// SPDX-License-Identifier: GPL-2.0-only
/* Quest VS1 PVT. No automatic firmware takeover or charge enable. */
#include <linux/crc32.h>
#include <linux/jiffies.h>
#include <linux/log2.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power/monterey.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#include "pmi8998-session.h"

#if IS_ENABLED(CONFIG_TYPEC_MONTEREY_SINK)
#include <linux/usb/pmi8998-sink.h>
#include <linux/usb/typec.h>
#endif

#define CHGR_STATUS1		0x1006
#define OTG_STATUS		0x1109
#define OTG_RT			0x1110
#define OTG_CMD			0x1140
#define OTG_CONFIG		0x1153
#define USB_RT			0x1310
#define CHGR_RT			0x1010
#define CHGR_QNOVO		0x1044
#define CHGR_CFG2		0x1051
#define CHGR_FCC		0x1061
#define CHGR_FV			0x1070
#define CHGR_JEITA		0x1090
#define BATIF_RT		0x1210
#define USB_INPUT		0x1306
#define USB_APSD		0x1307
#define USB_CC			0x130b
#define USB_CMD			0x1340
#define USB_SUSPEND		BIT(0)
#define USB_ALLOW		0x1360
#define USB_OPTIONS		0x1362
#define USB_AUTO_DETECT		BIT(3)
#define USB_TAPER		0x1364
#define USB_SW_CC		BIT(7)
#define USB_LOAD		0x1365
#define USB_ICL_OPTIONS		0x1366
#define USB_CC_CONTROL		0x1368
#define USB_CC_SELECT		BIT(6)
#define USB_ICL			0x1370
#define USB_AICL_OPTIONS	0x1380
#define DC_RT			0x1410
#define MISC_TEMP		0x1606
#define MISC_ICL		0x1607
#define MISC_AICL		0x160a
#define MISC_PATH		0x160b
#define MISC_BARK		0x160c
#define MISC_RT			0x1610
#define MISC_WD			0x1651
#define PHY_ENABLE		0x1746
#define FV_BASE_UV		3487500
#define FV_STEP_UV		7500
#define CURRENT_STEP_UA		25000
#define VS1_MAX_ICL_UA		3000000
#define VS1_MAX_FCC_UA		1900000
#define VS1_MAX_FV_UV		4300000
#define PD_INITIAL_UA		500000

struct vs1_power {
	struct regmap *map;
	struct monterey_owner owner;
	struct monterey_permit permit;
	unsigned int cc;
	unsigned int rp;
	bool v1;
	bool pd;
	bool active;
	unsigned int initial_fcc;
	unsigned int initial_fv;
	bool relaxing;
	bool tightening;
	bool recovering_input;
	unsigned int fcc;
	unsigned int fv;
	unsigned int icl;
#if IS_ENABLED(CONFIG_TYPEC_MONTEREY_SINK)
	struct pmi8998_sink *phy;
	struct pd_message last;
	unsigned int last_len;
	unsigned int requested_ma;
	unsigned int initial_icl;
	unsigned int old_options;
	unsigned int old_cc;
	bool routed;
	enum { WAIT_CAPS, WAIT_ACCEPT, WAIT_READY, CONTRACT } phase;
#endif
};

static int vs1_refresh_permit(struct vs1_power *s, bool new_cycle)
{
	struct monterey_permit *old = &s->permit, p = {};
	bool changed;
	int ret;

	ret = s->owner.refresh(s->owner.ctx, &p);
	if (ret)
		return ret < 0 ? ret : -EPERM;
	if (!p.generation || !p.exclusive || !p.pack_verified || !p.votes_valid ||
	    !p.parallel_inactive || !p.protections_verified || !p.vbus_5v ||
	    (s->pd && !p.pd_allowed) || !p.expires || time_after_eq(jiffies, p.expires) ||
	    p.profile < 0 || p.profile > 1 || p.thermal_level < 0 || p.thermal_level >= 4 ||
	    p.cycles < 0 || p.cycles > 65535 || p.id_kohm <= 0 ||
	    p.fcc_ua < CURRENT_STEP_UA || p.fcc_ua > VS1_MAX_FCC_UA ||
	    p.fv_uv < FV_BASE_UV || p.fv_uv > VS1_MAX_FV_UV ||
	    p.icl_ua < CURRENT_STEP_UA || p.icl_ua > VS1_MAX_ICL_UA)
		return -EPERM;

	changed = old->cycles != p.cycles || old->fcc_ua != p.fcc_ua || old->fv_uv != p.fv_uv;
	/* A new snapshot may renew a live permit, never revive or widen it. */
	if (old->generation &&
	    (time_after_eq(jiffies, old->expires) || old->generation != p.generation ||
	     old->id_kohm != p.id_kohm || old->icl_ua != p.icl_ua ||
	     old->cycles > p.cycles || old->fcc_ua < p.fcc_ua || old->fv_uv < p.fv_uv ||
	     (changed && (!new_cycle || s->pd)) ||
	     old->profile != p.profile ||
	     (old->thermal_level != p.thermal_level &&
	      (!new_cycle || s->pd ||
	       (p.thermal_level < old->thermal_level && !s->owner.restore_fcc)))))
		return -ESTALE;
#if IS_ENABLED(CONFIG_TYPEC_MONTEREY_SINK)
	if (s->phy && pmi8998_sink_faulted(s->phy))
		return -ECONNRESET;
#endif
	if (new_cycle) {
		/* The worker verifies the new cycle count against SRAM before
		 * recomputing both step FCC and cycle FV. Defer all raises.
		 */
		s->tightening = old->generation && changed;
		s->relaxing = !s->tightening && old->generation &&
			      p.thermal_level < old->thermal_level;
	}
	*old = p;
	return 0;
}

static int vs1_refresh(struct vs1_power *s)
{
	return vs1_refresh_permit(s, false);
}

/* Detect a mismatched board input. Always compare the actual SRAM bytes too. */
static bool vs1_profile_matches(const struct vs1_power *s)
{
	static const struct {
		int id;
		u32 crc;
	} profiles[] = {
		{ 10, 0xc1c4fffb }, { 15, 0xe190172b }, { 19, 0xf60f4f1e },
		{ 30, 0xba19af1c }, { 100, 0xba19af1c },
	};
	u32 crc = crc32_le(~0U, s->owner.profile, MONTEREY_PROFILE_LEN) ^ ~0U;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(profiles); i++)
		if (profiles[i].id == s->permit.id_kohm)
			return crc == profiles[i].crc;
	return false;
}

static int vs1_verify_gauge(struct pmi8998_ima *ima, void *ctx)
{
	struct vs1_power *s = ctx;
	u8 profile[MONTEREY_PROFILE_LEN], meta[20], check[20];
	unsigned int i, total = 0;
	int ret;

	/* Eight LE16 cycle buckets at word 75, integrity at word 79 byte 3. */
	ret = pmi8998_session_read(ima, 75, meta, 5);
	if (ret)
		return ret;
	if (meta[19] != 3 && meta[19] != 7 && meta[19] != 9)
		return -ENODATA;
	for (i = 0; i < 8; i++)
		total += get_unaligned_le16(meta + i * 2);
	if (DIV_ROUND_CLOSEST(total, 8) != s->permit.cycles)
		return -ESTALE;

	ret = vs1_refresh(s);
	if (ret)
		return ret;
	ret = pmi8998_session_read(ima, 24, profile, sizeof(profile) / 4);
	if (ret)
		return ret;
	for (i = 0; i < sizeof(profile); i++) {
		/* Only the two ESR bytes may change under RCONN compensation. */
		if ((meta[16] & BIT(0)) && (i == 40 || i == 108))
			continue;
		if (profile[i] != s->owner.profile[i])
			return -ENODATA;
	}
	ret = vs1_refresh(s);
	if (ret)
		return ret;
	ret = pmi8998_session_read(ima, 75, check, 5);
	if (ret)
		return ret;
	return memcmp(meta, check, sizeof(meta)) ? -EAGAIN : 0;
}

/* Fail closed on a missing read, including the live (unlatched) fault bits. */
static bool vs1_bits(struct vs1_power *s, unsigned int reg, unsigned int mask, unsigned int want)
{
	unsigned int val;

	return !regmap_read(s->map, reg, &val) && (val & mask) == want;
}

/* Nonlegacy 5 V only. Cap the settled current by both the external
 * vote and SMB2's APSD/Rp vote. Never raise ICL to meet this ceiling.
 */
static unsigned int vs1_input_ceiling(unsigned int rp, unsigned int result)
{
	switch (result) {
	case BIT(0): /* SDP */
		return rp == BIT(5) ? 3000000 : rp == BIT(6) ? 1500000 : 900000;
	case BIT(1): /* OCP */
	case BIT(3): /* DCP */
		return rp == BIT(5) ? 3000000 : 1500000;
	case BIT(2): /* CDP */
		return 1500000;
	default:
		return 0;
	}
}

/* A clear command alone cannot exclude hardware control or live boost. */
static bool vs1_otg_idle(struct vs1_power *s)
{
	return vs1_bits(s, OTG_CONFIG, BIT(4) | BIT(1), 0) &&
	       vs1_bits(s, OTG_CMD, BIT(0), 0) &&
	       vs1_bits(s, OTG_STATUS, GENMASK(3, 0), 0) &&
	       vs1_bits(s, OTG_RT, GENMASK(2, 0), 0);
}

static int vs1_check_port(struct vs1_power *s)
{
	u8 cc[6], confirm[6], chg[8], apsd[2], check[2];
	unsigned int icl;

	if (regmap_bulk_read(s->map, USB_CC, cc, sizeof(cc)) ||
	    regmap_bulk_read(s->map, CHGR_STATUS1, chg, sizeof(chg)) ||
	    regmap_bulk_read(s->map, USB_APSD, apsd, sizeof(apsd)) ||
	    regmap_read(s->map, s->recovering_input ? USB_ICL : MISC_ICL, &icl))
		return -EIO;

	/* STATUS5 and STATUS6 follow CHG_OPTION, STATUS3 and STATUS4. */
	if (s->recovering_input) {
		/* No active source or charge stage while USBIN is suspended.
		 * Reject disable and forced-zero overrides in either state.
		 */
		if ((chg[0] & 7) != 7 || (chg[5] & 0xe0) || (chg[7] & 0xf0))
			return -EPERM;
	} else if ((chg[0] & 7) >= 5 || (chg[5] & 0xf0) != 0x90 || !(chg[7] & 0xf0)) {
		return -EPERM;
	}
	if ((chg[1] & 0x7f) || (chg[6] & (BIT(7) | BIT(0))) || (chg[7] & 0x0f) ||
	    !vs1_bits(s, CHGR_RT, BIT(3) | BIT(0), 0) ||
	    !vs1_bits(s, BATIF_RT, GENMASK(5, 0), 0) ||
	    !vs1_bits(s, CHGR_QNOVO, BIT(0), 0) ||
	    !vs1_bits(s, CHGR_CFG2, 0xc0, 0xc0) ||
	    !vs1_bits(s, CHGR_JEITA, 0x1f, 0x1f) ||
	    !vs1_bits(s, MISC_TEMP, 0x7f, BIT(2)) ||
	    !vs1_bits(s, MISC_WD, 3, 0) || !vs1_bits(s, MISC_BARK, BIT(0), 0) ||
	    !vs1_bits(s, MISC_RT, GENMASK(2, 0), 0))
		return -EPERM;

	/* Stable nonlegacy sink, safe 5 V, valid USB path, settled AICL. */
	if ((cc[0] != BIT(7) && cc[0] != BIT(6) && cc[0] != BIT(5)) ||
	    (s->rp && s->rp != cc[0]) || (cc[1] & GENMASK(3, 0)) ||
	    cc[3] != (s->cc == 1 ? 0x51 : 0x53) || (cc[4] & 0x0c) ||
	    (cc[5] & 0x1f) != BIT(4) || (apsd[0] & GENMASK(3, 1)) ||
	    (apsd[1] & GENMASK(6, 4)) ||
	    ((apsd[1] & 0x0f) && !is_power_of_2(apsd[1] & 0x0f)) ||
	    !vs1_otg_idle(s) ||
	    !vs1_bits(s, USB_RT, GENMASK(4, 0), BIT(4)) ||
	    !vs1_bits(s, USB_INPUT, GENMASK(5, 0), BIT(0)) ||
	    !vs1_bits(s, USB_ALLOW, 0x0f, 0) ||
	    !vs1_bits(s, USB_OPTIONS, BIT(6) | BIT(5) | BIT(2), 0) ||
	    !vs1_bits(s, USB_CC_CONTROL, BIT(3) | BIT(1) | BIT(0), 0) ||
	    !vs1_bits(s, DC_RT, BIT(4), 0) ||
	    !vs1_bits(s, USB_CMD, USB_SUSPEND, s->recovering_input ? USB_SUSPEND : 0) ||
	    !vs1_bits(s, MISC_PATH, 0x59, s->recovering_input ? BIT(6) : 0x11) ||
	    (!s->recovering_input && !vs1_bits(s, MISC_AICL, 0x13, 1)) ||
	    !vs1_bits(s, USB_AICL_OPTIONS, BIT(2), BIT(2)) || !icl ||
	    icl > VS1_MAX_ICL_UA / CURRENT_STEP_UA)
		return -EPERM;

	if (!s->pd && (!(apsd[0] & BIT(0)) ||
		       icl > vs1_input_ceiling(cc[0], apsd[1] & 0x7f) / CURRENT_STEP_UA ||
		       icl > s->permit.icl_ua / CURRENT_STEP_UA))
		return -EPERM;
	if ((!s->pd || !s->active) && !vs1_bits(s, PHY_ENABLE, BIT(0), 0))
		return -EBUSY;
	/* Do not take over SDP options or enable a current-limit override. */
	if (s->pd && (!vs1_bits(s, USB_LOAD, BIT(4), BIT(4)) ||
		      !vs1_bits(s, USB_ICL_OPTIONS, BIT(0), BIT(0))))
		return -EPERM;
	if (s->icl && (icl > s->icl || !vs1_bits(s, USB_ICL, 0xff, s->icl)))
		return -EPERM;
	if (!s->pd && (regmap_bulk_read(s->map, USB_APSD, check, sizeof(check)) ||
		       memcmp(apsd, check, sizeof(check))))
		return -EAGAIN;
	if (regmap_bulk_read(s->map, USB_CC, confirm, sizeof(confirm)) ||
	    memcmp(cc, confirm, sizeof(cc)) || !vs1_otg_idle(s))
		return -EAGAIN;
	s->rp = cc[0];
	return 0;
}

static int vs1_write(struct vs1_power *s, unsigned int reg, unsigned int mask, unsigned int val)
{
	int ret = vs1_refresh(s);

	if (ret)
		return ret;
	ret = regmap_update_bits(s->map, reg, mask, val);
	if (ret)
		return ret;
	return vs1_bits(s, reg, mask, val & mask) ? 0 : -EIO;
}

/* Only a watch may unwind its own reductions. Recheck the pack and
 * both limits after the owner has reviewed the other voters.
 */
static int vs1_recover_limit(struct vs1_power *s, unsigned int fcc, unsigned int fv)
{
	struct monterey_limits now;
	int ret;

	if (s->pd || !s->active || !s->fcc || fcc > s->initial_fcc || fv > s->initial_fv)
		return -EPERM;
	if (s->relaxing && s->owner.restore_fcc && fcc > s->fcc && fv == s->fv)
		ret = s->owner.restore_fcc(s->owner.ctx, s->permit.generation,
					   fcc * CURRENT_STEP_UA);
	else if (s->owner.restore_fv && fv > s->fv && fcc == s->fcc)
		ret = s->owner.restore_fv(s->owner.ctx, s->permit.generation,
					  FV_BASE_UV + fv * FV_STEP_UV);
	else
		return -EPERM;
	if (ret)
		return ret < 0 ? ret : -EPERM;
	ret = vs1_refresh(s);
	if (ret)
		return ret;
	ret = monterey_pack_limits(s->map, s->v1, &s->permit, &now);
	if (ret)
		return ret;
	if (now.fcc_ua < (int)fcc * CURRENT_STEP_UA ||
	    now.fv_uv < FV_BASE_UV + (int)fv * FV_STEP_UV ||
	    now.voltage_uv >= FV_BASE_UV + (int)s->fv * FV_STEP_UV ||
	    now.current_ua <= 0 || now.current_ua > (int)s->fcc * CURRENT_STEP_UA ||
	    !vs1_bits(s, CHGR_FCC, 0xff, s->fcc) ||
	    !vs1_bits(s, CHGR_FV, 0xff, s->fv))
		return -ESTALE;
	return vs1_check_port(s);
}

static int vs1_limits(struct vs1_power *s, bool apply)
{
	struct monterey_limits lim;
	unsigned int fcc, fv, target_fcc, target_fv;
	int ret;

	ret = vs1_refresh(s);
	if (ret)
		return ret;
	ret = monterey_pack_limits(s->map, s->v1, &s->permit, &lim);
	if (ret)
		return ret;
	ret = vs1_check_port(s);
	if (ret)
		return ret;
	if (regmap_read(s->map, CHGR_FCC, &fcc) || regmap_read(s->map, CHGR_FV, &fv))
		return -EIO;
	if (!fcc || fcc > VS1_MAX_FCC_UA / CURRENT_STEP_UA ||
	    fv > (VS1_MAX_FV_UV - FV_BASE_UV) / FV_STEP_UV ||
	    (s->fcc && (s->fcc != fcc || s->fv != fv)))
		return -EPERM;

	target_fcc = min(fcc, (unsigned int)lim.fcc_ua / CURRENT_STEP_UA);
	target_fv = min(fv, (unsigned int)(lim.fv_uv - FV_BASE_UV) / FV_STEP_UV);
	/* A disconnected input can leave the battery supplying the load.
	 * Never use that snapshot to program limits or accept a live input.
	 */
	if (s->recovering_input ? (apply || lim.current_ua > 0) : lim.current_ua <= 0)
		return -EPERM;
	if (lim.voltage_uv >= FV_BASE_UV + (int)target_fv * FV_STEP_UV ||
	    lim.current_ua > (int)fcc * CURRENT_STEP_UA)
		return -EPERM;

	if (!apply) {
		if (s->active && (target_fcc != fcc || target_fv != fv))
			return -ESTALE;
		return vs1_refresh(s);
	}
	if (!s->initial_fcc) {
		s->initial_fcc = fcc;
		s->initial_fv = fv;
	}
	if (s->relaxing && s->active && target_fv == fv)
		target_fcc = min(s->initial_fcc, (unsigned int)lim.fcc_ua / CURRENT_STEP_UA);
	/* JEITA can relax on a cooler pack with no thermal-level change.
	 * Never increase both limits or defer a required reduction.
	 */
	if (s->active && !s->pd && !s->tightening && s->owner.restore_fv &&
	    target_fcc == fcc && target_fv == fv)
		target_fv = min(s->initial_fv, (unsigned int)(lim.fv_uv - FV_BASE_UV) / FV_STEP_UV);
	if (target_fcc > fcc || target_fv > fv) {
		ret = vs1_recover_limit(s, target_fcc, target_fv);
		if (ret)
			return ret;
	}
	s->relaxing = false;
	s->active = true;
	if (fcc != target_fcc) {
		ret = vs1_write(s, CHGR_FCC, 0xff, target_fcc);
		if (ret)
			return ret;
	}
	if (fv != target_fv) {
		ret = vs1_write(s, CHGR_FV, 0xff, target_fv);
		if (ret)
			return ret;
	}
	s->fcc = target_fcc;
	s->fv = target_fv;
	return vs1_refresh(s);
}

static int vs1_prepare(struct vs1_power *s, struct platform_device *pdev,
		       const struct monterey_owner *owner, unsigned int cc)
{
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	unsigned int reg;
	int ret;

	if (!owner || !owner->refresh || !owner->isolate || !owner->profile ||
	    owner->profile_len != MONTEREY_PROFILE_LEN || (cc != 1 && cc != 2))
		return -EINVAL;
	if (!of_machine_is_compatible("oculus,monterey-pvt-sdc") &&
	    !of_machine_is_compatible("oculus,monterey-pvt-b-sdc"))
		return -ENODEV;
	pmic = qcom_pmic_get(dev);
	if (IS_ERR_OR_NULL(pmic) || pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2 ||
	    device_property_read_u32(dev->parent, "reg", &reg) || reg != 2 ||
	    device_property_read_u32(dev, "reg", &reg) || reg != (s->pd ? 0x1700 : 0x4100))
		return -ENODEV;
	s->map = dev_get_regmap(dev->parent, NULL);
	if (!s->map)
		return -ENODEV;
	s->owner = *owner;
	s->v1 = pmic->major < 2;
	s->cc = cc;
	ret = vs1_limits(s, false);
	if (ret)
		return ret;
	if (!vs1_profile_matches(s))
		return -ENODATA;
	ret = pmi8998_ima_run(s->map, vs1_verify_gauge, s);
	if (ret) {
		owner->isolate(owner->ctx);
		return ret;
	}
	return vs1_limits(s, false);
}

static int vs1_reduce(struct vs1_power *s)
{
	int ret;

	ret = vs1_limits(s, true);
	if (!ret)
		ret = vs1_limits(s, false);
	return ret;
}

int monterey_charge_reduce(struct platform_device *pdev, const struct monterey_owner *owner,
			   unsigned int cc)
{
	struct vs1_power s = {};
	int ret;

	ret = vs1_prepare(&s, pdev, owner, cc);
	if (ret)
		return ret;
	ret = vs1_reduce(&s);
	if (ret && s.active)
		owner->isolate(owner->ctx);
	return ret;
}

/*
 * step-chg-jeita.c coalesces battery changes within five seconds. Keep the
 * same attachment, permit and register history until synchronous stop.
 * Independent fault and expiry protection must remain armed throughout.
 */
struct monterey_charge_watch {
	struct vs1_power power;
	struct power_supply *battery;
	struct notifier_block nb;
	struct delayed_work work;
	unsigned long next;
	bool failed;
};

static void vs1_charge_work(struct work_struct *work)
{
	struct monterey_charge_watch *w = container_of(to_delayed_work(work),
						      struct monterey_charge_watch, work);
	struct vs1_power *s = &w->power;
	unsigned long now = jiffies;
	int ret;

	if (w->failed)
		return;
	if (time_before(now, w->next)) {
		schedule_delayed_work(&w->work, w->next - now);
		return;
	}

	/* Latch mitigation changes only before sampling this cycle. */
	ret = vs1_refresh_permit(s, true);
	if (!ret)
		ret = pmi8998_ima_run(s->map, vs1_verify_gauge, s);
	if (!ret)
		ret = vs1_reduce(s);
	if (ret) {
		w->failed = true;
		s->owner.isolate(s->owner.ctx);
		return;
	}
	/* Check the live limits even if no battery property changed. */
	w->next = jiffies + msecs_to_jiffies(5000);
	schedule_delayed_work(&w->work, msecs_to_jiffies(5000));
}

static int vs1_charge_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct monterey_charge_watch *w = container_of(nb, struct monterey_charge_watch, nb);

	if (event == PSY_EVENT_PROP_CHANGED && data == w->battery)
		schedule_delayed_work(&w->work, 0);
	return NOTIFY_OK;
}

struct monterey_charge_watch *
monterey_charge_start(struct platform_device *pdev, struct power_supply *battery,
		      const struct monterey_owner *owner, unsigned int cc)
{
	struct monterey_charge_watch *w;
	int ret;

	if (!pdev || !battery || battery->dev.parent != &pdev->dev ||
	    battery->desc->type != POWER_SUPPLY_TYPE_BATTERY)
		return ERR_PTR(-EINVAL);
	w = kzalloc_obj(*w);
	if (!w)
		return ERR_PTR(-ENOMEM);
	ret = vs1_prepare(&w->power, pdev, owner, cc);
	if (ret)
		goto free_watch;

	w->battery = battery;
	w->nb.notifier_call = vs1_charge_event;
	INIT_DELAYED_WORK(&w->work, vs1_charge_work);
	w->next = jiffies;
	ret = power_supply_reg_notifier(&w->nb);
	if (ret)
		goto free_watch;
	/* Re-sample after subscribing to cover a racing battery change. */
	schedule_delayed_work(&w->work, 0);
	return w;

free_watch:
	kfree(w);
	return ERR_PTR(ret);
}

void monterey_charge_stop(struct monterey_charge_watch *w)
{
	power_supply_unreg_notifier(&w->nb);
	cancel_delayed_work_sync(&w->work);
	kfree(w);
}

#if IS_ENABLED(CONFIG_TYPEC_MONTEREY_SINK)
/* Match the downstream policy_engine.c timers, in milliseconds. */
#define VS1_WAIT_CAP_MS		500
#define VS1_RESPONSE_MS		26
#define VS1_TRANSITION_MS	450
#define VS1_MIN_SINK_MA		900

static int vs1_pd_check(void *ctx)
{
	struct vs1_power *s = ctx;
	int ret;

	ret = vs1_limits(s, s->active);
	if (ret)
		return ret;
	if (s->routed && (!vs1_bits(s, USB_OPTIONS, USB_AUTO_DETECT, 0) ||
			  !vs1_bits(s, USB_TAPER, USB_SW_CC, USB_SW_CC) ||
			  !vs1_bits(s, USB_CC_CONTROL, USB_CC_SELECT,
				    s->cc == 1 ? USB_CC_SELECT : 0)))
		return -EPERM;
	return vs1_refresh(s);
}

static int vs1_set_icl(struct vs1_power *s, unsigned int ua)
{
	unsigned int code = ua / CURRENT_STEP_UA;
	int ret;

	if (!code || ua > s->permit.icl_ua ||
	    (s->phase != WAIT_READY && code > s->initial_icl))
		return -ERANGE;
	ret = vs1_write(s, USB_ICL, 0xff, code);
	if (ret)
		return ret;
	s->icl = code;
	/* An unconfirmed decrease is never sufficient to send a Request. */
	return vs1_pd_check(s);
}

static int vs1_pd_begin(void *ctx, struct pmi8998_sink *phy)
{
	struct vs1_power *s = ctx;
	unsigned int cfg, actual;
	int ret;

	s->phy = phy;
	if (regmap_read(s->map, USB_ICL, &cfg) || regmap_read(s->map, MISC_ICL, &actual) ||
	    !cfg || cfg > VS1_MAX_ICL_UA / CURRENT_STEP_UA || !actual || actual > cfg ||
	    !vs1_bits(s, USB_TAPER, USB_SW_CC, 0))
		return -EPERM;

	/* A pre-existing lower input vote wins until PS_RDY. */
	s->initial_icl = min(min(cfg, actual), (unsigned int)PD_INITIAL_UA / CURRENT_STEP_UA);
	s->initial_icl = min(s->initial_icl, (unsigned int)s->permit.icl_ua / CURRENT_STEP_UA);
	ret = vs1_limits(s, true);
	if (ret)
		return ret;
	return vs1_set_icl(s, s->initial_icl * CURRENT_STEP_UA);
}

static int vs1_route_cc(struct vs1_power *s)
{
	int ret;

	if (regmap_read(s->map, USB_OPTIONS, &s->old_options) ||
	    regmap_read(s->map, USB_CC_CONTROL, &s->old_cc) ||
	    !vs1_bits(s, USB_TAPER, USB_SW_CC, 0))
		return -EIO;
	/* Source_Capabilities replaces APSD. Select CC_OUT, never source VCONN. */
	s->routed = true;
	ret = vs1_write(s, USB_OPTIONS, USB_AUTO_DETECT, 0);
	if (ret)
		return ret;
	ret = vs1_write(s, USB_CC_CONTROL, USB_CC_SELECT, s->cc == 1 ? USB_CC_SELECT : 0);
	if (ret)
		return ret;
	return vs1_write(s, USB_TAPER, USB_SW_CC, USB_SW_CC);
}

static int vs1_request(struct vs1_power *s, u32 pdo)
{
	struct pd_message request = {};
	unsigned int ma = pdo_fixed_current(pdo);
	unsigned int flags = RDO_NO_SUSPEND | RDO_USB_COMM;
	int ret;

	if (pdo_type(pdo) != PDO_TYPE_FIXED || pdo_fixed_voltage(pdo) != 5000 ||
	    !ma || ma > VS1_MAX_ICL_UA / 1000)
		return -ERANGE;
	ma = min(ma, (unsigned int)s->permit.icl_ua / 1000);
	ma -= ma % 10;
	if (ma * 1000 < CURRENT_STEP_UA)
		return -ERANGE;
	if (ma < VS1_MIN_SINK_MA)
		flags |= RDO_CAP_MISMATCH;
	s->requested_ma = ma;
	ret = vs1_set_icl(s, min(s->initial_icl * CURRENT_STEP_UA, ma * 1000));
	if (ret)
		return ret;
	ret = vs1_route_cc(s);
	if (ret)
		return ret;
	request.header = PD_HEADER_LE(PD_DATA_REQUEST, TYPEC_SINK, TYPEC_DEVICE,
				      PD_REV20, 0, 1);
	request.payload[0] = cpu_to_le32(RDO_FIXED(1, ma, max(ma, VS1_MIN_SINK_MA), flags));
	ret = pmi8998_sink_request(s->phy, &request);
	if (!ret)
		s->phase = WAIT_ACCEPT;
	return ret;
}

static int vs1_pd_rx(void *ctx, const struct pd_message *msg, unsigned int len)
{
	struct vs1_power *s = ctx;
	unsigned int hdr = le16_to_cpu(msg->header);
	unsigned int type = pd_header_type(hdr), count = pd_header_cnt(hdr);
	unsigned int id = pd_header_msgid(hdr), last = pd_header_msgid_le(s->last.header);
	int ret;

	if (len != 2 + count * 4 || len > sizeof(*msg) || (hdr & PD_HEADER_EXT_HDR) ||
	    !(hdr & PD_HEADER_PWR_ROLE) || !(hdr & PD_HEADER_DATA_ROLE) ||
	    (pd_header_rev(hdr) != PD_REV20 && pd_header_rev(hdr) != PD_REV30))
		return -EPROTO;
	if (!count && type == PD_CTRL_SOFT_RESET)
		return -ECONNRESET;
	if (s->last_len && id == last)
		return len == s->last_len && !memcmp(msg, &s->last, len) ? 1 : -EPROTO;
	if (s->last_len && (id != ((last + 1) & 7) || pd_header_rev(hdr) != PD_REV20))
		return -EPROTO;
	memcpy(&s->last, msg, len);
	s->last_len = len;

	if (s->phase == WAIT_CAPS && count && type == PD_DATA_SOURCE_CAP)
		return vs1_request(s, le32_to_cpu(msg->payload[0]));
	if (s->phase == WAIT_ACCEPT && !count && type == PD_CTRL_ACCEPT) {
		s->phase = WAIT_READY;
		return 0;
	}
	if (s->phase != WAIT_READY || count || type != PD_CTRL_PS_RDY)
		return -EPROTO;

	ret = vs1_pd_check(s);
	if (ret)
		return ret;
	ret = vs1_set_icl(s, s->requested_ma * 1000);
	if (ret)
		return ret;
	s->phase = CONTRACT;
	s->owner.contract(s->owner.ctx, s->requested_ma);
	return 0;
}

static unsigned int vs1_timeout_ms(void *ctx)
{
	struct vs1_power *s = ctx;

	switch (s->phase) {
	case WAIT_CAPS:
		return VS1_WAIT_CAP_MS;
	case WAIT_ACCEPT:
		return VS1_RESPONSE_MS;
	case WAIT_READY:
		return VS1_TRANSITION_MS;
	default:
		return 0;
	}
}

static int vs1_restore(struct vs1_power *s, unsigned int reg, unsigned int mask,
		       unsigned int val)
{
	if (regmap_update_bits(s->map, reg, mask, val) || !vs1_bits(s, reg, mask, val & mask))
		return -EIO;
	return 0;
}

static int vs1_suspend_path(struct vs1_power *s)
{
	int ret = 0;

	if (s->owner.suspend_input)
		ret = s->owner.suspend_input(s->owner.ctx, true);
	/* Preserve emergency suspend even on a failed or ineffective vote.
	 * A forced fallback must still report failure to independent isolation.
	 */
	if (!s->owner.suspend_input || ret ||
	    !vs1_bits(s, USB_CMD, USB_SUSPEND, USB_SUSPEND)) {
		if (vs1_restore(s, USB_CMD, USB_SUSPEND, USB_SUSPEND) ||
		    s->owner.suspend_input)
			return -EIO;
	}
	if (!vs1_bits(s, MISC_PATH, BIT(6) | BIT(4), BIT(6)))
		return -EIO;
	return 0;
}

static int vs1_pd_abort(void *ctx)
{
	struct vs1_power *s = ctx;
	unsigned int cfg;
	int ret;

	if (!s->active)
		return 0;
	/* The owner must guarantee exclusion for these emergency writes. */
	ret = vs1_suspend_path(s);
	if (regmap_read(s->map, USB_ICL, &cfg))
		ret = -EIO;
	else if (cfg > s->initial_icl)
		ret |= vs1_restore(s, USB_ICL, 0xff, s->initial_icl);
	/* Never switch CC pins under a live software routing override. */
	if (s->routed && !ret)
		ret = vs1_restore(s, USB_TAPER, USB_SW_CC, 0);
	if (s->routed && !ret)
		ret = vs1_restore(s, USB_CC_CONTROL, USB_CC_SELECT, s->old_cc);
	if (s->routed && !ret)
		ret = vs1_restore(s, USB_OPTIONS, USB_AUTO_DETECT, s->old_options);
	s->owner.contract(s->owner.ctx, 0);
	if (!ret)
		s->active = false;
	return ret;
}

/* Only the serialized live-contract close can reach this after a successful
 * abort. AICL may read zero while suspended. Check the programmed limit
 * first, then require the normal settled path before returning success.
 */
static int vs1_recover_input(void *ctx)
{
	struct vs1_power *s = ctx;
	unsigned int cfg, cmd;
	int ret = -EPERM;

	if (s->active || s->phase != CONTRACT || !s->owner.suspend_input ||
	    regmap_read(s->map, USB_ICL, &cfg) || !cfg || cfg > s->initial_icl ||
	    !vs1_bits(s, USB_TAPER, USB_SW_CC, 0))
		goto isolate;
	s->phy = NULL;
	s->pd = false;
	s->active = true;
	s->icl = cfg;
	s->recovering_input = true;
	ret = vs1_limits(s, false);
	if (ret)
		goto isolate;
	ret = s->owner.suspend_input(s->owner.ctx, false);
	if (ret || regmap_read(s->map, USB_CMD, &cmd))
		goto rollback;
	s->recovering_input = !!(cmd & USB_SUSPEND);
	if (vs1_limits(s, false))
		goto rollback;
	return s->recovering_input ? 1 : 0;

rollback:
	vs1_suspend_path(s);
	ret = -EIO;
isolate:
	s->owner.isolate(s->owner.ctx);
	return ret;
}

static void vs1_isolate(void *ctx)
{
	struct vs1_power *s = ctx;

	s->owner.isolate(s->owner.ctx);
}

static bool vs1_same_owner(void *ctx, void *owner, u64 generation)
{
	struct vs1_power *s = ctx;

	return s->owner.ctx == owner && generation && s->permit.generation == generation;
}

static const struct pmi8998_sink_ops vs1_ops = {
	.same_owner = vs1_same_owner,
	.recover_input = vs1_recover_input,
	.check = vs1_pd_check,
	.begin = vs1_pd_begin,
	.receive = vs1_pd_rx,
	.timeout_ms = vs1_timeout_ms,
	.abort = vs1_pd_abort,
	.isolate = vs1_isolate,
};

/* Consume the watch before PD can own the same SMB2 registers. No
 * automatic fallback on failure. The owner keeps fault protection armed.
 */
struct pmi8998_sink *monterey_charge_to_pd(struct monterey_charge_watch *w,
					   struct platform_device *phy)
{
	struct vs1_power *old = &w->power, *s;
	struct pmi8998_sink *sink;
	int ret = -ESTALE;

	power_supply_unreg_notifier(&w->nb);
	cancel_delayed_work_sync(&w->work);
	if (w->failed || !old->active || !old->owner.contract || !phy ||
	    !phy->dev.parent || dev_get_regmap(phy->dev.parent, NULL) != old->map)
		goto fail;
	ret = vs1_limits(old, false);
	if (ret)
		goto fail;
	s = devm_kzalloc(&phy->dev, sizeof(*s), GFP_KERNEL);
	if (!s) {
		ret = -ENOMEM;
		goto fail;
	}
	/* Preserve attachment, orientation, Rp, reduced limits and expiry.
	 * Leave active clear until the transport actually begins.
	 */
	s->pd = true;
	s->permit = old->permit;
	s->rp = old->rp;
	s->fcc = old->fcc;
	s->fv = old->fv;
	ret = vs1_prepare(s, phy, &old->owner, old->cc);
	if (ret)
		goto fail;
	sink = pmi8998_sink_open(phy, &vs1_ops, s);
	if (IS_ERR(sink)) {
		ret = PTR_ERR(sink);
		goto fail;
	}
	kfree(w);
	return sink;
fail:
	old->owner.isolate(old->owner.ctx);
	kfree(w);
	return ERR_PTR(ret);
}

struct pmi8998_sink *monterey_pd_start(struct platform_device *pdev,
				       const struct monterey_owner *owner, unsigned int cc)
{
	struct vs1_power *s;
	int ret;

	if (!owner || !owner->contract)
		return ERR_PTR(-EINVAL);
	s = devm_kzalloc(&pdev->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_PTR(-ENOMEM);
	s->pd = true;
	ret = vs1_prepare(s, pdev, owner, cc);
	if (ret)
		return ERR_PTR(ret);
	return pmi8998_sink_open(pdev, &vs1_ops, s);
}
#endif
