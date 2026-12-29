// SPDX-License-Identifier: GPL-2.0-only
/* PMI8998 SMB2 Type-C orientation and owner-controlled USB roles. */
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/usb/pmi8998-legacy.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/power/monterey-otg.h>
#include <soc/qcom/qcom-spmi-pmic.h>
#include <linux/regmap.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>

#define TYPE_C_STATUS_1		0x0b
#define UFP_RDSTD		BIT(7)
#define UFP_RD1P5		BIT(6)
#define UFP_RD3P0		BIT(5)
#define DFP_MODE		BIT(7)
#define VBUS_PRESENT		BIT(6)
#define VBUS_ERROR		BIT(5)
#define DEBOUNCE_DONE		BIT(4)
#define VCONN_OVERCURRENT	BIT(2)
#define CC_ORIENTATION		BIT(1)
#define CC_ATTACHED		BIT(0)
#define NONCOMPLIANT_LEGACY	BIT(2) /* TYPE_C_STATUS_5 */

struct pmi8998_typec {
	struct device *dev;
	struct regmap *map;
	struct typec_port *port;
	struct typec_partner *partner;
	struct usb_role_switch *role_sw;
	enum usb_role role;
	bool role_valid, dual;
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
	struct monterey_otg *otg;
	bool stopping, source_blocked;
	u8 source_lane;
#endif
	struct mutex lock;
	struct delayed_work poll;
	u32 base;
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
	struct pmi8998_legacy_owner owner;
	struct work_struct legacy;
	atomic_t cancel;
	u8 cached[5];
	bool pending, boot_pending, cycling, legacy_valid;
	bool failed, auth_changed, auth_saved, dpdm, suspended;
	bool disable_uncertain;
	int source_irq;
#endif
};

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
static struct platform_driver pmi8998_typec_driver;

#define LEGACY_APSD_STATUS	0x07
#define LEGACY_QC		BIT(1)
#define LEGACY_AUTH_DONE	BIT(2)
#define LEGACY_CABLE		BIT(3)
#define LEGACY_RT		0x10
#define LEGACY_PLUGIN		BIT(4)
#define LEGACY_APSD_CMD		0x41
#define LEGACY_RERUN		BIT(0)
#define LEGACY_SW_CTRL		0x68
#define LEGACY_DISABLE		BIT(0)
#define LEGACY_DFP_ENABLE	BIT(1)
#define LEGACY_SOURCE_IRQ	0x69
#define LEGACY_AUTH_ENABLE	BIT(2)

static int legacy_verify(struct pmi8998_typec *tc, bool disabled)
{
	struct pmi8998_legacy_owner *o = &tc->owner;
	int ret;

	if (atomic_read(&tc->cancel))
		return -ECANCELED;
	ret = o->verify(o->ctx, o->generation, disabled);
	if (atomic_read(&tc->cancel))
		return -ECANCELED;
	return ret > 0 ? -EPERM : ret;
}

static int legacy_bit(struct pmi8998_typec *tc, unsigned int reg,
		      unsigned int mask, bool on)
{
	unsigned int val, want = on ? mask : 0;
	int ret;

	ret = regmap_update_bits(tc->map, tc->base + reg, mask, want);
	if (ret)
		return ret;
	ret = regmap_read(tc->map, tc->base + reg, &val);
	return ret ?: ((val & mask) == want ? 0 : -EIO);
}

static int legacy_sample(struct pmi8998_typec *tc, u8 *cc)
{
	unsigned int rt, ctrl;
	u8 check[5];
	int ret;

	ret = legacy_verify(tc, false);
	if (ret)
		return ret;
	if (regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, cc, 5) ||
	    regmap_read(tc->map, tc->base + LEGACY_RT, &rt) ||
	    regmap_read(tc->map, tc->base + LEGACY_SW_CTRL, &ctrl) ||
	    regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, check, 5))
		return -EIO;
	if (memcmp(cc, check, 5) || (rt & GENMASK(4, 0)) != LEGACY_PLUGIN ||
	    (ctrl & (LEGACY_DISABLE | LEGACY_DFP_ENABLE)) ||
	    (cc[3] & (DFP_MODE | BIT(6) | VBUS_ERROR | DEBOUNCE_DONE |
		      VCONN_OVERCURRENT | CC_ATTACHED)) !=
	    (BIT(6) | DEBOUNCE_DONE | CC_ATTACHED))
		return -ENOTCONN;
	return legacy_verify(tc, false);
}

static int legacy_qc(struct pmi8998_typec *tc)
{
	unsigned int val;
	int ret = regmap_read(tc->map, tc->base + LEGACY_APSD_STATUS, &val);

	return ret ?: (val & LEGACY_QC ? 0 : -EOPNOTSUPP);
}

/* smblib_force_legacy_icl and smblib_get_apsd_result. The owner
 * applies the complete vote set. These are not programmed ICL values.
 */
static void legacy_vote(const u8 *cc, const u8 *apsd, struct pmi8998_legacy_vote *v)
{
	unsigned int result = apsd[1] & GENMASK(6, 0);
	bool high = cc[0] == UFP_RD3P0;

	if ((apsd[0] & LEGACY_QC) || result == (BIT(3) | BIT(5)) ||
	    result == (BIT(3) | BIT(6))) {
		v->unknown_ua = 3000000;
		return;
	}
	switch (result) {
	case BIT(0): /* SDP */
		if (cc[4] & LEGACY_CABLE) {
			v->usb_if_absent_ua = 100000;
			v->release_unknown = true;
		} else {
			v->unknown_ua = high ? 3000000 : cc[0] == UFP_RD1P5 ? 1500000 : 900000;
		}
		break;
	case BIT(1): /* OCP */
	case BIT(3): /* DCP */
		v->unknown_ua = high ? 3000000 : 1500000;
		break;
	case BIT(2): /* CDP */
		v->unknown_ua = 1500000;
		break;
	case BIT(4): /* FLOAT */
		v->unknown_ua = 100000;
		break;
	default:
		v->unknown_ua = 500000;
	}
}

static int legacy_commit(struct pmi8998_votes *b, const struct pmi8998_icl *next,
			 const u8 *cc, const u8 *apsd)
{
	unsigned int ua = next->other_ua;
	int ret;

	lockdep_assert_held(&b->lock);
	if (b->failed)
		return -EIO;
	if (next->usb)
		ua = min(ua, next->usb_ua);
	if (next->unknown)
		ua = min(ua, next->unknown_ua);
	if (next->pd_suspend || next->otg_suspend)
		ua = 0;
	ret = b->apply(b->ctx, b->generation, next, ua, cc, apsd);
	if (ret) {
		b->failed = true;
		b->isolate(b->ctx);
		return ret < 0 ? ret : -EIO;
	}
	b->live = *next;
	return 0;
}

int pmi8998_vote_input(struct pmi8998_votes *b, u64 generation,
		       enum pmi8998_client client, bool enabled, unsigned int ua)
{
	struct pmi8998_icl next;

	if (!b || !b->apply || !b->isolate || !generation || (!enabled && ua))
		return -EINVAL;
	guard(mutex)(&b->lock);
	if (generation != b->generation)
		return -ESTALE;
	next = b->live;
	switch (client) {
	case PMI8998_OTHER:
		if (!enabled)
			return -EINVAL;
		next.other_ua = ua;
		break;
	case PMI8998_USB_PSY:
		next.usb = enabled;
		next.usb_ua = ua;
		break;
	case PMI8998_PD_SUSPEND:
	case PMI8998_OTG_SUSPEND:
		if (ua)
			return -EINVAL;
		if (client == PMI8998_PD_SUSPEND)
			next.pd_suspend = enabled;
		else
			next.otg_suspend = enabled;
		break;
	default:
		return -EINVAL;
	}
	return legacy_commit(b, &next, NULL, NULL);
}

static int legacy_elect(struct pmi8998_typec *tc, const u8 *cc, const u8 *apsd,
			const struct pmi8998_legacy_vote *v, bool release, bool clear_short)
{
	struct pmi8998_legacy_owner *o = &tc->owner;
	struct pmi8998_votes *b = o->votes;
	struct pmi8998_icl next;
	int ret;

	guard(mutex)(&b->lock);
	if (b->generation != o->generation || b->ctx != o->ctx)
		return -ESTALE;
	ret = legacy_verify(tc, false);
	if (ret)
		return ret;
	next = b->live;
	if (v) {
		if (v->usb_if_absent_ua && !next.usb) {
			next.usb = true;
			next.usb_ua = v->usb_if_absent_ua;
		}
		if (v->unknown_ua) {
			next.unknown = true;
			next.unknown_ua = v->unknown_ua;
		}
		release = v->release_unknown;
	}
	if (release) {
		next.unknown = false;
		next.unknown_ua = 0;
	}
	if (clear_short)
		next.short_block = false;
	return legacy_commit(b, &next, cc, apsd);
}

static int legacy_source_status(struct pmi8998_typec *tc)
{
	struct pmi8998_legacy_vote vote = {};
	u8 apsd[2], check[2], cc[5];
	bool apply;
	int ret;

	ret = legacy_verify(tc, false);
	if (ret)
		return ret;
	ret = regmap_bulk_read(tc->map, tc->base + LEGACY_APSD_STATUS, apsd, sizeof(apsd));
	if (ret)
		return ret;
	if (apsd[0] & LEGACY_AUTH_DONE) {
		/* After QC authentication SMB2 multiplexes this interrupt
		 * with adapter voltage change. Preserve the pre-grant mask.
		 */
		tc->auth_changed = true;
		ret = legacy_bit(tc, LEGACY_SOURCE_IRQ, LEGACY_AUTH_ENABLE, false);
		if (ret)
			return ret;
	}
	ret = legacy_sample(tc, cc);
	if (ret)
		return ret;
	ret = regmap_bulk_read(tc->map, tc->base + LEGACY_APSD_STATUS, check, sizeof(check));
	if (ret || memcmp(apsd, check, sizeof(check)))
		return ret ?: -EAGAIN;
	if (tc->boot_pending) {
		if (memcmp(cc, tc->cached, 4))
			return -ESTALE;
		memcpy(cc, tc->cached, 4);
	}
	apply = (apsd[0] & BIT(0)) && !tc->legacy_valid && !(cc[4] & NONCOMPLIANT_LEGACY);
	if (apply)
		legacy_vote(cc, apsd, &vote);
	if (tc->owner.votes)
		ret = legacy_elect(tc, NULL, apsd, apply ? &vote : NULL, false, false);
	else
		ret = tc->owner.source(tc->owner.ctx, apsd[0], apsd[1],
				       apply ? &vote : NULL);
	if (!ret)
		power_supply_changed(tc->owner.usb);
	return ret;
}

static irqreturn_t legacy_source_irq(int irq, void *data)
{
	struct pmi8998_typec *tc = data;

	guard(mutex)(&tc->lock);
	if (atomic_read(&tc->cancel) || tc->failed)
		return IRQ_HANDLED;
	if (legacy_source_status(tc)) {
		tc->failed = true;
		tc->owner.isolate(tc->owner.ctx);
	}
	return IRQ_HANDLED;
}

static int legacy_restore(struct pmi8998_typec *tc)
{
	int ret = 0;

	/* Cleanup rights survive cancellation and grant expiry. An uncertain
	 * stop requires independent recovery before returning ownership.
	 */
	if (tc->disable_uncertain) {
		unsigned int ctrl;

		if (regmap_read(tc->map, tc->base + LEGACY_SW_CTRL, &ctrl) ||
		    (ctrl & LEGACY_DISABLE))
			return -EUCLEAN;
		tc->disable_uncertain = false;
	}
	if (tc->auth_changed) {
		ret = legacy_bit(tc, LEGACY_SOURCE_IRQ, LEGACY_AUTH_ENABLE, tc->auth_saved);
		if (!ret)
			tc->auth_changed = false;
	}
	if (tc->dpdm) {
		int err = tc->owner.dpdm(tc->owner.ctx, false);

		if (!err)
			tc->dpdm = false;
		else if (!ret)
			ret = err < 0 ? err : -EIO;
	}
	return ret;
}

static void legacy_work(struct work_struct *work)
{
	struct pmi8998_typec *tc = container_of(work, struct pmi8998_typec, legacy);
	struct pmi8998_legacy_owner *o = &tc->owner;
	unsigned int ctrl;
	u8 cc[5];
	bool boot, release_short;
	int ret;

	guard(mutex)(&tc->lock);
	boot = tc->boot_pending;
	if (tc->failed) {
		ret = -EIO;
		goto done;
	}
	ret = legacy_sample(tc, cc);
	if (ret)
		goto done;
	if (memcmp(cc, tc->cached, 4)) {
		ret = -ESTALE;
		goto done;
	}
	if (!boot) {
		ret = legacy_qc(tc);
		if (ret)
			goto done;
	}

	ret = legacy_verify(tc, false);
	if (ret)
		goto done;
	WRITE_ONCE(tc->cycling, true);
	tc->disable_uncertain = true;
	ret = legacy_bit(tc, LEGACY_SW_CTRL, LEGACY_DISABLE, true);
	if (ret)
		goto done;
	msleep(1000);
	ret = legacy_verify(tc, true);
	if (ret)
		goto done;
	if (regmap_read(tc->map, tc->base + LEGACY_SW_CTRL, &ctrl) ||
	    (ctrl & (LEGACY_DISABLE | LEGACY_DFP_ENABLE)) != LEGACY_DISABLE) {
		ret = -EIO;
		goto done;
	}
	ret = legacy_verify(tc, true);
	if (ret)
		goto done;
	ret = legacy_bit(tc, LEGACY_SW_CTRL, LEGACY_DISABLE, false);
	if (ret)
		goto done;
	tc->disable_uncertain = false;
	msleep(400);
	ret = legacy_sample(tc, cc);
	if (ret)
		goto done;
	if (((cc[3] ^ tc->cached[3]) & CC_ORIENTATION) ||
	    (!boot && cc[0] != tc->cached[0]) ||
	    (cc[4] & NONCOMPLIANT_LEGACY) ||
	    (cc[0] != BIT(7) && cc[0] != UFP_RD1P5 && cc[0] != UFP_RD3P0)) {
		ret = -ESTALE;
		goto done;
	}
	ret = legacy_verify(tc, false);
	if (ret)
		goto done;
	/* Keep boot status through the change callback. Only refresh STATUS5. */
	if (boot)
		memcpy(cc, tc->cached, 4);
	release_short = !boot && (!(cc[4] & LEGACY_CABLE) || tc->cached[0] != UFP_RD3P0);
	WRITE_ONCE(tc->cycling, false);
	if (o->votes)
		ret = legacy_elect(tc, cc, NULL, NULL, !boot, release_short);
	else
		ret = o->changed(o->ctx, cc, !boot, release_short);
	if (!ret) {
		if (!boot)
			tc->legacy_valid = true;
		power_supply_changed(o->usb);
	}
done:
	WRITE_ONCE(tc->cycling, false);
	tc->boot_pending = false;
	tc->pending = false;
	if (ret) {
		/* Never re-enable CC blindly after losing the attachment. */
		tc->failed = true;
		o->isolate(o->ctx);
		dev_warn(tc->dev, "legacy detection stopped: %d\n", ret);
	}
	mod_delayed_work(system_freezable_power_efficient_wq, &tc->poll, 0);
}

static int legacy_prepare_boot(struct pmi8998_typec *tc)
{
	struct pmi8998_legacy_owner *o = &tc->owner;
	unsigned int val;
	int ret;

	ret = regmap_read(tc->map, tc->base + LEGACY_SOURCE_IRQ, &val);
	if (ret)
		return ret;
	tc->dpdm = true;
	ret = o->dpdm(o->ctx, true);
	if (ret)
		return ret;
	ret = legacy_verify(tc, false);
	if (ret)
		return ret;
	tc->auth_saved = !!(val & LEGACY_AUTH_ENABLE);
	tc->auth_changed = !tc->auth_saved;
	ret = legacy_bit(tc, LEGACY_SOURCE_IRQ, LEGACY_AUTH_ENABLE, true);
	if (ret)
		return ret;
	ret = legacy_verify(tc, false);
	if (ret)
		return ret;
	/* RERUN is a command, not a persistent bit to verify or replay. */
	ret = regmap_write_bits(tc->map, tc->base + LEGACY_APSD_CMD,
				LEGACY_RERUN, LEGACY_RERUN);
	if (ret)
		return ret;
	ret = legacy_sample(tc, tc->cached);
	if (ret)
		return ret;
	tc->boot_pending = true;
	ret = o->initial_status(o->ctx, tc->cached);
	if (ret)
		return ret;
	return legacy_source_status(tc);
}

static int legacy_begin(struct platform_device *port,
			const struct pmi8998_legacy_owner *owner, bool boot)
{
	struct pmi8998_typec *tc;
	const struct qcom_spmi_pmic *pmic;
	struct device *supply;
	int irq = 0, ret;

	if (!port || !owner || !owner->usb || !owner->verify ||
	    !owner->isolate ||
	    !owner->generation || (boot && (!owner->dpdm || !owner->initial_status ||
					    !owner->ready)))
		return -EINVAL;
	if (owner->votes) {
		if (!owner->votes->apply || owner->votes->ctx != owner->ctx ||
		    owner->votes->generation != owner->generation ||
		    owner->votes->isolate != owner->isolate ||
		    owner->changed || owner->source)
			return -EINVAL;
	} else if (!owner->changed || (boot && !owner->source))
		return -EINVAL;
	guard(device)(&port->dev);
	if (port->dev.driver != &pmi8998_typec_driver.driver)
		return -ENODEV;
	tc = platform_get_drvdata(port);
	if (!tc || tc->base != 0x1300)
		return -ENODEV;
	pmic = qcom_pmic_get(tc->dev);
	supply = owner->usb->dev.parent;
	if (IS_ERR_OR_NULL(pmic) || pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2 ||
	    !supply || supply->parent != tc->dev->parent ||
	    !of_device_is_compatible(supply->of_node, "qcom,pmi8998-batt-info") ||
	    owner->usb->desc->type != POWER_SUPPLY_TYPE_USB)
		return -ENODEV;
	guard(mutex)(&tc->lock);
	if (tc->suspended || tc->pending || tc->legacy_valid || tc->failed || tc->owner.generation)
		return -EBUSY;
	if (owner->votes) {
		guard(mutex)(&owner->votes->lock);
		if (owner->votes->failed)
			return -EIO;
	}
	tc->owner = *owner;
	atomic_set(&tc->cancel, 0);
	ret = legacy_sample(tc, tc->cached);
	if (ret)
		goto fail;
	if (boot) {
		irq = platform_get_irq(port, 1);
		if (irq < 0) {
			ret = irq;
			goto fail;
		}
		ret = legacy_prepare_boot(tc);
		if (ret)
			goto fail;
		ret = request_threaded_irq(irq, NULL, legacy_source_irq,
					   IRQF_ONESHOT | IRQF_NO_AUTOEN, "pmi8998-apsd", tc);
		if (ret)
			goto fail;
		tc->source_irq = irq;
		enable_irq(irq);
		ret = tc->owner.ready(tc->owner.ctx);
		if (!ret)
			ret = legacy_source_status(tc);
		if (ret)
			goto fail;
	} else {
		ret = legacy_qc(tc);
		if (ret)
			goto fail;
	}
	ret = legacy_verify(tc, false);
	if (ret)
		goto fail;
	tc->pending = true;
	schedule_work(&tc->legacy);
	return 0;
fail:
	tc->boot_pending = false;
	if (tc->source_irq) {
		/* The threaded handler takes tc->lock. The device lock
		 * still excludes other sessions while we drain it.
		 */
		atomic_set(&tc->cancel, 1);
		mutex_unlock(&tc->lock);
		free_irq(tc->source_irq, tc);
		mutex_lock(&tc->lock);
		tc->source_irq = 0;
	}
	if (tc->dpdm || tc->auth_changed)
		tc->owner.isolate(tc->owner.ctx);
	if (legacy_restore(tc)) {
		tc->failed = true;
		return -EUCLEAN;
	}
	tc->owner = (struct pmi8998_legacy_owner){};
	return ret < 0 ? ret : -EIO;
}

int pmi8998_legacy_boot(struct platform_device *port, const struct pmi8998_legacy_owner *owner)
{
	return legacy_begin(port, owner, true);
}

int pmi8998_legacy_pd_off(struct platform_device *port, const struct pmi8998_legacy_owner *owner)
{
	return legacy_begin(port, owner, false);
}

static int legacy_cancel(struct pmi8998_typec *tc)
{
	int ret;

	atomic_set(&tc->cancel, 1);
	if (tc->source_irq) {
		free_irq(tc->source_irq, tc);
		tc->source_irq = 0;
	}
	cancel_work_sync(&tc->legacy);
	guard(mutex)(&tc->lock);
	ret = legacy_restore(tc);
	if (ret) {
		tc->owner.isolate(tc->owner.ctx);
		return ret;
	}
	tc->owner = (struct pmi8998_legacy_owner){};
	tc->boot_pending = false;
	tc->legacy_valid = false;
	tc->failed = false;
	tc->pending = false;
	return 0;
}

int pmi8998_legacy_cancel(struct platform_device *port, u64 generation)
{
	struct pmi8998_typec *tc;

	if (!port || !generation)
		return -EINVAL;
	guard(device)(&port->dev);
	if (port->dev.driver != &pmi8998_typec_driver.driver)
		return -ENODEV;
	tc = platform_get_drvdata(port);
	if (!tc || tc->owner.generation != generation)
		return -ESTALE;
	return legacy_cancel(tc);
}

static void legacy_cleanup(void *data)
{
	struct pmi8998_typec *tc = data;

	if (legacy_cancel(tc))
		dev_err(tc->dev, "legacy cleanup unconfirmed, port isolated\n");
}

static int legacy_suspend(struct device *dev)
{
	struct pmi8998_typec *tc = dev_get_drvdata(dev);

	tc->suspended = true;
	if (legacy_cancel(tc)) {
		tc->suspended = false;
		return -EIO;
	}
	return 0;
}

static int legacy_resume(struct device *dev)
{
	struct pmi8998_typec *tc = dev_get_drvdata(dev);

	tc->suspended = false;
	mod_delayed_work(system_freezable_power_efficient_wq, &tc->poll, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(legacy_pm, legacy_suspend, legacy_resume);

static void legacy_shutdown(struct platform_device *pdev)
{
	if (legacy_suspend(&pdev->dev))
		dev_err(&pdev->dev, "legacy shutdown unconfirmed, port isolated\n");
}
#endif

static enum typec_orientation pmi8998_decode_cc(u8 rp, u8 status,
					      enum typec_pwr_opmode *mode)
{
	*mode = TYPEC_PWR_MODE_USB;
	if (!(status & CC_ATTACHED) || (status & DFP_MODE))
		return TYPEC_ORIENTATION_NONE;

	/* Report Rp separately from lane selection. It cannot establish PD. */
	if ((status & DEBOUNCE_DONE) && !(status & (VBUS_ERROR | VCONN_OVERCURRENT))) {
		if (rp == UFP_RD1P5)
			*mode = TYPEC_PWR_MODE_1_5A;
		else if (rp == UFP_RD3P0)
			*mode = TYPEC_PWR_MODE_3_0A;
	}

	return status & CC_ORIENTATION ? TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL;
}

static int pmi8998_report_partner(struct pmi8998_typec *tc, u8 rp, u8 status)
{
	struct typec_partner_desc desc = {};
	struct typec_partner *partner;

	/* Only an attached UFP with a recognized source advertisement. */
	if (!(status & CC_ATTACHED) || (status & DFP_MODE) ||
	    (rp != UFP_RDSTD && rp != UFP_RD1P5 && rp != UFP_RD3P0)) {
		typec_unregister_partner(tc->partner);
		tc->partner = NULL;
		return 0;
	}

	if (tc->partner)
		return 0;

	partner = typec_register_partner(tc->port, &desc);
	if (IS_ERR(partner))
		return PTR_ERR(partner);

	tc->partner = partner;
	return 0;
}

static int pmi8998_set_usb_role(struct pmi8998_typec *tc,
				enum usb_role role)
{
	int ret;

	if (!tc->role_sw || (tc->role_valid && tc->role == role))
		return 0;

	ret = usb_role_switch_set_role(tc->role_sw, role);
	if (!ret) {
		tc->role = role;
		tc->role_valid = true;
	} else {
		tc->role_valid = false;
	}

	return ret;
}

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
static struct platform_driver pmi8998_typec_driver;

static bool pmi8998_source_cc(const u8 *cc, bool powered)
{
	u8 mask = CC_ATTACHED | DEBOUNCE_DONE | DFP_MODE | VBUS_PRESENT |
		  VBUS_ERROR | VCONN_OVERCURRENT;
	u8 expected = CC_ATTACHED | DEBOUNCE_DONE | DFP_MODE;

	if (powered)
		expected |= VBUS_PRESENT;

	/* Plain Rd only. No accessory, powered cable or VCONN handling. */
	return (cc[1] & GENMASK(3, 0)) == BIT(3) && (cc[3] & mask) == expected;
}

/* Also called under the boost lock on OC retry. Never take tc->lock here. */
int pmi8998_source_lane(struct regmap *map)
{
	u8 cc[5];
	int ret;

	ret = regmap_bulk_read(map, 0x1300 + TYPE_C_STATUS_1, cc, sizeof(cc));
	if (ret)
		return ret;
	if (!pmi8998_source_cc(cc, !!(cc[3] & VBUS_PRESENT)))
		return -ENOTCONN;
	return (cc[3] & CC_ORIENTATION) ? 2 : 1;
}

static int pmi8998_source_stop(struct pmi8998_typec *tc)
{
	int ret, role_ret;

	if (!tc->otg)
		return 0;

	tc->stopping = true;
	ret = monterey_otg_set_vbus(tc->otg, false);
	role_ret = pmi8998_set_usb_role(tc, USB_ROLE_NONE);
	if (ret || role_ret)
		return ret ?: role_ret;

	typec_unregister_partner(tc->partner);
	tc->partner = NULL;
	typec_set_data_role(tc->port, TYPEC_DEVICE);
	typec_set_pwr_role(tc->port, TYPEC_SINK);
	ret = typec_set_orientation(tc->port, TYPEC_ORIENTATION_NONE);
	if (ret)
		return ret;
	tc->otg = NULL;
	tc->stopping = false;
	return 0;
}

static int pmi8998_source_check(struct pmi8998_typec *tc, bool powered)
{
	u8 cc[5], check[5];
	int ret;

	ret = regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, cc, sizeof(cc));
	if (ret)
		return ret;
	ret = regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, check, sizeof(check));
	if (ret)
		return ret;
	if (cc[1] != check[1] || cc[3] != check[3] || !pmi8998_source_cc(cc, powered))
		return -ENOTCONN;
	if (powered) {
		if ((cc[3] & CC_ORIENTATION) != tc->source_lane)
			return -ESTALE;
		return monterey_otg_check_vbus(tc->otg);
	}

	tc->source_lane = cc[3] & CC_ORIENTATION;
	return typec_set_orientation(tc->port, tc->source_lane ?
				     TYPEC_ORIENTATION_REVERSE : TYPEC_ORIENTATION_NORMAL);
}

static int source_transition(struct platform_device *port, struct monterey_otg *otg,
			     bool on, bool prepare, bool finish)
{
	struct typec_partner_desc desc = {};
	struct typec_partner *partner;
	struct pmi8998_typec *tc;
	int ret;

	if (!port || IS_ERR_OR_NULL(otg))
		return -EINVAL;
	guard(device)(&port->dev);
	if (port->dev.driver != &pmi8998_typec_driver.driver)
		return -ENODEV;
	tc = platform_get_drvdata(port);
	if (!tc || !tc->dual || !tc->role_sw || tc->base != 0x1300)
		return -ENODEV;

	guard(mutex)(&tc->lock);
	if (tc->otg && tc->otg != otg)
		return -EBUSY;
	if (!on)
		return pmi8998_source_stop(tc);
	if (tc->source_blocked)
		return -ESHUTDOWN;
	if (!monterey_otg_matches(otg, tc->map))
		return -ENODEV;
	if (finish) {
		if (tc->otg != otg || tc->stopping || tc->partner)
			return -ENOTCONN;
		ret = pmi8998_source_check(tc, true);
		goto publish;
	}
	if (tc->otg || tc->partner || !tc->role_valid || tc->role != USB_ROLE_NONE)
		return -EBUSY;

	ret = pmi8998_source_check(tc, false);
	if (ret)
		return ret;

	if (prepare) {
		ret = monterey_source_try_sink(otg);
		if (ret == -EUCLEAN) {
			/* Keep the zero event connected to unfinished DRP recovery. */
			tc->otg = otg;
			tc->stopping = true;
			return ret;
		}
		if (ret)
			return ret;
		ret = pmi8998_source_check(tc, false);
		if (ret)
			return ret;
	}
	tc->otg = otg;
	ret = monterey_otg_set_vbus(otg, true);
	if (!ret)
		ret = pmi8998_source_check(tc, true);
	if (!ret && prepare)
		return 0;
publish:
	if (!ret)
		ret = pmi8998_set_usb_role(tc, USB_ROLE_HOST);
	/* CC IRQs wait on tc->lock while the role switch sleeps. */
	if (!ret)
		ret = pmi8998_source_check(tc, true);
	if (ret)
		goto stop;

	typec_set_pwr_role(tc->port, TYPEC_SOURCE);
	typec_set_data_role(tc->port, TYPEC_HOST);
	partner = typec_register_partner(tc->port, &desc);
	if (IS_ERR(partner)) {
		ret = PTR_ERR(partner);
		goto stop;
	}
	tc->partner = partner;
	ret = pmi8998_source_check(tc, true);
	if (ret)
		goto stop;
	return 0;
stop:
	return pmi8998_source_stop(tc) ? -EUCLEAN : ret;
}

int pmi8998_typec_source(struct platform_device *port, struct monterey_otg *otg, bool on)
{
	return source_transition(port, otg, on, false, false);
}

int pmi8998_source_stage(struct platform_device *port, struct monterey_otg *otg, bool finish)
{
	return source_transition(port, otg, true, !finish, finish);
}
#endif

static int pmi8998_update_orientation(struct pmi8998_typec *tc)
{
	enum typec_orientation orientation;
	enum typec_pwr_opmode mode;
	u8 status[5], check[5];
	enum usb_role role;
	int partner_ret, ret;

	guard(mutex)(&tc->lock);
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
	if (tc->otg) {
		if (tc->stopping)
			return pmi8998_source_stop(tc);
		ret = pmi8998_source_check(tc, true);
		if (ret)
			return pmi8998_source_stop(tc) ?: ret;
		return 0;
	}
#endif
	ret = regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, status, sizeof(status));
	if (ret)
		return ret;

	/* A transient CC edge must not reset a working SuperSpeed PHY. */
	ret = regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, check, sizeof(check));
	if (ret)
		return ret;
	if (status[0] != check[0] || status[3] != check[3] ||
	    ((status[4] ^ check[4]) & NONCOMPLIANT_LEGACY)) {
		typec_set_pwr_opmode(tc->port, TYPEC_PWR_MODE_USB);
		return 0;
	}
	if ((status[3] & (CC_ATTACHED | DFP_MODE | DEBOUNCE_DONE)) == CC_ATTACHED &&
	    !(status[3] & (VBUS_ERROR | VCONN_OVERCURRENT))) {
		typec_set_pwr_opmode(tc->port, TYPEC_PWR_MODE_USB);
		return 0;
	}

	partner_ret = pmi8998_report_partner(tc, status[0], status[3]);
	orientation = pmi8998_decode_cc(status[0], status[3], &mode);
	role = USB_ROLE_NONE;
	if (!partner_ret &&
	    (status[3] & (CC_ATTACHED | DFP_MODE | DEBOUNCE_DONE | VBUS_PRESENT |
			  VBUS_ERROR | VCONN_OVERCURRENT)) ==
	    (CC_ATTACHED | DEBOUNCE_DONE | VBUS_PRESENT) &&
	    (status[0] == UFP_RDSTD || status[0] == UFP_RD1P5 ||
	     status[0] == UFP_RD3P0))
		role = USB_ROLE_DEVICE;
	/* SMB2 ignores Rp for a noncompliant legacy cable. Preserve lane
	 * orientation while ordinary APSD reporting remains independent.
	 */
	if (status[4] & NONCOMPLIANT_LEGACY)
		mode = TYPEC_PWR_MODE_USB;
	if (role == USB_ROLE_NONE) {
		ret = pmi8998_set_usb_role(tc, role);
		if (ret)
			return ret;
	}
	if (orientation != typec_get_orientation(tc->port)) {
		ret = typec_set_orientation(tc->port, orientation);
		if (ret) {
			pmi8998_set_usb_role(tc, USB_ROLE_NONE);
			/* Retry even if the cable returns to its previous direction. */
			typec_set_pwr_opmode(tc->port, TYPEC_PWR_MODE_USB);
			typec_set_orientation(tc->port, TYPEC_ORIENTATION_NONE);
			return ret;
		}
	}
	typec_set_pwr_opmode(tc->port, mode);
	if (role == USB_ROLE_DEVICE)
		return pmi8998_set_usb_role(tc, role);
	return partner_ret;
}

/* Firmware may mask CC events. Leave USBIN interrupt enables untouched. */
static void pmi8998_typec_poll(struct work_struct *work)
{
	struct pmi8998_typec *tc = container_of(to_delayed_work(work),
					       struct pmi8998_typec, poll);
	int ret;

	ret = pmi8998_update_orientation(tc);
	if (ret)
		dev_err_ratelimited(tc->dev, "CC sample failed: %d\n", ret);
	queue_delayed_work(system_freezable_power_efficient_wq, &tc->poll, HZ);
}

static irqreturn_t pmi8998_typec_irq(int irq, void *data)
{
	struct pmi8998_typec *tc = data;
	int ret;

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
	if (READ_ONCE(tc->cycling))
		return IRQ_HANDLED;
#endif
	ret = pmi8998_update_orientation(tc);
	if (ret)
		dev_err_ratelimited(tc->dev, "Type-C update failed: %d\n", ret);

	return IRQ_HANDLED;
}

static void pmi8998_unregister_port(void *data)
{
	struct pmi8998_typec *tc = data;

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
	if (pmi8998_source_stop(tc))
		dev_err(tc->dev, "source teardown unconfirmed\n");
#endif
	pmi8998_set_usb_role(tc, USB_ROLE_NONE);
	typec_unregister_partner(tc->partner);
	typec_unregister_port(tc->port);
}

static void pmi8998_put_role_switch(void *data)
{
	struct pmi8998_typec *tc = data;

	usb_role_switch_put(tc->role_sw);
}

static int pmi8998_typec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct typec_capability cap = {
		.orientation_aware = true,
		.no_mode_control = true,
		.usb_capability = USB_CAPABILITY_USB2 | USB_CAPABILITY_USB3,
	};
	struct pmi8998_typec *tc;
	int irq, ret;

	tc = devm_kzalloc(dev, sizeof(*tc), GFP_KERNEL);
	if (!tc)
		return -ENOMEM;

	tc->dev = dev;
	mutex_init(&tc->lock);
	tc->map = dev_get_regmap(dev->parent, NULL);
	if (!tc->map)
		return -ENODEV;

	ret = device_property_read_u32(dev, "reg", &tc->base);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	struct fwnode_handle *connector __free(fwnode_handle) =
		device_get_named_child_node(dev, "connector");
	if (!connector)
		return -EINVAL;

	ret = typec_get_fw_cap(&cap, connector);
	if (ret)
		return ret;
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
	tc->dual = cap.type == TYPEC_PORT_DRP && cap.data == TYPEC_PORT_DRD &&
		   cap.prefer_role == TYPEC_SINK;
#endif
	if (!tc->dual && (cap.type != TYPEC_PORT_SNK || cap.data != TYPEC_PORT_UFP))
		return -EINVAL;

	/*
	 * The board may opt in to a standard DWC3 role switch from the
	 * connector node. Firmware-managed ports without a switch keep their
	 * existing fixed-device behavior.
	 */
	tc->role_sw = fwnode_usb_role_switch_get(connector);
	if (IS_ERR(tc->role_sw))
		return dev_err_probe(dev, PTR_ERR(tc->role_sw),
				     "getting USB role switch\n");
	if (tc->dual && !tc->role_sw)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, pmi8998_put_role_switch, tc);
	if (ret)
		return ret;

	tc->port = typec_register_port(dev, &cap);
	if (IS_ERR(tc->port))
		return dev_err_probe(dev, PTR_ERR(tc->port), "registering port\n");

	ret = devm_add_action_or_reset(dev, pmi8998_unregister_port, tc);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, irq, NULL, pmi8998_typec_irq,
					IRQF_ONESHOT, dev_name(dev), tc);
	if (ret)
		return dev_err_probe(dev, ret, "requesting Type-C interrupt\n");

	ret = devm_delayed_work_autocancel(dev, &tc->poll, pmi8998_typec_poll);
	if (ret)
		return ret;

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
	INIT_WORK(&tc->legacy, legacy_work);
	ret = devm_add_action_or_reset(dev, legacy_cleanup, tc);
	if (ret)
		return ret;
#endif
	platform_set_drvdata(pdev, tc);
	/* Retry transient read or switch errors even without a new edge. */
	ret = pmi8998_update_orientation(tc);
	if (ret)
		dev_warn(dev, "initial CC sample failed: %d\n", ret);
	queue_delayed_work(system_freezable_power_efficient_wq, &tc->poll, HZ);
	return 0;
}

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
/* The boost notifier alone cannot withdraw the DWC3 host role. */
static int pmi8998_source_suspend(struct device *dev)
{
	struct pmi8998_typec *tc = dev_get_drvdata(dev);
	int ret;

	guard(mutex)(&tc->lock);
	ret = pmi8998_source_stop(tc);

	/* Failed suspend has no matching resume. Stop retries stay enabled. */
	tc->source_blocked = !ret;
	return ret;
}

static int pmi8998_source_resume(struct device *dev)
{
	struct pmi8998_typec *tc = dev_get_drvdata(dev);

	guard(mutex)(&tc->lock);
	tc->source_blocked = false;
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(source_pm, pmi8998_source_suspend, pmi8998_source_resume);

static void pmi8998_source_shutdown(struct platform_device *pdev)
{
	if (pmi8998_source_suspend(&pdev->dev))
		dev_err(&pdev->dev, "source shutdown unconfirmed\n");
}
#endif

static const struct of_device_id pmi8998_typec_match[] = {
	{ .compatible = "qcom,pmi8998-typec" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmi8998_typec_match);

static struct platform_driver pmi8998_typec_driver = {
	.probe = pmi8998_typec_probe,
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
	.shutdown = legacy_shutdown,
#elif IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
	.shutdown = pmi8998_source_shutdown,
#endif
	.driver = {
		.name = "pmi8998-typec",
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
		.pm = pm_sleep_ptr(&legacy_pm),
#elif IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
		.pm = pm_sleep_ptr(&source_pm),
#endif
		.of_match_table = pmi8998_typec_match,
	},
};
module_platform_driver(pmi8998_typec_driver);

MODULE_DESCRIPTION("Qualcomm PMI8998 USB Type-C orientation");
MODULE_LICENSE("GPL");
