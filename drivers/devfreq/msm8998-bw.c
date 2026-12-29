// SPDX-License-Identifier: GPL-2.0-only
/* MSM8998 v2 active-only APSS and GFX votes on BIMC and EBI1. */
#include <linux/devfreq.h>
#include <linux/mutex.h>
#include <linux/math64.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/soc/qcom/msm8998-bw.h>
#include <linux/soc/qcom/smd-rpm.h>
#include <linux/sizes.h>

static const unsigned long levels[] = {
	762, 1144, 1525, 2288, 3143, 4173, 5195, 5859, 7759, 9887, 11863, 13763,
};

static const char * const clients[] = {
	"soc:qcom,cpubw", "soc:qcom,mincpubw",
	"soc:qcom,memlat-cpu0", "soc:qcom,memlat-cpu4",
};

struct bimc_vote {
	u32 khz;
	u64 average;
};

struct gpu_vote {
	unsigned long hz, peak;
	u64 average;
	int mod;
};

struct bimc {
	struct qcom_smd_rpm *rpm;
	unsigned long cpu[ARRAY_SIZE(clients)];
	struct gpu_vote gpu;
	unsigned int watermark;
	struct bimc_vote committed;
	bool dirty, average_known, ready;
};

static DEFINE_MUTEX(bimc_lock);
static struct bimc *provider;
static struct gpu_vote retained_gpu;

static int set_clock(struct bimc *b, u32 khz)
{
	struct clk_smd_rpm_req req = {
		.key = cpu_to_le32(QCOM_RPM_SMD_KEY_RATE),
		.nbytes = cpu_to_le32(sizeof(__le32)),
		.value = cpu_to_le32(khz),
	};

	return qcom_rpm_smd_write(b->rpm, QCOM_SMD_RPM_ACTIVE_STATE,
				  QCOM_SMD_RPM_MEM_CLK, 0, &req, sizeof(req));
}

static int set_average(struct bimc *b, u64 bytes)
{
	/* The 8998 bus protocol uses a 64-bit BW KVP even for small votes. */
	struct {
		__le32 key, size;
		__le64 value;
	} req = {
		.key = cpu_to_le32(0x7762),
		.size = cpu_to_le32(sizeof(__le64)),
		.value = cpu_to_le64(bytes),
	};

	return qcom_rpm_smd_write(b->rpm, QCOM_SMD_RPM_ACTIVE_STATE,
				  QCOM_SMD_RPM_BUS_SLAVE, 0, &req, sizeof(req));
}

static int restore(struct bimc *b)
{
	int ret;

	/* An unacknowledged request may have reached RPM. Re-establish the
	 * rpmcc handoff clock before restoring AB, even across repeated faults.
	 */
	b->dirty = true;
	ret = set_clock(b, INT_MAX);
	if (!ret && b->average_known)
		ret = set_average(b, b->committed.average);
	if (!ret)
		ret = set_clock(b, b->committed.khz);
	if (!ret)
		b->dirty = false;
	return ret;
}

static int commit(struct bimc *b)
{
	struct bimc_vote next;
	unsigned long peak = b->gpu.peak;
	u64 bytes;
	unsigned int i;
	int ret;

	lockdep_assert_held(&bimc_lock);
	if (b->dirty) {
		ret = restore(b);
		if (ret)
			return ret;
	}

	for (i = 0; i < ARRAY_SIZE(b->cpu); i++)
		peak = max(peak, b->cpu[i]);

	/* CPU votes are peak only. EBI has two ports and 153% utilization. */
	next.average = (b->gpu.average ?: b->gpu.peak / 4) * SZ_1M;
	bytes = max_t(u64, (u64)peak * SZ_1M, div64_u64(next.average * 153, 200));
	next.khz = DIV_ROUND_UP_ULL(bytes, 8 * 1000);
	if (next.khz > b->committed.khz) {
		ret = set_clock(b, next.khz);
		if (ret)
			goto undo;
	}
	if (next.average != b->committed.average) {
		ret = set_average(b, next.average);
		if (ret)
			goto undo;
	}
	if (next.khz < b->committed.khz) {
		ret = set_clock(b, next.khz);
		if (ret)
			goto undo;
	}
	if (next.average != b->committed.average)
		b->average_known = true;
	b->committed = next;
	return 0;
undo:
	if (restore(b))
		pr_err_ratelimited("msm8998-bw: RPM recovery pending\n");
	return ret;
}

struct gpu_level {
	unsigned long hz;
	int base, low, high;
};

static const struct gpu_level map[] = {
	{ 710000097, 12, 12, 12 }, { 670000048, 12, 11, 12 },
	{ 596000097, 11, 9, 12 }, { 515000097, 11, 9, 12 },
	{ 414000000, 9, 8, 11 }, { 342000000, 8, 5, 9 },
	{ 257000024, 5, 3, 8 },
};

static const struct gpu_level *lookup(unsigned long hz)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(map); i++)
		if (hz == map[i].hz)
			return &map[i];
	return NULL;
}

static int submit_gpu(struct bimc *b, struct gpu_vote vote)
{
	struct gpu_vote old = b->gpu;
	int ret;

	b->gpu = vote;
	ret = commit(b);
	if (ret) {
		/* A failed release retains demand for RPM recovery, but the
		 * previous sampling interval ended when the GPU powered down.
		 */
		if (!vote.peak) {
			old.hz = 0;
			old.mod = 0;
		}
		b->gpu = old;
	}
	return ret;
}

int msm8998_gpu_vote(unsigned long hz, bool raise_only)
{
	const struct gpu_level *level = lookup(hz);
	struct gpu_vote vote = {};

	if (!of_machine_is_compatible("qcom,msm8998"))
		return 0;
	if (hz && !level)
		return -EINVAL;

	guard(mutex)(&bimc_lock);
	if (!provider)
		return -EPROBE_DEFER;
	if (level) {
		/* Keep a retained AB for a guard only, never for startup. */
		if (provider->gpu.hz || raise_only)
			vote = provider->gpu;
		if (hz != vote.hz && (vote.mod < 0 || hz > vote.hz))
			vote.mod = 0;
		vote.hz = hz;
		vote.peak = levels[clamp(level->base + vote.mod, 1, 12) - 1];
		if (raise_only) {
			/* Publish a new level only once the clock has changed. */
			vote.peak = max(vote.peak, provider->gpu.peak);
			vote.hz = provider->gpu.hz;
			vote.mod = provider->gpu.mod;
		}
	}
	return submit_gpu(provider, vote);
}
EXPORT_SYMBOL_GPL(msm8998_gpu_vote);

/* The 50 ms window is supplied by the GPU's paired VBIF and busy counters. */
int msm8998_gpu_sample(unsigned long hz, u64 total, u64 busy, u64 beats, u64 wait)
{
	const struct gpu_level *level = lookup(hz);
	struct gpu_vote vote;
	unsigned int norm, up, down, index;
	u64 ab;

	if (!level || !total)
		return -EINVAL;
	guard(mutex)(&bimc_lock);
	if (!provider)
		return -ENODEV;
	vote = provider->gpu;
	if (vote.hz != hz || vote.peak != levels[clamp(level->base + vote.mod, 1, 12) - 1])
		return 0;
	index = clamp(level->base + vote.mod, 1, 12) - 1;
	norm = div64_u64(beats + wait, total);
	if (norm > provider->watermark) {
		provider->watermark = norm;
		if (level->base + vote.mod < level->high)
			vote.mod++;
	} else {
		up = index == 11 ? 100 : levels[index] * 100 / levels[11] - 5;
		down = index > 1 ? levels[index - 1] * 100 / levels[11] - 10 : 0;
		if (index == 1)
			down = 10;
		norm = norm * 100 / 80;
		if (norm > up * provider->watermark / 100 &&
		    div64_u64(100 * busy, total) > 75) {
			if (level->base + vote.mod < level->high)
				vote.mod++;
		} else if (norm < down * provider->watermark / 100 &&
			   level != map && level->base + vote.mod > level->low) {
			vote.mod--;
		}
	}

	/* 32 bytes per beat. Quantize average bandwidth in 160 MiB/s steps. */
	ab = div64_u64(beats, total) * 32 * 1000000ULL;
	vote.average = roundup(ab >> 20, 160);
	vote.peak = levels[clamp(level->base + vote.mod, 1, 12) - 1];
	return submit_gpu(provider, vote);
}
EXPORT_SYMBOL_GPL(msm8998_gpu_sample);

struct cpu_client {
	struct devfreq_dev_profile profile;
	struct bimc *bus;
	unsigned int index;
};

static int cpu_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct cpu_client *c = dev_get_drvdata(dev);
	unsigned long *vote = &c->bus->cpu[c->index];
	unsigned long old;
	struct dev_pm_opp *opp;
	int ret;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);

	guard(mutex)(&bimc_lock);
	old = *vote;
	*vote = *freq;
	/* START runs synchronously while the four devices are registered. */
	ret = c->bus->ready ? commit(c->bus) : 0;
	if (ret)
		*vote = old;
	return ret;
}

static void unregister_cpu(void *data)
{
	platform_device_unregister(data);
}

static void remove_opps(void *data)
{
	dev_pm_opp_remove_all_dynamic(data);
}

static void remove_df(void *data)
{
	devfreq_remove_device(data);
}

static int add_cpu(struct device *parent, struct bimc *b, unsigned int index)
{
	struct platform_device *pdev;
	struct cpu_client *c;
	struct devfreq *df;
	unsigned int i;
	int ret;

	c = devm_kzalloc(parent, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	pdev = platform_device_register_data(parent, clients[index],
					     PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	ret = devm_add_action_or_reset(parent, unregister_cpu, pdev);
	if (ret)
		return ret;
	c->bus = b;
	c->index = index;
	c->profile.target = cpu_target;
	c->profile.initial_freq = b->cpu[index];
	platform_set_drvdata(pdev, c);
	ret = devm_add_action_or_reset(parent, remove_opps, &pdev->dev);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(levels); i++) {
		ret = dev_pm_opp_add(&pdev->dev, levels[i], 0);
		if (ret)
			return ret;
	}
	df = devfreq_add_device(&pdev->dev, &c->profile,
				index ? DEVFREQ_GOV_POWERSAVE : DEVFREQ_GOV_PERFORMANCE,
				NULL);
	if (IS_ERR(df))
		return PTR_ERR(df);
	return devm_add_action_or_reset(parent, remove_df, df);
}

static void detach(void *data)
{
	struct bimc *b = data;

	guard(mutex)(&bimc_lock);
	provider = NULL;
	retained_gpu = b->gpu;
	/* Preserve the last EBI vote if an active GPU still depends on it. */
	if (set_clock(b, INT_MAX))
		pr_err("msm8998-bw: failed to restore BIMC handoff\n");
}

static int msm8998_bw_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bimc *b;
	unsigned int i;
	int ret;

	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->rpm = dev_get_drvdata(dev->parent->parent);
	if (!b->rpm)
		return -EPROBE_DEFER;
	b->committed.khz = INT_MAX;
	b->gpu = retained_gpu;
	b->watermark = 350;
	b->committed.average = (b->gpu.average ?: b->gpu.peak / 4) * SZ_1M;
	/* rpmcc only established the clock. Never synthesize an initial
	 * EBI request of zero. Reassert a retained GPU before lowering BIMC.
	 */
	b->average_known = b->gpu.peak != 0;
	b->dirty = b->average_known;
	b->cpu[0] = levels[ARRAY_SIZE(levels) - 1];
	for (i = 1; i < ARRAY_SIZE(clients); i++)
		b->cpu[i] = levels[0];

	ret = devm_add_action_or_reset(dev, detach, b);
	if (ret)
		return ret;
	/* rpmcc handed both contexts off at INT_MAX. These clients only
	 * own active requests. Leave the independent sleep vote intact.
	 */
	for (i = 0; i < ARRAY_SIZE(clients); i++) {
		ret = add_cpu(dev, b, i);
		if (ret)
			return dev_err_probe(dev, ret, "registering %s\n", clients[i]);
	}

	guard(mutex)(&bimc_lock);
	ret = commit(b);
	if (ret)
		return dev_err_probe(dev, ret, "BIMC handoff\n");
	b->ready = true;
	provider = b;
	return 0;
}

static struct platform_driver msm8998_bw_driver = {
	.probe = msm8998_bw_probe,
	.driver = {
		.name = "msm8998-bw",
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(msm8998_bw_driver);
