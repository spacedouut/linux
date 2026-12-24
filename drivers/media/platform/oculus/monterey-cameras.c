// SPDX-License-Identifier: GPL-2.0-only
/* Oculus Quest 1 tracking camera array, controlled by the SyncBoss MCU. */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/monterey-camera.h>
#include <linux/oculus-syncboss.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>

#define MONTEREY_CAMERAS	4
#define MONTEREY_MCLK		24000000
#define MONTEREY_AVDD_LOAD_UA	80000
#define MONTEREY_DVDD_LOAD_UA	105000
#define MONTEREY_FRAME_PERIOD_US	33333
#define MONTEREY_EXPOSURE_UNIT_US	100
#define MONTEREY_EXPOSURE_DEFAULT	40
#define MONTEREY_GAIN_MIN	16
#define MONTEREY_GAIN_DEFAULT	32
#define MONTEREY_GAIN_MAX	64
#define MONTEREY_EXPOSURE_MAX	80
#define SB_SET_DATA		3
#define SB_CAMERA_PROBE		40
#define SB_CAMERA_RELEASE	41
#define SB_CAMERA_EXPOSURE	54
#define SB_CAMERA_START		44
#define SB_CAMERA_STOP		45
#define SB_CAMERA_INIT		46
#define SB_CAMERA_DEINIT	47
#define SB_CAMERA_READ		51
#define SB_CAMERA_MASK		70
#define SB_CAMERA_VALUE		72
#define SB_STATUS		125

#define SB_CAMERA_PERIOD	137
#define SB_CAMERA_BPP		140
#define SB_CAMERA_TAG		141

#define OV7251_CHIP_ID_REG	0x300a
#define OV7251_CHIP_ID		0x7750

struct monterey_sensor {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *settings[2]; /* Exposure and analogue gain. */
	struct media_pad pad;
	struct regulator_bulk_data supplies[3];
	struct clk *source;
	struct clk *mclk;
	struct fwnode_handle *endpoint;
	u16 exposure_us;
	u16 gain_16ths;
};

struct monterey_cameras {
	struct monterey_sensor sensors[MONTEREY_CAMERAS];
	struct mutex lock; /* Protects the shared streaming state. */
	unsigned long active;
	bool group_start;
	bool running;
	struct device *dev;
};

/* Complete the remaining power-down steps even if one rail fails. */
static int monterey_sensor_off(struct monterey_sensor *sensor)
{
	int i, ret, first_error = 0;

	clk_disable_unprepare(sensor->mclk);
	clk_disable_unprepare(sensor->source);
	for (i = 0; i < ARRAY_SIZE(sensor->supplies); i++) {
		ret = regulator_disable(sensor->supplies[i].consumer);
		if (ret && !first_error)
			first_error = ret;
	}
	return first_error;
}

static int monterey_sensor_on(struct monterey_sensor *sensor)
{
	struct clk *source = sensor->source ?: sensor->mclk;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(sensor->supplies); i++) {
		ret = regulator_enable(sensor->supplies[i].consumer);
		if (ret)
			goto disable_supplies;
	}

	/* Older device trees set the same parent rate through the output. */
	ret = clk_set_rate(source, MONTEREY_MCLK);
	if (ret)
		goto disable_supplies;
	if (clk_get_rate(source) != MONTEREY_MCLK ||
	    clk_get_rate(sensor->mclk) != MONTEREY_MCLK) {
		ret = -EINVAL;
		goto disable_supplies;
	}

	/* The 4.4 clock helper waits after both the source and its output. */
	ret = clk_prepare_enable(sensor->source);
	if (ret)
		goto disable_supplies;
	usleep_range(1000, 2000);
	ret = clk_prepare_enable(sensor->mclk);
	if (ret) {
		clk_disable_unprepare(sensor->source);
		goto disable_supplies;
	}
	usleep_range(1000, 2000);
	return 0;

disable_supplies:
	while (i--)
		regulator_disable(sensor->supplies[i].consumer);
	return ret;
}

static int monterey_power_on(struct monterey_cameras *cams)
{
	int i, ret;

	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		ret = monterey_sensor_on(&cams->sensors[i]);
		if (ret)
			goto rollback;
	}
	return 0;

rollback:
	while (i--)
		if (monterey_sensor_off(&cams->sensors[i]))
			dev_err(cams->dev, "Camera %d rollback failed\n", i);
	return ret;
}

static int monterey_power_off(struct monterey_cameras *cams)
{
	int i, ret, first_error = 0;

	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		ret = monterey_sensor_off(&cams->sensors[i]);
		if (ret && !first_error)
			first_error = ret;
	}
	return first_error;
}

static int monterey_read(struct monterey_cameras *cams, u8 index, u16 reg, u8 *value)
{
	u8 request[3] = { index };

	put_unaligned_le16(reg, request + 1);
	return oculus_syncboss_command(cams->dev->parent, SB_CAMERA_READ,
				       request, sizeof(request), SB_CAMERA_VALUE, value, 1);
}

static int monterey_check_ids(struct monterey_cameras *cams)
{
	u8 id[2];
	int i, j, ret;

	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		for (j = 0; j < ARRAY_SIZE(id); j++) {
			ret = monterey_read(cams, i, OV7251_CHIP_ID_REG + j, &id[j]);
			if (ret)
				return ret;
		}
		if (get_unaligned_be16(id) != OV7251_CHIP_ID) {
			dev_err(cams->dev, "Unexpected chip ID on sensor %d\n", i);
			return -ENODEV;
		}
	}
	return 0;
}

static int monterey_status(struct monterey_cameras *cams, u8 cmd, const u8 *data, u8 len)
{
	__le32 status;
	int ret;

	ret = oculus_syncboss_command(cams->dev->parent, cmd, data, len,
				      SB_STATUS, &status, sizeof(status));
	if (ret)
		return ret;
	return status ? -EIO : 0;
}

static int monterey_release(struct monterey_cameras *cams)
{
	/* 4.4 drops the camera votes before the hub sees the release packet. */
	int power_ret = monterey_power_off(cams);
	int ret = monterey_status(cams, SB_CAMERA_RELEASE, NULL, 0);

	if (power_ret)
		dev_err(cams->dev, "Failed to release camera power: %d\n", power_ret);

	return ret ?: power_ret;
}

static int monterey_acquire(struct monterey_cameras *cams)
{
	u8 mask;
	int ret;

	ret = monterey_power_on(cams);
	if (ret)
		return ret;
	ret = oculus_syncboss_command(cams->dev->parent, SB_CAMERA_PROBE, NULL, 0,
				      SB_CAMERA_MASK, &mask, sizeof(mask));
	if (!ret && mask != GENMASK(MONTEREY_CAMERAS - 1, 0))
		ret = -ENODEV;
	if (!ret)
		ret = monterey_check_ids(cams);
	if (ret)
		monterey_release(cams);
	return ret;
}

static int monterey_stop(struct monterey_cameras *cams)
{
	u8 count = MONTEREY_CAMERAS;
	int ret, deinit, release;

	ret = monterey_status(cams, SB_CAMERA_STOP, &count, 1);
	deinit = monterey_status(cams, SB_CAMERA_DEINIT, &count, 1);
	release = monterey_release(cams);
	return ret ?: deinit ?: release;
}

static int monterey_send_exposure(struct monterey_cameras *cams,
				  struct monterey_sensor *updated,
				  u16 exposure_us, u16 gain_16ths)
{
	u8 settings[MONTEREY_CAMERAS * 5 + 1] = {};
	int i;

	/* Keep the SyncBoss array layout: exposures, gains, then per-sensor flags. */
	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		struct monterey_sensor *sensor = &cams->sensors[i];
		u16 exposure = sensor == updated ? exposure_us : sensor->exposure_us;
		u16 gain = sensor == updated ? gain_16ths : sensor->gain_16ths;

		put_unaligned_le16(exposure, settings + i * 2);
		put_unaligned_le16(gain, settings + 2 * (MONTEREY_CAMERAS + i));
		settings[4 * MONTEREY_CAMERAS + i] = 1;
	}

	return oculus_syncboss_command(cams->dev->parent, SB_CAMERA_EXPOSURE,
				       settings, sizeof(settings), 0, NULL, 0);
}

static int monterey_start(struct monterey_cameras *cams)
{
	struct device *hub = cams->dev->parent;
	const u8 bpp[] = { SB_CAMERA_BPP, 8 };
	const u8 tags[] = { SB_CAMERA_TAG, 1 };
	u8 period[5] = { SB_CAMERA_PERIOD };
	u8 count = MONTEREY_CAMERAS;
	int ret;

	ret = monterey_acquire(cams);
	if (ret)
		return ret;
	ret = monterey_status(cams, SB_SET_DATA, bpp, sizeof(bpp));
	if (ret)
		goto release;
	ret = oculus_syncboss_command(hub, SB_CAMERA_INIT, &count, 1, 0, NULL, 0);
	if (ret)
		goto deinit;

	/* The hub programs all four sensors without a reply. */
	msleep(120);
	put_unaligned_le32(MONTEREY_FRAME_PERIOD_US, period + 1);
	ret = monterey_status(cams, SB_SET_DATA, period, sizeof(period));
	if (ret)
		goto deinit;
	ret = monterey_status(cams, SB_SET_DATA, tags, sizeof(tags));
	if (ret)
		goto deinit;
	ret = oculus_syncboss_command(hub, SB_CAMERA_START, &count, 1, 0, NULL, 0);
	if (ret)
		goto stop;

	ret = monterey_send_exposure(cams, NULL, 0, 0);
	if (!ret)
		return 0;

stop:
	monterey_status(cams, SB_CAMERA_STOP, &count, 1);
deinit:
	monterey_status(cams, SB_CAMERA_DEINIT, &count, 1);
release:
	monterey_release(cams);
	return ret;
}

static int monterey_control(struct v4l2_ctrl *ctrl)
{
	struct monterey_sensor *sensor = container_of(ctrl->handler, struct monterey_sensor,
						     ctrls);
	struct monterey_cameras *cams = v4l2_get_subdevdata(&sensor->sd);
	u16 exposure_us, gain_16ths;
	int ret = 0;

	guard(mutex)(&cams->lock);
	if (ctrl->id == V4L2_CID_MONTEREY_GROUP_START) {
		if (cams->active)
			return -EBUSY;
		cams->group_start = ctrl->val;
		return 0;
	}
	if (ctrl->id != V4L2_CID_EXPOSURE_ABSOLUTE)
		return -EINVAL;

	/* The exposure control is the master of this two-control cluster. */
	exposure_us = ctrl->val * MONTEREY_EXPOSURE_UNIT_US;
	gain_16ths = sensor->settings[1]->val;
	if (cams->running) {
		ret = monterey_send_exposure(cams, sensor, exposure_us, gain_16ths);
		if (ret)
			return ret;
	}

	/* Commit cached settings only after a live command has succeeded. */
	sensor->exposure_us = exposure_us;
	sensor->gain_16ths = gain_16ths;
	return 0;
}

static const struct v4l2_ctrl_ops monterey_ctrl_ops = {
	.s_ctrl = monterey_control,
};

static const struct v4l2_ctrl_config monterey_group_start = {
	.ops = &monterey_ctrl_ops,
	.id = V4L2_CID_MONTEREY_GROUP_START,
	.name = "Synchronized Array Start",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.max = 1,
	.step = 1,
};

static int monterey_stream(struct v4l2_subdev *sd, int enable)
{
	struct monterey_cameras *cams = v4l2_get_subdevdata(sd);
	unsigned long bit = BIT(container_of(sd, struct monterey_sensor, sd) - cams->sensors);
	int ret = 0;

	guard(mutex)(&cams->lock);
	if (enable) {
		/* SyncBoss triggers the whole array with one command. */
		cams->active |= bit;
		if (cams->running || (cams->group_start &&
		    cams->active != GENMASK(MONTEREY_CAMERAS - 1, 0)))
			return 0;

		ret = monterey_start(cams);
		if (ret)
			cams->active &= ~bit;
		else
			cams->running = true;
	} else if (cams->active & bit) {
		cams->active &= ~bit;
		if (!cams->active && cams->running) {
			ret = monterey_stop(cams);
			cams->running = false;
		}
	}
	return ret;
}

static int monterey_format(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	fmt->format = (struct v4l2_mbus_framefmt) {
		/* The hub prepends a metadata line to the 480 active rows. */
		.width = 640, .height = 481,
		.code = MEDIA_BUS_FMT_Y8_1X8,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
	};
	return 0;
}

static int monterey_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = MEDIA_BUS_FMT_Y8_1X8;
	return 0;
}

static const struct v4l2_subdev_video_ops monterey_video_ops = {
	.s_stream = monterey_stream,
};

static const struct v4l2_subdev_pad_ops monterey_pad_ops = {
	.enum_mbus_code = monterey_code,
	.get_fmt = monterey_format,
	.set_fmt = monterey_format,
};

static const struct v4l2_subdev_ops monterey_ops = {
	.video = &monterey_video_ops,
	.pad = &monterey_pad_ops,
};

static void monterey_unregister(void *data)
{
	struct monterey_sensor *sensor = data;

	v4l2_async_unregister_subdev(&sensor->sd);
	monterey_stream(&sensor->sd, 0);
	v4l2_subdev_cleanup(&sensor->sd);
	media_entity_cleanup(&sensor->sd.entity);
	v4l2_ctrl_handler_free(&sensor->ctrls);
	fwnode_handle_put(sensor->endpoint);
}

static int monterey_register(struct monterey_cameras *cams, unsigned int i)
{
	static const s64 frequencies[] = { 240000000 };
	struct monterey_sensor *sensor = &cams->sensors[i];
	struct v4l2_subdev *sd = &sensor->sd;
	struct v4l2_ctrl *freq;
	int ret;

	sensor->endpoint = fwnode_graph_get_endpoint_by_id(dev_fwnode(cams->dev), i, 0, 0);
	if (!sensor->endpoint)
		return -EINVAL;

	v4l2_subdev_init(sd, &monterey_ops);
	sd->dev = cams->dev;
	sd->owner = THIS_MODULE;
	sd->entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	v4l2_set_subdevdata(sd, cams);
	snprintf(sd->name, sizeof(sd->name), "monterey-ov7251-%u", i);
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	v4l2_ctrl_handler_init(&sensor->ctrls, 5);
	if (!i)
		v4l2_ctrl_new_custom(&sensor->ctrls, &monterey_group_start, NULL);
	/* Bound the tagged mode to settings verified in the frame headers. */
	sensor->settings[0] = v4l2_ctrl_new_std(&sensor->ctrls, &monterey_ctrl_ops,
						V4L2_CID_EXPOSURE_ABSOLUTE, 1,
						MONTEREY_EXPOSURE_MAX,
						1, MONTEREY_EXPOSURE_DEFAULT);
	sensor->settings[1] = v4l2_ctrl_new_std(&sensor->ctrls, &monterey_ctrl_ops,
						V4L2_CID_ANALOGUE_GAIN,
						MONTEREY_GAIN_MIN, MONTEREY_GAIN_MAX,
						1, MONTEREY_GAIN_DEFAULT);
	if (!sensor->ctrls.error)
		v4l2_ctrl_cluster(ARRAY_SIZE(sensor->settings), sensor->settings);
	freq = v4l2_ctrl_new_int_menu(&sensor->ctrls, NULL, V4L2_CID_LINK_FREQ,
				      0, 0, frequencies);
	if (freq)
		freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(&sensor->ctrls, NULL, V4L2_CID_PIXEL_RATE,
			  48000000, 48000000, 1, 48000000);
	ret = sensor->ctrls.error;
	if (ret)
		goto cleanup;
	sd->ctrl_handler = &sensor->ctrls;
	ret = media_entity_pads_init(&sd->entity, 1, &sensor->pad);
	if (ret)
		goto cleanup;
	ret = v4l2_async_subdev_endpoint_add(sd, sensor->endpoint);
	if (ret)
		goto cleanup;
	ret = v4l2_async_register_subdev(sd);
	if (ret)
		goto cleanup;
	return devm_add_action_or_reset(cams->dev, monterey_unregister, sensor);
cleanup:
	monterey_unregister(sensor);
	return ret;
}

static int monterey_probe(struct platform_device *pdev)
{
	static const char * const clocks[] = { "mclk0", "mclk1", "mclk2", "mclk3" };
	static const char * const sources[] = {
		"mclk0-src", "mclk1-src", "mclk2-src", "mclk3-src",
	};
	struct device *dev = &pdev->dev;
	struct monterey_cameras *cams;
	int i, ret;

	cams = devm_kzalloc(dev, sizeof(*cams), GFP_KERNEL);
	if (!cams)
		return -ENOMEM;
	cams->dev = dev;
	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		struct monterey_sensor *sensor = &cams->sensors[i];

		/* Separate consumers let the shared load follow each sensor. */
		sensor->supplies[0].supply = "dovdd";
		sensor->supplies[1].supply = "avdd";
		sensor->supplies[1].init_load_uA = MONTEREY_AVDD_LOAD_UA;
		sensor->supplies[2].supply = "dvdd";
		sensor->supplies[2].init_load_uA = MONTEREY_DVDD_LOAD_UA;
		ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(sensor->supplies),
					      sensor->supplies);
		if (ret)
			return dev_err_probe(dev, ret, "Missing camera %d supplies\n", i);

		sensor->mclk = devm_clk_get(dev, clocks[i]);
		if (IS_ERR(sensor->mclk))
			return dev_err_probe(dev, PTR_ERR(sensor->mclk),
					     "Missing MCLK%d\n", i);
		sensor->source = devm_clk_get_optional(dev, sources[i]);
		if (IS_ERR(sensor->source))
			return dev_err_probe(dev, PTR_ERR(sensor->source),
					     "Cannot get MCLK%d source\n", i);
	}

	platform_set_drvdata(pdev, cams);
	mutex_init(&cams->lock);
	ret = monterey_acquire(cams);
	if (ret)
		return dev_err_probe(dev, ret, "Camera discovery failed\n");
	ret = monterey_release(cams);
	if (ret)
		return dev_err_probe(dev, ret, "Camera release failed\n");
	dev_info(dev, "Found four OV7251 tracking sensors\n");
	if (!fwnode_graph_get_endpoint_count(dev_fwnode(dev), 0))
		return 0;
	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		cams->sensors[i].exposure_us = MONTEREY_EXPOSURE_DEFAULT *
					       MONTEREY_EXPOSURE_UNIT_US;
		cams->sensors[i].gain_16ths = MONTEREY_GAIN_DEFAULT;
	}
	for (i = 0; i < MONTEREY_CAMERAS; i++) {
		ret = monterey_register(cams, i);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot register sensor %d\n", i);
	}
	return 0;
}

static const struct of_device_id monterey_match[] = {
	{ .compatible = "oculus,monterey-cameras" },
	{}
};
MODULE_DEVICE_TABLE(of, monterey_match);

static struct platform_driver monterey_driver = {
	.probe = monterey_probe,
	.driver = {
		.name = "monterey-cameras",
		.of_match_table = monterey_match,
	},
};
module_platform_driver(monterey_driver);

MODULE_DESCRIPTION("Oculus Quest 1 tracking cameras");
MODULE_LICENSE("GPL");
