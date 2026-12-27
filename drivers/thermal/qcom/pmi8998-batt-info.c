// SPDX-License-Identifier: GPL-2.0-only
/* Read-only pack thermometry from the firmware-configured Gen3 gauge. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#define BATT_INFO_BASE		0x4100
#define BATT_INFO_SUBTYPE	(BATT_INFO_BASE + 0x05)
#define BATT_INFO_TEMP_STS	(BATT_INFO_BASE + 0x06)
#define BATT_TEMP_AVAIL		BIT(0)
#define BATT_INFO_SYS_BATT	(BATT_INFO_BASE + 0x07)
#define BATT_MISSING_HW		BIT(2)
#define BATT_INFO_TEMP		(BATT_INFO_BASE + 0x50)

static int pmi8998_pack_temp(struct thermal_zone_device *tz, int *temp)
{
	struct regmap *map = thermal_zone_device_priv(tz);
	u8 status[2], sample[2];
	int ret, raw;

	ret = regmap_bulk_read(map, BATT_INFO_TEMP_STS, status, sizeof(status));
	if (ret)
		return ret;
	if (status[1] & BATT_MISSING_HW)
		return -ENODATA;
	if (!(status[0] & BATT_TEMP_AVAIL))
		return -EAGAIN;

	ret = regmap_bulk_read(map, BATT_INFO_TEMP, sample, sizeof(sample));
	if (ret)
		return ret;

	/* Quarter kelvins, with the same 273 K zero as the vendor gauge. */
	raw = get_unaligned_le16(sample) & GENMASK(10, 0);
	*temp = (raw - 273 * 4) * 250;
	if (*temp < -40000 || *temp > 125000)
		return -ENODATA;

	return 0;
}

static const struct thermal_zone_device_ops pmi8998_pack_ops = {
	.get_temp = pmi8998_pack_temp,
};

static int pmi8998_pack_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	struct thermal_zone_device *tz;
	struct regmap *map;
	u32 base, subtype;
	int ret;

	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return PTR_ERR(pmic);
	if (pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2)
		return -ENODEV;

	if (of_property_read_u32(dev->of_node, "reg", &base) || base != BATT_INFO_BASE)
		return -EINVAL;

	map = dev_get_regmap(dev->parent, NULL);
	if (!map)
		return -ENODEV;
	ret = regmap_read(map, BATT_INFO_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != 0x11)
		return -ENODEV;

	tz = devm_thermal_of_zone_register(dev, 0, map, &pmi8998_pack_ops);
	return PTR_ERR_OR_ZERO(tz);
}

static const struct of_device_id pmi8998_pack_match[] = {
	{ .compatible = "qcom,pmi8998-batt-info" },
	{}
};
MODULE_DEVICE_TABLE(of, pmi8998_pack_match);

static struct platform_driver pmi8998_pack_driver = {
	.probe = pmi8998_pack_probe,
	.driver = {
		.name = "pmi8998-batt-info",
		.of_match_table = pmi8998_pack_match,
	},
};
module_platform_driver(pmi8998_pack_driver);

MODULE_DESCRIPTION("PMI8998 battery pack temperature");
MODULE_LICENSE("GPL");
