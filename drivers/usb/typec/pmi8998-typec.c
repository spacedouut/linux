// SPDX-License-Identifier: GPL-2.0-only
/* PMI8998 SMB2 Type-C orientation for firmware-managed sink ports. */
#include <linux/devm-helpers.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/usb/typec.h>

#define TYPE_C_STATUS_1		0x0b
#define UFP_RD1P5		BIT(6)
#define UFP_RD3P0		BIT(5)
#define DFP_MODE		BIT(7)
#define VBUS_ERROR		BIT(5)
#define DEBOUNCE_DONE		BIT(4)
#define VCONN_OVERCURRENT	BIT(2)
#define CC_ORIENTATION		BIT(1)
#define CC_ATTACHED		BIT(0)

struct pmi8998_typec {
	struct device *dev;
	struct regmap *map;
	struct typec_port *port;
	struct mutex lock;
	struct delayed_work poll;
	u32 base;
};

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

static int pmi8998_update_orientation(struct pmi8998_typec *tc)
{
	enum typec_orientation orientation;
	enum typec_pwr_opmode mode;
	u8 status[4], check[4];
	int ret;

	guard(mutex)(&tc->lock);
	ret = regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, status, sizeof(status));
	if (ret)
		return ret;

	/* A transient CC edge must not reset a working SuperSpeed PHY. */
	ret = regmap_bulk_read(tc->map, tc->base + TYPE_C_STATUS_1, check, sizeof(check));
	if (ret)
		return ret;
	if (status[0] != check[0] || status[3] != check[3])
		return 0;
	if ((status[3] & (CC_ATTACHED | DFP_MODE | DEBOUNCE_DONE)) == CC_ATTACHED)
		return 0;

	orientation = pmi8998_decode_cc(status[0], status[3], &mode);
	if (orientation != typec_get_orientation(tc->port)) {
		ret = typec_set_orientation(tc->port, orientation);
		if (ret) {
			/* Retry even if the cable returns to its previous direction. */
			typec_set_pwr_opmode(tc->port, TYPEC_PWR_MODE_USB);
			typec_set_orientation(tc->port, TYPEC_ORIENTATION_NONE);
			return ret;
		}
	}
	typec_set_pwr_opmode(tc->port, mode);
	return 0;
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

	ret = pmi8998_update_orientation(tc);
	if (ret)
		dev_err_ratelimited(tc->dev, "orientation update failed: %d\n", ret);

	return IRQ_HANDLED;
}

static void pmi8998_unregister_port(void *data)
{
	typec_unregister_port(data);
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
	if (cap.type != TYPEC_PORT_SNK || cap.data != TYPEC_PORT_UFP)
		return -EINVAL;

	tc->port = typec_register_port(dev, &cap);
	if (IS_ERR(tc->port))
		return dev_err_probe(dev, PTR_ERR(tc->port), "registering port\n");

	ret = devm_add_action_or_reset(dev, pmi8998_unregister_port, tc->port);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, irq, NULL, pmi8998_typec_irq,
					IRQF_ONESHOT, dev_name(dev), tc);
	if (ret)
		return dev_err_probe(dev, ret, "requesting Type-C interrupt\n");

	ret = devm_delayed_work_autocancel(dev, &tc->poll, pmi8998_typec_poll);
	if (ret)
		return ret;

	/* Retry transient read or switch errors even without a new edge. */
	ret = pmi8998_update_orientation(tc);
	if (ret)
		dev_warn(dev, "initial CC sample failed: %d\n", ret);
	queue_delayed_work(system_freezable_power_efficient_wq, &tc->poll, HZ);
	return 0;
}

static const struct of_device_id pmi8998_typec_match[] = {
	{ .compatible = "qcom,pmi8998-typec" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmi8998_typec_match);

static struct platform_driver pmi8998_typec_driver = {
	.probe = pmi8998_typec_probe,
	.driver = {
		.name = "pmi8998-typec",
		.of_match_table = pmi8998_typec_match,
	},
};
module_platform_driver(pmi8998_typec_driver);

MODULE_DESCRIPTION("Qualcomm PMI8998 USB Type-C orientation");
MODULE_LICENSE("GPL");
