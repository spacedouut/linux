// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oculus Quest 1 SyncBoss proximity sensor.
 * Wire format from Oculus' 4.4 syncboss_spi.c and syncboss_protocol.h.
 */
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/iio/events.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define SB_MAGIC		0xdefec8ed
#define SB_FRAME_SIZE		248
#define SB_HEADER_SIZE		5
#define SB_SET_DATA		3
#define SB_PROX_ENABLE		203
#define SB_PROX_DISABLE		204
#define SB_PROX_CAL		205
#define SB_PROX_STATE		207
#define SB_PROX_VERSION		212

struct syncboss {
	struct spi_device *spi;
	struct gpio_desc *reset;
	struct gpio_desc *ready;
	struct delayed_work poll;
	u8 *tx;
	u8 *rx;
	int proximity;
	unsigned int bad_frames;
	bool events;
	bool streaming;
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
static int syncboss_parse(const u8 *frame)
{
	int state = -ENODATA;
	unsigned int pos = SB_HEADER_SIZE;

	if (get_unaligned_le32(frame) != SB_MAGIC || syncboss_checksum(frame))
		return -EBADMSG;

	while (pos < SB_FRAME_SIZE && frame[pos]) {
		const u8 *msg = frame + pos;

		if (SB_FRAME_SIZE - pos < 3 || msg[2] > SB_FRAME_SIZE - pos - 3)
			return -EBADMSG;
		/* Ignore command responses and unrelated sensor streams. */
		if (msg[0] == SB_PROX_STATE && !msg[1]) {
			if (!msg[2])
				return -EBADMSG;
			state = !!msg[3];
		}
		pos += 3 + msg[2];
	}
	return state;
}

/* Full duplex: the reply belongs to the previously queued sensor data. */
static int syncboss_transfer(struct syncboss *sb, const u8 *messages, size_t len)
{
	struct spi_transfer xfer = {
		.tx_buf = sb->tx,
		.rx_buf = sb->rx,
		.len = SB_FRAME_SIZE,
	};
	int ret;

	if (len > SB_FRAME_SIZE - SB_HEADER_SIZE)
		return -EINVAL;
	memset(sb->tx, 0, SB_FRAME_SIZE);
	put_unaligned_le32(SB_MAGIC, sb->tx);
	if (len)
		memcpy(sb->tx + SB_HEADER_SIZE, messages, len);
	sb->tx[4] = syncboss_checksum(sb->tx);
	ret = spi_sync_transfer(sb->spi, &xfer, 1);
	if (ret)
		return ret;
	return syncboss_parse(sb->rx);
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
	if (ret < 0 && ret != -ENODATA)
		return ret;
	sb->streaming = true;
	return 0;
}

static void syncboss_poll(struct work_struct *work)
{
	struct syncboss *sb = container_of(to_delayed_work(work), struct syncboss, poll);
	struct iio_dev *indio_dev = spi_get_drvdata(sb->spi);
	int state = syncboss_transfer(sb, NULL, 0);

	if (state < 0 && state != -ENODATA) {
		/* A disconnected hub must not leave an old reading available forever. */
		if (++sb->bad_frames == 5) {
			WRITE_ONCE(sb->proximity, -1);
			dev_warn_ratelimited(&sb->spi->dev, "Lost sensor stream: %d\n", state);
		}
		goto requeue;
	}

	sb->bad_frames = 0;
	if (state >= 0 && state != sb->proximity) {
		WRITE_ONCE(sb->proximity, state);
		if (READ_ONCE(sb->events)) {
			enum iio_event_direction dir;
			u64 code;

			dir = state ? IIO_EV_DIR_RISING : IIO_EV_DIR_FALLING;
			code = IIO_UNMOD_EVENT_CODE(IIO_PROXIMITY, 0, IIO_EV_TYPE_THRESH, dir);
			iio_push_event(indio_dev, code, iio_get_time_ns(indio_dev));
		}
	}

requeue:
	schedule_delayed_work(&sb->poll, msecs_to_jiffies(10));
}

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

	cancel_delayed_work_sync(&sb->poll);
	if (sb->streaming) {
		syncboss_transfer(sb, disable, sizeof(disable));
		sb->streaming = false;
	}
	gpiod_set_value_cansleep(sb->reset, 1);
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
	INIT_DELAYED_WORK(&sb->poll, syncboss_poll);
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
	if (ret < 0 && ret != -ENODATA)
		return dev_err_probe(dev, ret, "No valid SyncBoss frame\n");
	usleep_range(1000, 1500);
	ret = syncboss_calibrate(sb);
	if (ret)
		return dev_err_probe(dev, ret, "Proximity configuration failed\n");

	schedule_delayed_work(&sb->poll, msecs_to_jiffies(1));
	return 0;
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

MODULE_DESCRIPTION("Oculus Quest 1 SyncBoss proximity sensor");
MODULE_LICENSE("GPL");
