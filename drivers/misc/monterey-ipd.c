// SPDX-License-Identifier: GPL-2.0-only
/* Oculus Quest mechanical lens separation slider. */
#include <linux/device.h>
#include <linux/iio/consumer.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/monterey-soc.h>
#include <linux/platform_device.h>

/*
 * The installed SteamVR driver opens this exact 4.4 VADC path. Keep the
 * compatibility hierarchy separate from the real SPMI bus and link its
 * last component to the IIO consumer, without renaming any PMIC devices.
 */
static const char * const ipd_path[] = {
	"800f000.qcom,spmi", "spmi-0", "spmi0-00",
};

#define IPD_VADC "800f000.qcom,spmi:qcom,pm8998@0:vadc@3100"

struct monterey_ipd {
	struct iio_channel *channel;
	struct device *soc;
	struct kobject *dirs[ARRAY_SIZE(ipd_path)];
};

static ssize_t ipd_sensor_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct monterey_ipd *ipd = dev_get_drvdata(dev);
	int uv, ret;

	/* PM8998 ADC rev2 returns processed voltage in microvolts. */
	ret = iio_read_channel_processed(ipd->channel, &uv);
	if (ret < 0)
		return ret;

	/* SliderIpdMm() parses only Result. IIO does not export a raw code. */
	return sysfs_emit(buf, "Result:%d\n", uv);
}
static DEVICE_ATTR_RO(ipd_sensor);

static struct attribute *ipd_attrs[] = {
	&dev_attr_ipd_sensor.attr,
	NULL
};
static const struct attribute_group ipd_group = {
	.attrs = ipd_attrs,
};

static void monterey_ipd_cleanup(void *data)
{
	struct monterey_ipd *ipd = data;
	int i = ARRAY_SIZE(ipd_path) - 1;

	if (ipd->dirs[i])
		sysfs_remove_link(ipd->dirs[i], IPD_VADC);
	for (; i >= 0; i--)
		kobject_put(ipd->dirs[i]);
	monterey_soc_put();
}

static int monterey_ipd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct monterey_ipd *ipd;
	struct kobject *parent;
	int ret, i;

	ipd = devm_kzalloc(dev, sizeof(*ipd), GFP_KERNEL);
	if (!ipd)
		return -ENOMEM;

	ipd->channel = devm_iio_channel_get(dev, NULL);
	if (IS_ERR(ipd->channel))
		return dev_err_probe(dev, PTR_ERR(ipd->channel), "No slider channel\n");

	platform_set_drvdata(pdev, ipd);
	ret = devm_device_add_group(dev, &ipd_group);
	if (ret)
		return ret;

	ipd->soc = monterey_soc_get();
	if (IS_ERR(ipd->soc))
		return PTR_ERR(ipd->soc);

	ret = devm_add_action_or_reset(dev, monterey_ipd_cleanup, ipd);
	if (ret)
		return ret;

	parent = &ipd->soc->kobj;
	for (i = 0; i < ARRAY_SIZE(ipd_path); i++) {
		parent = kobject_create_and_add(ipd_path[i], parent);
		if (!parent)
			return -ENOMEM;
		ipd->dirs[i] = parent;
	}

	return sysfs_create_link(parent, &dev->kobj, IPD_VADC);
}

static const struct of_device_id monterey_ipd_match[] = {
	{ .compatible = "oculus,monterey-ipd" },
	{ }
};
MODULE_DEVICE_TABLE(of, monterey_ipd_match);

static struct platform_driver monterey_ipd_driver = {
	.probe = monterey_ipd_probe,
	.driver = {
		.name = "monterey-ipd",
		.of_match_table = monterey_ipd_match,
	},
};
module_platform_driver(monterey_ipd_driver);

MODULE_DESCRIPTION("Oculus Quest IPD slider compatibility");
MODULE_LICENSE("GPL");
