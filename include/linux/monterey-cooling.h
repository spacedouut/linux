/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MONTEREY_COOLING_H
#define _LINUX_MONTEREY_COOLING_H

#include <linux/of.h>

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
