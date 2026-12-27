// SPDX-License-Identifier: GPL-2.0-only
/* Oculus syncboss_camera.c, adapted for the common clock and regulator APIs. */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include "syncboss_camera.h"

struct sensor_ctrl {
	struct list_head list;
	struct platform_device *pdev;
	u32 id;
	bool enabled;
	struct regulator_bulk_data vregs[3];
	struct clk *source;
	struct clk *mclk;
};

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
	platform_set_drvdata(pdev, sensor);
	mutex_lock(&sensor_ctrl_list_mutex);
	list_add(&sensor->list, &sensor_ctrl_list);
	num_sensors++;
	mutex_unlock(&sensor_ctrl_list_mutex);
	return 0;
}

static void syncboss_sensor_platform_remove(struct platform_device *pdev)
{
	struct sensor_ctrl *sensor = platform_get_drvdata(pdev);

	mutex_lock(&sensor_ctrl_list_mutex);
	list_del(&sensor->list);
	num_sensors--;
	if (sensor->enabled)
		syncboss_sensor_driver_suspend(pdev);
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

void enable_cameras(void)
{
	struct sensor_ctrl *sensor;

	mutex_lock(&sensor_ctrl_list_mutex);
	list_for_each_entry(sensor, &sensor_ctrl_list, list) {
		if (!sensor->enabled && syncboss_sensor_driver_resume(sensor->pdev))
			dev_err(&sensor->pdev->dev, "Failed to enable camera %u\n", sensor->id);
	}
	mutex_unlock(&sensor_ctrl_list_mutex);
}

void disable_cameras(void)
{
	struct sensor_ctrl *sensor;

	mutex_lock(&sensor_ctrl_list_mutex);
	list_for_each_entry(sensor, &sensor_ctrl_list, list) {
		if (sensor->enabled)
			syncboss_sensor_driver_suspend(sensor->pdev);
	}
	mutex_unlock(&sensor_ctrl_list_mutex);
}

int get_num_cameras(void)
{
	guard(mutex)(&sensor_ctrl_list_mutex);
	return num_sensors;
}

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Driver for syncboss camera power");
