// SPDX-License-Identifier: GPL-2.0-only
/* Read-only pack thermometry from the firmware-configured Gen3 gauge. */
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/devm-helpers.h>
#include <linux/seq_file.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power/monterey.h>
#include <linux/power/pmi8998-report.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <soc/qcom/qcom-spmi-pmic.h>
#include "pmi8998-usbin.h"

#include "monterey-charge.h"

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

#define BATT_INFO_VBATT		(BATT_INFO_BASE + 0xa0)
#define BATT_INFO_IBATT		(BATT_INFO_BASE + 0xa2)

static int pmi8998_read_temp(struct regmap *map, int *temp)
{
	unsigned int rt;
	u8 status[2], sample[2];
	int ret, raw;

	ret = regmap_read(map, BATT_INFO_INT_RT_STS, &rt);
	if (ret)
		return ret;
	if (rt & BATT_MISSING)
		return -ENODATA;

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
/* Gen3 rounds to whole kelvin before the battery ABI conversion. */
static int pmi8998_decic(int mc)
{
	return (DIV_ROUND_CLOSEST(mc + 273000, 1000) - 273) * 10;
}

static int pmi8998_gauge_ready(struct regmap *map)
{
	unsigned int status;
	int ret;

	ret = regmap_read(map, BATT_SOC_EN_CTL, &status);
	if (ret)
		return ret;
	if (!(status & FG_ALGORITHM_EN))
		return -ENODATA;

	ret = regmap_read(map, BATT_SOC_RESTART, &status);
	if (ret)
		return ret;
	return status & RESTART_GO ? -ENODATA : 0;
}

static int pmi8998_read_capacity(struct regmap *map, int *capacity)
{
	int ret, i;
	u8 soc[2];

	ret = pmi8998_gauge_ready(map);
	if (ret)
		return ret;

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

	/* Firmware may have started a restart during the shadow retries. */
	ret = pmi8998_gauge_ready(map);
	if (ret)
		return ret;

	/* Reserve 0% and 100% for the actual endpoints of the gauge. */
	if (!soc[0])
		*capacity = 0;
	else if (soc[0] == 255)
		*capacity = 100;
	else
		*capacity = 1 + DIV_ROUND_CLOSEST((soc[0] - 1) * 98, 253);

	return 0;
}

/* SMB2 shares the gauge's SPMI slave. Never start the charger or RRADC. */
#define SMB2_STATUS1		0x1006
#define SMB2_STATE		GENMASK(2, 0)
#define SMB2_TRICKLE		0
#define SMB2_PRECHARGE		1
#define SMB2_FAST		2
#define SMB2_FULLON		3
#define SMB2_TERMINATE		5
#define SMB2_INHIBIT		6
#define SMB2_DISABLED		7
#define SMB2_STATUS2		0x1007
#define SMB2_SAFETY_EXPIRED	BIT(6)
#define SMB2_BATT_OV		BIT(5)
#define SMB2_TERM_MISSING	BIT(4)
#define SMB2_WARM		BIT(3)
#define SMB2_COOL		BIT(2)
#define SMB2_TOO_HOT		BIT(1)
#define SMB2_TOO_COLD		BIT(0)
#define SMB2_STATUS7		0x100d
#define SMB2_CHARGE_ENABLES	GENMASK(7, 4)
#define SMB2_QNOVO_CMD		0x1044
#define SMB2_QNOVO_ENABLE	BIT(0)
#define SMB2_FCC_CFG		0x1061
#define SMB2_FV_CFG		0x1070
#define SMB2_USB_RT_STS		0x1310
#define SMB2_DC_RT_STS		0x1410
#define SMB2_PLUGIN		BIT(4)
#define SMB2_ICL_STATUS		0x1607
#define SMB2_POWER_PATH		0x160b
#define SMB2_USE_USB		BIT(4)
#define SMB2_USE_DC		BIT(3)
#define SMB2_VALID		BIT(0)

struct pmi8998_pack {
	struct pmi8998_report *report;
	const struct monterey_gauge_provider *provider;
	struct regmap *map;
	bool v1;
	struct power_supply *battery;
	struct power_supply *usb;
	struct power_supply *dc;
	struct delayed_work poll;
	int last_temp;
	int last_health;
	bool resumed;
	bool sleeping;
	int last_icl;
	int last_usb_type;
	int last_status;
	int last_charge_type;
	int last_capacity;
	unsigned int last_path;
#if IS_ENABLED(CONFIG_MONTEREY_CHARGE_POLICY)
	bool monterey;
	union {
		u8 profile[148];
		u8 image[224];
	};
	struct mutex vote_lock;
	struct monterey_ranges ranges[2];
	int id_kohm;
	int temp_decic;
	int voltage_uv;
#endif
};

static int pmi8998_measure(struct pmi8998_pack *pack, bool voltage, int *value)
{
	unsigned int reg = voltage ? BATT_INFO_VBATT : BATT_INFO_IBATT;
	u8 data[2];
	u16 raw;
	int ret;

	ret = regmap_bulk_read(pack->map, reg, data, sizeof(data));
	if (ret)
		return ret;

	/* PMI8998 v1 reverses both words. The gauge counts discharge positive. */
	raw = pack->v1 ? get_unaligned_be16(data) : get_unaligned_le16(data);
	if (voltage)
		*value = div_u64((u64)raw * 122070, 1000);
	else
		*value = -div_s64((s64)(s16)raw * 488281, 1000);

	return 0;
}

static bool pmi8998_online(unsigned int path, unsigned int input)
{
	return (path & SMB2_VALID) && (path & input);
}

static int pmi8998_charge_type(unsigned int state, int status)
{
	if (status != POWER_SUPPLY_STATUS_CHARGING)
		return POWER_SUPPLY_CHARGE_TYPE_NONE;

	switch (state) {
	case SMB2_TRICKLE:
	case SMB2_PRECHARGE:
		return POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	case SMB2_FAST:
	case SMB2_FULLON:
		return POWER_SUPPLY_CHARGE_TYPE_FAST;
	default:
		/* SMB2 taper has no corresponding Linux charge type. */
		return POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;
	}
}

static int pmi8998_status(struct regmap *map, unsigned int path, int *value,
			  int *charge_type)
{
	unsigned int state, enables, qnovo;
	int ret;

	ret = regmap_read(map, SMB2_STATUS1, &state);
	if (ret)
		return ret;
	state &= SMB2_STATE;

	/* Termination and inhibit indicate full even as input drops out. */
	if (state == SMB2_TERMINATE || state == SMB2_INHIBIT) {
		*value = POWER_SUPPLY_STATUS_FULL;
	} else if (!pmi8998_online(path, SMB2_USE_USB | SMB2_USE_DC)) {
		*value = POWER_SUPPLY_STATUS_DISCHARGING;
	} else if (state == SMB2_DISABLED) {
		*value = POWER_SUPPLY_STATUS_NOT_CHARGING;
	} else {
		ret = regmap_read(map, SMB2_STATUS7, &enables);
		if (ret)
			return ret;
		ret = regmap_read(map, SMB2_QNOVO_CMD, &qnovo);
		if (ret)
			return ret;
		if ((enables & SMB2_CHARGE_ENABLES) || (qnovo & SMB2_QNOVO_ENABLE))
			*value = POWER_SUPPLY_STATUS_CHARGING;
		else
			*value = POWER_SUPPLY_STATUS_NOT_CHARGING;
	}

	*charge_type = pmi8998_charge_type(state, *value);
	return 0;
}

static int pmi8998_input_property(struct power_supply *psy,
				  enum power_supply_property prop,
				  union power_supply_propval *val)
{
	struct pmi8998_pack *pack = power_supply_get_drvdata(psy);
	struct pmi8998_usbin in;
	bool usb = psy->desc->type == POWER_SUPPLY_TYPE_USB;
	unsigned int data, before, after;
	int ret;

	switch (prop) {
	case POWER_SUPPLY_PROP_USB_TYPE:
		if (!usb)
			return -EINVAL;
		ret = pmi8998_stable_usbin(pack->map, &in);
		if (ret && ret != -EAGAIN)
			return ret;
		val->intval = ret ? POWER_SUPPLY_USB_TYPE_UNKNOWN : pmi8998_usb_type(&in);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		if (!usb)
			return -EINVAL;
		/* ICL status can retain the previous source's limit after unplug. */
		ret = regmap_read(pack->map, SMB2_USB_RT_STS, &before);
		if (ret)
			return ret;
		if (!(before & SMB2_PLUGIN))
			return -ENODATA;
		ret = regmap_read(pack->map, SMB2_ICL_STATUS, &data);
		if (ret)
			return ret;
		ret = regmap_read(pack->map, SMB2_USB_RT_STS, &after);
		if (ret)
			return ret;
		/* Omit a lost limit without aborting the USB change uevent. */
		if (!(after & SMB2_PLUGIN))
			return -ENODATA;
		val->intval = data * 25000;
		return 0;
	case POWER_SUPPLY_PROP_ONLINE:
		ret = regmap_read(pack->map, SMB2_POWER_PATH, &data);
		if (ret)
			return ret;
		val->intval = pmi8998_online(data, usb ? SMB2_USE_USB : SMB2_USE_DC);
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		ret = regmap_read(pack->map, usb ? SMB2_USB_RT_STS : SMB2_DC_RT_STS, &data);
		if (ret)
			return ret;
		val->intval = !!(data & SMB2_PLUGIN);
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pmi8998_input_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
};

static const enum power_supply_property pmi8998_usb_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static const struct power_supply_desc pmi8998_usb_desc = {
	.name = "usb",
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) | BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) | BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = pmi8998_usb_props,
	.num_properties = ARRAY_SIZE(pmi8998_usb_props),
	.get_property = pmi8998_input_property,
};

static const struct power_supply_desc pmi8998_dc_desc = {
	.name = "dc",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = pmi8998_input_props,
	.num_properties = ARRAY_SIZE(pmi8998_input_props),
	.get_property = pmi8998_input_property,
};

/* Report SMB2 fault indications without trying to infer firmware votes. */
static int pmi8998_health(unsigned int status)
{
	if (status & SMB2_BATT_OV)
		return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	if (status & SMB2_SAFETY_EXPIRED)
		return POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
	if (status & SMB2_TERM_MISSING)
		return POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	if (status & SMB2_TOO_COLD)
		return POWER_SUPPLY_HEALTH_COLD;
	if (status & SMB2_TOO_HOT)
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	if (status & SMB2_COOL)
		return POWER_SUPPLY_HEALTH_COOL;
	if (status & SMB2_WARM)
		return POWER_SUPPLY_HEALTH_WARM;

	return POWER_SUPPLY_HEALTH_GOOD;
}

static int pmi8998_pack_property(struct power_supply *psy,
				 enum power_supply_property prop,
				 union power_supply_propval *val)
{
	struct pmi8998_pack *pack = power_supply_get_drvdata(psy);
	struct regmap *map = pack->map;
	unsigned int status, hw;
	int ret, temp, charge_type, charge_status;

	ret = regmap_read(map, BATT_INFO_INT_RT_STS, &status);
	if (ret)
		return ret;
	ret = regmap_read(map, BATT_INFO_SYS_BATT, &hw);
	if (ret)
		return ret;
	if (prop == POWER_SUPPLY_PROP_PRESENT) {
		val->intval = !(status & BATT_MISSING) && !(hw & BATT_MISSING_HW);
		return 0;
	}
	if ((status & BATT_MISSING) || (hw & BATT_MISSING_HW))
		return -ENODATA;

	switch (prop) {
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		ret = regmap_read(map, SMB2_STATUS2, &status);
		if (ret)
			return ret;
		val->intval = pmi8998_health(status);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
	case POWER_SUPPLY_PROP_STATUS:
		ret = regmap_read(map, SMB2_POWER_PATH, &status);
		if (ret)
			return ret;
		ret = pmi8998_status(map, status, &charge_status, &charge_type);
		if (ret)
			return ret;
		val->intval = prop == POWER_SUPPLY_PROP_STATUS ? charge_status : charge_type;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return pmi8998_measure(pack, prop == POWER_SUPPLY_PROP_VOLTAGE_NOW,
					&val->intval);
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = regmap_read(map, SMB2_FCC_CFG, &status);
		if (ret)
			return ret;
		val->intval = status * 25000;
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		ret = regmap_read(map, SMB2_FV_CFG, &status);
		if (ret)
			return ret;
		val->intval = 3487500 + status * 7500;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		return pmi8998_read_capacity(map, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		ret = pmi8998_read_temp(map, &temp);
		if (ret)
			return ret == -EAGAIN ? -ENODATA : ret;
		val->intval = pmi8998_decic(temp);
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property pmi8998_pack_props[] = {
#if IS_ENABLED(CONFIG_QCOM_PMI8998_SMB2_DIAGNOSTICS)
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
#endif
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

#if IS_ENABLED(CONFIG_MONTEREY_CHARGE_POLICY)
#define RRADC_ID_STATUS		0x4562
#define RRADC_ID_READY		BIT(1)
#define RRADC_ID_DATA		0x4566

static int monterey_read_pack_id(struct regmap *map)
{
	u8 data[6], check[6];
	unsigned int status;

	/* Do not request a conversion. Even stable samples may be stale. */
	if (regmap_read(map, RRADC_ID_STATUS, &status) || !(status & RRADC_ID_READY) ||
	    regmap_bulk_read(map, RRADC_ID_DATA, data, sizeof(data)) ||
	    regmap_bulk_read(map, RRADC_ID_DATA, check, sizeof(check)) ||
	    memcmp(data, check, sizeof(data)))
		return 0;

	return monterey_pack_id(get_unaligned_le16(data), get_unaligned_le16(data + 2),
				get_unaligned_le16(data + 4));
}

#if IS_ENABLED(CONFIG_CHARGER_MONTEREY)
/* Sample twice so a path or termination transition cannot prime the gauge
 * from a mixture of two charger states. Inhibit is full but not done.
 */
static int monterey_gauge_sample(struct regmap *map, struct pmi8998_event *e)
{
	unsigned int usb, dc, path, state, qnovo;
	int temp, type;

	if (pmi8998_gauge_ready(map) || pmi8998_read_temp(map, &temp) ||
	    regmap_read(map, SMB2_USB_RT_STS, &usb) ||
	    regmap_read(map, SMB2_DC_RT_STS, &dc) ||
	    regmap_read(map, SMB2_POWER_PATH, &path) ||
	    regmap_read(map, SMB2_STATUS1, &state) ||
	    regmap_read(map, SMB2_QNOVO_CMD, &qnovo) ||
	    pmi8998_status(map, path, &e->status, &type))
		return -ENODATA;

	e->input = (usb | dc) & SMB2_PLUGIN;
	e->done = (state & SMB2_STATE) == SMB2_TERMINATE;
	e->qnovo = qnovo & SMB2_QNOVO_ENABLE;
	e->temp = pmi8998_decic(temp);
	if ((e->done && e->status != POWER_SUPPLY_STATUS_FULL) ||
	    (!e->input && e->status == POWER_SUPPLY_STATUS_CHARGING))
		return -EAGAIN;
	return 0;
}

int monterey_gauge_event(struct regmap *map, struct pmi8998_event *event)
{
	struct pmi8998_event a = {}, b = {
		.min_temp = 150, .max_temp = 450, .start_pct = 15,
		.max_inc = 5, .max_dec = 100,
	};
	int ret;

	ret = monterey_gauge_sample(map, &a);
	if (ret)
		return ret;
	ret = monterey_gauge_sample(map, &b);
	if (ret)
		return ret;
	if (a.input != b.input || a.done != b.done || a.qnovo != b.qnovo ||
	    a.temp != b.temp || a.status != b.status)
		return -EAGAIN;
	*event = b;
	return 0;
}

/*
 * Apply only to a fresh, independently identified pack. Keep diagnostic
 * history separate. Without a complete history require the smaller vote
 * on either side of a hysteresis boundary.
 */
int monterey_pack_limits(struct regmap *map, bool v1, const struct monterey_permit *permit,
			 struct monterey_limits *limits)
{
	struct pmi8998_pack pack = { .map = map, .v1 = v1 };
	struct monterey_ranges ranges = {};
	struct monterey_votes vote;
	unsigned int val;
	u8 jeita[4];
	int temp, decic, capacity, uv;

	if (regmap_read(map, BATT_SOC_SUBTYPE, &val) || val != 0x10 ||
	    regmap_read(map, BATT_INFO_SUBTYPE, &val) || val != 0x11 ||
	    regmap_read(map, BATT_SOC_BASE + 0x10, &val) || (val & BIT(5)) ||
	    regmap_read(map, BATT_INFO_BASE + 0x09, &val) || (val & BIT(7)) ||
	    regmap_read(map, BATT_INFO_INT_RT_STS, &val) ||
	    (val & (BIT(5) | BIT(4) | BATT_MISSING | BIT(1))) ||
	    regmap_read(map, BATT_INFO_SYS_BATT, &val) || (val & (BIT(4) | GENMASK(2, 0))) ||
	    regmap_read(map, BATT_INFO_TEMP_STS, &val) || (val & GENMASK(7, 4)) ||
	    regmap_bulk_read(map, BATT_INFO_BASE + 0x62, jeita, sizeof(jeita)) ||
	    pmi8998_read_capacity(map, &capacity) || !capacity ||
	    pmi8998_read_temp(map, &temp) || pmi8998_measure(&pack, true, &uv) ||
	    pmi8998_measure(&pack, false, &limits->current_ua) ||
	    !permit->id_kohm || monterey_read_pack_id(map) != permit->id_kohm ||
	    pmi8998_gauge_ready(map))
		return -ENODATA;

	/* VS1 hard/soft thresholds 1/11/50/50 C, 0.5 C steps from -30 C. */
	if (jeita[0] < 62 || jeita[1] < 82 || jeita[2] > 160 || jeita[3] > 160 ||
	    jeita[0] >= jeita[1] || jeita[1] >= jeita[2] || jeita[2] > jeita[3] ||
	    temp <= jeita[1] * 500 - 30000 || temp >= jeita[2] * 500 - 30000 ||
	    limits->current_ua > 1900000 ||
	    uv < 3600000 || uv >= 4300000 || permit->profile < 0 || permit->profile > 1)
		return -EPERM;

	decic = pmi8998_decic(temp);
	ranges.fcc = decic > 150 ? 2 : 1;
	ranges.fv = 2;
	ranges.step = permit->profile ? 2 : 1;
	monterey_update_ranges(&ranges, permit->profile, decic, uv);
	vote = monterey_vote(&ranges, permit->cycles, permit->thermal_level);
	if (vote.disabled || !ranges.step)
		return -EPERM;

	/* The caller checks the sign against the live USB power path. */
	limits->fcc_ua = min(vote.fcc_ua, permit->fcc_ua);
	limits->fv_uv = min(vote.fv_uv, permit->fv_uv);
	limits->voltage_uv = uv;
	return 0;
}
#endif

static bool monterey_sample(struct pmi8998_pack *pack, bool charging)
{
	struct monterey_ranges previous[2];
	bool changed;
	int id = 0, temp, uv, i;

	if (!pack->monterey)
		return false;

	if (charging && !pmi8998_read_temp(pack->map, &temp) &&
	    !pmi8998_measure(pack, true, &uv) && uv > 0)
		id = monterey_read_pack_id(pack->map);

	mutex_lock(&pack->vote_lock);
	memcpy(previous, pack->ranges, sizeof(previous));
	changed = id != pack->id_kohm;
	if (!id || changed)
		memset(pack->ranges, 0, sizeof(pack->ranges));
	pack->id_kohm = id;
	if (id) {
		/* Match Gen3 rounding to whole kelvin before converting to deci-C. */
		pack->temp_decic = pmi8998_decic(temp);
		pack->voltage_uv = uv;
		for (i = 0; i < 2; i++)
			monterey_update_ranges(&pack->ranges[i], i, pack->temp_decic, uv);
	}
	changed |= memcmp(previous, pack->ranges, sizeof(previous)) != 0;
	mutex_unlock(&pack->vote_lock);
	return changed;
}

static int monterey_votes_show(struct seq_file *s, void *unused)
{
	static const int first_cycle[] = { 0, 301, 501 };
	struct pmi8998_pack *pack = s->private;
	struct monterey_votes v;
	unsigned int i, j, level;

	seq_puts(s, "conditional votes only, no hardware control\n");
	mutex_lock(&pack->vote_lock);
	if (!pack->id_kohm) {
		seq_puts(s, "unavailable\n");
		goto out;
	}
	seq_printf(s, "cached_id_kohm=%d temp_decic=%d voltage_uv=%d\n",
		   pack->id_kohm, pack->temp_decic, pack->voltage_uv);
	/* Age, software profile and thermal daemon level are not known here. */
	seq_puts(s, "profile first_cycle level fcc_ua fv_uv parallel_disable charge_disable\n");
	for (i = 0; i < ARRAY_SIZE(pack->ranges); i++) {
		for (j = 0; j < ARRAY_SIZE(first_cycle); j++) {
			for (level = 0; level <= 4; level++) {
				v = monterey_vote(&pack->ranges[i], first_cycle[j], level);
				seq_printf(s, "%u %d %u %d %d %d %d\n",
					   i, first_cycle[j], level, v.fcc_ua, v.fv_uv,
					   v.parallel_disabled, v.disabled);
			}
		}
	}
out:
	mutex_unlock(&pack->vote_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(monterey_votes);

static void monterey_remove_votes(void *data)
{
	debugfs_remove(data);
}

static void monterey_init_votes(struct device *dev, struct pmi8998_pack *pack)
{
	struct dentry *file;

	if (!of_machine_is_compatible("oculus,monterey-pvt-sdc") &&
	    !of_machine_is_compatible("oculus,monterey-pvt-b-sdc"))
		return;

	mutex_init(&pack->vote_lock);
	pack->monterey = true;
	file = debugfs_create_file("monterey_charge_votes", 0400, NULL, pack,
				   &monterey_votes_fops);
	if (!IS_ERR_OR_NULL(file)) {
		int ret = devm_add_action_or_reset(dev, monterey_remove_votes, file);

		if (ret)
			dev_dbg(dev, "charge votes debugfs unavailable: %d\n", ret);
	}
}
#else
static bool monterey_sample(struct pmi8998_pack *pack, bool charging) { return false; }
static void monterey_init_votes(struct device *dev, struct pmi8998_pack *pack) { }
#endif

/* Notify userspace without taking over the firmware's charger interrupts. */
static void pmi8998_poll(struct work_struct *work)
{
	struct pmi8998_pack *pack = container_of(to_delayed_work(work),
						 struct pmi8998_pack, poll);
	union power_supply_propval val;
	unsigned int path, usb, dc;
	int status, capacity, health, icl, charge_type, temp;
	bool path_valid, votes_changed;

	path_valid = !regmap_read(pack->map, SMB2_POWER_PATH, &path) &&
		     !regmap_read(pack->map, SMB2_USB_RT_STS, &usb) &&
		     !regmap_read(pack->map, SMB2_DC_RT_STS, &dc);

	if (pmi8998_pack_property(pack->battery, POWER_SUPPLY_PROP_CAPACITY, &val))
		capacity = -1;
	else
		capacity = val.intval;

	if (!path_valid || pmi8998_status(pack->map, path, &status, &charge_type)) {
		status = POWER_SUPPLY_STATUS_UNKNOWN;
		charge_type = POWER_SUPPLY_CHARGE_TYPE_UNKNOWN;
	}

	votes_changed = monterey_sample(pack, capacity >= 0 &&
					status == POWER_SUPPLY_STATUS_CHARGING);
	if (path_valid) {
		path &= SMB2_USE_USB | SMB2_USE_DC | SMB2_VALID;
		path |= (usb & SMB2_PLUGIN) << 8;
		path |= (dc & SMB2_PLUGIN) << 16;
	}
	if (pmi8998_pack_property(pack->battery, POWER_SUPPLY_PROP_TEMP, &val))
		temp = INT_MIN;
	else
		temp = val.intval;
	if (pmi8998_pack_property(pack->battery, POWER_SUPPLY_PROP_HEALTH, &val))
		health = POWER_SUPPLY_HEALTH_UNKNOWN;
	else
		health = val.intval;
	if (pmi8998_input_property(pack->usb, POWER_SUPPLY_PROP_CURRENT_MAX, &val))
		icl = -1;
	else
		icl = val.intval;
	if (pmi8998_input_property(pack->usb, POWER_SUPPLY_PROP_USB_TYPE, &val))
		val.intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
	if (path_valid && (path != pack->last_path ||
	    val.intval != pack->last_usb_type || icl != pack->last_icl))
		power_supply_changed(pack->usb);
	if (path_valid) {
		pack->last_usb_type = val.intval;
		pack->last_icl = icl;
	}
	if (path_valid && path != pack->last_path)
		power_supply_changed(pack->dc);
	if (pack->resumed || temp != pack->last_temp || votes_changed ||
	    (path_valid && path != pack->last_path) ||
	    status != pack->last_status || charge_type != pack->last_charge_type ||
	    capacity != pack->last_capacity || health != pack->last_health)
		power_supply_changed(pack->battery);

	if (path_valid)
		pack->last_path = path;
	pack->resumed = false;
	pack->last_temp = temp;
	pack->last_status = status;
	pack->last_charge_type = charge_type;
	pack->last_health = health;
	pack->last_capacity = capacity;
	queue_delayed_work(system_freezable_power_efficient_wq, &pack->poll,
			   msecs_to_jiffies(5000));
}

static int pmi8998_register_pack(struct device *dev, struct regmap *map, bool v1)
{
	struct power_supply_config cfg = {
		.no_wakeup_source = true,
	};
	struct pmi8998_pack *pack;
	bool monitor = IS_ENABLED(CONFIG_QCOM_PMI8998_SMB2_DIAGNOSTICS);
	unsigned int subtype;
	int ret;

	ret = regmap_read(map, BATT_SOC_SUBTYPE, &subtype);
	if (ret)
		return ret;
	if (subtype != 0x10)
		return -ENODEV;

	pack = devm_kzalloc(dev, sizeof(*pack), GFP_KERNEL);
	if (!pack)
		return -ENOMEM;
	pack->map = map;
	pack->v1 = v1;
	cfg.drv_data = pack;

	if (monitor) {
		pack->usb = devm_power_supply_register(dev, &pmi8998_usb_desc, &cfg);
		if (IS_ERR(pack->usb))
			return PTR_ERR(pack->usb);
		pack->dc = devm_power_supply_register(dev, &pmi8998_dc_desc, &cfg);
		if (IS_ERR(pack->dc))
			return PTR_ERR(pack->dc);
	}

	pack->battery = devm_power_supply_register(dev, &pmi8998_pack_desc, &cfg);
	if (IS_ERR(pack->battery))
		return PTR_ERR(pack->battery);
	if (!monitor)
		return 0;

	monterey_init_votes(dev, pack);
	ret = devm_delayed_work_autocancel(dev, &pack->poll, pmi8998_poll);
	if (ret)
		return ret;
	dev_set_drvdata(dev, pack);
	queue_delayed_work(system_freezable_power_efficient_wq, &pack->poll, 0);
	return 0;
}
#endif

#if IS_ENABLED(CONFIG_CHARGER_MONTEREY)
static void monterey_gauge_drop(struct pmi8998_pack *pack)
{
	if (!pack || !pack->report)
		return;
	pmi8998_report_detach(pack->report);
	pack->report = NULL;
	pack->provider->release(pack->provider->ctx);
	pack->provider = NULL;
}

#define VS1_BATT_MISS_CFG	(BATT_INFO_BASE + 0x6b)
#define VS1_BM_FROM_ID		BIT(0)

/* qpnp-fg-gen3.c fg_get_batt_id(). Only a pinned VS1 owner may
 * temporarily disable detection by ID. Restore it even on ADC failure.
 */
static int monterey_gauge_identify(struct regmap *map, struct iio_channel *channel)
{
	unsigned int cfg, after;
	int ret, restore, ohms, temp;

	if (pmi8998_gauge_ready(map) || pmi8998_read_temp(map, &temp) ||
	    regmap_read(map, VS1_BATT_MISS_CFG, &cfg) || !(cfg & VS1_BM_FROM_ID))
		return -ENODATA;
	ret = regmap_clear_bits(map, VS1_BATT_MISS_CFG, VS1_BM_FROM_ID);
	if (!ret && (regmap_read(map, VS1_BATT_MISS_CFG, &after) ||
		     after != (cfg & ~VS1_BM_FROM_ID)))
		ret = -EIO;
	if (!ret) {
		ret = iio_read_channel_processed(channel, &ohms);
		if (!ret)
			msleep(200);
	}
	restore = regmap_set_bits(map, VS1_BATT_MISS_CFG, VS1_BM_FROM_ID);
	if (restore || regmap_read(map, VS1_BATT_MISS_CFG, &after) || after != cfg)
		return -EUCLEAN;
	if (ret)
		return ret < 0 ? ret : -EIO;
	if (ohms <= 0 || ohms % 1000 || pmi8998_read_temp(map, &temp) ||
	    pmi8998_gauge_ready(map))
		return -ENODATA;
	return monterey_match_kohm(ohms / 1000) ?: -ENODEV;
}

static int monterey_gauge_profile(struct device_node *node, int id, u8 *image)
{
	struct device_node *table __free(device_node) = of_parse_phandle(node,
								"qcom,battery-data", 0);
	bool found = false;
	u32 kohm, tolerance;

	if (!table || of_property_read_u32(table, "qcom,batt-id-range-pct", &tolerance) ||
	    tolerance != 15)
		return -EINVAL;
	for_each_available_child_of_node_scoped(table, child) {
		if (of_property_read_u32(child, "qcom,batt-id-kohm", &kohm))
			return -EINVAL;
		if (kohm != id)
			continue;
		if (found || of_property_count_u8_elems(child, "qcom,fg-profile-data") != 224 ||
		    of_property_read_u8_array(child, "qcom,fg-profile-data", image, 224))
			return -EINVAL;
		found = true;
	}
	return found ? 0 : -ENODEV;
}

/* Verify the same grant before and after ADC settling. The owner must pin
 * detector control and exclusion through restoration even on expiration.
 */
static int monterey_gauge_select(struct pmi8998_pack *pack,
				  struct pmi8998_report_owner *owner)
{
	struct device *dev = pack->battery->dev.parent;
	struct iio_channel *channel;
	u64 generation = 0, expiry = 0, again = 0, until = 0, now;
	int id, ret;

	if (!IS_REACHABLE(CONFIG_QCOM_SPMI_RRADC))
		return -EOPNOTSUPP;
	if (!owner->native_writes || !owner->native_events || owner->vs1_profile ||
	    owner->reload_image || owner->prime || owner->save || owner->verify_prime ||
	    owner->snapshot || !owner->verify || !pmi8998_sleep_policy(owner))
		return -EINVAL;
	channel = iio_channel_get(dev, "rradc_batt_id");
	if (IS_ERR(channel))
		return PTR_ERR(channel);
	ret = owner->verify(owner->ctx, &generation, &expiry);
	if (ret || !generation || expiry <= ktime_get_boottime_ns()) {
		iio_channel_release(channel);
		return ret < 0 ? ret : -ESTALE;
	}
	id = monterey_gauge_identify(pack->map, channel);
	iio_channel_release(channel);
	if (id < 0)
		return id;
	if (id != monterey_read_pack_id(pack->map))
		return -ESTALE;
	ret = monterey_gauge_profile(dev->of_node, id, pack->image);
	if (ret)
		return ret;
	ret = owner->verify(owner->ctx, &again, &until);
	now = ktime_get_boottime_ns();
	if (ret || again != generation || now >= expiry || now >= until)
		return ret < 0 ? ret : -ESTALE;
	owner->acquired_generation = generation;
	owner->acquired_until = expiry;
	owner->vs1_profile = &pack->profile;
	owner->vs1_id_kohm = id;
	if (owner->allow_profile_reload &&
	    of_property_read_bool(dev->of_node, "qcom,fg-force-load-profile"))
		owner->reload_image = &pack->image;
	return id;
}

/* RRADC data can be stale. A mismatch vetoes the operation, while a
 * match never replaces the provider's physical pack and generation checks.
 */
static inline int monterey_gauge_check_pack(struct regmap *map, int id)
{
	unsigned int cfg;
	int temp;

	if (pmi8998_gauge_ready(map) || pmi8998_read_temp(map, &temp) ||
	    regmap_read(map, VS1_BATT_MISS_CFG, &cfg) || !(cfg & VS1_BM_FROM_ID) ||
	    id <= 0 || monterey_read_pack_id(map) != id)
		return -ESTALE;
	return 0;
}

static int monterey_gauge_claim(struct pmi8998_pack *pack,
				const struct monterey_gauge_provider *provider)
{
	struct pmi8998_report_owner owner = {};
	struct pmi8998_report *report;
	int id, ret;

	if (pack->report)
		return -EBUSY;
	if (provider->acquire_vs1) {
		ret = provider->acquire_vs1(provider->ctx, &owner);
		if (ret)
			return ret < 0 ? ret : -EPERM;
		id = monterey_gauge_select(pack, &owner);
		owner.check_pack = monterey_gauge_check_pack;
		if (id < 0) {
			ret = id;
			goto release;
		}
	} else {
		id = monterey_read_pack_id(pack->map);
		if (!id || pmi8998_gauge_ready(pack->map))
			return -ENODATA;
		ret = provider->acquire(provider->ctx, id, &owner);
		if (ret)
			return ret < 0 ? ret : -EPERM;
	}
	if ((!provider->acquire_vs1 && (owner.allow_profile_reload || owner.reload_image)) ||
	    !owner.native_events || !pmi8998_sleep_policy(&owner) || !owner.verify ||
	    (owner.discard_history && !provider->acquire_vs1) ||
	    (!owner.native_writes && !owner.verify_prime) ||
	    (owner.vs1_profile && owner.vs1_id_kohm != id) ||
	    id != monterey_read_pack_id(pack->map)) {
		ret = -ESTALE;
		goto release;
	}
	report = pmi8998_report_attach(pack->battery, pack->map, &owner, NULL);
	if (IS_ERR(report)) {
		ret = PTR_ERR(report);
		goto release;
	}
	pack->provider = provider;
	pack->report = report;
	return 0;
release:
	provider->release(provider->ctx);
	return ret;
}

/* Single built-in board provider. No DT-derived authority.
 * Register during serialized early init, before the platform driver.
 */
static const struct monterey_gauge_provider *boot_provider __ro_after_init;

int __init monterey_gauge_boot_provider(const struct monterey_gauge_provider *provider)
{
	if (!provider || !provider->acquire_vs1 || provider->acquire || !provider->release)
		return -EINVAL;
	if (boot_provider)
		return -EBUSY;
	boot_provider = provider;
	return 0;
}

/* Probe already holds the device lock. Never recurse through bind(). */
static int monterey_gauge_boot(struct pmi8998_pack *pack)
{
	if (!boot_provider || !pack || !pack->monterey)
		return 0;
	return monterey_gauge_claim(pack, boot_provider);
}

static struct platform_driver pmi8998_pack_driver;

int monterey_gauge_bind(struct power_supply *battery,
			const struct monterey_gauge_provider *provider, bool bind)
{
	struct pmi8998_pack *pack;
	struct device *dev;
	int ret = -ENODEV;

	if (!battery || battery->desc != &pmi8998_pack_desc || !battery->dev.parent ||
	    !provider || !provider->release || !!provider->acquire == !!provider->acquire_vs1)
		return -EINVAL;
	dev = battery->dev.parent;
	device_lock(dev);
	if (dev->driver != &pmi8998_pack_driver.driver)
		goto unlock;
	pack = dev_get_drvdata(dev);
	if (!pack || !pack->monterey || pack->battery != battery)
		goto unlock;
	if (pack->sleeping) {
		ret = -EBUSY;
	} else if (bind) {
		ret = monterey_gauge_claim(pack, provider);
	} else if (pack->provider == provider) {
		monterey_gauge_drop(pack);
		ret = 0;
	}
unlock:
	device_unlock(dev);
	return ret;
}

static void pmi8998_pack_remove(struct platform_device *pdev)
{
	monterey_gauge_drop(dev_get_drvdata(&pdev->dev));
}

static int pmi8998_pack_suspend(struct device *dev)
{
	struct pmi8998_pack *pack = dev_get_drvdata(dev);
	int ret;

	if (!pack)
		return 0;
	pack->sleeping = true;
	if (!pack->report)
		return 0;
	ret = pmi8998_report_suspend(pack->report);
	if (ret) {
		pack->sleeping = false;
		monterey_gauge_drop(pack);
	}
	return ret;
}
#else
#define pmi8998_pack_suspend NULL
#endif

static int pmi8998_pack_resume(struct device *dev)
{
#if IS_ENABLED(CONFIG_QCOM_PMI8998_BATT_DIAGNOSTICS)
	struct pmi8998_pack *pack = dev_get_drvdata(dev);

	/* Recheck firmware-managed inputs on thaw, even after a short sleep. */
	if (pack) {
		/* The freezable worker cannot run until devices have resumed. */
#if IS_ENABLED(CONFIG_CHARGER_MONTEREY)
		pack->sleeping = false;
		if (pack->report && pmi8998_report_resume(pack->report)) {
			dev_warn(dev, "gauge continuity lost, dropping report\n");
			monterey_gauge_drop(pack);
		}
#endif
		pack->resumed = true;
		mod_delayed_work(system_freezable_power_efficient_wq, &pack->poll, 0);
	}
#endif

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pmi8998_pack_pm_ops, pmi8998_pack_suspend, pmi8998_pack_resume);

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
	if (!devres_open_group(dev, NULL, GFP_KERNEL)) {
		dev_warn(dev, "cannot allocate battery diagnostics group\n");
		return 0;
	}
	ret = pmi8998_register_pack(dev, map, pmic->major < 2);
	if (ret) {
		devres_release_group(dev, NULL);
		dev_warn(dev, "battery diagnostics unavailable: %d\n", ret);
	} else {
		devres_remove_group(dev, NULL);
#if IS_ENABLED(CONFIG_CHARGER_MONTEREY)
		ret = monterey_gauge_boot(dev_get_drvdata(dev));
		if (ret)
			dev_warn(dev, "APPS gauge unavailable: %d\n", ret);
#endif
	}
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
#if IS_ENABLED(CONFIG_CHARGER_MONTEREY)
	.remove = pmi8998_pack_remove,
#endif
	.driver = {
		.name = "pmi8998-batt-info",
		.of_match_table = pmi8998_pack_match,
		.pm = pm_sleep_ptr(&pmi8998_pack_pm_ops),
	},
};
module_platform_driver(pmi8998_pack_driver);

MODULE_DESCRIPTION("PMI8998 battery pack temperature");
MODULE_LICENSE("GPL");
