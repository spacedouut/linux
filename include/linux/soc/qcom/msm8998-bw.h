// SPDX-License-Identifier: GPL-2.0-only
#ifndef _LINUX_MSM8998_BW_H
#define _LINUX_MSM8998_BW_H

#include <linux/kconfig.h>
#include <linux/types.h>

#if IS_ENABLED(CONFIG_ARM_MSM8998_DEVFREQ)
int msm8998_gpu_vote(unsigned long hz, bool raise_only);
int msm8998_gpu_sample(unsigned long hz, u64 total, u64 busy, u64 beats, u64 wait);
#else
static inline int msm8998_gpu_vote(unsigned long hz, bool raise_only)
{
	return 0;
}
#endif
#endif
