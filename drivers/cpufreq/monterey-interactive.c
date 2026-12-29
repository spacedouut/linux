// SPDX-License-Identifier: GPL-2.0-only
/* Fixed Quest SteamOS interactive profile, using scheduler windows. */
#include <linux/cpufreq.h>
#include <linux/hrtimer.h>
#include <linux/math64.h>
#include <linux/monterey-load.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/sched/cpufreq.h>
#include <linux/sched/stat.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/workqueue.h>

#define CREATE_TRACE_POINTS
#include <trace/events/cpufreq_interactive.h>

#define Q1_WINDOW 20000ULL

struct q1_bucket {
	u64 id;
	u64 busy;
	u64 fresh;
};

struct q1_alert {
	struct hrtimer timer;
	struct work_struct *work;
	bool pending;
};

struct q1_cpu {
	struct q1_alert *alert;
	u64 sampled;
	u64 estimated;
	unsigned int ceiling;
	unsigned int reference;
	struct task_struct *running;
	struct q1_bucket buckets[2];
	u64 stamp;
	unsigned int khz;
};

/* Scheduler locks nest outside this lock. Never call cpufreq under it.
 * A running task stays alive until its switch-out replaces the pointer.
 */
static DEFINE_RAW_SPINLOCK(q1_lock);
static DEFINE_PER_CPU(struct q1_cpu, q1_cpus);

static struct q1_bucket *q1_bucket(struct q1_cpu *c, u64 id)
{
	struct q1_bucket *b = &c->buckets[id & 1];

	if (b->id != id)
		*b = (struct q1_bucket){ .id = id };
	return b;
}

static void q1_roll(struct task_struct *p, u64 id)
{
	if (p->q1.window == id)
		return;
	if (id > p->q1.window + 1)
		memset(p->q1.work, 0, sizeof(p->q1.work));
	p->q1.window = id;
	memset(p->q1.work[id & 1], 0, sizeof(p->q1.work[0]));
	p->q1.young[id & 1] = p->q1.age < 5;
	if (p->q1.age < 5)
		p->q1.age++;
}

/* msm8998.dtsi efficiency 1024:1536. Keep work in a common unit
 * through repeated transfers, converting only at the consumer.
 */
static unsigned int q1_scale(int cpu)
{
	return cpu < 4 ? 2 : 3;
}

static void q1_account(int cpu, u64 now)
{
	struct q1_cpu *c = &per_cpu(q1_cpus, cpu);
	struct task_struct *p = c->running;
	u64 start = c->stamp;

	c->stamp = now;
	if (!p || (is_idle_task(p) && !nr_iowait_cpu(cpu)))
		return;
	/* Bound catch-up after a long uninterrupted run. Only the current
	 * and last completed windows can still be sampled or migrated.
	 */
	if (now - start > 7 * Q1_WINDOW) {
		if (!is_idle_task(p))
			p->q1.age = 5;
		start = now - 2 * Q1_WINDOW;
	}
	while (start < now) {
		u64 id = start / Q1_WINDOW + 1;
		u64 end = min_t(u64, now, id * Q1_WINDOW);
		struct q1_bucket *b = q1_bucket(c, id);
		/* 100 kHz units keep one task-window within 32 bits. */
		u32 work = (end - start) * (c->khz / 100) * q1_scale(cpu);

		b->busy += work;
		if (!is_idle_task(p)) {
			q1_roll(p, id);
			p->q1.work[id & 1][cpu % 4] += work;
			if (p->q1.young[id & 1])
				b->fresh += work;
		}
		start = end;
	}
}

void q1_iowait_end(int cpu)
{
	if (!READ_ONCE(per_cpu(q1_cpus, cpu).khz))
		return;
	guard(raw_spinlock_irqsave)(&q1_lock);
	q1_account(cpu, ktime_to_us(ktime_get()));
}

void q1_switch(struct task_struct *next)
{
	struct q1_cpu *c = this_cpu_ptr(&q1_cpus);

	if (!READ_ONCE(c->khz))
		return;
	guard(raw_spinlock_irqsave)(&q1_lock);
	if (c->khz) {
		q1_account(smp_processor_id(), ktime_to_us(ktime_get()));
		c->running = next;
	}
}

/* Meta's unmodified frequency delta thresholds are in kHz. */
static void q1_alert_delta(struct q1_cpu *c, u64 delta)
{
	struct q1_alert *alert = c->alert;

	if (!alert || alert->pending || delta < 10ULL * 1024 * 1024)
		return;
	alert->pending = true;
	hrtimer_start(&alert->timer, ms_to_ktime(1), HRTIMER_MODE_REL);
}

static u64 q1_khz(int cpu, u64 work)
{
	return work * 100 / (Q1_WINDOW * q1_scale(cpu));
}

static void q1_notify(int cpu, u64 id)
{
	struct q1_cpu *c = &per_cpu(q1_cpus, cpu);
	struct q1_bucket *b = &c->buckets[id & 1];
	u64 busy = b->id == id ? b->busy : 0;
	u64 delta = max(busy, c->sampled) - min(busy, c->sampled);

	q1_alert_delta(c, q1_khz(cpu, delta));
}

static u64 q1_prediction(int cpu, struct task_struct *incoming)
{
	struct q1_cpu *c = &per_cpu(q1_cpus, cpu);

	return (u64)q1_estimate(cpu, incoming) * c->reference / SCHED_CAPACITY_SCALE;
}

void q1_migrate(struct task_struct *p, int dest)
{
	int src = task_cpu(p);
	struct q1_cpu *to = &per_cpu(q1_cpus, dest);
	u64 id, now;
	int i;

	if (src == dest)
		return;
	guard(raw_spinlock_irqsave)(&q1_lock);
	if (src / 4 == dest / 4) {
		u64 prev, predicted;

		if (!to->khz || to->khz >= to->ceiling)
			return;
		prev = max(to->estimated, q1_khz(dest, to->sampled));
		predicted = q1_prediction(dest, p);
		if (predicted > prev)
			q1_alert_delta(to, predicted - prev);
		return;
	}
	if (!to->khz || !per_cpu(q1_cpus, src).khz) {
		/* Slot indices are local to a cluster. Never debit a different
		 * CPU's work when a task returns through an inactive policy.
		 */
		memset(p->q1.work, 0, sizeof(p->q1.work));
		return;
	}
	now = ktime_to_us(ktime_get());
	q1_account(dest, now);
	for (id = now / Q1_WINDOW; id <= now / Q1_WINDOW + 1; id++) {
		struct q1_bucket *b;
		u32 *work = p->q1.work[id & 1];
		u32 total = 0;

		if (id > p->q1.window || id + 1 < p->q1.window)
			continue;
		b = q1_bucket(to, id);
		for (i = 0; i < 4; i++) {
			struct q1_cpu *from = &per_cpu(q1_cpus, (src & ~3) + i);
			struct q1_bucket *old = &from->buckets[id & 1];
			u32 move = work[i];

			if (!move || old->id != id)
				continue;
			move = min_t(u64, move, old->busy);
			total += move;
			old->busy -= move;
			b->busy += move;
			if (p->q1.young[id & 1]) {
				move = min_t(u64, move, old->fresh);
				old->fresh -= move;
				b->fresh += move;
			}
		}
		memset(work, 0, sizeof(p->q1.work[0]));
		work[dest % 4] = total;
	}
	q1_notify(src, now / Q1_WINDOW);
	q1_notify(dest, now / Q1_WINDOW);
}

static enum hrtimer_restart q1_alert_tick(struct hrtimer *timer)
{
	struct q1_alert *alert = container_of(timer, struct q1_alert, timer);

	queue_work(system_highpri_wq, alert->work);
	return HRTIMER_NORESTART;
}

struct q1_policy {
	struct q1_alert alert;
	struct cpufreq_policy *policy;
	struct mutex lock;
	struct hrtimer timer;
	struct work_struct work;
	unsigned int hispeed;
	unsigned int floor;
	u64 floor_time;
	u64 high_time;
	u64 max_time;
	bool big;
};

static unsigned int target_load(bool big, unsigned int khz)
{
	if (!big)
		return khz >= 1747200 ? 95 : 80;
	if (khz >= 2112000)
		return 95;
	return khz >= 1958400 ? 90 : 80;
}

/* Both target-load curves are monotonic. Find the lowest sufficient OSM
 * row without depending on the order of the firmware table.
 */
static unsigned int choose_rate(struct q1_policy *q, u64 demand)
{
	struct cpufreq_policy *p = q->policy;
	struct cpufreq_frequency_table *row;
	unsigned int best = p->max;

	cpufreq_for_each_valid_entry(row, p->freq_table) {
		unsigned int f = row->frequency;

		if (f >= p->min && f < best && demand / target_load(q->big, f) <= f)
			best = f;
	}
	return best;
}

static void q1_rate(struct cpufreq_policy *p, unsigned int khz)
{
	int cpu;
	u64 now;

	guard(raw_spinlock_irqsave)(&q1_lock);
	now = ktime_to_us(ktime_get());
	for_each_cpu(cpu, p->cpus) {
		struct q1_cpu *c = &per_cpu(q1_cpus, cpu);

		q1_account(cpu, now);
		if (!khz)
			c->running = NULL;
		c->ceiling = p->max;
		c->reference = p->cpuinfo.max_freq;
		WRITE_ONCE(c->khz, khz);
	}
}

static void q1_update(struct work_struct *work)
{
	struct q1_policy *q = container_of(work, struct q1_policy, work);
	struct cpufreq_policy *p = q->policy;
	unsigned int cpu, target, max_cpu = cpumask_first(p->cpus);
	u64 demand = 0, now;
	bool hysteresis, restore, changing, notify, jump = false;
	int ret;

	guard(mutex)(&q->lock);
	scoped_guard(raw_spinlock_irqsave, &q1_lock) {
		now = ktime_to_us(ktime_get());
		notify = q->alert.pending;
		q->alert.pending = false;
		for_each_cpu(cpu, p->cpus) {
			struct q1_cpu *c = &per_cpu(q1_cpus, cpu);
			struct q1_bucket *b;
			u64 load;

			q1_account(cpu, now);
			b = &c->buckets[(now / Q1_WINDOW) & 1];
			c->estimated = q1_prediction(cpu, NULL);
			c->sampled = b->id == now / Q1_WINDOW ? b->busy : 0;
			if (b->id != now / Q1_WINDOW)
				continue;
			load = q1_khz(cpu, b->busy) * 100;
			if (load >= 90ULL * p->cur && b->fresh * 4 >= b->busy * 3)
				jump = true;
			if (load > demand) {
				demand = load;
				max_cpu = cpu;
			}
		}
	}

	hysteresis = q->max_time && now - q->max_time < 79000;
	restore = hysteresis && demand >= 90ULL * p->cur && p->cur < p->max;
	target = choose_rate(q, demand);
	if (restore || jump)
		target = p->max;
	else if (!notify && demand >= 90ULL * p->cur)
		target = p->cur < q->hispeed ? q->hispeed : max(target, q->hispeed);
	if (hysteresis)
		target = max(target, q->hispeed);
	target = cpufreq_driver_resolve_freq(p, target);
	if (!restore && !jump && !notify && p->cur >= q->hispeed && target > p->cur &&
	    now - q->high_time < 19000)
		return;
	q->high_time = now;
	if (!restore && target < q->floor && now - q->floor_time < 19000)
		return;

	changing = target != p->cur;
	ret = __cpufreq_driver_target(p, target, CPUFREQ_RELATION_L);
	q1_rate(p, p->cur);
	if (changing)
		trace_cpufreq_interactive_setspeed(max_cpu, target, p->cur);
	if (ret) {
		pr_warn_ratelimited("q1-interactive: cpu%u transition failed: %d\n",
				    p->cpu, ret);
		return;
	}
	if (!restore || jump) {
		q->floor = p->cur;
		q->floor_time = now;
		if (p->cur >= p->max)
			q->max_time = now;
	}
}

static enum hrtimer_restart q1_sample_tick(struct hrtimer *timer)
{
	struct q1_policy *q = container_of(timer, struct q1_policy, timer);

	queue_work(system_highpri_wq, &q->work);
	hrtimer_forward_now(timer, ms_to_ktime(20));
	return HRTIMER_RESTART;
}

static int q1_policy_init(struct cpufreq_policy *p)
{
	struct q1_policy *q;
	unsigned int first = cpumask_first(p->related_cpus);

	if (!of_machine_is_compatible("oculus,monterey-pvt-b-sdc") ||
	    !p->freq_table || (first != 0 && first != 4))
		return -ENODEV;
	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	q->policy = p;
	q->big = first == 4;
	q->hispeed = q->big ? 1574400 : 1248000;
	mutex_init(&q->lock);
	INIT_WORK(&q->work, q1_update);
	q->alert.work = &q->work;
	hrtimer_setup(&q->alert.timer, q1_alert_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_setup(&q->timer, q1_sample_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	p->governor_data = q;
	return 0;
}

/* Local callback with interrupts disabled, serialized with switch-out.
 * Never retain a remotely sampled current pointer across a switch.
 */
static void q1_seed(void *unused)
{
	q1_switch(current);
}

static int q1_start(struct cpufreq_policy *p)
{
	struct q1_policy *q = p->governor_data;
	u64 now = ktime_to_us(ktime_get());
	int cpu;

	q1_rate(p, p->cur);
	on_each_cpu_mask(p->cpus, q1_seed, NULL, 1);
	scoped_guard(raw_spinlock_irqsave, &q1_lock) {
		q->alert.pending = false;
		for_each_cpu(cpu, p->cpus)
			per_cpu(q1_cpus, cpu).alert = &q->alert;
	}
	q->floor = p->cur;
	q->max_time = 0;
	q->high_time = q->floor_time = ktime_to_us(ktime_get());
	hrtimer_start(&q->timer, ns_to_ktime((now / Q1_WINDOW + 1) *
					     Q1_WINDOW * NSEC_PER_USEC), HRTIMER_MODE_ABS);
	return 0;
}

static void q1_limits(struct cpufreq_policy *p)
{
	struct q1_policy *q = p->governor_data;

	guard(mutex)(&q->lock);
	cpufreq_policy_apply_limits(p);
	q1_rate(p, p->cur);
}

static void q1_stop(struct cpufreq_policy *p)
{
	struct q1_policy *q = p->governor_data;
	int cpu;

	scoped_guard(raw_spinlock_irqsave, &q1_lock) {
		for_each_cpu(cpu, p->cpus)
			per_cpu(q1_cpus, cpu).alert = NULL;
	}
	hrtimer_cancel(&q->alert.timer);
	hrtimer_cancel(&q->timer);
	cancel_work_sync(&q->work);
	q1_rate(p, 0);
}

static void q1_exit(struct cpufreq_policy *p)
{
	kfree(p->governor_data);
	p->governor_data = NULL;
}

static struct cpufreq_governor q1_interactive = {
	.name = "q1-interactive",
	.init = q1_policy_init,
	.start = q1_start,
	.limits = q1_limits,
	.stop = q1_stop,
	.exit = q1_exit,
	.flags = CPUFREQ_GOV_DYNAMIC_SWITCHING,
};
cpufreq_governor_init(q1_interactive);
