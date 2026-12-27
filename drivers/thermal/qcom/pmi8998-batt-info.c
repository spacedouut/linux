// SPDX-License-Identifier: GPL-2.0-only
/* Read-only pack thermometry from the firmware-configured Gen3 gauge. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#define BATT_SOC_BASE		0x4000
#define BATT_SOC_SUBTYPE	(BATT_SOC_BASE + 0x05)
#define BATT_SOC_MONOTONIC	(BATT_SOC_BASE + 0x09)
#define BATT_SOC_EN_CTL		(BATT_SOC_BASE + 0x46)
#define FG_ALGORITHM_EN		BIT(7)
#define BATT_SOC_RESTART	(BATT_SOC_BASE + 0x48)
#define RESTART_GO		BIT(0)

#define BATT_INFO_BASE		0x4100
#define BATT_INFO_SUBTYPE	(BATT_INFO_BASE + 0x05)
#define BATT_INFO_TEMP_STS	(BATT_INFO_BASE + 0x06)
#define BATT_TEMP_AVAIL		BIT(0)
#define BATT_INFO_SYS_BATT	(BATT_INFO_BASE + 0x07)
#define BATT_MISSING_HW		BIT(2)
#define BATT_INFO_INT_RT_STS	(BATT_INFO_BASE + 0x10)
#define BATT_MISSING		BIT(3)
#define BATT_INFO_TEMP		(BATT_INFO_BASE + 0x50)

static int pmi8998_read_temp(struct regmap *map, int *temp)
{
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

static int pmi8998_pack_temp(struct thermal_zone_device *tz, int *temp)
{
	return pmi8998_read_temp(thermal_zone_device_priv(tz), temp);
}

static const struct thermal_zone_device_ops pmi8998_pack_ops = {
	.get_temp = pmi8998_pack_temp,
};

#if IS_ENABLED(CONFIG_QCOM_PMI8998_BATT_DIAGNOSTICS)
static int pmi8998_read_capacity(struct regmap *map, int *capacity)
{
	unsigned int status;
	int ret, i;
	u8 soc[2];

	ret = regmap_read(map, BATT_INFO_SYS_BATT, &status);
	if (ret)
		return ret;
	if (status & BATT_MISSING_HW)
		return -ENODATA;

	ret = regmap_read(map, BATT_SOC_EN_CTL, &status);
	if (ret)
		return ret;
	if (!(status & FG_ALGORITHM_EN))
		return -ENODATA;

	ret = regmap_read(map, BATT_SOC_RESTART, &status);
	if (ret)
		return ret;
	if (status & RESTART_GO)
		return -ENODATA;

	/* Read the monotonic value and its shadow in the same transaction. */
	for (i = 0; i < 5; i++) {
		ret = regmap_bulk_read(map, BATT_SOC_MONOTONIC, soc, sizeof(soc));
		if (ret)
			return ret;
		if (soc[0] == soc[1])
			break;
	}
	if (soc[0] != soc[1])
		return -ENODATA;

	/* Reserve 0% and 100% for the actual endpoints of the gauge. */
	if (!soc[0])
		*capacity = 0;
	else if (soc[0] == 255)
		*capacity = 100;
	else
		*capacity = 1 + DIV_ROUND_CLOSEST((soc[0] - 1) * 98, 253);

	return 0;
}

static int pmi8998_pack_property(struct power_supply *psy,
				 enum power_supply_property prop,
				 union power_supply_propval *val)
{
	struct regmap *map = power_supply_get_drvdata(psy);
	unsigned int status;
	int ret, temp;

	ret = regmap_read(map, BATT_INFO_INT_RT_STS, &status);
	if (ret)
		return ret;
	if (status & BATT_MISSING)
		return -ENODATA;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		return pmi8998_read_capacity(map, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		ret = pmi8998_read_temp(map, &temp);
		if (ret)
			return ret == -EAGAIN ? -ENODATA : ret;
		val->intval = DIV_ROUND_CLOSEST(temp, 100);
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pmi8998_pack_props[] = {
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc pmi8998_pack_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pmi8998_pack_props,
	.num_properties = ARRAY_SIZE(pmi8998_pack_props),
	.get_property = pmi8998_pack_property,
	.no_thermal = true,
};

static int pmi8998_register_pack(struct device *dev, struct regmap *map)
{
	struct power_supply_config cfg = {
		.drv_data = map,
		.no_wakeup_source = true,
	};
	struct power_supply *psy;
	unsigned int subtype;
	int ret;

	ret = regmap_read(map, BATT_SOC_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != 0x10)
		return -ENODEV;

	psy = devm_power_supply_register(dev, &pmi8998_pack_desc, &cfg);
	return PTR_ERR_OR_ZERO(psy);
}
#endif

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
	if (IS_ERR(tz))
		return PTR_ERR(tz);

#if IS_ENABLED(CONFIG_QCOM_PMI8998_BATT_DIAGNOSTICS)
	/* Optional telemetry must never take down the cooling sensor. */
	ret = pmi8998_register_pack(dev, map);
	if (ret)
		dev_warn(dev, "battery diagnostics unavailable: %d\n", ret);
#endif
	return 0;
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
