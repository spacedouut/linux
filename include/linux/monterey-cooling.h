/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MONTEREY_COOLING_H
#define _LINUX_MONTEREY_COOLING_H

#include <linux/of.h>

#if IS_ENABLED(CONFIG_MONTEREY_THERMAL) && IS_ENABLED(CONFIG_DRM_MSM_A540_KGSL)
void monterey_manager_bind(struct device *dev);
int monterey_gpu_bind(struct device *dev);
void monterey_gpu_unbind(struct device *dev);
void monterey_gpu_suspend(struct device *dev);
#else
static inline void monterey_manager_bind(struct device *dev) {}
static inline int monterey_gpu_bind(struct device *dev) { return -ENODEV; }
static inline void monterey_gpu_unbind(struct device *dev) {}
static inline void monterey_gpu_suspend(struct device *dev) {}
#endif

struct thermal_cooling_device;

static inline bool monterey_cooling_enabled(void)
{
	return IS_ENABLED(CONFIG_MONTEREY_THERMAL) &&
	       (of_machine_is_compatible("oculus,monterey-pvt-b-sdc") ||
		of_machine_is_compatible("oculus,monterey-pvt-sdc"));
}

struct monterey_sample {
	unsigned long seen;
	int fraction;
	bool cool;
	bool safe;
	bool ready;
	bool capped;
	bool tripped;
};

#ifdef CONFIG_MONTEREY_THERMAL
void monterey_poll_now(void);
#else
static inline void monterey_poll_now(void) {}
#endif

/* A pinned, independently powered supervisor must enforce the thermal
 * ceiling and emergency shutdown through sleep and failed wake. Verify
 * current temperatures and clock caps synchronously without reentry.
 * Serialize registration with removal and PM. Unbind before release.
 */
struct monterey_sleep_guard {
	int (*verify)(void *data);
	void *data;
};

int monterey_fan_guard(struct thermal_cooling_device *cdev,
		       const struct monterey_sleep_guard *owner, bool bind);

int monterey_fan_update(struct thermal_cooling_device *cdev,
			const struct monterey_sample *sample);

#endif
