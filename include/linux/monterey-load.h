/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MONTEREY_LOAD_H
#define _LINUX_MONTEREY_LOAD_H
struct task_struct;
unsigned long q1_estimate(int cpu, struct task_struct *incoming);
#endif
