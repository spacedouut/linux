// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oculus Quest 1 SyncBoss motion, camera timing, proximity and Touch input.
 * Wire format from Oculus' 4.4 syncboss_spi.c and syncboss_protocol.h.
 */
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/iio/buffer.h>
#include <linux/iio/events.h>
#include <linux/iio/iio.h>
#include <linux/iio/kfifo_buf.h>
#include <linux/input.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/oculus-syncboss.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/regulator/consumer.h>
#include <linux/sched.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/wait.h>

#include "oculus-touch.h"

#define SB_MAGIC		0xdefec8ed
#define SB_FRAME_SIZE		248
#define SB_HEADER_SIZE		5
#define SB_GET_DATA		2
#define SB_SET_DATA		3
#define SB_IMU_SAMPLE		80
#define SB_IMU_ENABLE		110
#define SB_IMU_DISABLE		111
#define SB_TOUCH_PAIRED		124
#define SB_REPLY		125
#define SB_TOUCH_START		133
#define SB_TOUCH_STOP		134
#define SB_TOUCH_DATA		143
#define SB_IMU_SIZE		36
#define SB_PROX_ENABLE		203
#define SB_PROX_DISABLE		204
#define SB_PROX_CAL		205
#define SB_PROX_STATE		207
#define SB_PROX_VERSION		212
#define SB_FRAME_SYNC		224
#define SB_FRAME_SYNC_SIZE	14

#define SB_MAX_PAIRINGS		6
#define SB_PAIRING_SIZE		16
#define SB_TOUCH_QUEUE_WRITE	0xe2
#define SB_TOUCH_HAPTIC		0x97
#define SB_RUMBLE_SIZE		24
#define SB_RUMBLE_STOPS		3

/* Read-only transport counters, available under /sys/module/oculus_syncboss/parameters. */
static unsigned long long diag_poll_count;
static unsigned long long diag_poll_late_count;
static unsigned long long diag_poll_missed_count;
static unsigned long long diag_spi_count;
static unsigned long long diag_spi_total_ns;
static unsigned long long diag_spi_max_ns;
static unsigned long long diag_sample_gap_count;
static unsigned long long diag_sample_missing_estimate;
static unsigned long long diag_buffer_full_count;
static unsigned int diag_stage;
static unsigned long long diag_wait_enter_count;
static unsigned long long diag_wait_return_count;
static unsigned long long diag_mutex_wait_count;
static unsigned long long diag_mutex_acquired_count;
static unsigned long long diag_spi_enter_count;
static unsigned long long diag_spi_return_count;
static unsigned long long diag_publish_enter_count;
static unsigned long long diag_publish_return_count;
module_param_named(poll_count, diag_poll_count, ullong, 0444);
module_param_named(poll_late_count, diag_poll_late_count, ullong, 0444);
module_param_named(poll_missed_count, diag_poll_missed_count, ullong, 0444);
module_param_named(spi_count, diag_spi_count, ullong, 0444);
module_param_named(spi_total_ns, diag_spi_total_ns, ullong, 0444);
module_param_named(spi_max_ns, diag_spi_max_ns, ullong, 0444);
module_param_named(sample_gap_count, diag_sample_gap_count, ullong, 0444);
module_param_named(sample_missing_estimate, diag_sample_missing_estimate, ullong, 0444);
module_param_named(buffer_full_count, diag_buffer_full_count, ullong, 0444);
module_param_named(stage, diag_stage, uint, 0444);
module_param_named(wait_enter_count, diag_wait_enter_count, ullong, 0444);
module_param_named(wait_return_count, diag_wait_return_count, ullong, 0444);
module_param_named(mutex_wait_count, diag_mutex_wait_count, ullong, 0444);
module_param_named(mutex_acquired_count, diag_mutex_acquired_count, ullong, 0444);
module_param_named(spi_enter_count, diag_spi_enter_count, ullong, 0444);
module_param_named(spi_return_count, diag_spi_return_count, ullong, 0444);
module_param_named(publish_enter_count, diag_publish_enter_count, ullong, 0444);
module_param_named(publish_return_count, diag_publish_return_count, ullong, 0444);

enum syncboss_diag_stage {
	SYNCBOSS_STAGE_IDLE,
	SYNCBOSS_STAGE_WAIT,
	SYNCBOSS_STAGE_MUTEX,
	SYNCBOSS_STAGE_SPI,
	SYNCBOSS_STAGE_PARSE,
	SYNCBOSS_STAGE_PUBLISH,
};

struct syncboss_touch {
	struct syncboss *sb;
	struct input_dev *input;
	struct iio_dev *imu;
	u64 id;
	u64 last_imu_us;
	s64 imu_offset;
	unsigned long last_seen;
	ktime_t next_rumble;
	unsigned int hand;
	u8 rumble;
	u8 stops_left;
	bool opened;
	bool iio_enabled;
	bool imu_clock_valid;
	bool live;
};

struct syncboss {
	struct spi_device *spi;
	struct gpio_desc *reset;
	struct gpio_desc *ready;
	struct task_struct *poll_task;
	wait_queue_head_t poll_wait;
	atomic_t poll_wake;
	struct mutex lock; /* Serializes SPI transfers and buffer transitions. */
	struct iio_dev *imu;
	struct iio_dev *sync;
	s64 offset;
	u64 offset_update_ns;
	s64 last_motion_ns;
	s64 last_pulse_ns;
	u64 last_us;
	u64 last_sync_us;
	u8 sequence;
	const u8 *response; /* Valid until the next transfer, under lock. */
	struct syncboss_touch touch[2];
	unsigned int touch_users;
	bool motion;
	bool timing;
	u8 *tx;
	u8 *rx;
	int proximity;
	unsigned int bad_frames;
	bool events;
	bool streaming;
};

struct syncboss_batch {
	const u8 *samples[(SB_FRAME_SIZE - SB_HEADER_SIZE) / (3 + SB_IMU_SIZE)];
	unsigned int count;
	const u8 *pulses[(SB_FRAME_SIZE - SB_HEADER_SIZE) / (3 + SB_FRAME_SYNC_SIZE)];
	unsigned int pulse_count;
	int proximity;
	u8 sequence;
	const u8 *response;
};

static u8 syncboss_checksum(const u8 *frame)
{
	u8 sum = 0;
	int i;

	for (i = 0; i < SB_FRAME_SIZE; i++)
		sum += frame[i];
	return -sum;
}

/* Validate the whole frame before publishing any state. */
static int syncboss_parse(const u8 *frame, struct syncboss_batch *batch)
{
	unsigned int pos = SB_HEADER_SIZE;

	if (get_unaligned_le32(frame) != SB_MAGIC || syncboss_checksum(frame))
		return -EBADMSG;

	while (pos < SB_FRAME_SIZE && frame[pos]) {
		const u8 *msg = frame + pos;

		if (SB_FRAME_SIZE - pos < 3 || msg[2] > SB_FRAME_SIZE - pos - 3)
			return -EBADMSG;
		if (msg[0] == SB_PROX_STATE && !msg[1]) {
			if (!msg[2])
				return -EBADMSG;
			batch->proximity = !!msg[3];
		} else if (msg[0] == SB_IMU_SAMPLE && !msg[1]) {
			if (msg[2] != SB_IMU_SIZE)
				return -EBADMSG;
			batch->samples[batch->count++] = msg + 3;
		} else if (msg[0] == SB_FRAME_SYNC && !msg[1]) {
			if (msg[2] != SB_FRAME_SYNC_SIZE)
				return -EBADMSG;
			batch->pulses[batch->pulse_count++] = msg + 3;
		} else if (msg[1] && msg[1] == batch->sequence) {
			batch->response = msg;
		}
		pos += 3 + msg[2];
	}
	return 0;
}

/*
 * The MCU sends little-endian binary32 in g and degrees/s. Convert to
 * micro m/s^2 and micro rad/s with integer arithmetic. Reject non-finite
 * and out-of-range inputs before shifting the significand.
 */
static int syncboss_axis(u32 bits, bool gyro, s32 *out)
{
	unsigned int exponent = (bits >> 23) & 0xff;
	u64 value = (bits & GENMASK(22, 0)) | BIT(23);

	if (exponent > (gyro ? 142 : 134))
		return -ERANGE;
	if (exponent < 87) {
		*out = 0;
		return 0;
	}
	value *= gyro ? 17453293ULL : 9806650000ULL;
	value >>= 150 - exponent;
	value = DIV_ROUND_CLOSEST_ULL(value, 1000);
	if (value > S32_MAX)
		return -ERANGE;
	*out = bits & BIT(31) ? -(s32)value : (s32)value;
	return 0;
}

static void syncboss_push(struct syncboss *sb, const struct syncboss_batch *batch)
{
	struct {
		s32 axis[6];
		s64 timestamp;
	} scan;
	u64 newest = get_unaligned_le64(batch->samples[batch->count - 1]);
	unsigned int i, j;

	for (i = 0; i < batch->count; i++) {
		const u8 *sample = batch->samples[i];
		u64 us = get_unaligned_le64(sample);
		s64 timestamp;

		if (us <= sb->last_us || us > newest)
			continue;
		if (sb->last_us && us - sb->last_us > 1500) {
			diag_sample_gap_count++;
			diag_sample_missing_estimate += (us - sb->last_us) / 1000 - 1;
		}
		for (j = 0; j < ARRAY_SIZE(scan.axis); j++) {
			u32 bits = get_unaligned_le32(sample + 8 + 4 * j);

			if (syncboss_axis(bits, j >= 3, &scan.axis[j]))
				break;
		}
		if (j != ARRAY_SIZE(scan.axis))
			continue;
		timestamp = sb->offset + (s64)us * NSEC_PER_USEC;
		if (timestamp <= sb->last_motion_ns)
			timestamp = sb->last_motion_ns + 1;
		sb->last_us = us;
		sb->last_motion_ns = timestamp;
		if (iio_push_to_buffers_with_ts(sb->imu, &scan, sizeof(scan), timestamp)) {
			diag_buffer_full_count++;
			dev_warn_ratelimited(&sb->spi->dev, "Motion buffer full\n");
		}
	}
}

static void syncboss_push_pulses(struct syncboss *sb, const struct syncboss_batch *batch)
{
	struct {
		u32 counter;
		u32 id;
		s64 timestamp;
	} scan;
	unsigned int i;

	for (i = 0; i < batch->pulse_count; i++) {
		const u8 *p = batch->pulses[i];
		u64 us = get_unaligned_le64(p + 1);
		s64 timestamp;

		if (us <= sb->last_sync_us || us > S64_MAX / NSEC_PER_USEC / 2)
			continue;
		scan.counter = get_unaligned_le32(p + 9);
		scan.id = p[13] & 0xf;
		timestamp = sb->offset + (s64)us * NSEC_PER_USEC;
		if (timestamp <= sb->last_pulse_ns)
			timestamp = sb->last_pulse_ns + 1;
		sb->last_sync_us = us;
		sb->last_pulse_ns = timestamp;
		if (iio_push_to_buffers_with_ts(sb->sync, &scan, sizeof(scan), timestamp))
			dev_warn_ratelimited(&sb->spi->dev, "Frame sync buffer full\n");
	}
}

static void syncboss_push_batch(struct syncboss *sb, const struct syncboss_batch *batch)
{
	u64 motion = 0, pulse = 0, newest;

	if (sb->motion && batch->count)
		motion = get_unaligned_le64(batch->samples[batch->count - 1]);
	if (sb->timing && batch->pulse_count)
		pulse = get_unaligned_le64(batch->pulses[batch->pulse_count - 1] + 1);
	newest = max(motion, pulse);
	if (!newest || newest > S64_MAX / NSEC_PER_USEC / 2)
		return;
	WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_PUBLISH);
	diag_publish_enter_count++;

	/* Both streams share a counter; follow host time with bounded slew. */
	{
		u64 now = iio_get_time_ns(motion ? sb->imu : sb->sync);
		s64 arrival = (s64)now - (s64)newest * NSEC_PER_USEC;

		if (!sb->last_us && !sb->last_sync_us) {
			sb->offset = arrival;
		} else {
			u64 elapsed = now > sb->offset_update_ns ?
				now - sb->offset_update_ns : 0;
			s64 up = min_t(u64, elapsed / 10000, S64_MAX);

			/* Correct lag promptly; limit positive drift correction to 100 ppm. */
			sb->offset += clamp_t(s64, arrival - sb->offset,
					      -100 * NSEC_PER_USEC, up);
		}
		sb->offset_update_ns = now;
	}
	if (motion)
		syncboss_push(sb, batch);
	if (pulse)
		syncboss_push_pulses(sb, batch);
	diag_publish_return_count++;
	WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_PARSE);
}

static void syncboss_report(struct syncboss *sb, int state)
{
	struct iio_dev *indio_dev = spi_get_drvdata(sb->spi);
	enum iio_event_direction dir;
	u64 code;

	if (state == sb->proximity)
		return;
	WRITE_ONCE(sb->proximity, state);
	if (READ_ONCE(sb->events)) {
		dir = state ? IIO_EV_DIR_RISING : IIO_EV_DIR_FALLING;
		code = IIO_UNMOD_EVENT_CODE(IIO_PROXIMITY, 0, IIO_EV_TYPE_THRESH, dir);
		iio_push_event(indio_dev, code, iio_get_time_ns(indio_dev));
	}
}

static const unsigned short touch_keys[][4] = {
	{ BTN_X, BTN_Y, BTN_THUMBL, BTN_SELECT },
	{ BTN_A, BTN_B, BTN_THUMBR, BTN_MODE },
};

static void syncboss_touch_input(struct syncboss_touch *touch,
				 const struct syncboss_touch_report *report)
{
	struct input_dev *input = touch->input;
	unsigned int i;

	if (report->has_buttons) {
		for (i = 0; i < ARRAY_SIZE(touch_keys[0]); i++)
			input_report_key(input, touch_keys[touch->hand][i],
					 report->buttons & BIT(i));
	}
	if (report->has_stick) {
		input_report_abs(input, ABS_X, report->x);
		input_report_abs(input, ABS_Y, report->y);
	}
	if (report->has_triggers) {
		input_report_abs(input, ABS_Z, report->trigger);
		input_report_abs(input, ABS_RZ, report->grip);
	}
	input_sync(input);
}

static void syncboss_touch_release(struct syncboss_touch *touch)
{
	const struct syncboss_touch_report neutral = {
		.has_buttons = true,
		.has_stick = true,
		.has_triggers = true,
	};

	if (touch->live) {
		WRITE_ONCE(touch->rumble, 0);
		if (touch->opened)
			syncboss_touch_input(touch, &neutral);
		touch->live = false;
	}
}

static void syncboss_touch_motion(struct syncboss_touch *touch,
				  const struct syncboss_touch_report *report)
{
	struct {
		s16 axis[6];
		u32 padding;
		s64 timestamp;
	} scan = { };
	s64 timestamp, controller_ns;
	unsigned int i;

	if (!touch->iio_enabled || !report->has_imu ||
	    (touch->imu_clock_valid && report->timestamp <= touch->last_imu_us) ||
	    report->timestamp > S64_MAX / NSEC_PER_USEC / 2)
		return;

	/* Anchor the first sample to the selected IIO clock for this hand. */
	controller_ns = (s64)report->timestamp * NSEC_PER_USEC;
	if (!touch->imu_clock_valid) {
		touch->imu_offset = iio_get_time_ns(touch->imu) - controller_ns;
		touch->imu_clock_valid = true;
	}
	timestamp = touch->imu_offset + controller_ns;

	for (i = 0; i < ARRAY_SIZE(report->accel); i++) {
		scan.axis[i] = report->accel[i];
		scan.axis[i + ARRAY_SIZE(report->accel)] = report->gyro[i];
	}
	touch->last_imu_us = report->timestamp;
	if (iio_push_to_buffers_with_ts(touch->imu, &scan, sizeof(scan), timestamp))
		dev_warn_ratelimited(&touch->sb->spi->dev,
				     "Touch %s motion buffer full\n",
				     touch->hand ? "right" : "left");
}

/* A frame can hold several reports. Walk it only after full validation. */
static void syncboss_touch_frame(struct syncboss *sb)
{
	struct syncboss_touch_report report;
	struct syncboss_touch *touch;
	unsigned int pos;

	for (pos = SB_HEADER_SIZE; pos < SB_FRAME_SIZE && sb->rx[pos]; ) {
		const u8 *msg = sb->rx + pos;

		pos += 3 + msg[2];
		if (msg[0] != SB_TOUCH_DATA || msg[1] ||
		    syncboss_touch_decode(msg + 3, msg[2], &report))
			continue;
		touch = &sb->touch[report.hand];
		if ((!touch->opened && !touch->iio_enabled) || touch->id != report.id)
			continue;

		/* Motion-only packets also tell us the controller is awake. */
		touch->last_seen = jiffies;
		touch->live = true;
		if (touch->opened &&
		    (report.has_buttons || report.has_stick || report.has_triggers))
			syncboss_touch_input(touch, &report);
		syncboss_touch_motion(touch, &report);
	}
}

/* Full duplex: the reply belongs to the previously queued sensor data. */
static int syncboss_transfer(struct syncboss *sb, const u8 *messages, size_t len)
{
	struct syncboss_batch batch = { .proximity = -1, .sequence = sb->sequence };
	struct spi_transfer xfer = {
		.tx_buf = sb->tx,
		.rx_buf = sb->rx,
		.len = SB_FRAME_SIZE,
	};
	u64 start_ns;
	int ret;

	if (len > SB_FRAME_SIZE - SB_HEADER_SIZE)
		return -EINVAL;
	memset(sb->tx, 0, SB_FRAME_SIZE);
	put_unaligned_le32(SB_MAGIC, sb->tx);
	if (len)
		memcpy(sb->tx + SB_HEADER_SIZE, messages, len);
	sb->tx[4] = syncboss_checksum(sb->tx);
	WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_SPI);
	diag_spi_enter_count++;
	start_ns = ktime_get_ns();
	ret = spi_sync_transfer(sb->spi, &xfer, 1);
	start_ns = ktime_get_ns() - start_ns;
	diag_spi_count++;
	diag_spi_total_ns += start_ns;
	diag_spi_max_ns = max(diag_spi_max_ns, start_ns);
	diag_spi_return_count++;
	WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_PARSE);
	if (ret) {
		WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_IDLE);
		return ret;
	}
	ret = syncboss_parse(sb->rx, &batch);
	if (ret) {
		WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_IDLE);
		return ret;
	}
	if (batch.proximity >= 0)
		syncboss_report(sb, batch.proximity);
	sb->response = batch.response;
	syncboss_push_batch(sb, &batch);
	if (sb->touch_users)
		syncboss_touch_frame(sb);
	WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_IDLE);
	return 0;
}

/* Poll for a matching reply while still delivering motion and wear samples. */
static int syncboss_command(struct syncboss *sb, u8 type, const void *data, size_t size,
			    u8 reply_type, void *reply, size_t reply_size)
{
	u8 message[SB_FRAME_SIZE - SB_HEADER_SIZE];
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	int ret;

	lockdep_assert_held(&sb->lock);
	if (!sb->streaming)
		return -ENODEV;
	if (size > sizeof(message) - 3 || reply_size > sizeof(message) - 3)
		return -EMSGSIZE;

	/* Zero denotes unsolicited data, 255 is used by the boot message. */
	if (++sb->sequence == U8_MAX)
		sb->sequence = 1;
	message[0] = type;
	message[1] = reply_type ? sb->sequence : 0;
	message[2] = size;
	if (size)
		memcpy(message + 3, data, size);

	usleep_range(50, 100);
	ret = syncboss_transfer(sb, message, size + 3);
	if (!reply_type)
		return ret;
	while (!ret && !sb->response) {
		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		usleep_range(500, 800);
		ret = syncboss_transfer(sb, NULL, 0);
	}
	if (ret)
		return ret;
	if (sb->response[0] != reply_type || sb->response[2] != reply_size)
		return -EPROTO;
	if (reply_size)
		memcpy(reply, sb->response + 3, reply_size);
	return 0;
}

/**
 * oculus_syncboss_command() - Send one request from a SyncBoss child
 * @hub: parent SPI device
 * @type: protocol command
 * @data: optional command payload
 * @size: payload size
 * @reply_type: expected response message, or zero for one-way commands
 * @reply: destination for response bytes
 * @reply_size: exact expected response length
 *
 * Return: 0 on success or a negative errno.
 */
int oculus_syncboss_command(struct device *hub, u8 type, const void *data, size_t size,
			    u8 reply_type, void *reply, size_t reply_size)
{
	struct syncboss *sb;

	if (!hub || hub->bus != &spi_bus_type ||
	    !of_device_is_compatible(hub->of_node, "oculus,monterey-syncboss") ||
	    !dev_get_drvdata(hub))
		return -ENODEV;
	if ((size && !data) || (reply_size && !reply))
		return -EINVAL;
	sb = iio_priv(dev_get_drvdata(hub));

	guard(mutex)(&sb->lock);
	return syncboss_command(sb, type, data, size, reply_type, reply, reply_size);
}
EXPORT_SYMBOL_GPL(oculus_syncboss_command);

static int syncboss_touch_beacon(struct syncboss *sb, bool enable)
{
	u8 command = enable ? SB_TOUCH_START : SB_TOUCH_STOP;
	__le32 status;
	int ret;

	ret = syncboss_command(sb, command, NULL, 0, SB_REPLY, &status, sizeof(status));
	if (ret)
		return ret;
	return status ? -EIO : 0;
}

/* Input and IIO clients share one radio beacon and one poll stream. */
static int syncboss_touch_stream_get(struct syncboss *sb)
{
	int ret;

	lockdep_assert_held(&sb->lock);
	if (!sb->touch_users) {
		ret = syncboss_touch_beacon(sb, true);
		if (ret) {
			if (syncboss_touch_beacon(sb, false))
				dev_warn(&sb->spi->dev,
					 "Touch radio state unknown after start failure\n");
			return ret;
		}
	}
	WRITE_ONCE(sb->touch_users, sb->touch_users + 1);
	atomic_set(&sb->poll_wake, 1);
	wake_up(&sb->poll_wait);
	return 0;
}

static int syncboss_touch_stream_put(struct syncboss *sb)
{
	lockdep_assert_held(&sb->lock);
	if (WARN_ON(!sb->touch_users))
		return -EINVAL;
	WRITE_ONCE(sb->touch_users, sb->touch_users - 1);
	atomic_set(&sb->poll_wake, 1);
	wake_up(&sb->poll_wait);
	if (sb->touch_users || !sb->streaming)
		return 0;
	return syncboss_touch_beacon(sb, false);
}

/* The input core calls this under event_lock. Defer the SPI write to the poll worker. */
static int syncboss_touch_play(struct input_dev *input, void *data,
			       struct ff_effect *effect)
{
	struct syncboss_touch *touch = input_get_drvdata(input);
	const struct ff_rumble_effect *rumble = &effect->u.rumble;

	/* Touch has one motor per hand. */
	WRITE_ONCE(touch->rumble, max(rumble->strong_magnitude, rumble->weak_magnitude) >> 8);
	return 0;
}

static void syncboss_rumble_message(u8 *msg, u64 id, u8 strength)
{
	/* Queue a radio write without a reply. Leave the reserved bytes zero. */
	memset(msg, 0, SB_RUMBLE_SIZE);
	msg[0] = SB_SET_DATA;
	msg[2] = SB_RUMBLE_SIZE - 3;
	msg[3] = SB_TOUCH_QUEUE_WRITE;
	put_unaligned_le64(id, msg + 4);
	put_unaligned_le16(4, msg + 20); /* Radio timeout, not effect length. */
	msg[22] = SB_TOUCH_HAPTIC;
	msg[23] = strength;
}

/* Closing the last input can stop the beacon before the next poll. */
static void syncboss_touch_stop_motor(struct syncboss_touch *touch)
{
	u8 msg[SB_RUMBLE_SIZE];
	u8 pending = touch->stops_left;
	int i;

	WRITE_ONCE(touch->rumble, 0);
	if (!pending || !touch->sb->streaming)
		return;

	syncboss_rumble_message(msg, touch->id, 0);
	for (i = 0; i < SB_RUMBLE_STOPS && touch->stops_left; i++) {
		usleep_range(500, 800);
		if (!syncboss_transfer(touch->sb, msg, sizeof(msg)))
			touch->stops_left--;
	}
	if (touch->stops_left == pending)
		dev_warn(&touch->sb->spi->dev, "Could not stop Touch rumble\n");
}

static int syncboss_touch_open(struct input_dev *input)
{
	struct syncboss_touch *touch = input_get_drvdata(input);
	struct syncboss *sb = touch->sb;
	int ret;

	guard(mutex)(&sb->lock);
	if (!sb->streaming)
		return -ENODEV;
	ret = syncboss_touch_stream_get(sb);
	if (ret)
		return ret;
	touch->opened = true;
	return 0;
}

static void syncboss_touch_close(struct input_dev *input)
{
	struct syncboss_touch *touch = input_get_drvdata(input);
	struct syncboss *sb = touch->sb;
	int ret;

	guard(mutex)(&sb->lock);
	if (!touch->opened)
		return;
	syncboss_touch_release(touch);
	touch->opened = false;
	syncboss_touch_stop_motor(touch);
	ret = syncboss_touch_stream_put(sb);
	if (ret)
		dev_warn(&sb->spi->dev, "Could not stop Touch radio\n");
}

#define SB_TOUCH_AXIS(kind, axis, index) { \
	.type = IIO_##kind, .modified = 1, .channel2 = IIO_MOD_##axis, \
	.scan_index = index, \
	.scan_type = { .sign = 's', .realbits = 16, .storagebits = 16, \
		       .endianness = IIO_CPU }, \
}

static const struct iio_chan_spec syncboss_touch_axes[] = {
	SB_TOUCH_AXIS(ACCEL, X, 0), SB_TOUCH_AXIS(ACCEL, Y, 1),
	SB_TOUCH_AXIS(ACCEL, Z, 2),
	SB_TOUCH_AXIS(ANGL_VEL, X, 3), SB_TOUCH_AXIS(ANGL_VEL, Y, 4),
	SB_TOUCH_AXIS(ANGL_VEL, Z, 5),
	IIO_CHAN_SOFT_TIMESTAMP(6),
};

static const unsigned long syncboss_touch_masks[] = { GENMASK(5, 0), 0 };

static int syncboss_touch_buffer_postenable(struct iio_dev *indio_dev)
{
	struct syncboss_touch *touch = iio_device_get_drvdata(indio_dev);
	struct syncboss *sb = touch->sb;
	int ret;

	guard(mutex)(&sb->lock);
	if (!sb->streaming)
		return -ENODEV;
	ret = syncboss_touch_stream_get(sb);
	if (ret)
		return ret;
	touch->iio_enabled = true;
	return 0;
}

static int syncboss_touch_buffer_predisable(struct iio_dev *indio_dev)
{
	struct syncboss_touch *touch = iio_device_get_drvdata(indio_dev);
	struct syncboss *sb = touch->sb;
	int ret;

	guard(mutex)(&sb->lock);
	if (!touch->iio_enabled)
		return 0;
	if (!touch->opened)
		syncboss_touch_release(touch);
	touch->imu_clock_valid = false;
	touch->iio_enabled = false;
	ret = syncboss_touch_stream_put(sb);
	if (ret)
		dev_warn(&sb->spi->dev, "Could not stop Touch radio\n");
	return 0;
}

static const struct iio_info syncboss_touch_info = {};

static const struct iio_buffer_setup_ops syncboss_touch_buffer_ops = {
	.postenable = syncboss_touch_buffer_postenable,
	.predisable = syncboss_touch_buffer_predisable,
};

static int syncboss_touch_register(struct syncboss *sb, unsigned int hand, u64 id)
{
	struct syncboss_touch *touch = &sb->touch[hand];
	struct input_dev *input;
	struct iio_dev *imu;
	unsigned int i;
	int ret;

	input = devm_input_allocate_device(&sb->spi->dev);
	if (!input)
		return -ENOMEM;
	touch->sb = sb;
	touch->id = id;
	touch->hand = hand;
	touch->input = input;
	input_set_drvdata(input, touch);
	input->name = hand ? "Oculus Touch Right" : "Oculus Touch Left";
	input->id.bustype = BUS_SPI;
	input->open = syncboss_touch_open;
	input->close = syncboss_touch_close;
	for (i = 0; i < ARRAY_SIZE(touch_keys[hand]); i++)
		input_set_capability(input, EV_KEY, touch_keys[hand][i]);
	input_set_abs_params(input, ABS_X, S16_MIN, S16_MAX, 0, 0);
	input_set_abs_params(input, ABS_Y, S16_MIN, S16_MAX, 0, 0);
	input_set_abs_params(input, ABS_Z, 0, 4095, 0, 0);
	input_set_abs_params(input, ABS_RZ, 0, 4095, 0, 0);
	input_set_capability(input, EV_FF, FF_RUMBLE);
	ret = input_ff_create_memless(input, NULL, syncboss_touch_play);
	if (ret)
		return ret;

	imu = devm_iio_device_alloc(&sb->spi->dev, 0);
	if (!imu)
		return -ENOMEM;
	iio_device_set_drvdata(imu, touch);
	imu->name = hand ? "syncboss-touch-right" : "syncboss-touch-left";
	imu->info = &syncboss_touch_info;
	imu->channels = syncboss_touch_axes;
	imu->num_channels = ARRAY_SIZE(syncboss_touch_axes);
	imu->available_scan_masks = syncboss_touch_masks;
	ret = iio_device_set_clock(imu, CLOCK_MONOTONIC);
	if (ret)
		return ret;
	ret = devm_iio_kfifo_buffer_setup(&sb->spi->dev, imu,
					  &syncboss_touch_buffer_ops);
	if (ret)
		return ret;
	touch->imu = imu;
	ret = devm_iio_device_register(&sb->spi->dev, imu);
	if (ret)
		return ret;

	return input_register_device(input);
}

/* Read the hub's existing pairings. Never initiate pairing or update firmware. */
static int syncboss_touch_probe(struct syncboss *sb)
{
	const u8 reg = SB_TOUCH_PAIRED;
	u8 list[1 + SB_MAX_PAIRINGS * SB_PAIRING_SIZE];
	unsigned int i;
	int ret;

	scoped_guard(mutex, &sb->lock) {
		ret = syncboss_command(sb, SB_GET_DATA, &reg, 1, reg, list, sizeof(list));
	}
	if (ret)
		return ret;
	if (list[0] > SB_MAX_PAIRINGS)
		return -EPROTO;
	for (i = 0; i < list[0]; i++) {
		const u8 *entry = list + 1 + SB_PAIRING_SIZE * i;
		u8 hand = entry[10];

		if (entry[8] != SYNCBOSS_TOUCH_INPUT_TYPE ||
		    entry[9] != SYNCBOSS_TOUCH_LCON_TYPE ||
		    hand >= ARRAY_SIZE(sb->touch) || sb->touch[hand].input)
			continue;
		ret = syncboss_touch_register(sb, hand, get_unaligned_le64(entry));
		if (ret)
			return ret;
	}
	return 0;
}

static int syncboss_cal_value(struct device *dev, const char *name, u16 *value)
{
	const struct firmware *fw;
	char buf[16];
	int ret;

	ret = request_firmware_direct(&fw, name, dev);
	if (ret)
		return ret;
	if (!fw->size || fw->size >= sizeof(buf) || memchr(fw->data, 0, fw->size)) {
		ret = -EINVAL;
	} else {
		memcpy(buf, fw->data, fw->size);
		buf[fw->size] = 0;
		ret = kstrtou16(buf, 10, value);
	}
	release_firmware(fw);
	return ret;
}

static int syncboss_calibrate(struct syncboss *sb)
{
	struct device *dev = &sb->spi->dev;
	u8 config[] = {
		SB_SET_DATA, 0, 2, SB_PROX_VERSION, 0,
		SB_SET_DATA, 0, 7, SB_PROX_CAL, 0, 0, 0, 0, 0, 0,
		SB_PROX_ENABLE, 0, 0,
	};
	u16 version, high, low, cancel;
	int ret;

	ret = syncboss_cal_value(dev, "PROX_PS_CAL_VERSION", &version);
	if (ret)
		return ret;
	ret = syncboss_cal_value(dev, "PROX_PS_THDH", &high);
	if (ret)
		return ret;
	ret = syncboss_cal_value(dev, "PROX_PS_THDL", &low);
	if (ret)
		return ret;
	ret = syncboss_cal_value(dev, "PROX_PS_CANC", &cancel);
	if (ret)
		return ret;
	if (version > U8_MAX || high <= low)
		return -EINVAL;

	config[4] = version;
	put_unaligned_le16(high, config + 9);
	put_unaligned_le16(low, config + 11);
	put_unaligned_le16(cancel, config + 13);
	ret = syncboss_transfer(sb, config, sizeof(config));
	if (ret)
		return ret;
	sb->streaming = true;
	return 0;
}

/* Refresh both motors in the usual full-duplex sensor transfer. */
static int syncboss_poll_transfer(struct syncboss *sb)
{
	u8 messages[ARRAY_SIZE(sb->touch) * SB_RUMBLE_SIZE];
	unsigned int i, len = 0, stopping = 0;
	ktime_t now;
	int ret;

	if (!sb->touch_users)
		return syncboss_transfer(sb, NULL, 0);
	now = ktime_get();

	for (i = 0; i < ARRAY_SIZE(sb->touch); i++) {
		struct syncboss_touch *touch = &sb->touch[i];
		u8 strength;

		if (!touch->opened && !touch->iio_enabled)
			continue;
		if (touch->live && time_after(jiffies, touch->last_seen + HZ / 2)) {
			syncboss_touch_release(touch);
			touch->imu_clock_valid = false;
		}
		if (!touch->opened)
			continue;

		strength = touch->live ? READ_ONCE(touch->rumble) : 0;
		if (strength) {
			if (touch->stops_left == SB_RUMBLE_STOPS &&
			    ktime_before(now, touch->next_rumble))
				continue;
			touch->next_rumble = ktime_add_ms(now, 10);
			/* The radio does not acknowledge writes. Repeat the stop. */
			touch->stops_left = SB_RUMBLE_STOPS;
		} else if (touch->stops_left) {
			if (touch->stops_left < SB_RUMBLE_STOPS &&
			    ktime_before(now, touch->next_rumble))
				continue;
			stopping |= BIT(i);
		} else {
			continue;
		}
		syncboss_rumble_message(messages + len, touch->id, strength);
		len += SB_RUMBLE_SIZE;
	}

	ret = syncboss_transfer(sb, messages, len);
	if (ret || !stopping)
		return ret;

	for (i = 0; i < ARRAY_SIZE(sb->touch); i++) {
		if (stopping & BIT(i)) {
			sb->touch[i].stops_left--;
			sb->touch[i].next_rumble = ktime_add_ms(now, 8);
		}
	}
	return 0;
}

static bool syncboss_poll_should_wake(struct syncboss *sb)
{
	return kthread_should_stop() || atomic_read(&sb->poll_wake);
}

/* Absolute expiry avoids turning an overdue deadline into a negative timeout. */
static bool syncboss_poll_wait_until(struct syncboss *sb, ktime_t deadline)
{
	DEFINE_WAIT(wait);
	bool woke = false;

	for (;;) {
		int ret;

		prepare_to_wait(&sb->poll_wait, &wait, TASK_INTERRUPTIBLE);
		if (syncboss_poll_should_wake(sb)) {
			woke = true;
			break;
		}
		ret = schedule_hrtimeout_range_clock(&deadline, 0, HRTIMER_MODE_ABS,
						     CLOCK_MONOTONIC);
		if (!ret)
			break;
	}
	finish_wait(&sb->poll_wait, &wait);
	return woke;
}

static int syncboss_poll_thread(void *data)
{
	struct syncboss *sb = data;
	ktime_t deadline = ktime_add_safe(ktime_get(), ms_to_ktime(10));
	int ret = 0;

	sched_set_fifo_low(current);
	while (!kthread_should_stop()) {
		ktime_t now, next, period;
		u64 late_ns = 0;
		bool active;

		WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_WAIT);
		diag_wait_enter_count++;
		if (syncboss_poll_wait_until(sb, deadline)) {
			diag_wait_return_count++;
			WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_IDLE);
			if (kthread_should_stop())
				break;
			atomic_xchg(&sb->poll_wake, 0);
			/* Start promptly after a stream changes state. */
			deadline = ktime_get();
		} else {
			diag_wait_return_count++;
			WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_IDLE);
		}

		if (kthread_should_stop())
			break;
		now = ktime_get();
		if (ktime_after(now, deadline))
			late_ns = ktime_to_ns(ktime_sub(now, deadline));
		WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_MUTEX);
		diag_mutex_wait_count++;
		scoped_guard(mutex, &sb->lock) {
			diag_mutex_acquired_count++;
			if (!sb->streaming) {
				deadline = ktime_add_safe(ktime_get(), ms_to_ktime(10));
				continue;
			}
			diag_poll_count++;
			if (late_ns > 100 * NSEC_PER_USEC)
				diag_poll_late_count++;
			ret = syncboss_poll_transfer(sb);
			if (!ret) {
				sb->bad_frames = 0;
			} else if (++sb->bad_frames == 5) {
				WRITE_ONCE(sb->proximity, -1);
				dev_warn_ratelimited(&sb->spi->dev,
						     "Lost sensor stream: %d\n", ret);
			}
		}
		WRITE_ONCE(diag_stage, SYNCBOSS_STAGE_IDLE);
		now = ktime_get();
		/* Keep a fixed phase, and skip missed periods instead of catching up. */
		active = READ_ONCE(sb->motion) || READ_ONCE(sb->timing) ||
			 READ_ONCE(sb->touch_users);
		period = ms_to_ktime(active ? 1 : 10);
		next = ktime_add_safe(deadline, period);
		if (!ktime_before(now, next)) {
			ktime_t overdue = ktime_sub(now, next);
			u64 missed = div64_u64(ktime_to_ns(overdue), ktime_to_ns(period)) + 1;

			diag_poll_missed_count += missed;
			next = ktime_add_safe(now, period);
		}
		deadline = next;
	}

	return 0;
}

static int syncboss_enable_motion(struct syncboss *sb)
{
	__le32 status;
	int ret;

	ret = syncboss_command(sb, SB_IMU_ENABLE, NULL, 0, SB_REPLY, &status, sizeof(status));
	if (ret)
		return ret;
	return status ? -EIO : 0;
}

static int syncboss_disable_motion(struct syncboss *sb)
{
	WRITE_ONCE(sb->motion, false);
	sb->last_us = 0;
	sb->last_motion_ns = 0;
	return syncboss_command(sb, SB_IMU_DISABLE, NULL, 0, 0, NULL, 0);
}

static int syncboss_post_enable(struct iio_dev *dev)
{
	struct syncboss *sb = iio_device_get_drvdata(dev);
	int ret;

	guard(mutex)(&sb->lock);
	if (!sb->streaming)
		return -ENODEV;
	if ((sb->motion || sb->timing) &&
	    iio_device_get_clock(sb->imu) != iio_device_get_clock(sb->sync))
		return -EINVAL;

	if (dev == sb->imu) {
		ret = syncboss_enable_motion(sb);
		if (ret) {
			syncboss_disable_motion(sb);
			return ret;
		}
		WRITE_ONCE(sb->motion, true);
	} else {
		/* The hub sends frame sync pulses without a start command. */
		WRITE_ONCE(sb->timing, true);
	}
	atomic_set(&sb->poll_wake, 1);
	wake_up(&sb->poll_wait);
	return 0;
}

static int syncboss_pre_disable(struct iio_dev *dev)
{
	struct syncboss *sb = iio_device_get_drvdata(dev);

	guard(mutex)(&sb->lock);
	if (dev == sb->imu)
		return sb->motion ? syncboss_disable_motion(sb) : 0;
	WRITE_ONCE(sb->timing, false);
	sb->last_sync_us = 0;
	sb->last_pulse_ns = 0;
	atomic_set(&sb->poll_wake, 1);
	wake_up(&sb->poll_wait);
	return 0;
}

static const struct iio_buffer_setup_ops syncboss_buffer_ops = {
	.postenable = syncboss_post_enable,
	.predisable = syncboss_pre_disable,
};

static int syncboss_scale(struct iio_dev *imu, const struct iio_chan_spec *chan,
			  int *val, int *val2, long mask)
{
	*val = 0;
	*val2 = 1;
	return IIO_VAL_INT_PLUS_MICRO;
}

static const struct iio_info syncboss_imu_info = {
	.read_raw = syncboss_scale,
};

#define SB_AXIS(kind, axis, index) { \
	.type = IIO_##kind, .modified = 1, .channel2 = IIO_MOD_##axis, \
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE), \
	.scan_index = index, \
	.scan_type = { .sign = 's', .realbits = 32, .storagebits = 32 }, \
}

static const struct iio_chan_spec syncboss_axes[] = {
	SB_AXIS(ACCEL, X, 0), SB_AXIS(ACCEL, Y, 1), SB_AXIS(ACCEL, Z, 2),
	SB_AXIS(ANGL_VEL, X, 3), SB_AXIS(ANGL_VEL, Y, 4), SB_AXIS(ANGL_VEL, Z, 5),
	IIO_CHAN_SOFT_TIMESTAMP(6),
};

static const unsigned long syncboss_masks[] = { GENMASK(5, 0), 0 };

static const struct iio_info syncboss_sync_info = {};

static const struct iio_chan_spec syncboss_counts[] = {
	{
		.type = IIO_COUNT, .indexed = 1, .channel = 0, .scan_index = 0,
		.scan_type = { .sign = 'u', .realbits = 32, .storagebits = 32 },
	}, {
		.type = IIO_COUNT, .indexed = 1, .channel = 1, .scan_index = 1,
		.scan_type = { .sign = 'u', .realbits = 4, .storagebits = 32 },
	},
	IIO_CHAN_SOFT_TIMESTAMP(2),
};

static const unsigned long syncboss_sync_masks[] = { GENMASK(1, 0), 0 };

static int syncboss_read_raw(struct iio_dev *indio_dev, const struct iio_chan_spec *chan,
			     int *val, int *val2, long mask)
{
	struct syncboss *sb = iio_priv(indio_dev);

	*val = READ_ONCE(sb->proximity);
	return *val < 0 ? -EAGAIN : IIO_VAL_INT;
}

static int syncboss_read_event_config(struct iio_dev *indio_dev,
				      const struct iio_chan_spec *chan,
				      enum iio_event_type type, enum iio_event_direction dir)
{
	struct syncboss *sb = iio_priv(indio_dev);

	return READ_ONCE(sb->events);
}

static int syncboss_write_event_config(struct iio_dev *indio_dev,
				       const struct iio_chan_spec *chan,
				       enum iio_event_type type, enum iio_event_direction dir,
				       bool enable)
{
	struct syncboss *sb = iio_priv(indio_dev);

	WRITE_ONCE(sb->events, enable);
	return 0;
}

static const struct iio_info syncboss_info = {
	.read_raw = syncboss_read_raw,
	.read_event_config = syncboss_read_event_config,
	.write_event_config = syncboss_write_event_config,
};

static const struct iio_event_spec syncboss_event = {
	.type = IIO_EV_TYPE_THRESH,
	.dir = IIO_EV_DIR_EITHER,
	.mask_separate = BIT(IIO_EV_INFO_ENABLE),
};

static const struct iio_chan_spec syncboss_channel = {
	.type = IIO_PROXIMITY,
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	.event_spec = &syncboss_event,
	.num_event_specs = 1,
};

static void syncboss_stop(void *data)
{
	static const u8 disable[] = { SB_PROX_DISABLE, 0, 0 };
	struct syncboss *sb = data;
	unsigned int i;

	scoped_guard(mutex, &sb->lock) {
		WRITE_ONCE(sb->timing, false);
		if (sb->motion)
			syncboss_disable_motion(sb);
		if (sb->streaming) {
			for (i = 0; i < ARRAY_SIZE(sb->touch); i++) {
				syncboss_touch_release(&sb->touch[i]);
				syncboss_touch_stop_motor(&sb->touch[i]);
			}
			if (sb->touch_users && syncboss_touch_beacon(sb, false))
				dev_warn(&sb->spi->dev, "Could not stop Touch radio\n");
			WRITE_ONCE(sb->touch_users, 0);
			for (i = 0; i < ARRAY_SIZE(sb->touch); i++) {
				sb->touch[i].opened = false;
				sb->touch[i].iio_enabled = false;
			}
			usleep_range(50, 100);
			syncboss_transfer(sb, disable, sizeof(disable));
		}
		sb->streaming = false;
		gpiod_set_value_cansleep(sb->reset, 1);
	}
	if (sb->poll_task) {
		wake_up_process(sb->poll_task);
		kthread_stop(sb->poll_task);
		sb->poll_task = NULL;
	}
}

static int syncboss_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct iio_dev *indio_dev;
	struct syncboss *sb;
	int ret, i;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*sb));
	if (!indio_dev)
		return -ENOMEM;
	sb = iio_priv(indio_dev);
	spi_set_drvdata(spi, indio_dev);
	sb->spi = spi;
	sb->proximity = -1;
	mutex_init(&sb->lock);
	init_waitqueue_head(&sb->poll_wait);
	atomic_set(&sb->poll_wake, 0);
	sb->tx = devm_kmalloc(dev, SB_FRAME_SIZE, GFP_KERNEL);
	sb->rx = devm_kmalloc(dev, SB_FRAME_SIZE, GFP_KERNEL);
	if (!sb->tx || !sb->rx)
		return -ENOMEM;

	sb->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sb->reset))
		return dev_err_probe(dev, PTR_ERR(sb->reset), "Missing reset line\n");
	sb->ready = devm_gpiod_get(dev, "ready", GPIOD_IN);
	if (IS_ERR(sb->ready))
		return dev_err_probe(dev, PTR_ERR(sb->ready), "Missing ready line\n");
	ret = devm_regulator_get_enable(dev, "vdd");
	if (ret)
		return dev_err_probe(dev, ret, "Cannot power sensors\n");

	indio_dev->name = "syncboss";
	indio_dev->info = &syncboss_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = &syncboss_channel;
	indio_dev->num_channels = 1;
	ret = devm_iio_device_register(dev, indio_dev);
	if (ret)
		return ret;

	sb->imu = devm_iio_device_alloc(dev, 0);
	if (!sb->imu)
		return -ENOMEM;
	iio_device_set_drvdata(sb->imu, sb);
	sb->imu->name = "syncboss-imu";
	sb->imu->info = &syncboss_imu_info;
	sb->imu->channels = syncboss_axes;
	sb->imu->num_channels = ARRAY_SIZE(syncboss_axes);
	sb->imu->available_scan_masks = syncboss_masks;
	ret = iio_device_set_clock(sb->imu, CLOCK_MONOTONIC);
	if (ret)
		return ret;
	ret = devm_iio_kfifo_buffer_setup(dev, sb->imu, &syncboss_buffer_ops);
	if (ret)
		return ret;

	sb->sync = devm_iio_device_alloc(dev, 0);
	if (!sb->sync)
		return -ENOMEM;
	iio_device_set_drvdata(sb->sync, sb);
	sb->sync->name = "syncboss-frame-sync";
	sb->sync->info = &syncboss_sync_info;
	sb->sync->channels = syncboss_counts;
	sb->sync->num_channels = ARRAY_SIZE(syncboss_counts);
	sb->sync->available_scan_masks = syncboss_sync_masks;
	ret = iio_device_set_clock(sb->sync, CLOCK_MONOTONIC);
	if (ret)
		return ret;
	ret = devm_iio_kfifo_buffer_setup(dev, sb->sync, &syncboss_buffer_ops);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, syncboss_stop, sb);
	if (ret)
		return ret;

	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(sb->reset, 0);
	for (i = 0; i < 250; i++) {
		ret = gpiod_get_value_cansleep(sb->ready);
		if (ret < 0)
			return ret;
		if (ret)
			break;
		msleep(20);
	}
	if (!ret)
		return dev_err_probe(dev, -ETIMEDOUT, "Sensor hub did not wake\n");

	/* The MCU can return incomplete frames in the first 100 ms. */
	for (i = 0; i < 100; i++) {
		ret = syncboss_transfer(sb, NULL, 0);
		if (ret != -EBADMSG)
			break;
		usleep_range(1000, 1500);
	}
	if (ret)
		return dev_err_probe(dev, ret, "No valid SyncBoss frame\n");
	usleep_range(1000, 1500);
	ret = syncboss_calibrate(sb);
	if (ret)
		return dev_err_probe(dev, ret, "Proximity configuration failed\n");

	sb->poll_task = kthread_run(syncboss_poll_thread, sb, "syncboss/%s",
				    dev_name(dev));
	if (IS_ERR(sb->poll_task)) {
		ret = PTR_ERR(sb->poll_task);
		sb->poll_task = NULL;
		return dev_err_probe(dev, ret, "Cannot start poll thread\n");
	}
	atomic_set(&sb->poll_wake, 1);
	wake_up(&sb->poll_wait);
	ret = devm_iio_device_register(dev, sb->imu);
	if (ret)
		return ret;

	ret = devm_iio_device_register(dev, sb->sync);
	if (ret)
		return ret;
	ret = syncboss_touch_probe(sb);
	if (ret)
		dev_warn(dev, "Touch discovery failed: %d\n", ret);
	return devm_of_platform_populate(dev);
}

static void syncboss_shutdown(struct spi_device *spi)
{
	syncboss_stop(iio_priv(spi_get_drvdata(spi)));
}

static const struct of_device_id syncboss_match[] = {
	{ .compatible = "oculus,monterey-syncboss" },
	{ }
};
MODULE_DEVICE_TABLE(of, syncboss_match);

static const struct spi_device_id syncboss_ids[] = {
	{ "monterey-syncboss" },
	{ }
};
MODULE_DEVICE_TABLE(spi, syncboss_ids);

static struct spi_driver syncboss_driver = {
	.driver = {
		.name = "oculus-syncboss",
		.of_match_table = syncboss_match,
	},
	.probe = syncboss_probe,
	.shutdown = syncboss_shutdown,
	.id_table = syncboss_ids,
};
module_spi_driver(syncboss_driver);

MODULE_DESCRIPTION("Oculus Quest 1 SyncBoss sensors and Touch controller input");
MODULE_LICENSE("GPL");
