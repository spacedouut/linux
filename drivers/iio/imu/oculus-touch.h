/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __OCULUS_TOUCH_H
#define __OCULUS_TOUCH_H

#include <linux/errno.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#define SYNCBOSS_TOUCH_HEADER_SIZE	19
#define SYNCBOSS_TOUCH_SIDECHANNEL_SIZE	4
#define SYNCBOSS_TOUCH_CHUNK_OFFSET	(SYNCBOSS_TOUCH_HEADER_SIZE + \
					 SYNCBOSS_TOUCH_SIDECHANNEL_SIZE)
#define SYNCBOSS_TOUCH_INPUT_OFFSET	8
#define SYNCBOSS_TOUCH_LCON_OFFSET	9
#define SYNCBOSS_TOUCH_HAND_OFFSET	10
#define SYNCBOSS_TOUCH_REG_OFFSET	18
#define SYNCBOSS_TOUCH_INPUT_TYPE	0x01
#define SYNCBOSS_TOUCH_LCON_TYPE	0x11
#define SYNCBOSS_TOUCH_IMU_TYPE	0x01
#define SYNCBOSS_TOUCH_IMU_SIZE	18

struct syncboss_touch_report {
	u64 id;
	u8 hand;
	bool has_buttons;
	bool has_stick;
	bool has_triggers;
	bool has_imu;
	u8 buttons;
	s16 x;
	s16 y;
	u16 trigger;
	u16 grip;
	u64 timestamp;
	s16 accel[3];
	s16 gyro[3];
};

/* Decode one complete 0x8f LCON payload, without its three-byte envelope. */
static inline int syncboss_touch_decode(const u8 *data, size_t len,
					struct syncboss_touch_report *report)
{
	struct syncboss_touch_report decoded = { };
	size_t pos;

	if (!data || !report)
		return -EINVAL;
	*report = decoded;
	if (len < SYNCBOSS_TOUCH_CHUNK_OFFSET || len > SYNCBOSS_TOUCH_HEADER_SIZE + 52)
		return -EMSGSIZE;

	if (data[SYNCBOSS_TOUCH_INPUT_OFFSET] != SYNCBOSS_TOUCH_INPUT_TYPE ||
	    data[SYNCBOSS_TOUCH_LCON_OFFSET] != SYNCBOSS_TOUCH_LCON_TYPE)
		return -EOPNOTSUPP;
	if (data[SYNCBOSS_TOUCH_HAND_OFFSET] > 1)
		return -EBADMSG;
	if (data[SYNCBOSS_TOUCH_REG_OFFSET] >= 2)
		return -EOPNOTSUPP;

	decoded.id = get_unaligned_le64(data);
	decoded.hand = data[SYNCBOSS_TOUCH_HAND_OFFSET];

	for (pos = SYNCBOSS_TOUCH_CHUNK_OFFSET; pos < len; ) {
		u16 header;
		u8 type, chunk_len;
		const u8 *chunk;

		if (len - pos < sizeof(header))
			return -EBADMSG;

		header = get_unaligned_le16(data + pos);
		type = header & 0x1f;
		chunk_len = (header >> 5) & 0x7f;
		pos += sizeof(header);
		if (chunk_len > len - pos)
			return -EBADMSG;
		chunk = data + pos;
		pos += chunk_len;

		/* The high nibble marks complete records with value 8. */
		if ((header & 0xf000) != 0x8000)
			continue;

		switch (type) {
		case SYNCBOSS_TOUCH_IMU_TYPE: {
			unsigned int i;

			if (chunk_len != SYNCBOSS_TOUCH_IMU_SIZE)
				return -EBADMSG;

			/*
			 * Timestamp is a 48-bit microsecond clock. The axes are
			 * raw signed chip XYZ counts. Scale comes from a separate
			 * controller config; the common 1/1024 g and 1/8.192 dps
			 * per count values are not assumed here.
			 */
			decoded.timestamp = get_unaligned_le32(chunk) |
				(u64)get_unaligned_le16(chunk + 4) << 32;
			for (i = 0; i < 3; i++) {
				decoded.accel[i] =
					(s16)get_unaligned_le16(chunk + 6 + 2 * i);
				decoded.gyro[i] =
					(s16)get_unaligned_le16(chunk + 12 + 2 * i);
			}
			decoded.has_imu = true;
			break;
		}
		case 2:
			if (chunk_len != 4)
				return -EBADMSG;
			decoded.x = (s16)get_unaligned_le16(chunk);
			decoded.y = (s16)get_unaligned_le16(chunk + 2);
			decoded.has_stick = true;
			break;
		case 3: {
			u32 values;

			if (chunk_len != 3)
				return -EBADMSG;
			values = chunk[0] | (u32)chunk[1] << 8 |
				 (u32)chunk[2] << 16;
			decoded.trigger = 0xfff - (values & 0xfff);
			decoded.grip = 0xfff - ((values >> 12) & 0xfff);
			decoded.has_triggers = true;
			break;
		}
		case 4:
			if (chunk_len != 1)
				return -EBADMSG;
			decoded.buttons = chunk[0] & 0x0f;
			decoded.has_buttons = true;
			break;
		default:
			break;
		}
	}

	*report = decoded;
	return 0;
}

#endif /* __OCULUS_TOUCH_H */
