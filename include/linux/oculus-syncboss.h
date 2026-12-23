/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OCULUS_SYNCBOSS_H
#define _LINUX_OCULUS_SYNCBOSS_H

#include <linux/types.h>

struct device;

int oculus_syncboss_command(struct device *hub, u8 type, const void *data, size_t size,
			    u8 reply_type, void *reply, size_t reply_size);

#endif
