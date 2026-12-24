// SPDX-License-Identifier: GPL-2.0-only
/* QEMU only. Hold discovery while the guest reads the regulator requests. */
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/oculus-syncboss.h>
#include <linux/unaligned.h>

static unsigned int phase;
module_param(phase, uint, 0600);
static bool reject_id;
module_param(reject_id, bool, 0400);

/* Odd values pause at a hub command. The guest writes the next value. */
static int wait_for_guest(unsigned int step)
{
	int i;

	WRITE_ONCE(phase, step);
	for (i = 0; i < 500; i++) {
		if (READ_ONCE(phase) == step + 1)
			return 0;
		msleep(20);
	}
	return -ETIMEDOUT;
}

int oculus_syncboss_command(struct device *hub, u8 type, const void *data, size_t size,
			    u8 reply_type, void *reply, size_t reply_size)
{
	const u8 *request = data;
	u8 *value = reply;

	switch (type) {
	case 40: /* Probe all four cameras. */
		if (size || reply_type != 70 || reply_size != 1)
			return -EINVAL;
		*value = 0xf;
		return wait_for_guest(1);
	case 51: /* Read the OV7251 chip ID. */
		if (size != 3 || request[0] >= 4 || reply_type != 72 || reply_size != 1)
			return -EINVAL;
		if (reject_id && request[0] == 3)
			return -EIO;
		switch (get_unaligned_le16(request + 1)) {
		case 0x300a:
			*value = 0x77;
			return 0;
		case 0x300b:
			*value = 0x50;
			return 0;
		default:
			return -EINVAL;
		}
	case 41: /* Release the array. */
		if (size || reply_type != 125 || reply_size != sizeof(__le32))
			return -EINVAL;
		put_unaligned_le32(0, reply);
		return wait_for_guest(3);
	default:
		return -EOPNOTSUPP;
	}
}
