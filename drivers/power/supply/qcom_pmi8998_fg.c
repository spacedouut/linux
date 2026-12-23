// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read the running PMI8998 fuel gauge without loading a battery profile.
 * Register layout and scaling from Qualcomm's qpnp-fg-gen3 driver.
 */

#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>
#include <linux/units.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#define FG_SUBTYPE		0x05
#define FG_SOC			0x10
#define FG_INFO			0x11
#define FG_INT_RT_STS		0x10

#define SOC_MONOTONIC		0x09
#define SOC_READY		BIT(1)
#define SOC_EN_CTL		0x46
#define SOC_ALGORITHM_EN	BIT(7)

#define INFO_TEMP_STS		0x06
#define INFO_TEMP_AVAIL		BIT(0)
#define INFO_BATT_MISSING	BIT(3)
#define INFO_TEMP		0x50
#define INFO_VOLTAGE		0xa0
#define INFO_CURRENT		0xa2

struct pmi8998_fg {
	struct regmap *map;
	u32 soc_base;
	u32 info_base;
	bool swap_vi;
};

static int pmi8998_fg_capacity(struct pmi8998_fg *fg, int *percent)
{
	unsigned int status;
	u8 soc[2];
	int i, ret;

	ret = regmap_read(fg->map, fg->soc_base + SOC_EN_CTL, &status);
	if (ret)
		return ret;
	if (!(status & SOC_ALGORITHM_EN))
		return -ENODATA;

	ret = regmap_read(fg->map, fg->soc_base + FG_INT_RT_STS, &status);
	if (ret)
		return ret;
	if (!(status & SOC_READY))
		return -ENODATA;

	/* A gauge update can race the read of the shadow register. */
	for (i = 0; i < 5; i++) {
		ret = regmap_bulk_read(fg->map, fg->soc_base + SOC_MONOTONIC,
				       soc, sizeof(soc));
		if (ret)
			return ret;
		if (soc[0] == soc[1])
			break;
	}
	if (soc[0] != soc[1])
		return -ENODATA;

	/* Reserve 0% and 100% for the two hardware endpoints. */
	if (!soc[0])
		*percent = 0;
	else if (soc[0] == 255)
		*percent = 100;
	else
		*percent = 1 + DIV_ROUND_CLOSEST((soc[0] - 1) * 98, 253);

	return 0;
}

static int pmi8998_fg_measure(struct pmi8998_fg *fg, unsigned int reg, int *value)
{
	u8 data[2];
	u16 raw;
	int ret;

	ret = regmap_bulk_read(fg->map, fg->info_base + reg, data, sizeof(data));
	if (ret)
		return ret;

	/* Only the voltage and current pairs are big-endian on revision 1. */
	if (reg == INFO_TEMP) {
		raw = get_unaligned_le16(data) & GENMASK(10, 0);
		/* One count is a quarter kelvin. The ABI uses tenths of a degree C. */
		*value = DIV_ROUND_CLOSEST(milli_kelvin_to_millicelsius(raw * 250), 100);
		return 0;
	}

	raw = fg->swap_vi ? get_unaligned_be16(data) : get_unaligned_le16(data);
	if (reg == INFO_VOLTAGE)
		*value = div_u64((u64)raw * 122070, 1000);
	else
		/* The gauge counts discharge as positive. Linux uses the opposite sign. */
		*value = div_s64(-(s64)(s16)raw * 488281, 1000);

	return 0;
}

static int pmi8998_fg_get_property(struct power_supply *psy,
				   enum power_supply_property prop,
				   union power_supply_propval *val)
{
	struct pmi8998_fg *fg = power_supply_get_drvdata(psy);
	unsigned int status;
	int ret;

	ret = regmap_read(fg->map, fg->info_base + FG_INT_RT_STS, &status);
	if (ret)
		return ret;

	if (prop == POWER_SUPPLY_PROP_PRESENT) {
		val->intval = !(status & INFO_BATT_MISSING);
		return 0;
	}
	if (status & INFO_BATT_MISSING)
		return -ENODATA;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		return pmi8998_fg_capacity(fg, &val->intval);
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return pmi8998_fg_measure(fg, INFO_VOLTAGE, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return pmi8998_fg_measure(fg, INFO_CURRENT, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		ret = regmap_read(fg->map, fg->info_base + INFO_TEMP_STS, &status);
		if (ret)
			return ret;
		if (!(status & INFO_TEMP_AVAIL))
			return -ENODATA;
		return pmi8998_fg_measure(fg, INFO_TEMP, &val->intval);
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pmi8998_fg_properties[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static const struct power_supply_desc pmi8998_fg_desc = {
	.name = "pmi8998-bms",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = pmi8998_fg_properties,
	.num_properties = ARRAY_SIZE(pmi8998_fg_properties),
	.get_property = pmi8998_fg_get_property,
};

static int pmi8998_fg_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct power_supply *psy = thermal_zone_device_priv(tz);
	union power_supply_propval val;
	int ret;

	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP, &val);
	if (ret)
		return ret;

	/* Power supplies report tenths of a degree, thermal uses millidegrees. */
	*temp = val.intval * 100;
	return 0;
}

static const struct thermal_zone_device_ops pmi8998_fg_thermal_ops = {
	.get_temp = pmi8998_fg_get_temp,
};

static int pmi8998_fg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config config = { .fwnode = dev_fwnode(dev) };
	const struct power_supply_desc *desc = &pmi8998_fg_desc;
	struct thermal_zone_device *tz;
	const struct qcom_spmi_pmic *pmic;
	struct power_supply *psy;
	struct pmi8998_fg *fg;
	unsigned int subtype;
	u32 bases[2];
	int ret;

	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return PTR_ERR(pmic);
	if (pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2)
		return -ENODEV;

	fg = devm_kzalloc(dev, sizeof(*fg), GFP_KERNEL);
	if (!fg)
		return -ENOMEM;

	fg->map = dev_get_regmap(dev->parent, NULL);
	if (!fg->map)
		return -ENODEV;

	ret = device_property_read_u32_array(dev, "reg", bases, ARRAY_SIZE(bases));
	if (ret)
		return dev_err_probe(dev, ret, "Missing gauge registers\n");

	fg->soc_base = bases[0];
	fg->info_base = bases[1];
	fg->swap_vi = pmic->major < 2;

	ret = regmap_read(fg->map, fg->soc_base + FG_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != FG_SOC)
		return dev_err_probe(dev, -ENODEV, "Unexpected charge gauge block\n");

	ret = regmap_read(fg->map, fg->info_base + FG_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != FG_INFO)
		return dev_err_probe(dev, -ENODEV, "Unexpected battery info block\n");

	/* Avoid creating a second, tripless zone for the same sensor. */
	if (IS_ENABLED(CONFIG_THERMAL_OF) &&
	    device_property_present(dev, "#thermal-sensor-cells")) {
		struct power_supply_desc *copy;

		copy = devm_kmemdup(dev, desc, sizeof(*desc), GFP_KERNEL);
		if (!copy)
			return -ENOMEM;
		copy->no_thermal = true;
		desc = copy;
	}

	config.drv_data = fg;
	psy = devm_power_supply_register(dev, desc, &config);
	if (IS_ERR(psy) || !desc->no_thermal)
		return PTR_ERR_OR_ZERO(psy);

	tz = devm_thermal_of_zone_register(dev, 0, psy, &pmi8998_fg_thermal_ops);
	return PTR_ERR_OR_ZERO(tz);
}

static const struct of_device_id pmi8998_fg_match[] = {
	{ .compatible = "qcom,pmi8998-fg" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmi8998_fg_match);

static struct platform_driver pmi8998_fg_driver = {
	.probe = pmi8998_fg_probe,
	.driver = {
		.name = "qcom-pmi8998-fg",
		.of_match_table = pmi8998_fg_match,
	},
};
module_platform_driver(pmi8998_fg_driver);

MODULE_DESCRIPTION("Qualcomm PMI8998 read-only battery fuel gauge");
MODULE_LICENSE("GPL");
