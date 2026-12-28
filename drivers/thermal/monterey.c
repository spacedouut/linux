// SPDX-License-Identifier: GPL-2.0-only
/* Keep CPU and GPU ceilings conservative until the Quest cooling path works. */
#define pr_fmt(fmt) "monterey-cooling: " fmt

#include <linux/cpufreq.h>
#include <linux/moduleparam.h>
#include <linux/monterey-cooling.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#include "thermal_core.h"

/* Keep initial OSM bring-up at row zero unless this boot opts into scaling. */
static unsigned int monterey_max_khz __ro_after_init = 300000;
static unsigned int cpu4_max_khz __ro_after_init;
static bool auto_scale __ro_after_init;

/*
 * Keep a single boot argument. An older kernel rejects a pair as an
 * invalid uint and stays at row zero. Never install half a pair.
 */
static int set_ceiling(const char *val, const struct kernel_param *kp)
{
	char buf[sizeof("1478400,1574400")], *second = buf, *first;
	unsigned int cpu0, cpu4;

	monterey_max_khz = 300000;
	cpu4_max_khz = 0;
	auto_scale = false;
	if (!strcmp(val, "auto")) {
		auto_scale = true;
		return 0;
	}
	if (!strchr(val, ','))
		return param_set_uint(val, kp);

	if (strscpy(buf, val) < 0)
		return -EINVAL;
	first = strsep(&second, ",");
	if (kstrtouint(first, 10, &cpu0) || kstrtouint(second, 10, &cpu4) ||
	    cpu0 <= 300000 || cpu0 > 1478400 || cpu4 <= 300000 || cpu4 > 1574400)
		return -EINVAL;

	monterey_max_khz = cpu0;
	cpu4_max_khz = cpu4;
	return 0;
}

static int get_ceiling(char *buf, const struct kernel_param *kp)
{
	if (auto_scale)
		return scnprintf(buf, PAGE_SIZE, "auto\n");
	if (!cpu4_max_khz)
		return param_get_uint(buf, kp);

	return scnprintf(buf, PAGE_SIZE, "%u,%u\n", monterey_max_khz, cpu4_max_khz);
}

static const struct kernel_param_ops ceiling_ops = {
	.set = set_ceiling,
	.get = get_ceiling,
};
module_param_cb(monterey_max_khz, &ceiling_ops, &monterey_max_khz, 0444);
MODULE_PARM_DESC(monterey_max_khz, "Quest CPU ceiling in kHz, common, CPU0,CPU4 or auto");

/* The two policies share neither their clock nor their cap request. */
static DEFINE_MUTEX(limits_lock);
static struct freq_qos_request limits[2];

#ifdef CONFIG_DRM_MSM_A540_KGSL
/* A separate device vote keeps native devfreq and KGSL below the test cap. */
static unsigned int monterey_gpu_max_mhz __ro_after_init = 257;
module_param(monterey_gpu_max_mhz, uint, 0444);
MODULE_PARM_DESC(monterey_gpu_max_mhz, "Quest GPU test ceiling in MHz (default 257)");

#define GPU_MIN_KHZ DIV_ROUND_UP(257000024, HZ_PER_KHZ)
static struct dev_pm_qos_request gpu_limit;
static unsigned int gpu_max_khz;

bool monterey_gpu_test(void)
{
	return monterey_gpu_max_mhz > 257 && monterey_max_khz == 300000;
}

int monterey_gpu_bind(struct device *dev)
{
	u32 id[2];
	unsigned long rate;
	struct dev_pm_opp *opp;
	int ret;

	if (monterey_max_khz != 300000 ||
	    monterey_gpu_max_mhz < 257 || monterey_gpu_max_mhz > 710 ||
	    of_property_read_variable_u32_array(of_root, "qcom,board-id", id, 2, 2) != 2 ||
	    id[0] != 8 || id[1] != 0x0c)
		return -EINVAL;

	if (dev_pm_opp_get_opp_count(dev) != 7)
		return -EINVAL;
	opp = dev_pm_opp_find_freq_exact(dev, 257000024, true);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);

	rate = monterey_gpu_max_mhz * HZ_PER_MHZ;
	opp = dev_pm_opp_find_freq_ceil(dev, &rate);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);
	if (rate - monterey_gpu_max_mhz * HZ_PER_MHZ >= HZ_PER_KHZ)
		return -EINVAL;

	guard(mutex)(&limits_lock);
	if (dev_pm_qos_request_active(&gpu_limit))
		return -EBUSY;

	ret = dev_pm_qos_add_request(dev, &gpu_limit, DEV_PM_QOS_MAX_FREQUENCY,
				     GPU_MIN_KHZ);
	if (ret < 0)
		return ret;

	gpu_max_khz = DIV_ROUND_UP(rate, HZ_PER_KHZ);
	return 0;
}

void monterey_gpu_unbind(struct device *dev)
{
	guard(mutex)(&limits_lock);
	if (gpu_limit.dev == dev)
		dev_pm_qos_remove_request(&gpu_limit);
}

static void update_gpu_limit(bool allow)
{
	if (dev_pm_qos_request_active(&gpu_limit) &&
	    dev_pm_qos_update_request(&gpu_limit, allow ? gpu_max_khz : GPU_MIN_KHZ) < 0)
		pr_err_ratelimited("cannot update GPU limit\n");
}

void monterey_gpu_suspend(struct device *dev)
{
	/* The freezable monitor must qualify the fan again after system sleep. */
	guard(mutex)(&limits_lock);
	if (gpu_limit.dev == dev)
		update_gpu_limit(false);
}
#endif

static int monterey_policy(struct notifier_block *nb, unsigned long event, void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned int first = cpumask_first(policy->related_cpus);
	struct freq_qos_request *req;
	int ret;

	if (first != 0 && first != 4)
		return NOTIFY_DONE;

	req = &limits[first / 4];
	guard(mutex)(&limits_lock);
	if (event == CPUFREQ_CREATE_POLICY) {
		ret = freq_qos_add_request(&policy->constraints, req, FREQ_QOS_MAX,
					   policy->cpuinfo.min_freq);
		if (ret < 0)
			pr_err("cannot limit CPU%u: %d\n", first, ret);
	} else if (event == CPUFREQ_REMOVE_POLICY && freq_qos_request_active(req)) {
		freq_qos_remove_request(req);
	}

	return NOTIFY_OK;
}

static struct notifier_block monterey_nb = {
	.notifier_call = monterey_policy,
};

static const char * const zones[] = {
	"cpu0-thermal", "cpu1-thermal", "cpu2-thermal", "cpu3-thermal",
	"cpu4-thermal", "cpu5-thermal", "cpu6-thermal", "cpu7-thermal",
	"gpu-bottom-thermal", "gpu-top-thermal", "mem-thermal", "battery-thermal",
};

/* Only cooling_work changes the per-zone hysteresis latches. */
static unsigned long tripped;

/* Use the stricter limits at boot clocks and with paired CPU ceilings. */
static bool use_bench_limits(void)
{
	return monterey_max_khz == 300000 || cpu4_max_khz;
}

/* Both the zone and its bindings are stable under the list and zone locks. */
static int check_zone(struct thermal_zone_device *tz, void *data)
{
	struct monterey_sample *sample = data;
	struct thermal_trip_desc *td;
	bool active = false, passive = false, critical = false, battery, gpu;
	int temp, high, low, span;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(zones); i++)
		if (!strcmp(zones[i], tz->type))
			break;
	if (i == ARRAY_SIZE(zones))
		return 0;
	if (sample->seen & BIT(i))
		return -EEXIST;
	sample->seen |= BIT(i);

	guard(thermal_zone)(tz);
	if (tz->state != TZ_STATE_READY || tz->mode != THERMAL_DEVICE_ENABLED ||
	    !tz->governor || strcmp(tz->governor->name, "step_wise") ||
	    __thermal_zone_get_temp(tz, &temp) || temp < -40000 || temp > 125000)
		return -ENODATA;

	battery = i == ARRAY_SIZE(zones) - 1;
	gpu = i == 8 || i == 9;
	high = battery ? 48000 : 85000;
	low = battery ? 46000 : 84000;
	for_each_trip_desc(tz, td) {
		const struct thermal_trip *trip = &td->trip;
		struct thermal_instance *instance;

		if (trip->type == THERMAL_TRIP_CRITICAL &&
		    trip->temperature > 0 && trip->temperature <= 110000)
			critical = true;

		list_for_each_entry(instance, &td->thermal_instances, trip_node) {
			const char *type = instance->cdev->type;

			if (trip->type == THERMAL_TRIP_PASSIVE && trip->temperature > 0 &&
			    trip->temperature <= (gpu ? 70000 : 75000) &&
			    !strncmp(type, gpu ? "devfreq-" : "cpufreq-", 8))
				passive = true;
			if (trip->type == THERMAL_TRIP_ACTIVE && !strcmp(type, "pwm-fan") &&
			    trip->temperature > 0 && trip->temperature <= high) {
				high = trip->temperature;
				low = min(low, high - trip->hysteresis);
				active = true;
			}
		}
	}
	if (!active || (i < 8 && (!passive || !critical)) ||
	    (gpu && auto_scale && monterey_gpu_test() && !passive))
		return -ENODEV;
	/* Linux reports both TSENS and battery in millidegrees Celsius. */
	span = battery ? 12000 : 30000;
	if (temp >= high)
		tripped |= BIT(i);
	else if (temp <= low)
		tripped &= ~BIT(i);

	/* Preserve both integer divisions and distinguish zero from below ramp. */
	if (temp >= high - span) {
		int fraction = (temp - (high - span)) * 256 / span;

		sample->fraction = max(sample->fraction, min(fraction, 256));
	}
	if (temp > low)
		sample->cool = false;

	/* Isolated trials stop at the start of the fan ramp. */
	if (sample->bench && temp <= 0)
		return -ERANGE;
	if (!auto_scale && (cpu4_max_khz || monterey_gpu_test()) && temp >= high - span)
		return -ERANGE;

	return 0;
}

static int check_fan(struct thermal_cooling_device *cdev, void *data)
{
	struct monterey_sample *sample = data;
	int ret;

	ret = monterey_fan_update(cdev, sample);
	if (ret > 0)
		sample->ready = true;

	return ret < 0 ? ret : 0;
}

static void check_cooling(struct work_struct *work);
static DECLARE_DELAYED_WORK(cooling_work, check_cooling);
static bool monitor_active __ro_after_init;

void monterey_poll_now(void)
{
	if (READ_ONCE(monitor_active))
		mod_delayed_work(system_freezable_wq, &cooling_work, 0);
}

static void check_cooling(struct work_struct *work)
{
	static bool capped;
	struct monterey_sample sample = {
		.cool = true,
		.fraction = -1,
		.bench = use_bench_limits(),
		.capped = capped,
	};
	static const unsigned int max_khz[] = { 1900800, 2208000 };
	static bool running;
	bool allow;
	int ret;
	unsigned int i;

	ret = for_each_thermal_zone(check_zone, &sample);
	sample.safe = !ret && sample.seen == GENMASK(ARRAY_SIZE(zones) - 1, 0);
	if (!sample.safe)
		pr_warn_ratelimited("zone check failed: seen=%#lx err=%d\n", sample.seen, ret);
	sample.tripped = tripped;
	if (monterey_max_khz < 300000)
		sample.safe = false;
	scoped_guard(mutex, &limits_lock) {
		for (i = 0; i < ARRAY_SIZE(limits); i++)
			sample.safe &= freq_qos_request_active(&limits[i]);
#ifdef CONFIG_DRM_MSM_A540_KGSL
		if (auto_scale && monterey_gpu_test())
			sample.safe &= dev_pm_qos_request_active(&gpu_limit);
#endif
	}
	allow = !for_each_thermal_cooling_device(check_fan, &sample) && sample.ready;

	guard(mutex)(&limits_lock);
	for (i = 0; i < ARRAY_SIZE(limits); i++)
		allow &= freq_qos_request_active(&limits[i]);
#ifdef CONFIG_DRM_MSM_A540_KGSL
	update_gpu_limit(allow && sample.safe && sample.cool);
#endif
	allow &= auto_scale || monterey_max_khz > 300000;
	/* A standby stop must wait for both CPU votes to reach row zero. */
	capped = !allow && sample.safe;

	for (i = 0; i < ARRAY_SIZE(limits); i++) {
		unsigned int requested = i && cpu4_max_khz ? cpu4_max_khz : monterey_max_khz;
		unsigned int cap = auto_scale ? max_khz[i] : min(max_khz[i], requested);

		if (!allow)
			cap = 300000;

		if (freq_qos_request_active(&limits[i]) &&
		    freq_qos_update_request(&limits[i], cap) < 0) {
			capped = false;
			pr_err_ratelimited("cannot update CPU%u limit\n", i * 4);
		}
	}

	if (running != allow) {
		running = allow;
		pr_info("CPU scaling %s\n", allow ? "enabled" : "limited to 300 MHz");
	}
	queue_delayed_work(system_freezable_wq, &cooling_work, HZ);
}

static int __init monterey_cooling_init(void)
{
	struct device_node *osm __free(device_node) = NULL;
	u32 id[2];
	int ret;

	if (!monterey_cooling_enabled())
		return 0;

	osm = of_find_compatible_node(NULL, NULL, "qcom,msm8998-cpufreq-hw");
	if (!of_device_is_available(osm))
		return 0;

	if ((auto_scale || cpu4_max_khz) &&
	    (!of_machine_is_compatible("oculus,monterey-pvt-b-sdc") ||
	     of_property_read_variable_u32_array(of_root, "qcom,board-id", id, 2, 2) != 2 ||
	     id[0] != 8 || id[1] != 0x0c)) {
		pr_warn("automatic or paired ceilings require PVT B SDC, keeping row zero\n");
		auto_scale = false;
		monterey_max_khz = 300000;
		cpu4_max_khz = 0;
	}
	if (auto_scale)
		pr_info("automatic CPU scaling after cooling checks\n");
	else
		pr_info("requested ceilings %u/%u kHz\n", monterey_max_khz,
			cpu4_max_khz ?: monterey_max_khz);

	/* Register before the OSM and before the fan can probe. */
	ret = cpufreq_register_notifier(&monterey_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;

	WRITE_ONCE(monitor_active, true);
	queue_delayed_work(system_freezable_wq, &cooling_work, HZ);
	return 0;
}
core_initcall(monterey_cooling_init);
