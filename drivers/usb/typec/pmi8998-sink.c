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
#include <linux/usb/pmi8998-legacy.h>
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
	struct completion tx, rx;
	void *group;
	bool source, stopping;
	struct work_struct ready_work;
	int (*source_check)(void *);
	void (*source_isolate)(void *);
	unsigned int tx_id, sink_ma;
	struct pd_message last_rx;
	bool late_irq;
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

static unsigned int phy_config(struct pmi8998_sink *p)
{
	return PD_REV20 | (p->source ? MSG_CONFIG_PORT_DATA_ROLE | MSG_CONFIG_PORT_POWER_ROLE : 0);
}

static int sink_running(struct pmi8998_sink *p)
{
	unsigned int cfg, en, filter;

	if (regmap_read(p->map, PHY_REG(MSG_CONFIG), &cfg) ||
	    regmap_read(p->map, PHY_REG(EN_CONTROL), &en) ||
	    regmap_read(p->map, PHY_REG(FRAME_FILTER), &filter))
		return -EIO;
	if ((cfg & 0xf) != phy_config(p) || en != CONTROL_ENABLE ||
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
				 MSG_CONFIG_SPEC_REV_MASK, phy_config(p));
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

static int phy_stage(struct pmi8998_sink *p, const struct pd_message *msg)
{
	unsigned int pending, len = pd_header_cnt_le(msg->header) * 4;
	int ret;

	ret = regmap_read(p->map, PHY_REG(RX_ACKNOWLEDGE), &pending);
	if (ret || pending)
		return ret ?: -EBUSY;
	ret = regmap_bulk_write(p->map, PHY_REG(TX_BUFFER_HDR), &msg->header, 2);
	if (ret)
		return ret;
	if (len) {
		ret = regmap_bulk_write(p->map, PHY_REG(TX_BUFFER_DATA), msg->payload, len);
		if (ret)
			return ret;
	}
	ret = regmap_write(p->map, PHY_REG(TX_SIZE), 1 + len);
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

static int phy_send(struct pmi8998_sink *p, const struct pd_message *msg, bool responding)
{
	int ret;

	ret = phy_stage(p, msg);
	if (ret)
		return ret;
	/* Do not send a late response after slow owner or SPMI checks. */
	if (responding && ktime_ms_delta(ktime_get(), READ_ONCE(p->rx_start)) >= RECEIVER_RESPONSE_TIME)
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
	if (msg->header != PD_HEADER_LE(PD_DATA_REQUEST, TYPEC_SINK, TYPEC_DEVICE,
					PD_REV20, 0, 1) ||
	    (le32_to_cpu(msg->payload[0]) >> 28) != 1)
		return -EINVAL;
	ret = phy_send(p, msg, true);
	if (!ret) {
		p->sink_ma = rdo_op_current(le32_to_cpu(msg->payload[0]));
		p->tx_id = 1;
	}
	return ret;
}

/* After PS_RDY the transport owns SOP sequencing until teardown. */
static int sink_ready_rx(struct pmi8998_sink *p, const struct pd_message *msg)
{
	unsigned int id = pd_header_msgid_le(msg->header);
	unsigned int last = pd_header_msgid_le(p->last_rx.header);
	unsigned int type = pd_header_type(le16_to_cpu(msg->header));
	struct pd_message reply = {};
	int ret;

	if (id == last)
		return memcmp(msg, &p->last_rx, sizeof(*msg)) ? -EPROTO : 1;
	if (id != ((last + 1) & PD_HEADER_ID_MASK) ||
	    msg->header != PD_HEADER_LE(type, TYPEC_SOURCE, TYPEC_HOST, PD_REV20, id, 0))
		return -EPROTO;

	switch (type) {
	case PD_CTRL_GET_SINK_CAP:
		/* Advertise only the operating current already granted at 5 V. */
		if (!p->sink_ma)
			return -EPROTO;
		reply.header = PD_HEADER_LE(PD_DATA_SINK_CAP, TYPEC_SINK, TYPEC_DEVICE,
					    PD_REV20, p->tx_id, 1);
		reply.payload[0] = cpu_to_le32(PDO_FIXED(5000, p->sink_ma, PDO_FIXED_USB_COMM));
		break;
	case PD_CTRL_GET_SOURCE_CAP:
	case PD_CTRL_DR_SWAP:
	case PD_CTRL_PR_SWAP:
	case PD_CTRL_VCONN_SWAP:
		/* A sink grant confers no source, host or VCONN permission. */
		reply.header = PD_HEADER_LE(PD_CTRL_REJECT, TYPEC_SINK, TYPEC_DEVICE,
					    PD_REV20, p->tx_id, 0);
		break;
	default:
		return -EPROTO;
	}

	ret = p->ops->check(p->ctx);
	if (!ret)
		ret = sink_running(p);
	if (!ret)
		ret = phy_send(p, &reply, true);
	if (!ret)
		p->tx_id = (p->tx_id + 1) & PD_HEADER_ID_MASK;
	return ret;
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

	if (ret && !p->source)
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
	if (!p->armed) {
		p->late_irq = true;
		return IRQ_HANDLED;
	}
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
	if (p->waiting) {
		p->receiving = true;
		ret = p->ops->receive(p->ctx, &msg, len);
		p->receiving = false;
	} else {
		ret = sink_ready_rx(p, &msg);
	}
	if (ret < 0 || pmi8998_sink_faulted(p))
		goto abort;
	if (!ret) {
		p->last_rx = msg;
		sink_arm_timer(p);
	}
	return IRQ_HANDLED;
abort:
	cleanup = sink_shutdown(p);
	dev_warn(p->dev, "PD stopped (%d), cleanup returned %d\n", ret, cleanup);
	return IRQ_HANDLED;
}

static void sink_drain(struct pmi8998_sink *p)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(irq_names); i++)
		synchronize_irq(p->irq[i]);
	cancel_delayed_work_sync(&p->timer);
	if (p->source)
		cancel_work_sync(&p->ready_work);
}

int pmi8998_sink_stop(struct pmi8998_sink *p)
{
	int ret;

	if (p->source) {
		WRITE_ONCE(p->stopping, true);
		complete(&p->rx);
	}
	atomic_set(&p->fault, 1);
	if (atomic_cmpxchg(&p->result, -EINPROGRESS, -ESHUTDOWN) == -EINPROGRESS)
		complete(&p->tx);
	mutex_lock(&p->lock);
	ret = sink_shutdown(p);
	mutex_unlock(&p->lock);
	sink_drain(p);
	return ret;
}

#if IS_ENABLED(CONFIG_TYPEC_PMI8998_LEGACY)
int pmi8998_sink_fallback(struct pmi8998_sink *phy, struct platform_device *port,
			  const struct pmi8998_legacy_owner *owner)
{
	int ret;

	if (!phy || !port || !owner || port->dev.parent != phy->dev->parent)
		return -EINVAL;
	scoped_guard(mutex, &phy->lock) {
		if (!phy->ops->same_owner ||
		    !phy->ops->same_owner(phy->ctx, owner->ctx, owner->generation))
			return -ESTALE;
	}
	/* Disarm IRQs, withdraw the contract, restore CC and drain TX/RX and
	 * the deadline worker before any legacy action. Keep input suspended.
	 */
	ret = pmi8998_sink_stop(phy);
	if (ret)
		return ret;
	return pmi8998_legacy_pd_off(port, owner);
}
#endif

static void sink_release(void *data)
{
	struct pmi8998_sink *p = data;

	if (pmi8998_sink_stop(p))
		dev_err(p->dev, "PD cleanup failed\n");
}

static struct pmi8998_sink *phy_acquire(struct platform_device *pdev, irq_handler_t handler)
{
	struct device *dev = &pdev->dev;
	const struct qcom_spmi_pmic *pmic;
	struct pmi8998_sink *p;
	int i, ret, uv;
	u32 base;

	if (device_property_read_u32(dev, "reg", &base) || base != PHY_BASE ||
	    device_property_read_u32(dev->parent, "reg", &base) || base != 2)
		return ERR_PTR(-EINVAL);
	pmic = qcom_pmic_get(dev);
	if (IS_ERR_OR_NULL(pmic) || pmic->subtype != PMI8998_SUBTYPE || pmic->major > 2)
		return ERR_PTR(-ENODEV);
	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return ERR_PTR(-ENOMEM);
	p->dev = dev;
	p->map = dev_get_regmap(dev->parent, NULL);
	if (!p->map)
		return ERR_PTR(-ENODEV);
	mutex_init(&p->lock);
	init_completion(&p->tx);
	init_completion(&p->rx);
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
		ret = devm_request_threaded_irq(dev, p->irq[i], NULL, handler,
						IRQF_NO_AUTOEN | IRQF_ONESHOT, irq_names[i], p);
		if (ret)
			return ERR_PTR(ret);
	}
	return p;
}

static int phy_power(struct pmi8998_sink *p)
{
	int ret;

	ret = regulator_set_load(p->vdd, VDD_PDPHY_HPM_LOAD);
	if (ret < 0)
		return ret;
	p->loaded = true;
	ret = regulator_enable(p->vdd);
	if (ret)
		return ret;
	p->powered = true;
	return 0;
}

static struct pmi8998_sink *phy_start_sink(struct platform_device *pdev,
				       const struct pmi8998_sink_ops *ops, void *ctx)
{
	struct device *dev = &pdev->dev;
	struct pmi8998_sink *p;
	int i, ret;

	if (!ops || !ops->check || !ops->begin || !ops->abort ||
	    !ops->timeout_ms || !ops->receive || !ops->isolate)
		return ERR_PTR(-EINVAL);
	ret = ops->check(ctx);
	if (ret)
		return ERR_PTR(ret);
	p = phy_acquire(pdev, sink_irq);
	if (IS_ERR(p))
		return p;
	p->ctx = ctx;
	p->ops = ops;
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
	ret = phy_power(p);
	if (ret)
		goto fail;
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
		return ERR_PTR(-EUCLEAN);
	}
	return ERR_PTR(ret);
}

struct pmi8998_sink *pmi8998_sink_open(struct platform_device *pdev,
				       const struct pmi8998_sink_ops *ops, void *ctx)
{
	struct pmi8998_sink *p;
	void *group;

	group = devres_open_group(&pdev->dev, NULL, GFP_KERNEL);
	if (!group)
		return ERR_PTR(-ENOMEM);
	p = phy_start_sink(pdev, ops, ctx);
	devres_close_group(&pdev->dev, group);
	if (!IS_ERR(p))
		p->group = group;
	else if (PTR_ERR(p) != -EUCLEAN)
		devres_release_group(&pdev->dev, group);
	return p;
}

/* The caller serializes ownership of the entire PHY through cleanup. */
static irqreturn_t source_irq(int irq, void *data)
{
	struct pmi8998_sink *p = data;
	int result;

	if (irq == p->irq[PMIC_PDPHY_MSG_RX_IRQ]) {
		WRITE_ONCE(p->rx_start, ktime_get());
		complete(&p->rx);
		schedule_work(&p->ready_work);
		return IRQ_HANDLED;
	}
	if (irq == p->irq[PMIC_PDPHY_MSG_TX_IRQ])
		result = 0;
	else if (irq == p->irq[PMIC_PDPHY_MSG_TX_FAIL_IRQ])
		result = 1; /* Hardware exhausted its GoodCRC retries. */
	else {
		atomic_set(&p->fault, 1);
		complete(&p->rx);
		schedule_work(&p->ready_work);
		result = -ECONNRESET;
	}
	if (atomic_cmpxchg(&p->result, -EINPROGRESS, result) == -EINPROGRESS)
		complete(&p->tx);
	return IRQ_HANDLED;
}

static int source_send(struct pmi8998_sink *p, int (*check)(void *),
		       unsigned int type, bool caps, bool responding)
{
	struct pd_message msg = {
		.header = PD_HEADER_LE(type, TYPEC_SOURCE, TYPEC_HOST, PD_REV20, p->tx_id, caps),
	};
	int ret;

	/* policy_engine.c default_src_caps, VSafe5V at 1.5 A. */
	if (caps)
		msg.payload[0] = cpu_to_le32(0x36019096);
	ret = check(p->ctx);
	if (!ret)
		ret = sink_running(p);
	if (ret)
		return ret == -ENOMSG ? -EIO : ret;
	ret = phy_send(p, &msg, responding);
	if (!ret)
		p->tx_id = (p->tx_id + 1) & PD_HEADER_ID_MASK;
	if (ret == 1)
		return -ENOMSG;
	return ret == -ENOMSG ? -EIO : ret;
}

/* Positive means Reject was acknowledged. Keep an existing contract. */
static int source_request(struct pmi8998_sink *p, int (*check)(void *),
			  const struct pd_message *msg, int len)
{
	unsigned int peer = pd_header_msgid_le(msg->header);
	u32 rdo;
	int ret;

	if (len != 6 || msg->header != PD_HEADER_LE(PD_DATA_REQUEST, TYPEC_SINK,
						   TYPEC_DEVICE, PD_REV20, peer, 1))
		return -EPROTO;
	p->last_rx = *msg;
	rdo = le32_to_cpu(msg->payload[0]);
	if (rdo_index(rdo) != 1 || rdo_op_current(rdo) > 1500)
		return source_send(p, check, PD_CTRL_REJECT, false, true) ?: 1;

	ret = source_send(p, check, PD_CTRL_ACCEPT, false, true);
	if (ret)
		return ret;
	usleep_range(25000, 30000);
	return source_send(p, check, PD_CTRL_PS_RDY, false, false);
}

static int source_caps(struct pmi8998_sink *p, int (*check)(void *), bool ready)
{
	struct pd_message msg = {};
	int ret;

	ret = source_send(p, check, PD_DATA_SOURCE_CAP, true, ready);
	if (ret)
		return ret;
	if (!wait_for_completion_timeout(&p->rx, msecs_to_jiffies(26)))
		return -ETIMEDOUT;
	if (atomic_read(&p->fault) || READ_ONCE(p->stopping))
		return -ECONNRESET;
	ret = sink_read(p, &msg);
	if (ret < 0)
		return ret == -ENOMSG ? -EIO : ret;
	ret = source_request(p, check, &msg, ret);
	return ret == -ENOMSG ? -EPROTO : ret;
}

/* Only the initial unacknowledged advertisement counts towards non-PD. */
static int source_exchange(struct pmi8998_sink *p, int (*check)(void *))
{
	int i, ret;

	for (i = 0; i < 50; i++) {
		ret = source_caps(p, check, false);
		if (ret <= 0)
			return ret == -ENOMSG && i ? -EPROTO : ret;
	}
	return -EPROTO;
}

static int source_ready_rx(struct pmi8998_sink *p)
{
	struct pd_message msg = {};
	unsigned int peer;
	int len;

	len = sink_read(p, &msg);
	if (len < 0)
		return len;
	peer = pd_header_msgid_le(msg.header);
	if (peer == pd_header_msgid_le(p->last_rx.header))
		return memcmp(&msg, &p->last_rx, sizeof(msg)) ? -EPROTO : 0;
	if (len == 2 && msg.header == PD_HEADER_LE(PD_CTRL_GET_SOURCE_CAP, TYPEC_SINK,
						   TYPEC_DEVICE, PD_REV20, peer, 0)) {
		p->last_rx = msg;
		return source_caps(p, p->source_check, true);
	}
	return source_request(p, p->source_check, &msg, len);
}

/* The initial exchange owns the lock and consumes its own RX completions.
 * IRQs can still complete TX and the Request following Get_Source_Cap.
 */
static void source_ready_work(struct work_struct *work)
{
	struct pmi8998_sink *p = container_of(work, struct pmi8998_sink, ready_work);

	guard(mutex)(&p->lock);
	if (!p->armed || READ_ONCE(p->stopping))
		return;
	while (!atomic_read(&p->fault) && try_wait_for_completion(&p->rx)) {
		if (source_ready_rx(p) < 0)
			goto fault;
	}
	if (!atomic_read(&p->fault))
		return;
fault:
	if (!READ_ONCE(p->stopping)) {
		p->source_isolate(p->ctx);
		sink_shutdown(p);
	}
}

int pmi8998_phy_close(struct pmi8998_sink **slot)
{
	struct pmi8998_sink *p = *slot;
	int ret;

	if (!p)
		return 0;
	ret = pmi8998_sink_stop(p);
	if (ret)
		return -EUCLEAN;
	*slot = NULL;
	devres_release_group(p->dev, p->group);
	return 0;
}

int pmi8998_sink_recover(struct pmi8998_sink **slot, void *owner, u64 generation)
{
	struct pmi8998_sink *p;
	unsigned int pending;
	int ret, cleanup;

	if (!slot || !*slot || (*slot)->source)
		return -EINVAL;
	p = *slot;
	scoped_guard(mutex, &p->lock) {
		if (!p->ops->recover_input || !p->ops->same_owner ||
		    !p->ops->same_owner(p->ctx, owner, generation))
			return -ESTALE;
		if (!p->armed || p->waiting || pmi8998_sink_faulted(p))
			return -ECONNRESET;
		ret = sink_running(p);
		if (!ret)
			ret = p->ops->check(p->ctx);
		/* A pending frame may precede dispatch of its threaded IRQ. */
		if (!ret)
			ret = regmap_read(p->map, PHY_REG(RX_ACKNOWLEDGE), &pending);
		if (!ret && pending)
			ret = -ECONNRESET;
		cleanup = sink_shutdown(p);
	}
	/* A queued RX or reset may have been waiting on the shutdown lock. */
	sink_drain(p);
	if (cleanup)
		return -EUCLEAN;
	if (p->late_irq)
		ret = -ECONNRESET;
	if (ret)
		p->ops->isolate(p->ctx);
	else
		ret = p->ops->recover_input(p->ctx);
	*slot = NULL;
	devres_release_group(p->dev, p->group);
	return ret;
}

int pmi8998_source_offer(struct platform_device *pdev, struct pmi8998_sink **slot,
			 int (*check)(void *), void (*isolate)(void *), void *ctx)
{
	struct pmi8998_sink *p;
	void *group;
	int i, ret;

	if (!slot || *slot || !pdev || !check || !isolate)
		return -EINVAL;
	ret = check(ctx);
	if (ret)
		return ret == -ENOMSG ? -EIO : ret;
	group = devres_open_group(&pdev->dev, NULL, GFP_KERNEL);
	if (!group)
		return -ENOMEM;
	p = phy_acquire(pdev, source_irq);
	devres_close_group(&pdev->dev, group);
	if (IS_ERR(p)) {
		devres_release_group(&pdev->dev, group);
		return PTR_ERR(p) == -ENOMSG ? -EIO : PTR_ERR(p);
	}
	p->group = group;
	p->ctx = ctx;
	p->source = true;
	p->source_check = check;
	p->source_isolate = isolate;
	INIT_WORK(&p->ready_work, source_ready_work);
	*slot = p;
	mutex_lock(&p->lock);
	ret = phy_power(p);
	if (!ret)
		ret = check(ctx);
	if (!ret)
		ret = sink_idle(p);
	if (!ret)
		ret = sink_enable(p);
	if (!ret) {
		p->armed = true;
		for (i = 0; i < ARRAY_SIZE(irq_names); i++)
			enable_irq(p->irq[i]);
		ret = source_exchange(p, check);
		if (!ret && !atomic_read(&p->fault)) {
			mutex_unlock(&p->lock);
			return 0;
		}
		/* Drain conflicting IRQs before crediting a TX or a missed ACK. */
		p->armed = false;
		for (i = 0; i < ARRAY_SIZE(irq_names); i++)
			disable_irq(p->irq[i]);
		if (atomic_read(&p->fault) || completion_done(&p->rx))
			ret = -ECONNRESET;
	} else if (ret == -ENOMSG) {
		ret = -EIO;
	}
	mutex_unlock(&p->lock);
	if (pmi8998_phy_close(slot)) {
		isolate(ctx);
		return -EUCLEAN;
	}
	return ret;
}
