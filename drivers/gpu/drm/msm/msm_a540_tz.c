// SPDX-License-Identifier: GPL-2.0-only
/* Adreno 540 DCVS v2 governor; algorithm based on Meta's msm-adreno-tz. */
#include <linux/devfreq.h>
#include <linux/devfreq-governor.h>
#include <linux/firmware/qcom/qcom_scm_addon.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/pm_opp.h>
#include <linux/slab.h>

#include "msm_gpu.h"

#define TZ_LEVELS 10
#define TZ_TOTAL_US 5000
#define TZ_BUSY_US 1000
#define TZ_BURST_US 50000

struct a540_tz {
	u32 freq[TZ_LEVELS]; /* descending Hz */
	unsigned int count;
	u64 total, busy;
	bool failed, monitoring;
};

/* SCM DCVS has one global context. A failed reset poisons it until reboot. */
static DEFINE_MUTEX(tz_owner_lock);
static DEFINE_MUTEX(tz_events_lock);
static struct devfreq *tz_owner;
static bool tz_poisoned;

/* df->lock and tz_owner_lock are held, in that order. */
static int tz_reset(void)
{
	int ret = qcom_scm_dcvs_reset();

	if (ret)
		tz_poisoned = true;
	return ret;
}

/* Reject an altered or partially disabled OPP table, including added OPPs. */
static int tz_check_table(struct devfreq *df, struct a540_tz *tz)
{
	struct msm_a540_tz_state *state = msm_a540_tz_get_state(df);
	struct dev_pm_opp *opp;
	unsigned int i;

	if (!state || state->max_state != tz->count ||
	    df->max_state != tz->count || !df->freq_table ||
	    dev_pm_opp_get_opp_count(df->dev.parent) != tz->count)
		return -ESTALE;
	for (i = 0; i < tz->count; i++) {
		unsigned long f = tz->freq[tz->count - i - 1];

		if (state->freq_table[i] != f || df->freq_table[i] != f)
			return -ESTALE;
		opp = dev_pm_opp_find_freq_exact(df->dev.parent, f, true);
		if (IS_ERR(opp))
			return -ESTALE;
		dev_pm_opp_put(opp);
	}
	return 0;
}

static int tz_target(struct devfreq *df, unsigned long *freq)
{
	struct devfreq_dev_status *stat = &df->last_status;
	struct a540_tz *tz = df->governor_data;
	unsigned int level;
	s64 next;
	s32 delta;
	int ret;

	lockdep_assert_held(&df->lock);
	if (!tz || tz->failed)
		return -EIO;
	/* Core may request an update while the GPU is suspended. */
	if (atomic_read(&df->suspend_count)) {
		*freq = df->previous_freq;
		return 0;
	}
	ret = tz_check_table(df, tz);
	if (ret)
		goto fail;
	ret = devfreq_update_stats(df);
	if (ret)
		goto fail;
	for (level = 0; level < tz->count; level++)
		if (tz->freq[level] == stat->current_frequency)
			break;
	if (level == tz->count) {
		ret = -ESTALE;
		goto fail;
	}
	*freq = stat->current_frequency;
	if (stat->busy_time > stat->total_time || stat->total_time > U32_MAX ||
	    stat->busy_time > U32_MAX || tz->total > U32_MAX - stat->total_time ||
	    tz->busy > U32_MAX - stat->busy_time) {
		ret = -ERANGE;
		goto fail;
	}
	tz->total += stat->total_time;
	tz->busy += stat->busy_time;
	if (!stat->total_time || tz->total < TZ_TOTAL_US || tz->busy < TZ_BUSY_US)
		return 0;
	if (tz->busy > TZ_BURST_US) {
		delta = -(s32)level;
	} else {
		mutex_lock(&tz_owner_lock);
		ret = tz_poisoned || tz_owner != df ? -EIO :
			qcom_scm_dcvs_update_v2_delta(level, tz->total, tz->busy, &delta);
		mutex_unlock(&tz_owner_lock);
		if (ret)
			goto fail;
	}
	tz->total = tz->busy = 0;
	next = (s64)level + delta;
	next = clamp_t(s64, next, 0, tz->count - 1);
	*freq = tz->freq[next];
	return 0;
fail:
	tz->failed = true;
	return ret;
}

static int tz_start(struct devfreq *df)
{
	struct msm_a540_tz_state *state;
	struct a540_tz *tz;
	u32 table[TZ_LEVELS + 1] = {};
	unsigned int i;
	int ret = 0, version = -1;
	bool attempted;

	tz = kzalloc(sizeof(*tz), GFP_KERNEL);
	if (!tz)
		return -ENOMEM;
	mutex_lock(&df->lock);
	state = msm_a540_tz_get_state(df);
	if (!state || !state->max_state || state->max_state >= TZ_LEVELS) {
		ret = -EINVAL;
		goto out;
	}
	tz->count = state->max_state;
	table[0] = tz->count;
	for (i = 0; i < tz->count; i++) {
		unsigned long f = state->freq_table[tz->count - 1 - i];

		if (!f || f > U32_MAX || (i && tz->freq[i - 1] <= f)) {
			ret = -EINVAL;
			goto out;
		}
		table[i + 1] = tz->freq[i] = f;
	}
	ret = tz_check_table(df, tz);
	if (ret)
		goto out;
	mutex_lock(&tz_owner_lock);
	if (tz_poisoned || tz_owner) {
		ret = tz_poisoned ? -EIO : -EBUSY;
		goto owner_out;
	}
	tz_owner = df;
	ret = qcom_scm_dcvs_init_v2_table(table, ARRAY_SIZE(table), &version,
					   &attempted);
	if (!ret && version != 0)
		ret = -EOPNOTSUPP;
	if (ret) {
		/* INIT may have changed secure state even on an error. */
		if (attempted)
			tz_reset();
		tz_owner = NULL;
		goto owner_out;
	}
	df->governor_data = tz;
	/* Prevent interval writes from queuing uninitialized work. */
	df->stop_polling = true;
owner_out:
	mutex_unlock(&tz_owner_lock);
out:
	mutex_unlock(&df->lock);
	if (ret) {
		kfree(tz);
		return ret;
	}
	if (!atomic_read(&df->suspend_count)) {
		devfreq_monitor_start(df);
		tz->monitoring = true;
	}
	return 0;
}

static int tz_event(struct devfreq *df, unsigned int event, void *data)
{
	struct a540_tz *tz;
	int ret = 0;

	/* Event callbacks and monitor helpers run without df->lock. */
	mutex_lock(&tz_events_lock);
	if (event == DEVFREQ_GOV_START) {
		ret = tz_start(df);
		goto out;
	}
	/* A PM event may have sampled the previous governor before STOP. */
	if (tz_owner != df) {
		ret = -ENODEV;
		goto out;
	}
	tz = df->governor_data;
	if (!tz) {
		ret = -EINVAL;
		goto out;
	}
	switch (event) {
	case DEVFREQ_GOV_STOP:
		if (tz->monitoring)
			devfreq_monitor_stop(df);
		mutex_lock(&df->lock);
		mutex_lock(&tz_owner_lock);
		if (tz_owner == df) {
			ret = tz_reset();
			tz_owner = NULL;
		}
		mutex_unlock(&tz_owner_lock);
		df->governor_data = NULL;
		mutex_unlock(&df->lock);
		kfree(tz);
		/* STOP has completed; a reset failure remains globally latched. */
		if (ret)
			dev_err(&df->dev, "DCVS reset failed; governor disabled until reboot\n");
		ret = 0;
		break;
	case DEVFREQ_GOV_SUSPEND:
		if (tz->monitoring)
			devfreq_monitor_suspend(df);
		mutex_lock(&df->lock);
		mutex_lock(&tz_owner_lock);
		ret = tz_owner == df ? tz_reset() : -EIO;
		mutex_unlock(&tz_owner_lock);
		tz->total = tz->busy = 0;
		if (ret)
			tz->failed = true;
		mutex_unlock(&df->lock);
		break;
	case DEVFREQ_GOV_RESUME:
		mutex_lock(&df->lock);
		ret = tz->failed ? -EIO : tz_check_table(df, tz);
		if (ret)
			tz->failed = true;
		mutex_unlock(&df->lock);
		if (ret)
			break;
		if (!tz->monitoring) {
			devfreq_monitor_start(df);
			tz->monitoring = true;
		} else {
			devfreq_monitor_resume(df);
		}
		break;
	case DEVFREQ_GOV_UPDATE_INTERVAL:
		devfreq_update_interval(df, data);
		break;
	}
out:
	mutex_unlock(&tz_events_lock);
	return ret;
}

static struct devfreq_governor a540_tz_governor = {
	.name = "msm-adreno-tz",
	.attrs = DEVFREQ_GOV_ATTR_POLLING_INTERVAL | DEVFREQ_GOV_ATTR_TIMER,
	.get_target_freq = tz_target,
	.event_handler = tz_event,
};

static int __init a540_tz_init(void)
{
	return devfreq_add_governor(&a540_tz_governor);
}
subsys_initcall(a540_tz_init);
