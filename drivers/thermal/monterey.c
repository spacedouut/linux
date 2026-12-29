// SPDX-License-Identifier: GPL-2.0-only
/* Coordinate the Quest CPU and GPU cooling votes with fan feedback. */
#define pr_fmt(fmt) "monterey-cooling: " fmt

#include <linux/cpufreq.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/monterey-cooling.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/units.h>
#include <linux/workqueue.h>

#include "thermal_core.h"

/* Keep the lowest votes until all cooling providers have bound. */
static bool auto_scale __ro_after_init;

/* The two policies share neither their clock nor their cap request. */
static DEFINE_MUTEX(limits_lock);
static struct freq_qos_request limits[2];
/* Changes invalidate zone and fan evidence collected for earlier requests. */
static u64 limits_generation;

#ifdef CONFIG_DRM_MSM_A540_KGSL
#define GPU_MIN_KHZ DIV_ROUND_UP(257000024, HZ_PER_KHZ)
static struct dev_pm_qos_request gpu_limit;
static unsigned int gpu_max_khz;

/* Protected by limits_lock. These requests never replace cooling votes. */
static struct cpufreq_policy *manager_policy[2];
static struct device *manager_gpu;
static struct file *manager_owner;
static struct freq_qos_request manager_cpu[2];
static struct dev_pm_qos_request manager_min, manager_max;
static s32 manager_previous[4];

void monterey_manager_bind(struct device *dev)
{
	guard(mutex)(&limits_lock);
	if (WARN_ON_ONCE(manager_gpu && manager_gpu != dev))
		return;
	manager_gpu = dev;
}

static void manager_detach(void)
{
	int i;

	manager_owner = NULL;
	for (i = 0; i < 2; i++)
		if (freq_qos_request_active(&manager_cpu[i]))
			freq_qos_remove_request(&manager_cpu[i]);
	if (dev_pm_qos_request_active(&manager_min))
		dev_pm_qos_remove_request(&manager_min);
	if (dev_pm_qos_request_active(&manager_max))
		dev_pm_qos_remove_request(&manager_max);
}

static int manager_open(struct inode *inode, struct file *file)
{
	int i, ret;

	guard(mutex)(&limits_lock);
	if (manager_owner)
		return -EBUSY;
	if (!manager_gpu || !manager_policy[0] || !manager_policy[1])
		return -ENODEV;

	manager_previous[0] = PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE;
	manager_previous[1] = PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE;
	ret = dev_pm_qos_add_request(manager_gpu, &manager_min,
				     DEV_PM_QOS_MIN_FREQUENCY, manager_previous[0]);
	if (ret < 0)
		return ret;
	ret = dev_pm_qos_add_request(manager_gpu, &manager_max,
				     DEV_PM_QOS_MAX_FREQUENCY, manager_previous[1]);
	if (ret < 0)
		goto fail;
	for (i = 0; i < 2; i++) {
		manager_previous[i + 2] = FREQ_QOS_MAX_DEFAULT_VALUE;
		ret = freq_qos_add_request(&manager_policy[i]->constraints, &manager_cpu[i],
					   FREQ_QOS_MAX, manager_previous[i + 2]);
		if (ret < 0)
			goto fail;
	}
	manager_owner = file;
	return 0;
fail:
	manager_detach();
	return ret;
}

static int manager_release(struct inode *inode, struct file *file)
{
	guard(mutex)(&limits_lock);
	if (manager_owner == file)
		manager_detach();
	return 0;
}

static int manager_vote(int index, s32 value)
{
	if (index >= 2)
		return freq_qos_update_request(&manager_cpu[index - 2], value);
	return dev_pm_qos_update_request(index ? &manager_max : &manager_min, value);
}

/* One native-endian u32 tuple per write. GPU min/max Hz, CPU0/4 max kHz. */
static ssize_t manager_write(struct file *file, const char __user *buf,
			     size_t len, loff_t *off)
{
	u32 raw[4];
	s32 next[4];
	int order[] = { 0, 1, 2, 3 };
	int i, ret;

	if (len != sizeof(raw))
		return -EINVAL;
	if (copy_from_user(raw, buf, sizeof(raw)))
		return -EFAULT;
	if (!raw[0] || raw[0] > raw[1] || !raw[2] || !raw[3] ||
	    raw[2] > S32_MAX || raw[3] > S32_MAX)
		return -EINVAL;
	next[0] = raw[0] / HZ_PER_KHZ;
	next[1] = DIV_ROUND_UP_ULL(raw[1], HZ_PER_KHZ);
	next[2] = raw[2];
	next[3] = raw[3];

	guard(mutex)(&limits_lock);
	if (manager_owner != file)
		return -ENODEV;
	if (next[0] > manager_previous[1])
		swap(order[0], order[1]);
	for (i = 0; i < ARRAY_SIZE(order); i++) {
		ret = manager_vote(order[i], next[order[i]]);
		if (ret < 0)
			goto undo;
	}
	memcpy(manager_previous, next, sizeof(next));
	return sizeof(raw);
undo:
	while (i--) {
		if (manager_vote(order[i], manager_previous[order[i]]) < 0) {
			manager_detach();
			return -EIO;
		}
	}
	return ret;
}

static const struct file_operations manager_fops = {
	.open = manager_open,
	.release = manager_release,
	.write = manager_write,
};

static struct miscdevice manager_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "monterey-limits",
	.fops = &manager_fops,
	.mode = 0600,
};

int monterey_gpu_bind(struct device *dev)
{
	unsigned long rate = ULONG_MAX;
	struct dev_pm_opp *opp;
	int ret;

	if (!auto_scale)
		return -EINVAL;

	opp = dev_pm_opp_find_freq_exact(dev, 257000024, true);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);

	opp = dev_pm_opp_find_freq_floor(dev, &rate);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);
	if (rate > 710000097)
		return -ERANGE;

	guard(mutex)(&limits_lock);
	if (dev_pm_qos_request_active(&gpu_limit))
		return -EBUSY;

	ret = dev_pm_qos_add_request(dev, &gpu_limit, DEV_PM_QOS_MAX_FREQUENCY,
				     GPU_MIN_KHZ);
	if (ret < 0)
		return ret;

	gpu_max_khz = DIV_ROUND_UP(rate, HZ_PER_KHZ);
	limits_generation++;
	return 0;
}

void monterey_gpu_unbind(struct device *dev)
{
	guard(mutex)(&limits_lock);
	if (manager_gpu == dev) {
		manager_detach();
		manager_gpu = NULL;
	}
	if (gpu_limit.dev == dev) {
		dev_pm_qos_remove_request(&gpu_limit);
		limits_generation++;
	}
}

static bool update_gpu_limit(bool allow)
{
	if (dev_pm_qos_request_active(&gpu_limit) &&
	    dev_pm_qos_update_request(&gpu_limit, allow ? gpu_max_khz : GPU_MIN_KHZ) < 0) {
		pr_err_ratelimited("cannot update GPU limit\n");
		return false;
	}
	return true;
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
#ifdef CONFIG_DRM_MSM_A540_KGSL
	if (event == CPUFREQ_CREATE_POLICY)
		manager_policy[first / 4] = policy;
	else if (event == CPUFREQ_REMOVE_POLICY && manager_policy[first / 4] == policy) {
		manager_detach();
		manager_policy[first / 4] = NULL;
	}
#endif
	if (event == CPUFREQ_CREATE_POLICY) {
		ret = freq_qos_add_request(&policy->constraints, req, FREQ_QOS_MAX,
					   policy->cpuinfo.min_freq);
		if (ret < 0)
			pr_err("cannot limit CPU%u: %d\n", first, ret);
		else
			limits_generation++;
	} else if (event == CPUFREQ_REMOVE_POLICY && freq_qos_request_active(req)) {
		freq_qos_remove_request(req);
		limits_generation++;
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
	    (gpu && auto_scale && !passive))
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
	static u64 previous_generation;
	u64 generation;
	struct monterey_sample sample = {
		.cool = true,
		.fraction = -1,
		.capped = capped,
	};
	static const unsigned int max_khz[] = { 1900800, 2208000 };
	static bool running;
	bool allow;
	int ret;
	unsigned int i;

	scoped_guard(mutex, &limits_lock)
		generation = limits_generation;

	ret = for_each_thermal_zone(check_zone, &sample);
	sample.safe = !ret && sample.seen == GENMASK(ARRAY_SIZE(zones) - 1, 0);
	if (!sample.safe)
		pr_warn_ratelimited("zone check failed: seen=%#lx err=%d\n", sample.seen, ret);
	sample.tripped = tripped;
	sample.safe &= auto_scale;
	scoped_guard(mutex, &limits_lock) {
		sample.safe &= generation == limits_generation &&
			       generation == previous_generation;
		for (i = 0; i < ARRAY_SIZE(limits); i++)
			sample.safe &= freq_qos_request_active(&limits[i]);
#ifdef CONFIG_DRM_MSM_A540_KGSL
		sample.safe &= dev_pm_qos_request_active(&gpu_limit);
#endif
	}
	allow = !for_each_thermal_cooling_device(check_fan, &sample) && sample.ready;

	guard(mutex)(&limits_lock);
	/* A late rebind must also reset the fan on the next pass. */
	allow &= generation == limits_generation;
	previous_generation = generation;
	for (i = 0; i < ARRAY_SIZE(limits); i++)
		allow &= freq_qos_request_active(&limits[i]);
	/* Require a stable pass with no release and successful cap votes. */
	capped = !allow && sample.safe && generation == limits_generation;
#ifdef CONFIG_DRM_MSM_A540_KGSL
	capped &= update_gpu_limit(allow && sample.safe && sample.cool);
#endif
	/* A standby stop must wait for both CPU votes to reach row zero. */

	for (i = 0; i < ARRAY_SIZE(limits); i++) {
		unsigned int cap = allow ? max_khz[i] : 300000;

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
	/* Recheck a lost stop authorization once without waiting a second. */
	queue_delayed_work(system_freezable_wq, &cooling_work,
			   sample.capped && !capped && !allow ? 0 : HZ);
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

	/* The PVT B cooling map includes both passive GPU zones. */
	auto_scale = of_machine_is_compatible("oculus,monterey-pvt-b-sdc") &&
		     of_property_read_variable_u32_array(of_root, "qcom,board-id", id, 2, 2) == 2 &&
		     id[0] == 8 && id[1] == 0x0c;
	if (!auto_scale)
		pr_warn("no qualified cooling map, keeping minimum votes\n");

	/* Register before the OSM and before the fan can probe. */
	ret = cpufreq_register_notifier(&monterey_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;

	WRITE_ONCE(monitor_active, true);
	queue_delayed_work(system_freezable_wq, &cooling_work, HZ);
	return 0;
}
core_initcall(monterey_cooling_init);

#ifdef CONFIG_DRM_MSM_A540_KGSL
static int __init monterey_manager_init(void)
{
	if (!monitor_active || !auto_scale || !IS_ENABLED(CONFIG_MONTEREY_MM_COMPAT))
		return 0;

	return misc_register(&manager_misc);
}
late_initcall(monterey_manager_init);
#endif
