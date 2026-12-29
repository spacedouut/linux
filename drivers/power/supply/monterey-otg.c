// SPDX-License-Identifier: GPL-2.0-only
/* Quest VS1 PMI8998 source transitions. No automatic probe or role change. */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/iio/consumer.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power/monterey-otg.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/suspend.h>
#include <linux/usb/pmi8998-sink.h>
#include <linux/workqueue.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#define OTG_STATUS		0x1109
#define SOFTSTART_DONE		BIT(3)
#define OTG_RT			0x1110
#define OC_DISABLED		BIT(2)
#define OVERCURRENT		BIT(1)
#define BOOST_FAILED		BIT(0)
#define OTG_COMMAND		0x1140
#define OTG_ENABLE		BIT(0)
#define OTG_CURRENT		0x1152
#define OTG_LIMIT_1500_MA	((1500000 - 250000) / 250000)
#define OTG_CONFIG		0x1153
#define QUICKSTART		BIT(4)
#define HW_CONTROL		BIT(1)
#define OTG_ENGINE		0x11c0
#define HALT_ONE_IN_EIGHT	BIT(0)
#define BATIF_RT		0x1210
#define DC_RT			0x1410
#define MISC_TEMP		0x1606
#define MISC_PATH		0x160b
#define USB_COMMAND		0x1340
#define INPUT_SUSPEND		BIT(0)
#define DC_ENGINE		0x14c1
#define SOFTSTART_SLOW		3
#define MAX_RESTARTS		3

struct monterey_otg {
	struct regmap *map;
	struct monterey_otg_owner owner;
	struct mutex lock;
	struct delayed_work settle;
	unsigned long deadline;
	u64 generation;
	unsigned int retries;
	bool voted;
	bool driving;
	bool running;
	bool suspended;
	bool shutdown;
	bool restore_pending;
	struct notifier_block pm;
	struct notifier_block reboot;
};

static int otg_sample(struct monterey_otg *otg, int *uv)
{
	u64 id = 0;
	int ret;

	*uv = -1;
	ret = otg->owner.sample(otg->owner.ctx, &id, uv);
	if (ret)
		return ret < 0 ? ret : -EPERM;
	if (!id || *uv < 0 || (otg->generation && otg->generation != id))
		return -ESTALE;
	otg->generation = id;
	return 0;
}

static int otg_expect(struct monterey_otg *otg, unsigned int reg,
		      unsigned int mask, unsigned int value)
{
	unsigned int data;
	int ret = regmap_read(otg->map, reg, &data);

	if (ret)
		return ret;
	return (data & mask) == value ? 0 : -EIO;
}

/* SMB2 requires a per-peripheral access write for engineering registers. */
static int otg_write(struct monterey_otg *otg, unsigned int reg,
		     unsigned int mask, unsigned int value)
{
	int ret;

	if (reg == DC_ENGINE || reg == OTG_ENGINE) {
		ret = regmap_write(otg->map, (reg & 0xff00) | 0xd0, 0xa5);
		if (ret)
			return ret;
	}
	ret = regmap_update_bits(otg->map, reg, mask, value);
	if (ret)
		return ret;
	return otg_expect(otg, reg, mask, value);
}

static int otg_wait_zero(struct monterey_otg *otg)
{
	int i, ret, uv;

	for (i = 0; i < 100; i++) {
		ret = otg_sample(otg, &uv);
		if (ret)
			return ret;
		if (uv <= 800000) {
			if (i)
				msleep(100);
			return 0;
		}
		usleep_range(20000, 30000);
	}
	return -ETIMEDOUT;
}

/* Cleanup remains callable after loss of the current attachment. */
static int otg_drive_off(struct monterey_otg *otg)
{
	int ret;

	otg->running = false;
	if (!otg->driving)
		return 0;
	ret = otg_write(otg, OTG_COMMAND, OTG_ENABLE, 0);
	if (ret)
		return ret;
	ret = otg_write(otg, OTG_ENGINE, HALT_ONE_IN_EIGHT, 0);
	if (ret)
		return ret;
	otg->driving = false;
	return 0;
}

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
static int try_restore(struct monterey_otg *otg);
#endif

static int otg_stop(struct monterey_otg *otg)
{
	int ret;

	cancel_delayed_work(&otg->settle);
	ret = otg_drive_off(otg);
#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
	if (!ret && otg->restore_pending)
		ret = try_restore(otg);
#endif
	if (!ret && otg->voted)
		ret = otg->owner.suspend_input(otg->owner.ctx, false);
	if (ret) {
		otg->owner.isolate(otg->owner.ctx);
		return ret;
	}
	otg->voted = false;
	otg->generation = 0;
	otg->retries = 0;
	return 0;
}

/* A command latch alone does not prove the USB input path is off. */
static int otg_interlock(struct monterey_otg *otg)
{
	int ret;

	ret = otg_expect(otg, MISC_PATH, BIT(6) | BIT(4) | BIT(3), BIT(6));
	if (ret)
		return ret;
	ret = otg_expect(otg, BATIF_RT, GENMASK(5, 0), 0);
	if (ret)
		return ret;
	ret = otg_expect(otg, MISC_TEMP, GENMASK(6, 0), BIT(2));
	if (ret)
		return ret;
	return otg_expect(otg, DC_RT, BIT(4), 0);
}

static int otg_check(struct monterey_otg *otg, bool on)
{
	int ret;

	ret = otg_interlock(otg);
	if (ret)
		return ret;
	ret = otg_expect(otg, USB_COMMAND, INPUT_SUSPEND, INPUT_SUSPEND);
	if (ret)
		return ret;
	ret = otg_expect(otg, OTG_CONFIG, HW_CONTROL | QUICKSTART, 0);
	if (ret)
		return ret;
	ret = otg_expect(otg, OTG_COMMAND, OTG_ENABLE, on ? OTG_ENABLE : 0);
	if (ret)
		return ret;
	ret = otg_expect(otg, OTG_CURRENT, GENMASK(2, 0), OTG_LIMIT_1500_MA);
	if (ret)
		return ret;
	return otg_expect(otg, OTG_RT, BOOST_FAILED | OC_DISABLED | OVERCURRENT, 0);
}

bool monterey_otg_matches(struct monterey_otg *otg, struct regmap *map)
{
	return otg->map == map;
}

/* Checking a lost grant or a tripped source must never restart the boost. */
int monterey_otg_check_vbus(struct monterey_otg *otg)
{
	int ret, uv;

	guard(mutex)(&otg->lock);
	if (!otg->running || otg->shutdown || otg->suspended)
		return -ESHUTDOWN;
	ret = otg_sample(otg, &uv);
	if (ret || uv < 4750000)
		return ret ?: -EIO;
	return otg_check(otg, true);
}

static int otg_start(struct monterey_otg *otg)
{
	int ret, uv, i;

	ret = otg_wait_zero(otg);
	if (ret)
		return ret;
	ret = otg_check(otg, false);
	if (ret)
		return ret;
	/* A failed transfer can still have reached the peripheral. */
	otg->driving = true;
	ret = otg_write(otg, OTG_ENGINE, HALT_ONE_IN_EIGHT, HALT_ONE_IN_EIGHT);
	if (ret)
		return ret;
	ret = otg_sample(otg, &uv);
	if (ret || uv > 800000)
		return ret ?: -EBUSY;
	ret = otg_check(otg, false);
	if (ret)
		return ret;
	ret = otg_write(otg, OTG_COMMAND, OTG_ENABLE, OTG_ENABLE);
	if (ret)
		return ret;
	for (i = 0; i < 10; i++) {
		ret = otg_sample(otg, &uv);
		if (ret)
			return ret;
		ret = otg_check(otg, true);
		if (ret)
			return ret;
		if (uv >= 4750000) {
			otg->running = true;
			return 0;
		}
		usleep_range(10000, 12000);
	}
	return -ETIMEDOUT;
}

int monterey_otg_set_vbus(struct monterey_otg *otg, bool enable)
{
	int ret, uv;

	guard(mutex)(&otg->lock);
	if (!enable)
		return otg_stop(otg);
	if (otg->shutdown || otg->suspended)
		return -ESHUTDOWN;
	if (otg->restore_pending || (otg->voted && !otg->running))
		return -EBUSY;
	ret = otg_sample(otg, &uv);
	if (ret)
		goto stop;
	if (otg->running) {
		ret = otg_check(otg, true);
		if (!ret && uv >= 4750000)
			return 0;
		ret = ret ?: -EIO;
		goto stop;
	}
	ret = otg_expect(otg, OTG_COMMAND, OTG_ENABLE, 0);
	if (ret)
		goto stop;
	ret = otg_expect(otg, OTG_CONFIG, HW_CONTROL | QUICKSTART, 0);
	if (ret)
		goto stop;
	otg->voted = true;
	ret = otg->owner.suspend_input(otg->owner.ctx, true);
	if (ret)
		goto stop;
	ret = otg_expect(otg, USB_COMMAND, INPUT_SUSPEND, INPUT_SUSPEND);
	if (ret)
		goto stop;
	ret = otg_write(otg, DC_ENGINE, GENMASK(2, 0), SOFTSTART_SLOW);
	if (ret)
		goto stop;
	ret = otg_write(otg, OTG_CURRENT, GENMASK(2, 0), OTG_LIMIT_1500_MA);
	if (ret)
		goto stop;
	ret = otg_start(otg);
	if (!ret)
		return 0;
stop:
	otg_stop(otg);
	return ret;
}

static void otg_settled(struct work_struct *work)
{
	struct monterey_otg *otg = container_of(to_delayed_work(work), struct monterey_otg,
					       settle);
	int uv;

	guard(mutex)(&otg->lock);
	if (!otg->running || !otg->retries || time_before(jiffies, otg->deadline))
		return;
	if (otg_sample(otg, &uv) || uv < 4750000 ||
	    otg_expect(otg, OTG_STATUS, SOFTSTART_DONE, SOFTSTART_DONE) ||
	    otg_check(otg, true)) {
		otg_stop(otg);
		return;
	}
	otg->retries = 0;
}

int monterey_otg_fault(struct monterey_otg *otg)
{
	unsigned int status;
	int ret, i;

	guard(mutex)(&otg->lock);
	if (!otg->running)
		return 0;
	ret = regmap_read(otg->map, OTG_RT, &status);
	if (ret)
		goto stop;
	if (status & (BOOST_FAILED | OC_DISABLED)) {
		ret = -EIO;
		goto stop;
	}
	if (!(status & OVERCURRENT))
		return 0;
	ret = otg_drive_off(otg);
	if (ret)
		goto stop;
	if (++otg->retries > MAX_RESTARTS) {
		ret = -EIO;
		goto stop;
	}
	for (i = 0; i < 10; i++) {
		usleep_range(1000, 2000);
		ret = regmap_read(otg->map, OTG_RT, &status);
		if (ret)
			goto stop;
		if (status & (BOOST_FAILED | OC_DISABLED)) {
			ret = -EIO;
			goto stop;
		}
		if (!(status & OVERCURRENT))
			break;
	}
	if (i == 10) {
		ret = -ETIMEDOUT;
		goto stop;
	}
	/* Wait for discharge again instead of disabling the PMIC VBUS check. */
	ret = otg_start(otg);
	if (ret)
		goto stop;
	otg->deadline = jiffies + msecs_to_jiffies(500);
	mod_delayed_work(system_wq, &otg->settle, msecs_to_jiffies(500));
	return 0;
stop:
	otg_stop(otg);
	return ret;
}

/* Hold off new enables while draining the retry timer. Never resume a
 * previous attachment automatically. The next enable needs a fresh sample.
 */
static int otg_quiesce(struct monterey_otg *otg, bool permanent)
{
	int ret;

	scoped_guard(mutex, &otg->lock) {
		otg->shutdown |= permanent;
		otg->suspended = true;
		ret = otg_stop(otg);
	}
	cancel_delayed_work_sync(&otg->settle);
	return ret;
}

static void otg_cleanup(void *data)
{
	otg_quiesce(data, true);
}

static int otg_pm_event(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct monterey_otg *otg = container_of(nb, struct monterey_otg, pm);

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		if (otg_quiesce(otg, false))
			return NOTIFY_BAD;
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		scoped_guard(mutex, &otg->lock)
			otg->suspended = false;
		break;
	default:
		return NOTIFY_DONE;
	}
	return NOTIFY_OK;
}

static int otg_reboot(struct notifier_block *nb, unsigned long event, void *unused)
{
	struct monterey_otg *otg = container_of(nb, struct monterey_otg, reboot);

	/* Isolation is handled by otg_stop. Never block later PON callbacks. */
	if (otg_quiesce(otg, true))
		pr_err("Monterey OTG shutdown could not be confirmed\n");
	return NOTIFY_DONE;
}

static void otg_unregister_pm(void *data)
{
	struct monterey_otg *otg = data;

	unregister_pm_notifier(&otg->pm);
}

static irqreturn_t otg_overcurrent(int irq, void *data)
{
	struct monterey_otg *otg = data;
	int ret;

	/* Both edges fire. The locked handler checks live status first. */
	ret = monterey_otg_fault(otg);
	if (ret)
		pr_warn_ratelimited("Monterey OTG fault handling failed: %d\n", ret);
	return IRQ_HANDLED;
}

/* Match SMB2 debug IRQs. Only the overcurrent handler drives recovery. */
static irqreturn_t otg_status_irq(int irq, void *data)
{
	const char *name = data;

	pr_debug_ratelimited("Monterey OTG %s IRQ %d\n", name, irq);
	return IRQ_HANDLED;
}

struct monterey_otg *monterey_otg_create(struct platform_device *pdev,
					 const struct monterey_otg_owner *owner)
{
	static const char * const status_irqs[] = {
		"otg-fail", "otg-oc-dis-sw-sts", "testmode-change-detect",
	};
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	unsigned int i;
	struct monterey_otg *otg;
	u32 reg;
	int ret, irq;

	if (!owner || !owner->sample || !owner->isolate || !owner->suspend_input)
		return ERR_PTR(-EINVAL);
	if (!of_machine_is_compatible("oculus,monterey-pvt-sdc") &&
	    !of_machine_is_compatible("oculus,monterey-pvt-b-sdc"))
		return ERR_PTR(-ENODEV);
	pmic = qcom_pmic_get(dev);
	if (IS_ERR_OR_NULL(pmic) || pmic->subtype != PMI8998_SUBTYPE ||
	    device_property_read_u32(dev->parent, "reg", &reg) || reg != 2 ||
	    device_property_read_u32(dev, "reg", &reg) || reg != 0x1000)
		return ERR_PTR(-ENODEV);
	irq = platform_get_irq_byname(pdev, "otg-overcurrent");
	if (irq < 0)
		return ERR_PTR(irq);
	otg = devm_kzalloc(dev, sizeof(*otg), GFP_KERNEL);
	if (!otg)
		return ERR_PTR(-ENOMEM);
	otg->map = dev_get_regmap(dev->parent, NULL);
	if (!otg->map)
		return ERR_PTR(-ENODEV);
	otg->owner = *owner;
	mutex_init(&otg->lock);
	INIT_DELAYED_WORK(&otg->settle, otg_settled);
	/* Stop the switch while the fault IRQ and owner are still pinned. */
	ret = devm_request_threaded_irq(dev, irq, NULL, otg_overcurrent,
					IRQF_ONESHOT, "monterey-otg-oc", otg);
	if (ret)
		return ERR_PTR(ret);
	for (i = 0; i < ARRAY_SIZE(status_irqs); i++) {
		if (of_property_match_string(dev->of_node, "interrupt-names",
					     status_irqs[i]) < 0)
			continue;
		irq = platform_get_irq_byname(pdev, status_irqs[i]);
		if (irq < 0)
			return ERR_PTR(irq);
		ret = devm_request_threaded_irq(dev, irq, NULL, otg_status_irq,
						IRQF_ONESHOT, status_irqs[i],
						(void *)status_irqs[i]);
		if (ret)
			return ERR_PTR(ret);
	}
	ret = devm_add_action_or_reset(dev, otg_cleanup, otg);
	if (ret)
		return ERR_PTR(ret);
	otg->pm.notifier_call = otg_pm_event;
	ret = register_pm_notifier(&otg->pm);
	if (ret)
		return ERR_PTR(ret);
	ret = devm_add_action_or_reset(dev, otg_unregister_pm, otg);
	if (ret)
		return ERR_PTR(ret);
	otg->reboot.notifier_call = otg_reboot;
	ret = devm_register_reboot_notifier(dev, &otg->reboot);
	return ret ? ERR_PTR(ret) : otg;
}

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_OTG)
struct monterey_source {
	struct platform_device *port;
	struct iio_channel *vbus;
	struct monterey_source_ops ops;
	struct pmi8998_sink *pending_phy;
	int lane;
	struct monterey_otg *otg;
	u64 generation;
};

static int source_grant(struct monterey_source *src, unsigned long *expires)
{
	struct monterey_source_grant grant = {};
	int ret;

	ret = src->ops.refresh(src->ops.ctx, &grant);
	if (ret)
		return ret < 0 ? ret : -EPERM;
	if (!src->generation || grant.generation != src->generation ||
	    !time_before(jiffies, grant.expires))
		return -ESTALE;
	if (!grant.exclusive || !grant.protected_source || !grant.sink_idle ||
	    grant.mv != 5000 || grant.ma != 1500)
		return -EPERM;
	if (expires)
		*expires = grant.expires;
	return 0;
}

static int source_verify(struct monterey_source *src)
{
	return source_grant(src, NULL);
}

static int source_sample(void *ctx, u64 *generation, int *uv)
{
	struct monterey_source *src = ctx;
	int ret;

	ret = source_verify(src);
	if (ret)
		return ret;
	/* PMI8998 RRADC USBIN_V already scales the raw code to microvolts. */
	ret = iio_read_channel_processed(src->vbus, uv);
	if (ret < 0)
		return ret;
	/* Continuous-mode conversion can sleep across detach or expiry. */
	ret = source_verify(src);
	if (ret)
		return ret;
	/* Check live Rd even during an OC restart with VBUS discharged. */
	ret = pmi8998_source_lane(src->otg->map);
	if (ret < 0)
		return ret;
	if (ret != src->lane)
		return -ESTALE;
	*generation = src->generation;
	return 0;
}

#define TRY_CTRL		0x1368
#define TRY_UFP			BIT(2)
#define TRY_DFP			BIT(1)
#define TRY_STATUS		0x130e
#define TRY_SOURCE		BIT(7)
#define TRY_VBUS		BIT(6)
#define TRY_FAULT		(BIT(5) | BIT(2))
#define TRY_DONE		BIT(4)
#define TRY_MISC		0x1652
#define TRY_FAST		BIT(5)
#define TRY_PBS			0x16e9

/* PMI8998 TYPEC_PBS_WA_BIT applies to every VS1 PMIC revision. */
static int try_role(struct monterey_otg *otg, unsigned int role)
{
	unsigned int pbs = role == TRY_UFP ? 0 : 0xa5;
	int ret;

	ret = regmap_write(otg->map, 0x16d0, 0xa5);
	if (!ret)
		ret = regmap_write(otg->map, TRY_PBS, pbs);
	if (!ret)
		ret = otg_expect(otg, TRY_PBS, 0xff, pbs);
	return ret ?: otg_write(otg, TRY_CTRL, GENMASK(2, 0), role);
}

static int try_restore(struct monterey_otg *otg)
{
	int role, debounce;

	role = try_role(otg, 0);
	debounce = otg_write(otg, TRY_MISC, TRY_FAST, 0);
	otg->restore_pending = role || debounce;
	return otg->restore_pending ? -EUCLEAN : 0;
}

static int try_status(struct monterey_source *src, unsigned int *status)
{
	int ret = source_verify(src);

	if (!ret)
		ret = regmap_read(src->otg->map, TRY_STATUS, status);
	return ret ?: (*status & TRY_FAULT ? -EIO : 0);
}

/* Hold both role and boost locks. No VBUS drive during partner selection. */
static int try_partner(struct monterey_source *src)
{
	struct monterey_otg *otg = src->otg;
	unsigned int status;
	unsigned long expires;
	int ret;

	ret = source_grant(src, &expires);
	if (ret)
		return ret;
	/* Only start from the normal DRP setting, never adopt a forced role. */
	if (otg_expect(otg, TRY_CTRL, GENMASK(2, 0), 0) ||
	    otg_expect(otg, TRY_MISC, TRY_FAST, 0) ||
	    otg_expect(otg, TRY_PBS, 0xff, 0xa5))
		return -EBUSY;
	ret = try_role(otg, TRY_UFP);
	if (!ret)
		ret = otg_write(otg, TRY_MISC, TRY_FAST, TRY_FAST);
	if (ret)
		goto out;
	msleep(120);
	ret = try_status(src, &status);
	if (ret)
		goto out;
	if (status & TRY_VBUS) {
		ret = -EALREADY;
		goto out;
	}
	if (status & TRY_DONE) {
		ret = try_role(otg, 0);
		if (ret)
			goto out;
		/* A non-renewing grant bounds the 4.4 Rp wait. */
		do {
			if (!time_before(jiffies, expires)) {
				ret = -ESTALE;
				goto out;
			}
			ret = try_status(src, &status);
			if (ret)
				goto out;
			if (status & TRY_VBUS) {
				ret = -EALREADY;
				goto out;
			}
			usleep_range(1000, 2000);
		} while ((status & (TRY_DONE | TRY_SOURCE)) == TRY_DONE);
	}
	ret = source_verify(src);
	if (!ret)
		ret = try_role(otg, TRY_DFP);
	if (ret)
		goto out;
	msleep(80);
	ret = try_status(src, &status);
	if (!ret && (status & (TRY_DONE | TRY_SOURCE | TRY_VBUS)) !=
		    (TRY_DONE | TRY_SOURCE))
		ret = -ENOTCONN;
out:
	/* The owner retains exclusivity through cleanup, including expiry. */
	if (try_restore(otg)) {
		src->ops.isolate(src->ops.ctx);
		return -EUCLEAN;
	}
	return ret ?: source_verify(src);
}

int monterey_source_try_sink(struct monterey_otg *otg)
{
	struct monterey_source *src;

	guard(mutex)(&otg->lock);
	if (otg->owner.sample != source_sample)
		return -EPERM;
	src = otg->owner.ctx;
	if (otg->restore_pending)
		return -EUCLEAN;
	if (!src->ops.try_sink)
		return 0;
	if (otg->suspended || otg->shutdown || otg->driving || otg->running || otg->voted)
		return -EBUSY;
	return try_partner(src);
}

static int source_vote(void *ctx, bool suspend)
{
	struct monterey_source *src = ctx;

	return src->ops.suspend_input(src->ops.ctx, suspend);
}

static void source_isolate(void *ctx)
{
	struct monterey_source *src = ctx;

	src->ops.isolate(src->ops.ctx);
}

struct monterey_source *
monterey_source_bind(struct platform_device *charger, struct platform_device *port,
		     const struct monterey_source_ops *ops)
{
	struct monterey_otg_owner owner = {
		.sample = source_sample,
		.suspend_input = source_vote,
		.isolate = source_isolate,
	};
	struct monterey_source *src;

	if (!charger || !port || charger->dev.parent != port->dev.parent ||
	    !ops || !ops->refresh || !ops->suspend_input || !ops->isolate ||
	    (!!ops->offer == !!ops->pdphy) ||
	    (ops->pdphy && (!IS_ENABLED(CONFIG_TYPEC_PMI8998_SINK_PHY) ||
			    ops->pdphy->dev.parent != charger->dev.parent)))
		return ERR_PTR(-EINVAL);
	src = devm_kzalloc(&charger->dev, sizeof(*src), GFP_KERNEL);
	if (!src)
		return ERR_PTR(-ENOMEM);
	src->port = port;
	src->ops = *ops;
	src->vbus = devm_iio_channel_get(&charger->dev, "usbin_v");
	if (IS_ERR(src->vbus))
		return ERR_CAST(src->vbus);
	owner.ctx = src;
	src->otg = monterey_otg_create(charger, &owner);
	if (IS_ERR(src->otg))
		return ERR_CAST(src->otg);
	return src;
}

static int source_pd_check(void *ctx)
{
	struct monterey_source *src = ctx;

	return monterey_otg_check_vbus(src->otg) ?: source_verify(src);
}

/* No Type-C lock across PHY I/O. Detach and fault handling stay live. */
static int source_negotiate(struct monterey_source *src)
{
	int i, ret;

	for (i = 0; i < 10; i++) {
		msleep(i ? 120 : 200);
		ret = monterey_otg_check_vbus(src->otg);
		if (ret)
			return ret;
		ret = source_verify(src);
		if (ret)
			return ret;
		if (IS_ENABLED(CONFIG_TYPEC_PMI8998_SINK_PHY) && src->ops.pdphy)
			ret = pmi8998_source_offer(src->ops.pdphy, &src->pending_phy,
						   source_pd_check, source_isolate, src);
		else
			ret = src->ops.offer(src->ops.ctx, src->generation);
		if (ret != -ENOMSG)
			return ret > 0 ? -EPROTO : ret;
	}
	/* Ten unacknowledged offers with stable Rd indicate a non-PD sink. */
	return 0;
}

static int source_off(struct monterey_source *src)
{
	int ret = 0;

	if (IS_ENABLED(CONFIG_TYPEC_PMI8998_SINK_PHY) && src->pending_phy) {
		ret = pmi8998_phy_close(&src->pending_phy);
		if (ret)
			source_isolate(src);
	}
	if (pmi8998_typec_source(src->port, src->otg, false))
		return -EUCLEAN;
	return ret;
}

int monterey_source_event(struct monterey_source *src, u64 generation)
{
	int ret;

	if (!generation) {
		ret = source_off(src);
		if (!ret)
			src->generation = 0;
		return ret;
	}
	if (src->generation)
		return -EBUSY;
	src->generation = generation;
	ret = source_verify(src);
	if (ret)
		goto clear;
	ret = pmi8998_source_lane(src->otg->map);
	if (ret < 0)
		goto clear;
	src->lane = ret;
	ret = pmi8998_source_stage(src->port, src->otg, false);
	if (ret == -EUCLEAN)
		return ret;
	if (ret)
		goto clear;
	ret = source_negotiate(src);
	if (!ret)
		ret = source_verify(src);
	if (!ret)
		ret = pmi8998_source_stage(src->port, src->otg, true);
	if (!ret)
		return 0;
	if (source_off(src) || ret == -EUCLEAN)
		return -EUCLEAN;
clear:
	src->generation = 0;
	return ret;
}
#endif
