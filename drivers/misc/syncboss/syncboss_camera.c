// SPDX-License-Identifier: GPL-2.0-only
/* Oculus syncboss_camera.c, adapted for the common clock and regulator APIs. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/of_graph.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>
#include "syncboss_camera.h"

struct sensor_ctrl {
#if IS_BUILTIN(CONFIG_VIDEO_QCOM_CAMSS)
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct media_pad pad;
#endif
	struct list_head list;
	struct platform_device *pdev;
	u32 id;
	bool enabled;
	struct regulator_bulk_data vregs[3];
	struct clk *source;
	struct clk *mclk;
};

#if IS_BUILTIN(CONFIG_VIDEO_QCOM_CAMSS)
/*
 * The MCU owns sensor register programming and starts the entire group
 * after all four VFE queues are armed. Each pad describes the RAW8 mode
 * including the row of frame metadata preceding the 480 image rows.
 */
static int syncboss_format(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	if (fmt->pad)
		return -EINVAL;

	fmt->format = (struct v4l2_mbus_framefmt) {
		.width = 640,
		.height = 481,
		.code = MEDIA_BUS_FMT_Y8_1X8,
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
	};
	return 0;
}

static int syncboss_enum_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *state,
			      struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->pad || code->index)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_Y8_1X8;
	return 0;
}

static int syncboss_enum_frame_size(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *state,
				    struct v4l2_subdev_frame_size_enum *fse)
{
	struct v4l2_subdev_format fmt = { .pad = fse->pad };

	if (fse->index || syncboss_format(sd, state, &fmt) ||
	    fse->code != fmt.format.code)
		return -EINVAL;

	fse->min_width = fse->max_width = fmt.format.width;
	fse->min_height = fse->max_height = fmt.format.height;
	return 0;
}

/* MCU group periods selected by MontereyCameraProvider for 60/50 Hz mains.
 * Enumeration only. Setting the period remains a group command on SyncBoss.
 */
static int syncboss_enum_frame_interval(struct v4l2_subdev *sd,
					struct v4l2_subdev_state *state,
					struct v4l2_subdev_frame_interval_enum *fie)
{
	static const u32 periods_us[] = { 33333, 40000 };
	struct v4l2_subdev_format fmt = { .pad = fie->pad };

	if (fie->stream || fie->index >= ARRAY_SIZE(periods_us) ||
	    syncboss_format(sd, state, &fmt) || fie->code != fmt.format.code ||
	    fie->width != fmt.format.width || fie->height != fmt.format.height)
		return -EINVAL;

	fie->interval.numerator = periods_us[fie->index];
	fie->interval.denominator = 1000000;
	return 0;
}

static int syncboss_arm(struct v4l2_subdev *sd, int enable)
{
	/* Group start and stop use SyncBoss commands 44 and 45. */
	return 0;
}

static const struct v4l2_subdev_video_ops syncboss_video_ops = {
	.s_stream = syncboss_arm,
};

static const struct v4l2_subdev_pad_ops syncboss_pad_ops = {
	.enum_mbus_code = syncboss_enum_code,
	.enum_frame_size = syncboss_enum_frame_size,
	.enum_frame_interval = syncboss_enum_frame_interval,
	.get_fmt = syncboss_format,
	.set_fmt = syncboss_format,
};

static const struct v4l2_subdev_ops syncboss_ops = {
	.video = &syncboss_video_ops,
	.pad = &syncboss_pad_ops,
};

static void syncboss_unregister_sensor(void *data)
{
	struct sensor_ctrl *sensor = data;

	v4l2_async_unregister_subdev(&sensor->sd);
	media_entity_cleanup(&sensor->sd.entity);
	v4l2_ctrl_handler_free(&sensor->ctrls);
}

static int syncboss_register_sensor(struct sensor_ctrl *sensor)
{
	static const s64 rates[] = { 240000000 };
	struct device *dev = &sensor->pdev->dev;
	struct v4l2_subdev *sd = &sensor->sd;
	struct v4l2_ctrl *ctrl;
	int ret;

	if (!of_graph_is_present(dev->of_node))
		return 0;

	v4l2_subdev_init(sd, &syncboss_ops);
	sd->dev = dev;
	sd->owner = THIS_MODULE;
	sd->fwnode = dev_fwnode(dev);
	sd->entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sd->flags = V4L2_SUBDEV_FL_HAS_DEVNODE;
	snprintf(sd->name, sizeof(sd->name), "syncboss-camera%u", sensor->id);
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sd->entity, 1, &sensor->pad);
	if (ret)
		return ret;

	v4l2_ctrl_handler_init(&sensor->ctrls, 2);
	sd->ctrl_handler = &sensor->ctrls;
	ctrl = v4l2_ctrl_new_int_menu(sd->ctrl_handler, NULL, V4L2_CID_LINK_FREQ,
				      0, 0, rates);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(sd->ctrl_handler, NULL, V4L2_CID_PIXEL_RATE,
			  48000000, 48000000, 1, 48000000);
	ret = sensor->ctrls.error;
	if (!ret)
		ret = v4l2_async_register_subdev(sd);
	if (ret) {
		v4l2_ctrl_handler_free(&sensor->ctrls);
		media_entity_cleanup(&sd->entity);
		return ret;
	}

	return devm_add_action_or_reset(dev, syncboss_unregister_sensor, sensor);
}
#else
static int syncboss_register_sensor(struct sensor_ctrl *sensor)
{
	return 0;
}
#endif

static LIST_HEAD(sensor_ctrl_list);
static int num_sensors;
static DEFINE_MUTEX(sensor_ctrl_list_mutex);

static void syncboss_sensor_driver_suspend(struct platform_device *pdev)
{
	struct sensor_ctrl *sensor = platform_get_drvdata(pdev);
	int i;

	clk_disable_unprepare(sensor->mclk);
	clk_disable_unprepare(sensor->source);
	/* Meta disables VIO, VANA and VDIG in the same order as power-on. */
	for (i = 0; i < ARRAY_SIZE(sensor->vregs); i++)
		regulator_disable(sensor->vregs[i].consumer);
	sensor->enabled = false;
}

static int syncboss_sensor_driver_resume(struct platform_device *pdev)
{
	struct sensor_ctrl *sensor = platform_get_drvdata(pdev);
	int i, rc;

	for (i = 0; i < ARRAY_SIZE(sensor->vregs); i++) {
		rc = regulator_enable(sensor->vregs[i].consumer);
		if (rc)
			goto power_off;
	}

	rc = clk_set_rate(sensor->source, 24000000);
	if (rc)
		goto power_off;
	if (clk_get_rate(sensor->source) != 24000000 ||
	    clk_get_rate(sensor->mclk) != 24000000) {
		rc = -ERANGE;
		goto power_off;
	}
	rc = clk_prepare_enable(sensor->source);
	if (rc)
		goto power_off;
	usleep_range(1000, 1100);
	rc = clk_prepare_enable(sensor->mclk);
	if (rc) {
		clk_disable_unprepare(sensor->source);
		goto power_off;
	}
	usleep_range(1000, 1100);
	sensor->enabled = true;
	return 0;

power_off:
	while (i--)
		regulator_disable(sensor->vregs[i].consumer);
	return rc;
}

static int syncboss_sensor_driver_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sensor_ctrl *sensor;
	struct gpio_desc *pwdn;
	struct sensor_ctrl *other;
	int rc;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;
	rc = of_property_read_u32(dev->of_node, "cell-index", &sensor->id);
	if (rc || sensor->id >= 4)
		return -EINVAL;

	pwdn = devm_gpiod_get(dev, "pwdn", GPIOD_IN);
	if (IS_ERR(pwdn))
		return PTR_ERR(pwdn);
	sensor->source = devm_clk_get(dev, "cam_src_clk");
	if (IS_ERR(sensor->source))
		return PTR_ERR(sensor->source);
	sensor->mclk = devm_clk_get(dev, "cam_clk");
	if (IS_ERR(sensor->mclk))
		return PTR_ERR(sensor->mclk);

	sensor->vregs[0].supply = "cam_vio";
	sensor->vregs[1].supply = "cam_vana";
	sensor->vregs[1].init_load_uA = 80000;
	sensor->vregs[2].supply = "cam_vdig";
	sensor->vregs[2].init_load_uA = 105000;
	rc = devm_regulator_bulk_get(dev, ARRAY_SIZE(sensor->vregs), sensor->vregs);
	if (rc)
		return rc;

	sensor->pdev = pdev;
	rc = syncboss_register_sensor(sensor);
	if (rc)
		return rc;
	platform_set_drvdata(pdev, sensor);
	mutex_lock(&sensor_ctrl_list_mutex);
	list_for_each_entry(other, &sensor_ctrl_list, list) {
		if (other->id == sensor->id) {
			mutex_unlock(&sensor_ctrl_list_mutex);
			return -EBUSY;
		}
	}
	list_add(&sensor->list, &sensor_ctrl_list);
	num_sensors++;
	mutex_unlock(&sensor_ctrl_list_mutex);
	return 0;
}

static void disable_cameras_locked(void)
{
	struct sensor_ctrl *sensor;

	lockdep_assert_held(&sensor_ctrl_list_mutex);

	list_for_each_entry(sensor, &sensor_ctrl_list, list) {
		if (sensor->enabled)
			syncboss_sensor_driver_suspend(sensor->pdev);
	}
}

static void syncboss_sensor_platform_remove(struct platform_device *pdev)
{
	struct sensor_ctrl *sensor = platform_get_drvdata(pdev);

	mutex_lock(&sensor_ctrl_list_mutex);
	/* Losing one member invalidates the entire MCU camera group. */
	disable_cameras_locked();
	list_del(&sensor->list);
	num_sensors--;
	mutex_unlock(&sensor_ctrl_list_mutex);
}

static const struct of_device_id syncboss_sensor_driver_dt_match[] = {
	{
		.compatible = "oculus,camera"
	},
	{}
};

static struct platform_driver syncboss_sensor_platform_driver = {
	.probe = syncboss_sensor_driver_platform_probe,
	.driver = {
		.name = "oculus,camera",
		.owner = THIS_MODULE,
		.of_match_table = syncboss_sensor_driver_dt_match,
	},
	.remove = syncboss_sensor_platform_remove,
};
module_platform_driver(syncboss_sensor_platform_driver);

int enable_cameras(void)
{
	struct sensor_ctrl *sensor;
	int ret;

	guard(mutex)(&sensor_ctrl_list_mutex);
	if (num_sensors != 4)
		return -ENODEV;

	list_for_each_entry(sensor, &sensor_ctrl_list, list) {
		if (sensor->enabled)
			continue;

		ret = syncboss_sensor_driver_resume(sensor->pdev);
		if (ret) {
			dev_err(&sensor->pdev->dev, "Camera power failed: %d\n", ret);
			goto unwind;
		}
	}
	return 0;

unwind:
	list_for_each_entry_reverse(sensor, &sensor_ctrl_list, list)
		if (sensor->enabled)
			syncboss_sensor_driver_suspend(sensor->pdev);
	return ret;
}

void disable_cameras(void)
{
	guard(mutex)(&sensor_ctrl_list_mutex);
	disable_cameras_locked();
}

int get_num_cameras(void)
{
	guard(mutex)(&sensor_ctrl_list_mutex);
	return num_sensors;
}

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Driver for syncboss camera power");
