/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MONTEREY_COOLING_H
#define _LINUX_MONTEREY_COOLING_H

#include <linux/of.h>

#if IS_ENABLED(CONFIG_MONTEREY_THERMAL) && IS_ENABLED(CONFIG_DRM_MSM_A540_KGSL)
bool monterey_gpu_test(void);
int monterey_gpu_bind(struct device *dev);
void monterey_gpu_unbind(struct device *dev);
void monterey_gpu_suspend(struct device *dev);
#else
static inline bool monterey_gpu_test(void) { return false; }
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

int monterey_fan_update(struct thermal_cooling_device *cdev, bool safe, bool cool,
			bool bench);

#endif
