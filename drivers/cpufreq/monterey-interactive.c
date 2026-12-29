// SPDX-License-Identifier: GPL-2.0-only
/* Quest SteamOS interactive governor, using scheduler windows. */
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

#define Q1_DEFAULT_WINDOW 20000U

struct q1_bucket {
	u64 id;
	u64 busy;
	u64 fresh;
};

struct q1_alert {
	struct hrtimer timer;
	struct work_struct *work;
	bool pending;
	bool io_busy;
	bool migration;
};

struct q1_cpu {
	struct q1_alert *alert;
	u64 idle, wall;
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
static LIST_HEAD(q1_active);
static unsigned int q1_window_us = Q1_DEFAULT_WINDOW;
static u64 q1_epoch, q1_origin;

/* The completed window has this ID. The current window is one ahead. */
static u64 q1_completed(u64 now)
{
	lockdep_assert_held(&q1_lock);
	return q1_epoch + div_u64(now - q1_origin, q1_window_us);
}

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
	if (!p || (is_idle_task(p) && (!c->alert || !c->alert->io_busy ||
				       !nr_iowait_cpu(cpu))))
		return;
	/* Bound catch-up after a long uninterrupted run. Only the current
	 * and last completed windows can still be sampled or migrated.
	 */
	if (now - start > 7 * q1_window_us) {
		if (!is_idle_task(p))
			p->q1.age = 5;
		start = now - 2 * q1_window_us;
	}
	while (start < now) {
		u64 id = q1_completed(start) + 1;
		u64 end = min(now, q1_origin + (id - q1_epoch) * q1_window_us);
		struct q1_bucket *b = q1_bucket(c, id);
		/* Long scheduler windows require 64-bit work in 100 kHz units. */
		u64 work = (end - start) * (c->khz / 100) * q1_scale(cpu);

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

	if (!alert || !alert->migration || alert->pending || delta < 10ULL * 1024 * 1024)
		return;
	alert->pending = true;
	hrtimer_start(&alert->timer, ms_to_ktime(1), HRTIMER_MODE_REL);
}

static u64 q1_khz(int cpu, u64 work)
{
	return work * 100 / (q1_window_us * q1_scale(cpu));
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
	u64 id, now, completed;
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
	completed = q1_completed(now);
	for (id = completed; id <= completed + 1; id++) {
		struct q1_bucket *b;
		u64 *work = p->q1.work[id & 1];
		u64 total = 0;

		if (id > p->q1.window || id + 1 < p->q1.window)
			continue;
		b = q1_bucket(to, id);
		for (i = 0; i < 4; i++) {
			struct q1_cpu *from = &per_cpu(q1_cpus, (src & ~3) + i);
			struct q1_bucket *old = &from->buckets[id & 1];
			u64 move = work[i];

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
	q1_notify(src, completed);
	q1_notify(dest, completed);
}

static enum hrtimer_restart q1_alert_tick(struct hrtimer *timer)
{
	struct q1_alert *alert = container_of(timer, struct q1_alert, timer);

	queue_work(system_highpri_wq, alert->work);
	return HRTIMER_NORESTART;
}

#define Q1_LOAD_WORDS 31

struct q1_tunables {
	unsigned int use_sched_load;
	unsigned int use_migration_notif;
	unsigned int ignore_hispeed_on_notif;
	unsigned int above_hispeed_delay;
	unsigned int go_hispeed_load;
	unsigned int timer_rate;
	unsigned int io_is_busy;
	unsigned int min_sample_time;
	unsigned int max_freq_hysteresis;
	unsigned int hispeed_freq;
	unsigned int nr_loads;
	unsigned int loads[Q1_LOAD_WORDS];
};

struct q1_policy {
	struct list_head active;
	struct kobject kobj;
	struct q1_tunables tunables;
	struct q1_alert alert;
	struct cpufreq_policy *policy;
	struct mutex lock;
	struct hrtimer timer;
	struct work_struct work;
	unsigned int floor;
	u64 floor_time;
	u64 high_time;
	u64 max_time;
	bool reset_idle;
};

struct q1_attr {
	struct kobj_attribute attr;
	size_t offset;
	unsigned int min, max;
};

static ssize_t q1_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct q1_policy *q = container_of(kobj, struct q1_policy, kobj);
	struct q1_attr *a = container_of(attr, struct q1_attr, attr);
	unsigned int *value = (void *)&q->tunables + a->offset;

	guard(mutex)(&q->lock);
	return sysfs_emit(buf, "%u\n", READ_ONCE(*value));
}

static void q1_sync_flags(struct q1_policy *q)
{
	lockdep_assert_held(&q1_lock);
	q->alert.io_busy = q->tunables.io_is_busy;
	q->alert.migration = q->tunables.use_sched_load && q->tunables.use_migration_notif;
}

static void q1_arm(struct q1_policy *q, u64 now)
{
	u64 next;

	lockdep_assert_held(&q1_lock);
	if (q->tunables.use_sched_load)
		next = q1_origin + (q1_completed(now) - q1_epoch + 1) * q1_window_us;
	else
		next = now + q->tunables.timer_rate;
	hrtimer_start(&q->timer, ns_to_ktime(next * NSEC_PER_USEC), HRTIMER_MODE_ABS);
}

/* Like 4.4 sched_set_window(), migrated work must have the same scale
 * on both clusters. Leave a gap in IDs to invalidate sleeping tasks'
 * old work lazily without walking the task list under scheduler locks.
 */
static void q1_set_window(unsigned int period, u64 now)
{
	struct q1_policy *q;
	int cpu;

	lockdep_assert_held(&q1_lock);
	if (period == q1_window_us)
		return;
	q1_epoch = q1_completed(now) + 3;
	q1_origin = now;
	q1_window_us = period;
	for_each_possible_cpu(cpu) {
		struct q1_cpu *c = &per_cpu(q1_cpus, cpu);

		c->stamp = now;
		c->sampled = 0;
		c->estimated = 0;
		memset(c->buckets, 0, sizeof(c->buckets));
	}
	list_for_each_entry(q, &q1_active, active) {
		if (!q->tunables.use_sched_load)
			continue;
		WRITE_ONCE(q->tunables.timer_rate, period);
		q1_arm(q, now);
	}
}

static void q1_join_window(struct q1_policy *q, u64 now)
{
	struct q1_policy *other;

	lockdep_assert_held(&q1_lock);
	list_for_each_entry(other, &q1_active, active) {
		if (other != q && other->tunables.use_sched_load) {
			WRITE_ONCE(q->tunables.timer_rate, q1_window_us);
			return;
		}
	}
	q1_set_window(q->tunables.timer_rate, now);
}

static ssize_t q1_store(struct kobject *kobj, struct kobj_attribute *attr,
			const char *buf, size_t count)
{
	struct q1_policy *q = container_of(kobj, struct q1_policy, kobj);
	struct q1_attr *a = container_of(attr, struct q1_attr, attr);
	unsigned int *value = (void *)&q->tunables + a->offset;
	unsigned int v;

	if (kstrtouint(buf, 10, &v) || v < a->min || v > a->max)
		return -EINVAL;

	if (value == &q->tunables.timer_rate)
		v = jiffies_to_usecs(usecs_to_jiffies(v));

	guard(mutex)(&q->lock);
	guard(raw_spinlock_irqsave)(&q1_lock);
	if (*value == v)
		return count;
	if (value == &q->tunables.io_is_busy || value == &q->tunables.use_sched_load)
		q->reset_idle = true;
	WRITE_ONCE(*value, v);
	if (!list_empty(&q->active)) {
		u64 now = ktime_to_us(ktime_get());

		if (value == &q->tunables.timer_rate && q->tunables.use_sched_load)
			q1_set_window(v, now);
		else if (value == &q->tunables.timer_rate || value == &q->tunables.use_sched_load) {
			if (q->tunables.use_sched_load)
				q1_join_window(q, now);
			q1_arm(q, now);
		}
	}
	q1_sync_flags(q);
	return count;
}

#define Q1_ATTR(field, lo, hi)						\
	static struct q1_attr q1_##field = {				\
		.attr = __ATTR(field, 0644, q1_show, q1_store),		\
		.offset = offsetof(struct q1_tunables, field),		\
		.min = (lo), .max = (hi),				\
	}

Q1_ATTR(use_sched_load, 0, 1);
Q1_ATTR(use_migration_notif, 0, 1);
Q1_ATTR(ignore_hispeed_on_notif, 0, 1);
Q1_ATTR(above_hispeed_delay, 0, UINT_MAX);
Q1_ATTR(go_hispeed_load, 1, 100);
Q1_ATTR(timer_rate, 1, USEC_PER_SEC);
Q1_ATTR(io_is_busy, 0, 1);
Q1_ATTR(min_sample_time, 0, UINT_MAX);
Q1_ATTR(max_freq_hysteresis, 0, UINT_MAX);
Q1_ATTR(hispeed_freq, 1, UINT_MAX);

static ssize_t target_loads_show(struct kobject *kobj, struct kobj_attribute *attr,
				 char *buf)
{
	struct q1_policy *q = container_of(kobj, struct q1_policy, kobj);
	struct q1_tunables *t = &q->tunables;
	int i, len = 0;

	guard(mutex)(&q->lock);
	for (i = 0; i < t->nr_loads; i++)
		len += sysfs_emit_at(buf, len, "%u%c", t->loads[i],
				     i + 1 == t->nr_loads ? '\n' : i & 1 ? ':' : ' ');
	return len;
}

static ssize_t target_loads_store(struct kobject *kobj, struct kobj_attribute *attr,
				  const char *buf, size_t count)
{
	struct q1_policy *q = container_of(kobj, struct q1_policy, kobj);
	unsigned int loads[Q1_LOAD_WORDS], n = 0;
	char *rest, *word;

	char *copy __free(kfree) = kstrndup(buf, count, GFP_KERNEL);

	if (!copy)
		return -ENOMEM;
	rest = strim(copy);
	while ((word = strsep(&rest, n & 1 ? ":" : " "))) {
		if (n == ARRAY_SIZE(loads) || kstrtouint(word, 10, &loads[n]) ||
		    !loads[n] || (!(n & 1) && loads[n] > 100) ||
		    ((n & 1) && n > 1 && loads[n] <= loads[n - 2]))
			return -EINVAL;
		n++;
	}
	if (!(n & 1))
		return -EINVAL;

	guard(mutex)(&q->lock);
	memcpy(q->tunables.loads, loads, n * sizeof(*loads));
	q->tunables.nr_loads = n;
	return count;
}
static struct kobj_attribute q1_target_loads = __ATTR_RW(target_loads);

static struct attribute *q1_attrs[] = {
	&q1_use_sched_load.attr.attr,
	&q1_use_migration_notif.attr.attr,
	&q1_ignore_hispeed_on_notif.attr.attr,
	&q1_above_hispeed_delay.attr.attr,
	&q1_go_hispeed_load.attr.attr,
	&q1_timer_rate.attr.attr,
	&q1_io_is_busy.attr.attr,
	&q1_min_sample_time.attr.attr,
	&q1_max_freq_hysteresis.attr.attr,
	&q1_hispeed_freq.attr.attr,
	&q1_target_loads.attr,
	NULL,
};
ATTRIBUTE_GROUPS(q1);

static void q1_release(struct kobject *kobj)
{
	kfree(container_of(kobj, struct q1_policy, kobj));
}

static const struct kobj_type q1_ktype = {
	.sysfs_ops = &kobj_sysfs_ops,
	.default_groups = q1_groups,
	.release = q1_release,
};

static unsigned int target_load(const struct q1_tunables *t, unsigned int khz)
{
	unsigned int i;

	for (i = 0; i + 1 < t->nr_loads && khz >= t->loads[i + 1]; i += 2)
		;
	return t->loads[i];
}

/* Find the lowest sufficient OSM row regardless of firmware table order. */
static unsigned int choose_rate(struct q1_policy *q, u64 demand)
{
	struct cpufreq_policy *p = q->policy;
	struct cpufreq_frequency_table *row;
	unsigned int best = p->max;

	cpufreq_for_each_valid_entry(row, p->freq_table) {
		unsigned int f = row->frequency;

		if (f >= p->min && f < best && demand / target_load(&q->tunables, f) <= f)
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
	struct q1_tunables *t = &q->tunables;
	unsigned int cpu, target, max_cpu = cpumask_first(p->cpus);
	u64 demand = 0, now, completed;
	bool hysteresis, restore, changing, notify, jump = false;
	int ret;

	guard(mutex)(&q->lock);
	scoped_guard(raw_spinlock_irqsave, &q1_lock) {
		now = ktime_to_us(ktime_get());
		completed = q1_completed(now);
		notify = q->alert.pending && q->alert.migration && t->ignore_hispeed_on_notif;
		q->alert.pending = false;
		for_each_cpu(cpu, p->cpus) {
			struct q1_cpu *c = &per_cpu(q1_cpus, cpu);
			struct q1_bucket *b;
			u64 load;

			q1_account(cpu, now);
			b = &c->buckets[completed & 1];
			c->estimated = q1_prediction(cpu, NULL);
			c->sampled = b->id == completed ? b->busy : 0;
			if (!t->use_sched_load || b->id != completed)
				continue;
			load = q1_khz(cpu, b->busy) * 100;
			if (load >= (u64)t->go_hispeed_load * p->cur && b->fresh * 4 >= b->busy * 3)
				jump = true;
			if (load > demand) {
				demand = load;
				max_cpu = cpu;
			}
		}
	}

	/* Idle-time sampling is the fallback when scheduler load is disabled. */
	if (!t->use_sched_load) {
		for_each_cpu(cpu, p->cpus) {
			struct q1_cpu *c = &per_cpu(q1_cpus, cpu);
			u64 wall, idle = get_cpu_idle_time(cpu, &wall, t->io_is_busy);
			u64 elapsed = wall - c->wall, asleep = idle - c->idle;
			u64 load;

			c->wall = wall;
			c->idle = idle;
			if (q->reset_idle || !elapsed || asleep >= elapsed)
				continue;
			load = mul_u64_u64_div_u64(elapsed - asleep, 100ULL * p->cur, elapsed);
			if (load > demand) {
				demand = load;
				max_cpu = cpu;
			}
		}
		q->reset_idle = false;
	}

	hysteresis = q->max_time && now - q->max_time < t->max_freq_hysteresis;
	restore = hysteresis && demand >= (u64)t->go_hispeed_load * p->cur && p->cur < p->max;
	target = choose_rate(q, demand);
	if (restore || jump)
		target = p->max;
	else if (!notify && demand >= (u64)t->go_hispeed_load * p->cur)
		target = p->cur < t->hispeed_freq ? t->hispeed_freq : max(target, t->hispeed_freq);
	if (hysteresis)
		target = max(target, t->hispeed_freq);
	target = cpufreq_driver_resolve_freq(p, target);
	if (!restore && !jump && !notify && p->cur >= t->hispeed_freq && target > p->cur &&
	    now - q->high_time < t->above_hispeed_delay)
		return;
	q->high_time = now;
	if (!restore && target < q->floor && now - q->floor_time < t->min_sample_time)
		return;

	changing = target != p->cur;
	ret = __cpufreq_driver_target(p, target, CPUFREQ_RELATION_L);
	q1_rate(p, p->cur);
	if (changing)
		trace_cpufreq_interactive_setspeed(max_cpu, target, p->cur);
	if (ret) {
		pr_warn_ratelimited("interactive: cpu%u transition failed: %d\n",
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
	u64 period;

	/* A concurrent window change may already have queued the next tick. */
	scoped_guard(raw_spinlock_irqsave, &q1_lock) {
		if (list_empty(&q->active) || hrtimer_is_queued(timer))
			return HRTIMER_NORESTART;
		period = q->tunables.timer_rate;
		hrtimer_forward_now(timer, ns_to_ktime(period * NSEC_PER_USEC));
	}
	queue_work(system_highpri_wq, &q->work);
	return HRTIMER_RESTART;
}

static int q1_policy_init(struct cpufreq_policy *p)
{
	struct q1_policy *q;
	unsigned int first = cpumask_first(p->related_cpus);
	int ret;

	if ((!of_machine_is_compatible("oculus,monterey-pvt-b-sdc") &&
	     !of_machine_is_compatible("oculus,monterey-pvt-sdc")) ||
	    !p->freq_table || (first != 0 && first != 4))
		return -ENODEV;
	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	q->policy = p;
	/* holo-perf.sh sets these per cluster on the existing installation. */
	q->tunables = (struct q1_tunables) {
		.use_sched_load = 1,
		.use_migration_notif = 1,
		.ignore_hispeed_on_notif = 1,
		.above_hispeed_delay = 19000,
		.go_hispeed_load = 90,
		.timer_rate = Q1_DEFAULT_WINDOW,
		.io_is_busy = 1,
		.min_sample_time = 19000,
		.max_freq_hysteresis = 79000,
		.hispeed_freq = first ? 1574400 : 1248000,
		.nr_loads = first ? 5 : 3,
		.loads = { 80, first ? 1958400 : 1747200, first ? 90 : 95, 2112000, 95 },
	};
	INIT_LIST_HEAD(&q->active);
	mutex_init(&q->lock);
	INIT_WORK(&q->work, q1_update);
	q->alert.work = &q->work;
	hrtimer_setup(&q->alert.timer, q1_alert_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_setup(&q->timer, q1_sample_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ret = kobject_init_and_add(&q->kobj, &q1_ktype, &p->kobj, "interactive");
	if (ret) {
		kobject_put(&q->kobj);
		return ret;
	}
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
	int cpu;

	guard(mutex)(&q->lock);
	for_each_cpu(cpu, p->cpus) {
		struct q1_cpu *c = &per_cpu(q1_cpus, cpu);

		c->idle = get_cpu_idle_time(cpu, &c->wall, q->tunables.io_is_busy);
	}
	q1_rate(p, p->cur);
	on_each_cpu_mask(p->cpus, q1_seed, NULL, 1);
	scoped_guard(raw_spinlock_irqsave, &q1_lock) {
		if (q->tunables.use_sched_load)
			q1_join_window(q, ktime_to_us(ktime_get()));
		list_add(&q->active, &q1_active);
		q1_sync_flags(q);
		q->alert.pending = false;
		for_each_cpu(cpu, p->cpus)
			per_cpu(q1_cpus, cpu).alert = &q->alert;
		q1_arm(q, ktime_to_us(ktime_get()));
	}
	q->floor = p->cur;
	q->max_time = 0;
	q->high_time = q->floor_time = ktime_to_us(ktime_get());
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
		list_del_init(&q->active);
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
	struct q1_policy *q = p->governor_data;

	p->governor_data = NULL;
	kobject_del(&q->kobj);
	kobject_put(&q->kobj);
}

static struct cpufreq_governor q1_interactive = {
	.name = "interactive",
	.init = q1_policy_init,
	.start = q1_start,
	.limits = q1_limits,
	.stop = q1_stop,
	.exit = q1_exit,
	.flags = CPUFREQ_GOV_DYNAMIC_SWITCHING,
};
cpufreq_governor_init(q1_interactive);
