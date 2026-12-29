// SPDX-License-Identifier: GPL-2.0-only
/* Shared OLED AVDD handshake on Samsung-equipped Oculus Quest PVT boards. */

#include <linux/atomic.h>
#include <linux/cleanup.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>
#include <linux/slab.h>

struct quest_avdd {
	struct device *dev;
	struct gpio_desc *request[2];
	struct gpio_desc *pmi;
	struct gpio_desc *avdd;
	struct gpio_desc *ocp;
	atomic_t ocp_latched;
	int irq[2];
	/* Serialize both IRQ threads with regulator operations and teardown. */
	struct mutex lock;
	int requests;
	bool boot_on;
	bool armed;
	bool fault;
	bool stopping;
};

/* Also handles rollback when either output direction is still unknown. */
static int quest_avdd_off(struct quest_avdd *q)
{
	int pmi, avdd;

	pmi = gpiod_direction_output(q->pmi, 0);
	avdd = gpiod_direction_output(q->avdd, 0);
	if (pmi || avdd)
		dev_err(q->dev, "Failed to switch off (PMI %d, AVDD %d)\n",
			pmi, avdd);

	return pmi ?: avdd;
}

/* Only the number of asserted requests matters. */
static int quest_avdd_requests(struct quest_avdd *q)
{
	int a, b;

	a = gpiod_get_value_cansleep(q->request[0]);
	if (a < 0)
		return a;
	b = gpiod_get_value_cansleep(q->request[1]);
	if (b < 0)
		return b;

	return a + b;
}

static int quest_avdd_ocp_check(struct quest_avdd *q)
{
	int ret;

	if (!q->ocp)
		return 0;
	if (atomic_read(&q->ocp_latched))
		return -EIO;
	ret = gpiod_get_value_cansleep(q->ocp);
	if (ret) {
		atomic_set(&q->ocp_latched, 1);
		return ret < 0 ? ret : -EIO;
	}
	return atomic_read(&q->ocp_latched) ? -EIO : 0;
}

static int quest_avdd_update(struct quest_avdd *q)
{
	int requests, ret;
	bool on;

	lockdep_assert_held(&q->lock);

	ret = quest_avdd_ocp_check(q);
	if (ret)
		return ret;

	requests = quest_avdd_requests(q);
	if (requests < 0)
		return requests;

	/* Ignore stale IRQs from a previous enable. Split requests hold. */
	if (requests == q->requests)
		return 0;
	q->requests = requests;
	if (requests == 1)
		return 0;

	on = requests == 2;
	ret = gpiod_set_value_cansleep(q->pmi, on);
	if (ret)
		return ret;
	ret = quest_avdd_ocp_check(q);
	if (ret)
		return ret;

	ret = gpiod_set_value_cansleep(q->avdd, on);
	if (ret)
		return ret;
	return quest_avdd_ocp_check(q);
}

static int quest_avdd_disarm(struct quest_avdd *q)
{
	lockdep_assert_held(&q->lock);

	q->boot_on = false;
	if (q->armed) {
		q->armed = false;
		/* A queued thread may be waiting for this same mutex. */
		disable_irq_nosync(q->irq[0]);
		disable_irq_nosync(q->irq[1]);
	}

	return quest_avdd_off(q);
}

/* Latch even a short pulse before the sleeping handler takes the mutex. */
static irqreturn_t quest_avdd_ocp_irq(int irq, void *data)
{
	struct quest_avdd *q = data;

	atomic_set(&q->ocp_latched, 1);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t quest_avdd_ocp_thread(int irq, void *data)
{
	struct quest_avdd *q = data;

	guard(mutex)(&q->lock);
	q->fault = true;
	quest_avdd_disarm(q);
	dev_err(q->dev, "AVDD overcurrent latched\n");
	return IRQ_HANDLED;
}

static irqreturn_t quest_avdd_irq(int irq, void *data)
{
	struct quest_avdd *q = data;
	int ret;

	guard(mutex)(&q->lock);
	if (!q->armed)
		return IRQ_HANDLED;

	ret = quest_avdd_update(q);
	if (ret) {
		q->fault = true;
		quest_avdd_disarm(q);
		dev_err(q->dev, "AVDD handshake failed: %d\n", ret);
	}

	return IRQ_HANDLED;
}

static int quest_avdd_enable(struct regulator_dev *rdev)
{
	struct quest_avdd *q = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&q->lock);
	if (q->stopping)
		return -ESHUTDOWN;
	if (q->fault || atomic_read(&q->ocp_latched))
		return -EIO;
	if (q->armed)
		return 0;

	/*
	 * Match the bootloader handoff on the first boot-on vote only.
	 * Cold enables start off, even with stale high requests before the
	 * panel I/O supplies come up. Only a change may override this state.
	 */
	ret = quest_avdd_ocp_check(q);
	if (ret)
		goto err;
	ret = quest_avdd_requests(q);
	if (ret < 0)
		goto err;
	q->requests = ret;

	if (q->boot_on) {
		q->boot_on = false;
		ret = gpiod_direction_output(q->pmi, 1);
		if (ret)
			goto err;
		ret = quest_avdd_ocp_check(q);
		if (ret)
			goto err;
		ret = gpiod_direction_output(q->avdd, 1);
		if (ret)
			goto err;
	}

	ret = quest_avdd_ocp_check(q);
	if (ret)
		goto err;

	q->armed = true;
	enable_irq(q->irq[0]);
	enable_irq(q->irq[1]);

	/* Cover changes between the baseline sample and unmasking both IRQs. */
	ret = quest_avdd_update(q);
	if (!ret)
		return 0;

err:
	q->fault = quest_avdd_disarm(q) != 0 ||
		   atomic_read(&q->ocp_latched);

	/* The core tolerates -EINVAL when applying boot constraints. */
	return ret == -EINVAL ? -EIO : ret;
}

static int quest_avdd_disable(struct regulator_dev *rdev)
{
	struct quest_avdd *q = rdev_get_drvdata(rdev);
	int ret;

	guard(mutex)(&q->lock);
	ret = quest_avdd_disarm(q);
	q->fault = ret != 0 || atomic_read(&q->ocp_latched);

	return ret;
}

static int quest_avdd_is_enabled(struct regulator_dev *rdev)
{
	struct quest_avdd *q = rdev_get_drvdata(rdev);

	/* Enabling arms the handshake. The panels can still request off. */
	guard(mutex)(&q->lock);
	return q->fault || atomic_read(&q->ocp_latched) ? -EIO : q->armed;
}

static const struct regulator_ops quest_avdd_ops = {
	.enable = quest_avdd_enable,
	.disable = quest_avdd_disable,
	.is_enabled = quest_avdd_is_enabled,
};

static const struct regulator_desc quest_avdd_desc = {
	.name = "quest-oled-avdd",
	.supply_name = "vin",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &quest_avdd_ops,
	.n_voltages = 1,
	.fixed_uV = 1800000,
};

static void quest_avdd_stop(struct platform_device *pdev)
{
	struct quest_avdd *q = platform_get_drvdata(pdev);

	guard(mutex)(&q->lock);
	q->stopping = true;
	if (q->armed || q->fault || q->boot_on)
		quest_avdd_disarm(q);
}

/* Installed before IRQs so they are freed before this final shutdown. */
static void quest_avdd_auo_cleanup(void *data)
{
	struct quest_avdd *q = data;

	guard(mutex)(&q->lock);
	quest_avdd_off(q);
}

static int quest_avdd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { .dev = dev, .of_node = dev->of_node };
	struct regulator_init_data *init;
	struct regulator_dev *rdev;
	struct device_node *vin __free(device_node) =
		of_parse_phandle(dev->of_node, "vin-supply", 0);
	struct quest_avdd *q;
	unsigned int i;
	int ret, ocp_irq;
	bool auo;

	if (!vin || vin == dev->of_node || !of_device_is_available(vin))
		return dev_err_probe(dev, -EINVAL, "Invalid input supply\n");

	init = of_get_regulator_init_data(dev, dev->of_node, &quest_avdd_desc);
	if (!init)
		return dev_err_probe(dev, -EINVAL, "Missing regulator data\n");
	if (init->constraints.min_uV != quest_avdd_desc.fixed_uV ||
	    init->constraints.max_uV != quest_avdd_desc.fixed_uV ||
	    init->constraints.always_on)
		return dev_err_probe(dev, -EINVAL, "Invalid AVDD constraints\n");

	q = devm_kzalloc(dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	q->dev = dev;
	auo = of_device_is_compatible(dev->of_node, "oculus,monterey-auo-oled-avdd");
	atomic_set(&q->ocp_latched, 0);
	q->boot_on = init->constraints.boot_on;
	mutex_init(&q->lock);

	for (i = 0; i < ARRAY_SIZE(q->request); i++) {
		q->request[i] = devm_gpiod_get_index(dev, "request", i, GPIOD_IN);
		if (IS_ERR(q->request[i]))
			return dev_err_probe(dev, PTR_ERR(q->request[i]),
					     "Failed to get request %u\n", i);
	}

	q->pmi = devm_gpiod_get(dev, "pmi-enable", GPIOD_ASIS);
	if (IS_ERR(q->pmi))
		return dev_err_probe(dev, PTR_ERR(q->pmi), "Missing PMI enable\n");
	q->avdd = devm_gpiod_get(dev, "avdd-enable", GPIOD_ASIS);
	if (IS_ERR(q->avdd))
		return dev_err_probe(dev, PTR_ERR(q->avdd), "Missing AVDD enable\n");

	if (!gpiod_is_active_low(q->pmi) || gpiod_is_active_low(q->avdd) ||
	    gpiod_is_active_low(q->request[0]) || gpiod_is_active_low(q->request[1]))
		return dev_err_probe(dev, -EINVAL, "Invalid GPIO polarity\n");

	if (auo) {
		ret = devm_add_action_or_reset(dev, quest_avdd_auo_cleanup, q);
		if (ret)
			return ret;
		q->ocp = devm_gpiod_get(dev, "ocp", GPIOD_IN);
		if (IS_ERR(q->ocp))
			return dev_err_probe(dev, PTR_ERR(q->ocp), "Missing OCP input\n");
		if (!gpiod_is_active_low(q->ocp))
			return dev_err_probe(dev, -EINVAL, "Invalid OCP polarity\n");
		ocp_irq = gpiod_to_irq(q->ocp);
		if (ocp_irq < 0)
			return dev_err_probe(dev, ocp_irq, "Failed to map OCP IRQ\n");
		ret = devm_request_threaded_irq(dev, ocp_irq, quest_avdd_ocp_irq,
						quest_avdd_ocp_thread,
						IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
						dev_name(dev), q);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to request OCP IRQ\n");
		guard(mutex)(&q->lock);
		ret = quest_avdd_ocp_check(q);
		if (ret) {
			q->fault = true;
			quest_avdd_disarm(q);
			return dev_err_probe(dev, ret, "OCP asserted at probe\n");
		}
	}

	if (!q->boot_on) {
		ret = quest_avdd_off(q);
		if (ret)
			return ret;
	}

	for (i = 0; i < ARRAY_SIZE(q->irq); i++) {
		q->irq[i] = gpiod_to_irq(q->request[i]);
		if (q->irq[i] < 0)
			return dev_err_probe(dev, q->irq[i],
					     "Failed to map request %u\n", i);
		ret = devm_request_threaded_irq(dev, q->irq[i], NULL, quest_avdd_irq,
						IRQF_ONESHOT | IRQF_NO_AUTOEN |
						IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
						dev_name(dev), q);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to request IRQ %u\n", i);
	}

	platform_set_drvdata(pdev, q);
	cfg.init_data = init;
	cfg.driver_data = q;
	rdev = devm_regulator_register(dev, &quest_avdd_desc, &cfg);
	if (IS_ERR(rdev)) {
		/* Roll back only if registration touched the gates. */
		guard(mutex)(&q->lock);
		if (q->armed || q->fault)
			quest_avdd_disarm(q);
		return dev_err_probe(dev, PTR_ERR(rdev), "Failed to register AVDD\n");
	}

	return 0;
}

static const struct of_device_id quest_avdd_of_match[] = {
	{ .compatible = "oculus,monterey-sdc-oled-avdd" },
	{ .compatible = "oculus,monterey-auo-oled-avdd" },
	{ }
};
MODULE_DEVICE_TABLE(of, quest_avdd_of_match);

static struct platform_driver quest_avdd_driver = {
	.probe = quest_avdd_probe,
	.remove = quest_avdd_stop,
	.shutdown = quest_avdd_stop,
	.driver = {
		.name = "quest-oled-avdd",
		.of_match_table = quest_avdd_of_match,
	},
};
module_platform_driver(quest_avdd_driver);

MODULE_DESCRIPTION("Oculus Quest Samsung OLED AVDD handshake");
MODULE_LICENSE("GPL");
