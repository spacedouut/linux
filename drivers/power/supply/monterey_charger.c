// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oculus Quest 1 PMI8998 charger.
 * Register layout and units from the Oculus 4.4 tree's Qualcomm
 * smb-reg.h, smb-lib.c and qpnp-smb2.c.
 */

#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#define CHG_STATUS		0x1006
#define CHG_FAULTS		0x1007
#define CHG_TEMP		0x100d
#define CHG_CMD			0x1042
#define CHG_CFG2		0x1051
#define CHG_FCC			0x1061
#define CHG_FV			0x1070
#define CHG_JEITA		0x1090
#define BATIF_STATUS		0x1210
#define USB_STATUS		0x1310
#define USB_OPTIONS		0x1362
#define USB_AICL		0x1380
#define DIE_TEMP		0x1606
#define ICL_STATUS		0x1607
#define POWER_PATH		0x160b
#define WD_CFG			0x1651
#define WD_TIMEOUT		0x1653
#define FG_COLD			0x4162
#define FG_HOT			0x4165

#define CURRENT_STEP_UA		25000
#define FV_MIN_UV		3487500
#define FV_STEP_UV		7500

struct monterey_charger {
	struct regmap *map;
	struct power_supply *gauge;
	struct iio_channel *id;
};

static int monterey_get_property(struct power_supply *psy,
				 enum power_supply_property prop,
				 union power_supply_propval *val)
{
	struct monterey_charger *chg = power_supply_get_drvdata(psy);
	unsigned int raw;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(chg->map, POWER_PATH, &raw);
		if (!ret)
			val->intval = (raw & (BIT(6) | BIT(4) | BIT(0))) == (BIT(4) | BIT(0));
		return ret;
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(chg->map, CHG_STATUS, &raw);
		if (ret)
			return ret;
		raw &= GENMASK(2, 0);
		if (raw < 5)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (raw == 5)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = regmap_read(chg->map, prop == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT ?
				  ICL_STATUS : CHG_FCC, &raw);
		if (!ret)
			val->intval = raw * CURRENT_STEP_UA;
		return ret;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = regmap_read(chg->map, CHG_FV, &raw);
		if (!ret)
			val->intval = FV_MIN_UV + raw * FV_STEP_UV;
		return ret;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property monterey_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
};

static const struct power_supply_desc monterey_desc = {
	.name = "monterey-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = monterey_props,
	.num_properties = ARRAY_SIZE(monterey_props),
	.get_property = monterey_get_property,
};

static int monterey_probe(struct platform_device *pdev)
{
	static const u16 registers[] = {
		CHG_STATUS, CHG_FAULTS, CHG_TEMP, CHG_CMD, CHG_CFG2, CHG_FCC,
		CHG_FV, CHG_JEITA, BATIF_STATUS, USB_STATUS, USB_OPTIONS,
		USB_AICL, DIE_TEMP, ICL_STATUS, POWER_PATH, WD_CFG, WD_TIMEOUT,
		FG_COLD, FG_HOT,
	};
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = { .fwnode = dev_fwnode(dev) };
	const struct qcom_spmi_pmic *pmic;
	struct monterey_charger *chg;
	unsigned int raw;
	int i, ret, ohms;
	u32 base;

	pmic = qcom_pmic_get(dev);
	if (IS_ERR(pmic))
		return PTR_ERR(pmic);
	if (pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2 ||
	    device_property_read_u32(dev, "reg", &base) || base != 0x1000)
		return -ENODEV;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;
	chg->map = dev_get_regmap(dev->parent, NULL);
	if (!chg->map)
		return -ENODEV;
	chg->gauge = devm_power_supply_get_by_reference(dev, "monitored-battery");
	if (IS_ERR_OR_NULL(chg->gauge))
		return dev_err_probe(dev, chg->gauge ? PTR_ERR(chg->gauge) : -EPROBE_DEFER,
				     "No fuel gauge\n");
	chg->id = devm_iio_channel_get(dev, "batt-id");
	if (IS_ERR(chg->id))
		return dev_err_probe(dev, PTR_ERR(chg->id), "No battery ID ADC\n");

	for (i = 0; i < ARRAY_SIZE(registers); i++) {
		ret = regmap_read(chg->map, registers[i], &raw);
		if (ret)
			return ret;
		dev_info(dev, "handoff %04x=%02x\n", registers[i], raw);
	}
	ret = iio_read_channel_processed(chg->id, &ohms);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Cannot read battery ID\n");
	dev_info(dev, "battery ID %d ohms, monitoring only\n", ohms);

	cfg.drv_data = chg;
	return PTR_ERR_OR_ZERO(devm_power_supply_register(dev, &monterey_desc, &cfg));
}

static const struct of_device_id monterey_match[] = {
	{ .compatible = "oculus,monterey-charger" },
	{}
};
MODULE_DEVICE_TABLE(of, monterey_match);

static struct platform_driver monterey_driver = {
	.probe = monterey_probe,
	.driver = {
		.name = "monterey-charger",
		.of_match_table = monterey_match,
	},
};
module_platform_driver(monterey_driver);

MODULE_DESCRIPTION("Oculus Quest 1 PMI8998 USB charger");
MODULE_LICENSE("GPL");
