// SPDX-License-Identifier: GPL-2.0-only
/* Quest VS1 PVT. No automatic firmware takeover or charge enable. */
#include <linux/crc32.h>
#include <linux/jiffies.h>
#include <linux/log2.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power/monterey.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#include "pmi8998-ima.h"

#if IS_ENABLED(CONFIG_TYPEC_MONTEREY_SINK)
#include <linux/usb/pmi8998-sink.h>
#include <linux/usb/typec.h>
#endif

#define CHGR_STATUS1		0x1006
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

static int vs1_refresh(struct vs1_power *s)
{
	struct monterey_permit *old = &s->permit, p = {};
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

	/* A new snapshot may renew a live permit, never revive or widen it. */
	if (old->generation &&
	    (time_after_eq(jiffies, old->expires) || old->generation != p.generation ||
	     old->id_kohm != p.id_kohm || old->cycles != p.cycles ||
	     old->profile != p.profile || old->thermal_level != p.thermal_level ||
	     old->fcc_ua != p.fcc_ua || old->fv_uv != p.fv_uv || old->icl_ua != p.icl_ua))
		return -ESTALE;
#if IS_ENABLED(CONFIG_TYPEC_MONTEREY_SINK)
	if (s->phy && pmi8998_sink_faulted(s->phy))
		return -ECONNRESET;
#endif
	*old = p;
	return 0;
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

static int vs1_verify_gauge(struct vs1_power *s)
{
	u8 profile[MONTEREY_PROFILE_LEN], meta[20], check[20];
	unsigned int i, total = 0;
	int ret;

	/* Eight LE16 cycle buckets at word 75, integrity at word 79 byte 3. */
	ret = pmi8998_ima_read(s->map, 75, meta, 5);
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
	ret = pmi8998_ima_read(s->map, 24, profile, sizeof(profile) / 4);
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
	ret = pmi8998_ima_read(s->map, 75, check, 5);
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

static int vs1_check_port(struct vs1_power *s)
{
	u8 cc[6], confirm[6], chg[8], apsd[2];
	unsigned int icl;

	if (regmap_bulk_read(s->map, USB_CC, cc, sizeof(cc)) ||
	    regmap_bulk_read(s->map, CHGR_STATUS1, chg, sizeof(chg)) ||
	    regmap_bulk_read(s->map, USB_APSD, apsd, sizeof(apsd)) ||
	    regmap_read(s->map, MISC_ICL, &icl))
		return -EIO;

	/* STATUS5 and STATUS6 follow CHG_OPTION, STATUS3 and STATUS4. */
	if ((chg[0] & 7) >= 5 || (chg[1] & 0x7f) || (chg[5] & 0xf0) != 0x90 ||
	    (chg[6] & (BIT(7) | BIT(0))) || !(chg[7] & 0xf0) || (chg[7] & 0x0f) ||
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
	    !vs1_bits(s, USB_INPUT, GENMASK(5, 0), BIT(0)) ||
	    !vs1_bits(s, USB_ALLOW, 0x0f, 0) ||
	    !vs1_bits(s, USB_OPTIONS, BIT(6) | BIT(5) | BIT(2), 0) ||
	    !vs1_bits(s, USB_CC_CONTROL, BIT(3) | BIT(1) | BIT(0), 0) ||
	    !vs1_bits(s, USB_CMD, USB_SUSPEND, 0) || !vs1_bits(s, DC_RT, BIT(4), 0) ||
	    !vs1_bits(s, MISC_PATH, 0x59, 0x11) || !vs1_bits(s, MISC_AICL, 0x13, 1) ||
	    !vs1_bits(s, USB_AICL_OPTIONS, BIT(2), BIT(2)) || !icl ||
	    icl > VS1_MAX_ICL_UA / CURRENT_STEP_UA)
		return -EPERM;

	if (!s->pd && (!(apsd[0] & BIT(0)) ||
		       !(apsd[1] & 0x0f) ||
		       icl > s->permit.icl_ua / CURRENT_STEP_UA))
		return -EPERM;
	if ((!s->pd || !s->active) && !vs1_bits(s, PHY_ENABLE, BIT(0), 0))
		return -EBUSY;
	/* Do not take over SDP options or enable a current-limit override. */
	if (s->pd && (!vs1_bits(s, USB_LOAD, BIT(4), BIT(4)) ||
		      !vs1_bits(s, USB_ICL_OPTIONS, BIT(0), BIT(0)) ||
		      (s->icl && (icl > s->icl || !vs1_bits(s, USB_ICL, 0xff, s->icl)))))
		return -EPERM;
	if (regmap_bulk_read(s->map, USB_CC, confirm, sizeof(confirm)) ||
	    memcmp(cc, confirm, sizeof(cc)))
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

/* Never raise either charge setting, switch enable ownership or clear a fault. */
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
	if (lim.voltage_uv >= FV_BASE_UV + (int)target_fv * FV_STEP_UV ||
	    lim.current_ua > (int)fcc * CURRENT_STEP_UA)
		return -EPERM;

	if (!apply) {
		if (s->active && (target_fcc != fcc || target_fv != fv))
			return -ESTALE;
		return vs1_refresh(s);
	}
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
	ret = vs1_verify_gauge(s);
	if (ret) {
		owner->isolate(owner->ctx);
		return ret;
	}
	return vs1_limits(s, false);
}

int monterey_charge_reduce(struct platform_device *pdev, const struct monterey_owner *owner,
			   unsigned int cc)
{
	struct vs1_power s = {};
	int ret;

	ret = vs1_prepare(&s, pdev, owner, cc);
	if (ret)
		return ret;
	ret = vs1_limits(&s, true);
	if (!ret)
		ret = vs1_limits(&s, false);
	if (ret && s.active)
		owner->isolate(owner->ctx);
	return ret;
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

static int vs1_pd_abort(void *ctx)
{
	struct vs1_power *s = ctx;
	unsigned int cfg;
	int ret;

	if (!s->active)
		return 0;
	/* The owner must guarantee exclusion for these emergency writes. */
	ret = vs1_restore(s, USB_CMD, USB_SUSPEND, USB_SUSPEND);
	if (!vs1_bits(s, MISC_PATH, BIT(6), BIT(6)))
		ret = -EIO;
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

static void vs1_isolate(void *ctx)
{
	struct vs1_power *s = ctx;

	s->owner.isolate(s->owner.ctx);
}

static const struct pmi8998_sink_ops vs1_ops = {
	.check = vs1_pd_check,
	.begin = vs1_pd_begin,
	.receive = vs1_pd_rx,
	.timeout_ms = vs1_timeout_ms,
	.abort = vs1_pd_abort,
	.isolate = vs1_isolate,
};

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
