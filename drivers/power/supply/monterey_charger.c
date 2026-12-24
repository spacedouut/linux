// SPDX-License-Identifier: GPL-2.0-only
/*
 * Oculus Quest 1 PMI8998 charger.
 * Register layout and units from the Oculus 4.4 tree's Qualcomm
 * smb-reg.h, smb-lib.c and qpnp-smb2.c.
 */

#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#include "monterey_charge.h"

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

/* These offsets and encodings are from smb-reg.h and qpnp-smb2.c. */
#define ENABLE_CHARGE		BIT(0)
#define CHG_PIN_CONTROL		GENMASK(7, 6)
#define JEITA_HARD_LIMIT	BIT(4)
#define USB_HVDCP_NEGOTIATE	(BIT(6) | BIT(5))
#define USB_PLUGIN		BIT(4)
#define USB_OV_UV		(BIT(3) | BIT(2))
#define USB_AICL_ENABLE		BIT(2)
#define USB_PATH_VALID		(BIT(4) | BIT(0))
#define USB_SUSPENDED		BIT(6)
#define CHG_ERRORS		(GENMASK(6, 4) | GENMASK(1, 0))
#define BATIF_ERRORS		(GENMASK(5, 4) | BIT(2) | BIT(1))
#define DIE_UNSAFE		(BIT(5) | BIT(4) | BIT(3) | BIT(0))
#define WD_PET			0x1643
#define WD_BITE_INHIBIT		BIT(7)
#define WD_BARK_BITE_MASK	GENMASK(3, 0)
#define WD_BARK_16_BITE_8	0x03
#define WD_ENABLE_ON_PLUGIN	BIT(1)
#define WD_AFP			BIT(7)

/* Disabled by default even on the dedicated test board. */
static bool manage;
module_param(manage, bool, 0444);
MODULE_PARM_DESC(manage, "Take over the PMI8998 charger instead of monitoring it");

struct monterey_charger {
	struct device *dev;
	struct mutex lock; /* Serialize limit changes with charger updates. */
	int level;
	bool armed;
	bool registered;
	bool failed;
	int pack;
	unsigned int max_fcc;
	unsigned int max_fv;
	struct power_supply *psy;
	struct delayed_work work;
	struct monterey_charge_state state;
	bool at_limit;
	int last_result;
	int last_status;
	struct regmap *map;
	struct power_supply *gauge;
	struct iio_channel *id;
};

static int monterey_update(struct monterey_charger *chg, u16 reg,
			   unsigned int mask, unsigned int val)
{
	unsigned int raw;
	int ret;

	ret = regmap_update_bits(chg->map, reg, mask, val);
	if (ret)
		return ret;
	ret = regmap_read(chg->map, reg, &raw);
	if (ret)
		return ret;
	return (raw & mask) == val ? 0 : -EIO;
}

static int monterey_inhibit(struct monterey_charger *chg)
{
	int ret;

	ret = monterey_update(chg, CHG_CMD, ENABLE_CHARGE, 0);
	if (ret)
		dev_err_ratelimited(chg->dev, "Cannot verify charge inhibit: %d\n", ret);
	return ret;
}

static int gauge_read(struct monterey_charger *chg,
		      enum power_supply_property prop, int *out)
{
	union power_supply_propval val;
	int ret;

	ret = power_supply_get_property(chg->gauge, prop, &val);
	if (!ret)
		*out = val.intval;
	return ret;
}

/* The boot firmware on PVT hands us pin control. Switch to software
 * control with the enable command already clear, as in smb2_init_hw().
 * Preserve the fuel gauge's potentially tighter hardware thermal limits.
 */
static int monterey_take_control(struct monterey_charger *chg)
{
	int ret;

	ret = monterey_inhibit(chg);
	if (ret)
		return ret;
	ret = monterey_update(chg, CHG_CFG2, CHG_PIN_CONTROL, 0);
	if (ret)
		return ret;

	return 0;
}

static int monterey_arm(struct monterey_charger *chg)
{
	int ret;

	/* Keep source detection and AICL. Do not request a higher USB voltage. */
	ret = monterey_update(chg, USB_OPTIONS, USB_HVDCP_NEGOTIATE, 0);
	if (ret)
		return ret;

	/* A stalled worker must stop charging even if Linux is unresponsive. */
	ret = monterey_update(chg, WD_TIMEOUT, WD_BITE_INHIBIT | WD_BARK_BITE_MASK,
			      WD_BITE_INHIBIT | WD_BARK_16_BITE_8);
	if (ret)
		return ret;
	return monterey_update(chg, WD_CFG, WD_AFP | WD_ENABLE_ON_PLUGIN,
			       WD_ENABLE_ON_PLUGIN);
}

static int monterey_inputs(struct monterey_charger *chg,
			    struct monterey_limits *limits)
{
	static const struct {
		u16 reg;
		u8 mask;
		u8 required;
	} checks[] = {
		{ CHG_CFG2, CHG_PIN_CONTROL, 0 },
		{ CHG_JEITA, JEITA_HARD_LIMIT, JEITA_HARD_LIMIT },
		{ CHG_FAULTS, CHG_ERRORS, 0 },
		{ CHG_TEMP, BIT(3) | BIT(2), 0 },
		{ BATIF_STATUS, BATIF_ERRORS, 0 },
		{ USB_STATUS, USB_PLUGIN | USB_OV_UV, USB_PLUGIN },
		{ USB_OPTIONS, USB_HVDCP_NEGOTIATE, 0 },
		{ USB_AICL, USB_AICL_ENABLE, USB_AICL_ENABLE },
		{ POWER_PATH, USB_PATH_VALID | USB_SUSPENDED, USB_PATH_VALID },
		{ DIE_TEMP, DIE_UNSAFE, 0 },
		{ WD_TIMEOUT, WD_BITE_INHIBIT | WD_BARK_BITE_MASK,
		  WD_BITE_INHIBIT | WD_BARK_16_BITE_8 },
		{ WD_CFG, WD_AFP | WD_ENABLE_ON_PLUGIN, WD_ENABLE_ON_PLUGIN },
	};
	int present, temp, voltage, ohms, ret, i;
	unsigned int raw;

	for (i = 0; i < ARRAY_SIZE(checks); i++) {
		ret = regmap_read(chg->map, checks[i].reg, &raw);
		if (ret)
			return ret;
		if ((raw & checks[i].mask) != checks[i].required)
			return -EAGAIN;
	}

	ret = regmap_read(chg->map, ICL_STATUS, &raw);
	if (ret)
		return ret;
	if (!raw || raw * CURRENT_STEP_UA > 3000000)
		return -ERANGE;

	ret = gauge_read(chg, POWER_SUPPLY_PROP_PRESENT, &present);
	if (ret || !present)
		return ret ?: -ENODEV;
	if (!chg->armed) {
		ret = iio_read_channel_processed(chg->id, &ohms);
		if (ret < 0)
			return ret;
		if (monterey_fg_profile_from_resistance_ohms(ohms) != chg->pack)
			return -ENODEV;
	}
	ret = gauge_read(chg, POWER_SUPPLY_PROP_TEMP, &temp);
	if (ret)
		return ret;
	ret = gauge_read(chg, POWER_SUPPLY_PROP_VOLTAGE_NOW, &voltage);
	if (ret)
		return ret;

	/* FG temperature thresholds use half-degree steps from -30 C. */
	ret = regmap_read(chg->map, FG_COLD, &raw);
	if (ret)
		return ret;
	if (raw < 62 || temp <= (int)raw * 5 - 300)
		return -ERANGE;
	ret = regmap_read(chg->map, FG_HOT, &raw);
	if (ret)
		return ret;
	if (raw > 160 || temp >= (int)raw * 5 - 300)
		return -ERANGE;

	/* Profile 1 is the tighter envelope. FG cycle SRAM is not available. */
	ret = monterey_charge_limits(&chg->state, 1, -1, temp, voltage, limits);
	if (ret)
		return ret;

	/* Use the actual rounded-down SMB2 setting. The original 4250 mV
	 * recharge point is 50 mV below the 4300 mV board maximum.
	 */
	limits->fcc_ua = monterey_thermal_limit(chg->level, limits->fcc_ua);
	limits->fcc_ua = min_t(int, limits->fcc_ua, chg->max_fcc);
	limits->fv_uv = min_t(int, limits->fv_uv, chg->max_fv);
	if (!limits->fcc_ua || limits->fv_uv < 3600000)
		return -ERANGE;
	limits->fv_uv -= (limits->fv_uv - FV_MIN_UV) % FV_STEP_UV;
	if (voltage >= limits->fv_uv)
		chg->at_limit = true;
	else if (voltage <= limits->fv_uv - 50000)
		chg->at_limit = false;
	return chg->at_limit ? -EAGAIN : 0;
}

/* Work and IRQs funnel through one delayed work item. Never override the
 * USB source's negotiated current, even when the battery permits more.
 */
static int monterey_charge(struct monterey_charger *chg)
{
	struct monterey_limits limits;
	unsigned int fcc, fv, cmd;
	int ret;

	if (chg->level == MONTEREY_CHARGE_STOP || chg->failed)
		return -EAGAIN;
	if (!chg->armed) {
		ret = monterey_arm(chg);
		if (ret)
			return ret;
	}
	ret = monterey_inputs(chg, &limits);
	if (ret)
		return ret;

	ret = regmap_read(chg->map, CHG_CMD, &cmd);
	if (ret)
		return ret;
	ret = regmap_read(chg->map, CHG_FCC, &fcc);
	if (ret)
		return ret;
	ret = regmap_read(chg->map, CHG_FV, &fv);
	if (ret)
		return ret;
	if (fcc != limits.fcc_ua / CURRENT_STEP_UA ||
	    fv != (limits.fv_uv - FV_MIN_UV) / FV_STEP_UV) {
		ret = monterey_inhibit(chg);
		if (ret)
			return ret;
		ret = monterey_update(chg, CHG_FCC, 0xff, limits.fcc_ua / CURRENT_STEP_UA);
		if (ret)
			return ret;
		ret = monterey_update(chg, CHG_FV, 0xff, (limits.fv_uv - FV_MIN_UV) / FV_STEP_UV);
		if (ret)
			return ret;
		cmd = 0;
	}

	ret = regmap_write(chg->map, WD_PET, BIT(0));
	if (ret)
		return ret;
	if (!(cmd & ENABLE_CHARGE)) {
		ret = monterey_update(chg, CHG_CMD, ENABLE_CHARGE, ENABLE_CHARGE);
		if (ret)
			return ret;
	}
	chg->armed = true;
	return 0;
}

static void monterey_work(struct work_struct *work)
{
	struct monterey_charger *chg = container_of(to_delayed_work(work),
						   struct monterey_charger, work);
	unsigned int status;
	int ret;

	if (manage) {
		mutex_lock(&chg->lock);
		ret = monterey_charge(chg);
		if (ret) {
			chg->armed = false;
			if (monterey_inhibit(chg) ||
			    (ret != -EAGAIN && ret != -ERANGE && ret != -ENODATA))
				chg->failed = true;
		}
		if (chg->last_result != ret) {
			dev_info(chg->dev, "charging %s (%d)\n", ret ? "paused" : "enabled", ret);
			chg->last_result = ret;
			power_supply_changed(chg->psy);
		}
		mutex_unlock(&chg->lock);
	}

	if (!regmap_read(chg->map, CHG_STATUS, &status) && chg->last_status != status) {
		chg->last_status = status;
		power_supply_changed(chg->psy);
	}
	schedule_delayed_work(&chg->work, msecs_to_jiffies(5000));
}

static irqreturn_t monterey_irq(int irq, void *arg)
{
	struct monterey_charger *chg = arg;

	mod_delayed_work(system_wq, &chg->work, 0);
	return IRQ_HANDLED;
}

static int monterey_resume(struct device *dev);

static int monterey_suspend(struct device *dev)
{
	struct monterey_charger *chg = dev_get_drvdata(dev);
	int ret;

	disable_delayed_work_sync(&chg->work);
	if (!manage)
		return 0;
	mutex_lock(&chg->lock);
	chg->armed = false;
	ret = monterey_inhibit(chg);
	mutex_unlock(&chg->lock);
	if (ret)
		monterey_resume(dev);
	return ret;
}

static int monterey_resume(struct device *dev)
{
	struct monterey_charger *chg = dev_get_drvdata(dev);

	enable_delayed_work(&chg->work);
	schedule_delayed_work(&chg->work, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(monterey_pm, monterey_suspend, monterey_resume);

static void monterey_shutdown(struct platform_device *pdev)
{
	struct monterey_charger *chg = platform_get_drvdata(pdev);

	disable_delayed_work_sync(&chg->work);
	mutex_lock(&chg->lock);
	chg->registered = false;
	if (manage)
		monterey_inhibit(chg);
	mutex_unlock(&chg->lock);
}


static int monterey_get_property(struct power_supply *psy,
				 enum power_supply_property prop,
				 union power_supply_propval *val)
{
	struct monterey_charger *chg = power_supply_get_drvdata(psy);
	unsigned int raw;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		val->intval = READ_ONCE(chg->level);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX:
		val->intval = MONTEREY_CHARGE_STOP;
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(chg->map, POWER_PATH, &raw);
		if (!ret)
			val->intval = (raw & (USB_SUSPENDED | USB_PATH_VALID)) == USB_PATH_VALID;
		return ret;
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(chg->map, POWER_PATH, &raw);
		if (ret)
			return ret;
		if ((raw & (USB_SUSPENDED | USB_PATH_VALID)) != USB_PATH_VALID) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			return 0;
		}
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

static int monterey_writable(struct power_supply *psy, enum power_supply_property prop)
{
	return manage && prop == POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT;
}

static int monterey_set_property(struct power_supply *psy, enum power_supply_property prop,
				  const union power_supply_propval *val)
{
	struct monterey_charger *chg = power_supply_get_drvdata(psy);
	int ret;

	if (!monterey_writable(psy, prop) || val->intval < 0 ||
	    val->intval > MONTEREY_CHARGE_STOP)
		return -EINVAL;

	guard(mutex)(&chg->lock);
	if (!chg->registered || chg->failed)
		return -EIO;
	ret = monterey_inhibit(chg);
	if (ret) {
		chg->failed = true;
		return ret;
	}
	chg->armed = false;
	WRITE_ONCE(chg->level, val->intval);
	mod_delayed_work(system_wq, &chg->work, 0);
	return 0;
}

static const enum power_supply_property monterey_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX,
};

static const struct power_supply_desc monterey_desc = {
	.name = "monterey-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = monterey_props,
	.num_properties = ARRAY_SIZE(monterey_props) - 2,
	.get_property = monterey_get_property,
};

static int monterey_probe(struct platform_device *pdev)
{
	static const char * const irqs[] = {
		"usb-plugin", "bat-ov", "wdog-bark", "usbin-icl-change",
	};
	static const u16 registers[] = {
		CHG_STATUS, CHG_FAULTS, CHG_TEMP, CHG_CMD, CHG_CFG2, CHG_FCC,
		CHG_FV, CHG_JEITA, BATIF_STATUS, USB_STATUS, USB_OPTIONS,
		USB_AICL, DIE_TEMP, ICL_STATUS, POWER_PATH, WD_CFG, WD_TIMEOUT,
		FG_COLD, FG_HOT,
	};
	struct device *dev = &pdev->dev;
	struct power_supply_desc *desc;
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
	chg->dev = dev;
	mutex_init(&chg->lock);
	chg->level = MONTEREY_CHARGE_STOP;
	chg->last_result = -1;
	chg->last_status = -1;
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
		dev_dbg(dev, "handoff %04x=%02x\n", registers[i], raw);
	}
	ret = iio_read_channel_processed(chg->id, &ohms);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Cannot read battery ID\n");
	ret = monterey_fg_profile_from_resistance_ohms(ohms);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Unrecognized battery ID: %d ohms\n", ohms);

	chg->pack = ret;
	desc = devm_kmemdup(dev, &monterey_desc, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;
	if (manage) {
		desc->num_properties = ARRAY_SIZE(monterey_props);
		desc->set_property = monterey_set_property;
		desc->property_is_writeable = monterey_writable;
		ret = regmap_read(chg->map, CHG_FCC, &raw);
		if (ret)
			return ret;
		chg->max_fcc = raw * CURRENT_STEP_UA;
		ret = regmap_read(chg->map, CHG_FV, &raw);
		if (ret)
			return ret;
		chg->max_fv = FV_MIN_UV + raw * FV_STEP_UV;
	}
	dev_info(dev, "battery ID %d ohms, %s\n", ohms,
		 manage ? "managed charging" : "monitoring only");
	cfg.drv_data = chg;
	chg->psy = devm_power_supply_register(dev, desc, &cfg);
	if (IS_ERR(chg->psy))
		return PTR_ERR(chg->psy);

	platform_set_drvdata(pdev, chg);
	INIT_DELAYED_WORK(&chg->work, monterey_work);
	disable_delayed_work(&chg->work);
	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		int irq = platform_get_irq_byname(pdev, irqs[i]);

		if (irq < 0)
			return irq;
		ret = devm_request_threaded_irq(dev, irq, NULL, monterey_irq,
						IRQF_ONESHOT, irqs[i], chg);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot request %s\n", irqs[i]);
	}

	if (manage) {
		ret = monterey_take_control(chg);
		if (ret)
			return dev_err_probe(dev, ret, "Cannot verify charger setup\n");
	}
	mutex_lock(&chg->lock);
	chg->registered = true;
	mutex_unlock(&chg->lock);
	return monterey_resume(dev);
}

static const struct of_device_id monterey_match[] = {
	{ .compatible = "oculus,monterey-charger" },
	{}
};
MODULE_DEVICE_TABLE(of, monterey_match);

static struct platform_driver monterey_driver = {
	.probe = monterey_probe,
	.remove = monterey_shutdown,
	.shutdown = monterey_shutdown,
	.driver = {
		.name = "monterey-charger",
		.of_match_table = monterey_match,
		.pm = pm_sleep_ptr(&monterey_pm),
	},
};
module_platform_driver(monterey_driver);

MODULE_DESCRIPTION("Oculus Quest 1 PMI8998 USB charger");
MODULE_LICENSE("GPL");
