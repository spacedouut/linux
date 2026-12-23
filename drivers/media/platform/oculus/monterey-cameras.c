// SPDX-License-Identifier: GPL-2.0-only
/* Oculus Quest 1 tracking camera array, controlled by the SyncBoss MCU. */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/oculus-syncboss.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

#define MONTEREY_CAMERAS	4
#define MONTEREY_MCLK		24000000
#define SB_CAMERA_PROBE		40
#define SB_CAMERA_RELEASE	41
#define SB_CAMERA_MASK		70
#define SB_STATUS		125

struct monterey_cameras {
	struct device *dev;
	struct clk_bulk_data clks[MONTEREY_CAMERAS];
	struct regulator_bulk_data supplies[3];
};

static int monterey_power_on(struct monterey_cameras *cams)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(cams->supplies); i++) {
		ret = regulator_enable(cams->supplies[i].consumer);
		if (ret)
			goto disable_supplies;
	}
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(cams->clks), cams->clks);
	if (ret)
		goto disable_supplies;

	usleep_range(2000, 3000);
	return 0;

disable_supplies:
	while (--i >= 0)
		regulator_disable(cams->supplies[i].consumer);
	return ret;
}

static void monterey_power_off(struct monterey_cameras *cams)
{
	clk_bulk_disable_unprepare(ARRAY_SIZE(cams->clks), cams->clks);
	regulator_bulk_disable(ARRAY_SIZE(cams->supplies), cams->supplies);
}

static int monterey_detect(struct monterey_cameras *cams)
{
	struct device *hub = cams->dev->parent;
	__le32 status;
	u8 mask;
	int ret, release;

	ret = monterey_power_on(cams);
	if (ret)
		return ret;
	ret = oculus_syncboss_command(hub, SB_CAMERA_PROBE, NULL, 0,
				      SB_CAMERA_MASK, &mask, sizeof(mask));
	release = oculus_syncboss_command(hub, SB_CAMERA_RELEASE, NULL, 0,
					  SB_STATUS, &status, sizeof(status));
	monterey_power_off(cams);

	if (ret)
		return dev_err_probe(cams->dev, ret, "Camera discovery failed\n");
	if (release || status)
		return dev_err_probe(cams->dev, release ?: -EIO, "Camera release failed\n");
	if (mask != GENMASK(MONTEREY_CAMERAS - 1, 0))
		return dev_err_probe(cams->dev, -ENODEV, "Camera mask %#x\n", mask);
	dev_info(cams->dev, "Found four tracking cameras (mask %#x)\n", mask);
	return 0;
}

static int monterey_probe(struct platform_device *pdev)
{
	static const char * const names[] = { "mclk0", "mclk1", "mclk2", "mclk3" };
	struct device *dev = &pdev->dev;
	struct monterey_cameras *cams;
	int ret, i;

	cams = devm_kzalloc(dev, sizeof(*cams), GFP_KERNEL);
	if (!cams)
		return -ENOMEM;
	cams->dev = dev;
	cams->supplies[0].supply = "dovdd";
	cams->supplies[1].supply = "avdd";
	cams->supplies[2].supply = "dvdd";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(cams->supplies), cams->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Missing camera supplies\n");

	for (i = 0; i < ARRAY_SIZE(cams->clks); i++)
		cams->clks[i].id = names[i];
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(cams->clks), cams->clks);
	if (ret)
		return dev_err_probe(dev, ret, "Missing sensor clocks\n");
	for (i = 0; i < ARRAY_SIZE(cams->clks); i++) {
		struct clk *clk = cams->clks[i].clk;

		ret = clk_set_rate(clk, MONTEREY_MCLK);
		if (ret || clk_get_rate(clk) != MONTEREY_MCLK)
			return dev_err_probe(dev, ret ?: -EINVAL, "Cannot set MCLK%d\n", i);
	}

	platform_set_drvdata(pdev, cams);
	return monterey_detect(cams);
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
