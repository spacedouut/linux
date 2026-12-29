/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MONTEREY_SOC_H
#define _LINUX_MONTEREY_SOC_H
struct device;
struct device *monterey_soc_get(void);
void monterey_soc_put(void);
#endif
