// SPDX-License-Identifier: GPL-2.0-only
/* Keep CPU policy ceilings conservative until the Quest cooling path works. */
#define pr_fmt(fmt) "monterey-cooling: " fmt

#include <linux/cpufreq.h>
#include <linux/moduleparam.h>
#include <linux/monterey-cooling.h>
#include <linux/workqueue.h>

#include "thermal_core.h"

/* Keep initial OSM bring-up at row zero unless this boot opts into scaling. */
static unsigned int monterey_max_khz = 300000;
module_param(monterey_max_khz, uint, 0444);
MODULE_PARM_DESC(monterey_max_khz, "Quest CPU test ceiling in kHz (default 300000)");

/* The two policies share neither their clock nor their cap request. */
static DEFINE_MUTEX(limits_lock);
static struct freq_qos_request limits[2];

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

struct cooling_sample {
	unsigned long seen;
	bool cool;
	bool safe;
	bool ready;
};

/* Both the zone and its bindings are stable under the list and zone locks. */
static int check_zone(struct thermal_zone_device *tz, void *data)
{
	struct cooling_sample *sample = data;
	struct thermal_trip_desc *td;
	bool active = false, passive = false, critical = false;
	int temp, high, low;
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

	high = i == ARRAY_SIZE(zones) - 1 ? 48000 : 85000;
	low = high == 48000 ? 46000 : 84000;
	for_each_trip_desc(tz, td) {
		const struct thermal_trip *trip = &td->trip;
		struct thermal_instance *instance;

		if (trip->type == THERMAL_TRIP_CRITICAL &&
		    trip->temperature > 0 && trip->temperature <= 110000)
			critical = true;

		list_for_each_entry(instance, &td->thermal_instances, trip_node) {
			const char *type = instance->cdev->type;

			if (trip->type == THERMAL_TRIP_PASSIVE && trip->temperature > 0 &&
			    trip->temperature <= 75000 && !strncmp(type, "cpufreq-", 8))
				passive = true;
			if (trip->type == THERMAL_TRIP_ACTIVE && !strcmp(type, "pwm-fan") &&
			    trip->temperature > 0 && trip->temperature <= high) {
				high = trip->temperature;
				low = min(low, high - trip->hysteresis);
				active = true;
			}
		}
	}
	if (!active || (i < 8 && (!passive || !critical)))
		return -ENODEV;
	if (temp > low)
		sample->cool = false;

	return temp >= high ? -ERANGE : 0;
}

static int check_fan(struct thermal_cooling_device *cdev, void *data)
{
	struct cooling_sample *sample = data;
	int ret;

	ret = monterey_fan_update(cdev, sample->safe, sample->cool);
	if (ret > 0)
		sample->ready = true;

	return ret < 0 ? ret : 0;
}

static void check_cooling(struct work_struct *work);
static DECLARE_DELAYED_WORK(cooling_work, check_cooling);

static void check_cooling(struct work_struct *work)
{
	struct cooling_sample sample = { .cool = true };
	static const unsigned int max_khz[] = { 1900800, 2208000 };
	static bool running;
	bool allow;
	int ret;
	unsigned int i;

	ret = for_each_thermal_zone(check_zone, &sample);
	sample.safe = !ret && sample.seen == GENMASK(ARRAY_SIZE(zones) - 1, 0);
	if (!sample.safe)
		pr_warn_ratelimited("zone check failed: seen=%#lx err=%d\n", sample.seen, ret);
	if (monterey_max_khz <= 300000)
		sample.safe = false;
	scoped_guard(mutex, &limits_lock) {
		for (i = 0; i < ARRAY_SIZE(limits); i++)
			sample.safe &= freq_qos_request_active(&limits[i]);
	}
	allow = !for_each_thermal_cooling_device(check_fan, &sample) && sample.ready;

	guard(mutex)(&limits_lock);
	for (i = 0; i < ARRAY_SIZE(limits); i++)
		allow &= freq_qos_request_active(&limits[i]);

	for (i = 0; i < ARRAY_SIZE(limits); i++) {
		unsigned int cap = allow ? min(max_khz[i], monterey_max_khz) : 300000;

		if (freq_qos_request_active(&limits[i]) &&
		    freq_qos_update_request(&limits[i], cap) < 0)
			pr_err_ratelimited("cannot update CPU%u limit\n", i * 4);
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
	int ret;

	if (!monterey_cooling_enabled())
		return 0;

	osm = of_find_compatible_node(NULL, NULL, "qcom,msm8998-cpufreq-hw");
	if (!of_device_is_available(osm))
		return 0;

	pr_info("requested ceiling %u kHz\n", monterey_max_khz);

	/* Register before the OSM and before the fan can probe. */
	ret = cpufreq_register_notifier(&monterey_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;

	queue_delayed_work(system_freezable_wq, &cooling_work, HZ);
	return 0;
}
core_initcall(monterey_cooling_init);
