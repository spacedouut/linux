// SPDX-License-Identifier: GPL-2.0-only
/*
 * Shared OLED analog supply on the original Oculus Quest.
 * Based on Facebook Technologies' 4.4 ovr-oled-avdd-regulator driver.
 */

#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>

struct monterey_avdd {
	struct device *dev;
	struct gpio_descs *requests;
	struct gpio_desc *pmi_en;
	struct gpio_desc *avdd_en;
	struct gpio_desc *ocp;
	struct mutex lock; /* Serialize regulator operations and GPIO IRQs. */
	bool handoff;
	bool armed;
	bool fault;
};

/*
 * The PMI output is active low and the TLMM output is active high.
 * Change PMI first in both directions, as on the original hardware.
 * Only set the directions once the parent supply is available at handoff.
 */
static int monterey_drive(struct monterey_avdd *avdd, bool on)
{
	int (*set)(struct gpio_desc *gpio, int value);
	int ret, err;

	set = avdd->handoff ? gpiod_direction_output : gpiod_set_value_cansleep;
	ret = set(avdd->pmi_en, on);
	if (ret && on)
		return ret;

	/* On shutdown, try both pins even if the first write failed. */
	err = set(avdd->avdd_en, on);
	if (!ret && !err)
		avdd->handoff = false;
	return ret ?: err;
}

static void monterey_force_off(struct monterey_avdd *avdd)
{
	if (monterey_drive(avdd, false))
		dev_err_ratelimited(avdd->dev, "Failed to turn off panel supply\n");
}

static int monterey_update(struct monterey_avdd *avdd)
{
	struct gpio_descs *requests = avdd->requests;
	unsigned long values = 0;
	int ret;

	if (avdd->ocp) {
		int fault = gpiod_get_value_cansleep(avdd->ocp);

		if (fault < 0)
			return fault;
		if (fault)
			avdd->fault = true;
	}

	if (avdd->fault)
		return -EIO;

	/* Keep the bootloader's supply on until a panel request changes. */
	if (avdd->handoff)
		return monterey_drive(avdd, true);

	ret = gpiod_get_array_value_cansleep(requests->ndescs, requests->desc,
					     requests->info, &values);
	if (ret)
		return ret;

	/* While the two panels disagree, retain the previous output state. */
	if (test_bit(0, &values) != test_bit(1, &values))
		return 0;

	return monterey_drive(avdd, test_bit(0, &values));
}

static int monterey_enable(struct regulator_dev *rdev)
{
	struct monterey_avdd *avdd = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&avdd->lock);

	ret = monterey_update(avdd);
	if (ret) {
		monterey_force_off(avdd);
		return ret;
	}

	avdd->armed = true;
	return 0;
}

static int monterey_disable(struct regulator_dev *rdev)
{
	struct monterey_avdd *avdd = rdev_get_drvdata(rdev);

	guard(mutex)(&avdd->lock);
	avdd->armed = false;
	return monterey_drive(avdd, false);
}

static int monterey_is_enabled(struct regulator_dev *rdev)
{
	struct monterey_avdd *avdd = rdev_get_drvdata(rdev);

	/* Preserve the boot-on state until the first panel takes control. */
	guard(mutex)(&avdd->lock);
	return (avdd->handoff || avdd->armed) && !avdd->fault;
}

static const struct regulator_ops monterey_ops = {
	.enable = monterey_enable,
	.disable = monterey_disable,
	.is_enabled = monterey_is_enabled,
};

static const struct regulator_desc monterey_desc = {
	.name = "monterey-oled-avdd",
	.supply_name = "vin",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &monterey_ops,
	.n_voltages = 1,
	.fixed_uV = 1800000,
};

static irqreturn_t monterey_irq(int irq, void *data)
{
	struct monterey_avdd *avdd = data;
	int ret;

	guard(mutex)(&avdd->lock);
	if (!avdd->armed || avdd->fault)
		return IRQ_HANDLED;

	ret = monterey_update(avdd);
	if (ret) {
		dev_err_ratelimited(avdd->dev, "Panel supply update failed: %d\n", ret);
		monterey_force_off(avdd);
	}

	return IRQ_HANDLED;
}

static irqreturn_t monterey_ocp_irq(int irq, void *data)
{
	struct monterey_avdd *avdd = data;

	/* Latch even a short pulse that disappeared before the thread ran. */
	guard(mutex)(&avdd->lock);
	avdd->fault = true;
	monterey_force_off(avdd);
	dev_err_ratelimited(avdd->dev, "Overcurrent, panel supply locked off\n");

	return IRQ_HANDLED;
}

static int monterey_request_irq(struct monterey_avdd *avdd, struct gpio_desc *gpio,
				irq_handler_t handler, unsigned long flags)
{
	int irq = gpiod_to_irq(gpio);

	if (irq < 0)
		return irq;

	return devm_request_threaded_irq(avdd->dev, irq, NULL, handler,
					 flags | IRQF_ONESHOT, dev_name(avdd->dev), avdd);
}

static void monterey_release(void *data)
{
	struct monterey_avdd *avdd = data;

	/* The regulator and both threaded request IRQs have been released. */
	if (avdd->armed)
		monterey_force_off(avdd);
}

static int monterey_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config config = { .dev = dev, .of_node = dev->of_node };
	struct regulator_dev *rdev;
	struct monterey_avdd *avdd;
	enum gpiod_flags flags;
	int ret, i;

	avdd = devm_kzalloc(dev, sizeof(*avdd), GFP_KERNEL);
	if (!avdd)
		return -ENOMEM;

	avdd->dev = dev;
	mutex_init(&avdd->lock);
	config.driver_data = avdd;
	config.init_data = of_get_regulator_init_data(dev, dev->of_node, &monterey_desc);
	if (!config.init_data)
		return -ENOMEM;

	avdd->requests = devm_gpiod_get_array(dev, "request", GPIOD_IN);
	if (IS_ERR(avdd->requests))
		return dev_err_probe(dev, PTR_ERR(avdd->requests), "Missing panel requests\n");
	if (avdd->requests->ndescs != 2)
		return dev_err_probe(dev, -EINVAL, "Expected two panel requests\n");

	avdd->ocp = devm_gpiod_get_optional(dev, "ocp", GPIOD_IN);
	if (IS_ERR(avdd->ocp))
		return dev_err_probe(dev, PTR_ERR(avdd->ocp), "Invalid overcurrent input\n");

	avdd->handoff = config.init_data->constraints.boot_on;
	flags = avdd->handoff ? GPIOD_ASIS : GPIOD_OUT_LOW;
	avdd->pmi_en = devm_gpiod_get(dev, "pmi-en", flags);
	if (IS_ERR(avdd->pmi_en))
		return dev_err_probe(dev, PTR_ERR(avdd->pmi_en), "Missing PMI enable\n");

	avdd->avdd_en = devm_gpiod_get(dev, "avdd-en", flags);
	if (IS_ERR(avdd->avdd_en))
		return dev_err_probe(dev, PTR_ERR(avdd->avdd_en), "Missing AVDD enable\n");

	ret = devm_add_action_or_reset(dev, monterey_release, avdd);
	if (ret)
		return ret;

	if (avdd->ocp) {
		ret = monterey_request_irq(avdd, avdd->ocp, monterey_ocp_irq,
					   IRQF_TRIGGER_FALLING);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to request overcurrent IRQ\n");
	}

	for (i = 0; i < 2; i++) {
		ret = monterey_request_irq(avdd, avdd->requests->desc[i], monterey_irq,
					   IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to request panel %d IRQ\n", i);
	}

	rdev = devm_regulator_register(dev, &monterey_desc, &config);
	return PTR_ERR_OR_ZERO(rdev);
}

static const struct of_device_id monterey_of_match[] = {
	{ .compatible = "oculus,monterey-oled-avdd" },
	{ }
};
MODULE_DEVICE_TABLE(of, monterey_of_match);

static struct platform_driver monterey_driver = {
	.probe = monterey_probe,
	.driver = {
		.name = "oculus-monterey-avdd",
		.of_match_table = monterey_of_match,
	},
};
module_platform_driver(monterey_driver);

MODULE_DESCRIPTION("Oculus Quest shared OLED analog supply");
MODULE_LICENSE("GPL");
