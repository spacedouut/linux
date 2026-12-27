// SPDX-License-Identifier: GPL-2.0-only
/* PMI8998 PD PHY. A board policy must own the port before opening it. */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/pmi8998-sink.h>
#include <linux/workqueue.h>
#include <soc/qcom/qcom-spmi-pmic.h>

#include "tcpm/qcom/qcom_pmic_typec_pdphy.h"

#define PHY_BASE	0x1700
#define PHY_TRIM3	0x17f3
#define PHY_REG(name)	(PHY_BASE + USB_PDPHY_##name##_REG)

static const char * const irq_names[] = {
	"sig-tx", "sig-rx", "msg-tx", "msg-rx", "msg-tx-failed",
	"msg-tx-discarded", "msg-rx-discarded",
};

struct pmi8998_sink {
	struct device *dev;
	struct regmap *map;
	struct regulator *vdd;
	const struct pmi8998_sink_ops *ops;
	void *ctx;
	/* Serialize the owner callbacks, receive path, timeout and teardown. */
	struct mutex lock;
	struct delayed_work timer;
	struct completion tx;
	atomic_t result;
	atomic_t fault;
	unsigned long deadline;
	ktime_t rx_start;
	int irq[ARRAY_SIZE(irq_names)];
	unsigned int config;
	bool armed, powered, loaded, owned, started, receiving, waiting;
};

/* Require the vendor trim already installed and an idle, released PHY. */
static int sink_idle(struct pmi8998_sink *p)
{
	unsigned int en, tx, rx, filter, bist, trim;

	if (regmap_read(p->map, PHY_REG(EN_CONTROL), &en) ||
	    regmap_read(p->map, PHY_REG(TX_CONTROL), &tx) ||
	    regmap_read(p->map, PHY_REG(RX_ACKNOWLEDGE), &rx) ||
	    regmap_read(p->map, PHY_REG(FRAME_FILTER), &filter) ||
	    regmap_read(p->map, PHY_REG(BIST_MODE), &bist) ||
	    regmap_read(p->map, PHY_TRIM3, &trim) ||
	    regmap_read(p->map, PHY_REG(MSG_CONFIG), &p->config))
		return -EIO;
	if (en || tx || rx || filter || bist || trim != 2)
		return -EBUSY;
	return 0;
}

static int sink_running(struct pmi8998_sink *p)
{
	unsigned int cfg, en, filter;

	if (regmap_read(p->map, PHY_REG(MSG_CONFIG), &cfg) ||
	    regmap_read(p->map, PHY_REG(EN_CONTROL), &en) ||
	    regmap_read(p->map, PHY_REG(FRAME_FILTER), &filter))
		return -EIO;
	if ((cfg & 0xf) != PD_REV20 || en != CONTROL_ENABLE ||
	    filter != (FRAME_FILTER_EN_HARD_RESET | FRAME_FILTER_EN_SOP))
		return -EPROTO;
	return 0;
}

static int sink_enable(struct pmi8998_sink *p)
{
	int ret;

	p->owned = true;
	ret = regmap_update_bits(p->map, PHY_REG(MSG_CONFIG),
				 MSG_CONFIG_PORT_DATA_ROLE | MSG_CONFIG_PORT_POWER_ROLE |
				 MSG_CONFIG_SPEC_REV_MASK, PD_REV20);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(EN_CONTROL), 0);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(EN_CONTROL), CONTROL_ENABLE);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(FRAME_FILTER),
			   FRAME_FILTER_EN_HARD_RESET | FRAME_FILTER_EN_SOP);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(RX_ACKNOWLEDGE), 0);
	return ret ?: sink_running(p);
}

static int sink_read(struct pmi8998_sink *p, struct pd_message *msg)
{
	unsigned int size, status, token;
	int ret;

	/* A stale IRQ must never replay a buffer already returned to hardware. */
	ret = regmap_read(p->map, PHY_REG(RX_ACKNOWLEDGE), &token);
	if (ret || token != RX_BUFFER_TOKEN)
		return ret ?: -ENODATA;
	ret = regmap_read(p->map, PHY_REG(RX_SIZE), &size);
	if (ret)
		return ret;
	if (size < 1 || size > USB_PDPHY_MAX_DATA_OBJ_LEN + 1)
		return -EMSGSIZE;
	ret = regmap_read(p->map, PHY_REG(RX_STATUS), &status);
	if (ret)
		return ret;
	if (status & RX_FRAME_TYPE)
		return -EPROTO;
	ret = regmap_bulk_read(p->map, PHY_REG(RX_BUFFER), msg, size + 1);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(RX_ACKNOWLEDGE), 0);
	if (ret)
		return ret;
	if (size != 1 + 4 * pd_header_cnt_le(msg->header))
		return -EPROTO;
	return size + 1;
}

static bool sink_expired(struct pmi8998_sink *p)
{
	return p->waiting && time_after_eq(jiffies, p->deadline);
}

static int sink_stage(struct pmi8998_sink *p, const struct pd_message *msg)
{
	unsigned int pending;
	int ret;

	if (msg->header != PD_HEADER_LE(PD_DATA_REQUEST, TYPEC_SINK, TYPEC_DEVICE,
					PD_REV20, 0, 1) ||
	    (le32_to_cpu(msg->payload[0]) >> 28) != 1)
		return -EINVAL;
	ret = regmap_read(p->map, PHY_REG(RX_ACKNOWLEDGE), &pending);
	if (ret || pending)
		return ret ?: -EBUSY;
	ret = regmap_bulk_write(p->map, PHY_REG(TX_BUFFER_HDR), &msg->header, 2);
	if (ret)
		return ret;
	ret = regmap_bulk_write(p->map, PHY_REG(TX_BUFFER_DATA), msg->payload, 4);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(TX_SIZE), 5);
	if (ret)
		return ret;
	ret = regmap_write(p->map, PHY_REG(TX_CONTROL), 0);
	if (ret)
		return ret;
	usleep_range(2, 3);
	return 0;
}

bool pmi8998_sink_faulted(struct pmi8998_sink *p)
{
	lockdep_assert_held(&p->lock);
	return atomic_read(&p->fault) || sink_expired(p);
}

int pmi8998_sink_request(struct pmi8998_sink *p, const struct pd_message *msg)
{
	int ret;

	lockdep_assert_held(&p->lock);
	if (!p->receiving || pmi8998_sink_faulted(p))
		return -ESHUTDOWN;
	ret = p->ops->check(p->ctx);
	if (ret)
		return ret;
	ret = sink_running(p);
	if (ret)
		return ret;
	ret = sink_stage(p, msg);
	if (ret)
		return ret;
	/* Do not send a stale Request after slow owner or SPMI checks. */
	if (ktime_ms_delta(ktime_get(), p->rx_start) >= RECEIVER_RESPONSE_TIME)
		return -ETIMEDOUT;
	reinit_completion(&p->tx);
	atomic_set(&p->result, -EINPROGRESS);
	if (pmi8998_sink_faulted(p))
		return -ECONNRESET;
	ret = regmap_write(p->map, PHY_REG(TX_CONTROL),
			   TX_CONTROL_RETRY_COUNT(3) | TX_CONTROL_SEND_MSG);
	if (ret)
		return ret;
	if (!wait_for_completion_timeout(&p->tx, msecs_to_jiffies(RECEIVER_RESPONSE_TIME)))
		return -ETIMEDOUT;
	return atomic_read(&p->fault) ? -ECONNRESET : atomic_read(&p->result);
}

static int sink_quiesce(struct pmi8998_sink *p)
{
	int ret = 0, i;

	lockdep_assert_held(&p->lock);
	atomic_set(&p->fault, 1);
	cancel_delayed_work(&p->timer);
	p->waiting = false;
	p->deadline = 0;
	if (p->armed) {
		p->armed = false;
		for (i = 0; i < ARRAY_SIZE(irq_names); i++)
			disable_irq_nosync(p->irq[i]);
	}
	if (p->started) {
		ret = p->ops->abort(p->ctx);
		if (!ret)
			p->started = false;
	}
	if (p->owned) {
		unsigned int val;
		int err;

		err = regmap_write(p->map, PHY_REG(FRAME_FILTER), 0);
		err |= regmap_write(p->map, PHY_REG(TX_CONTROL), 0);
		err |= regmap_write(p->map, PHY_REG(EN_CONTROL), 0);
		err |= regmap_write(p->map, PHY_REG(RX_ACKNOWLEDGE), 0);
		err |= regmap_update_bits(p->map, PHY_REG(MSG_CONFIG), 0xf, p->config);
		if (err || regmap_read(p->map, PHY_REG(EN_CONTROL), &val) || val ||
		    regmap_read(p->map, PHY_REG(FRAME_FILTER), &val) || val ||
		    regmap_read(p->map, PHY_REG(MSG_CONFIG), &val) || val != p->config)
			return -EIO;
		p->owned = false;
	}
	if (p->powered) {
		if (regulator_disable(p->vdd))
			return -EIO;
		p->powered = false;
	}
	if (p->loaded) {
		if (regulator_set_load(p->vdd, 0) < 0)
			return -EIO;
		p->loaded = false;
	}
	return ret;
}

static int sink_shutdown(struct pmi8998_sink *p)
{
	int ret = sink_quiesce(p);

	if (ret)
		p->ops->isolate(p->ctx);
	return ret;
}

static void sink_arm_timer(struct pmi8998_sink *p)
{
	unsigned int ms = p->ops->timeout_ms(p->ctx);

	p->waiting = !!ms;
	if (!ms) {
		/* Backstop only. The owner must signal detach immediately. */
		mod_delayed_work(system_wq, &p->timer, HZ);
		p->deadline = 0;
		return;
	}
	p->deadline = jiffies + msecs_to_jiffies(ms);
	mod_delayed_work(system_wq, &p->timer, msecs_to_jiffies(ms));
}

static void sink_timeout(struct work_struct *work)
{
	struct pmi8998_sink *p = container_of(to_delayed_work(work),
					      struct pmi8998_sink, timer);
	int ret;

	guard(mutex)(&p->lock);
	if (!p->armed)
		return;
	if (p->waiting && !sink_expired(p) && !atomic_read(&p->fault))
		return;
	if (!p->waiting && !atomic_read(&p->fault) &&
	    !sink_running(p) && !p->ops->check(p->ctx)) {
		mod_delayed_work(system_wq, &p->timer, HZ);
		return;
	}
	ret = sink_shutdown(p);
	dev_warn(p->dev, "PD timeout or lost interlock, cleanup returned %d\n", ret);
}

static irqreturn_t sink_irq(int irq, void *data)
{
	struct pmi8998_sink *p = data;
	struct pd_message msg = {};
	ktime_t start = ktime_get();
	int cleanup, len, ret = -ECONNRESET;

	/* TX completion must never wait for the RX thread holding lock. */
	if (irq == p->irq[PMIC_PDPHY_MSG_TX_IRQ]) {
		if (atomic_cmpxchg(&p->result, -EINPROGRESS, 0) == -EINPROGRESS)
			complete(&p->tx);
		return IRQ_HANDLED;
	}
	if (irq != p->irq[PMIC_PDPHY_MSG_RX_IRQ]) {
		atomic_set(&p->fault, 1);
		if (atomic_cmpxchg(&p->result, -EINPROGRESS, -EIO) == -EINPROGRESS)
			complete(&p->tx);
	}

	guard(mutex)(&p->lock);
	if (!p->armed)
		return IRQ_HANDLED;
	if (pmi8998_sink_faulted(p))
		goto abort;
	p->rx_start = start;
	ret = sink_running(p);
	if (!ret)
		ret = p->ops->check(p->ctx);
	if (ret)
		goto abort;
	len = sink_read(p, &msg);
	if (len < 0 || pmi8998_sink_faulted(p)) {
		ret = len < 0 ? len : -ECONNRESET;
		goto abort;
	}
	p->receiving = true;
	ret = p->ops->receive(p->ctx, &msg, len);
	p->receiving = false;
	if (ret < 0 || pmi8998_sink_faulted(p))
		goto abort;
	if (!ret)
		sink_arm_timer(p);
	return IRQ_HANDLED;
abort:
	cleanup = sink_shutdown(p);
	dev_warn(p->dev, "PD stopped (%d), cleanup returned %d\n", ret, cleanup);
	return IRQ_HANDLED;
}

int pmi8998_sink_stop(struct pmi8998_sink *p)
{
	int ret, i;

	atomic_set(&p->fault, 1);
	if (atomic_cmpxchg(&p->result, -EINPROGRESS, -ESHUTDOWN) == -EINPROGRESS)
		complete(&p->tx);
	mutex_lock(&p->lock);
	ret = sink_shutdown(p);
	mutex_unlock(&p->lock);
	for (i = 0; i < ARRAY_SIZE(irq_names); i++)
		synchronize_irq(p->irq[i]);
	cancel_delayed_work_sync(&p->timer);
	return ret;
}

static void sink_release(void *data)
{
	struct pmi8998_sink *p = data;

	if (pmi8998_sink_stop(p))
		dev_err(p->dev, "PD cleanup failed\n");
}

struct pmi8998_sink *pmi8998_sink_open(struct platform_device *pdev,
				       const struct pmi8998_sink_ops *ops, void *ctx)
{
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	struct pmi8998_sink *p;
	int i, ret, uv;
	u32 base;

	if (!ops || !ops->check || !ops->begin || !ops->abort ||
	    !ops->timeout_ms || !ops->receive || !ops->isolate)
		return ERR_PTR(-EINVAL);
	if (device_property_read_u32(dev, "reg", &base) || base != PHY_BASE ||
	    device_property_read_u32(dev->parent, "reg", &base) || base != 2)
		return ERR_PTR(-EINVAL);
	pmic = qcom_pmic_get(dev);
	if (IS_ERR_OR_NULL(pmic) || pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2)
		return ERR_PTR(-ENODEV);
	ret = ops->check(ctx);
	if (ret)
		return ERR_PTR(ret);
	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return ERR_PTR(-ENOMEM);
	p->dev = dev;
	p->map = dev_get_regmap(dev->parent, NULL);
	if (!p->map)
		return ERR_PTR(-ENODEV);
	p->ctx = ctx;
	p->ops = ops;
	mutex_init(&p->lock);
	init_completion(&p->tx);
	INIT_DELAYED_WORK(&p->timer, sink_timeout);
	ret = sink_idle(p);
	if (ret)
		return ERR_PTR(ret);
	p->vdd = devm_regulator_get(dev, "vdd-pdphy");
	if (IS_ERR(p->vdd))
		return ERR_CAST(p->vdd);
	uv = regulator_get_voltage(p->vdd);
	if (uv < VDD_PDPHY_VOL_MIN || uv > VDD_PDPHY_VOL_MAX ||
	    regulator_is_enabled(p->vdd) <= 0)
		return ERR_PTR(-ENODEV);
	for (i = 0; i < ARRAY_SIZE(irq_names); i++) {
		p->irq[i] = platform_get_irq_byname(pdev, irq_names[i]);
		if (p->irq[i] < 0)
			return ERR_PTR(p->irq[i]);
		ret = devm_request_threaded_irq(dev, p->irq[i], NULL, sink_irq,
						IRQF_NO_AUTOEN | IRQF_ONESHOT, irq_names[i], p);
		if (ret)
			return ERR_PTR(ret);
	}
	ret = devm_add_action_or_reset(dev, sink_release, p);
	if (ret)
		return ERR_PTR(ret);

	guard(mutex)(&p->lock);
	ret = ops->check(ctx);
	if (ret)
		return ERR_PTR(ret);
	p->started = true;
	ret = ops->begin(ctx, p);
	if (ret)
		goto fail;
	ret = regulator_set_load(p->vdd, VDD_PDPHY_HPM_LOAD);
	if (ret < 0)
		goto fail;
	p->loaded = true;
	ret = regulator_enable(p->vdd);
	if (ret)
		goto fail;
	p->powered = true;
	ret = ops->check(ctx);
	if (!ret)
		ret = sink_idle(p);
	if (!ret)
		ret = sink_enable(p);
	if (ret)
		goto fail;
	p->armed = true;
	sink_arm_timer(p);
	for (i = 0; i < ARRAY_SIZE(irq_names); i++)
		enable_irq(p->irq[i]);
	return p;
fail:
	if (sink_shutdown(p)) {
		dev_err(dev, "PD rollback failed\n");
		return ERR_PTR(-EIO);
	}
	return ERR_PTR(ret);
}
