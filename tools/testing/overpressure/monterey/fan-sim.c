// SPDX-License-Identifier: GPL-2.0-only
/* Only loaded on QEMU virt with fan-sim.dtso. Exercise pwm-fan itself. */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

static int chip_temp = 30000;
static int cell_temp = 29000;
static unsigned int pulse_ms = 12;
static unsigned long duty;

module_param(chip_temp, int, 0600);
module_param(cell_temp, int, 0600);
module_param(pulse_ms, uint, 0600);
module_param(duty, ulong, 0400);

static int sim_get_temp(struct thermal_zone_device *tz, int *temp)
{
	int *input = thermal_zone_device_priv(tz);

	*temp = READ_ONCE(*input);
	return *temp == THERMAL_TEMP_INVALID ? -EIO : 0;
}

static const struct thermal_zone_device_ops sim_sensor_ops = {
	.get_temp = sim_get_temp,
};

static int sim_apply(struct pwm_chip *chip, struct pwm_device *pwm,
		     const struct pwm_state *state)
{
	WRITE_ONCE(duty, state->enabled ? state->duty_cycle : 0);
	return 0;
}

static const struct pwm_ops sim_pwm_ops = {
	.apply = sim_apply,
};

struct sim_tach {
	struct delayed_work work;
	int irq;
};

static void sim_pulse(struct work_struct *work)
{
	struct sim_tach *tach = container_of(to_delayed_work(work), struct sim_tach, work);
	unsigned int delay = READ_ONCE(pulse_ms);

	if (delay)
		irq_set_irqchip_state(tach->irq, IRQCHIP_STATE_PENDING, true);
	schedule_delayed_work(&tach->work, msecs_to_jiffies(delay ?: 100));
}

static void sim_stop(void *data)
{
	struct sim_tach *tach = data;

	cancel_delayed_work_sync(&tach->work);
}

static int sim_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;
	struct sim_tach *tach;
	struct pwm_chip *chip;
	int ret;

	if (!of_machine_is_compatible("linux,dummy-virt"))
		return -ENODEV;

	if (of_device_is_compatible(dev->of_node, "test,cell")) {
		tz = devm_thermal_of_zone_register(dev, 0, &cell_temp, &sim_sensor_ops);
		return PTR_ERR_OR_ZERO(tz);
	}

	tz = devm_thermal_of_zone_register(dev, 0, &chip_temp, &sim_sensor_ops);
	if (IS_ERR(tz))
		return PTR_ERR(tz);

	chip = devm_pwmchip_alloc(dev, 1, 0);
	if (IS_ERR(chip))
		return PTR_ERR(chip);
	chip->ops = &sim_pwm_ops;
	ret = devm_pwmchip_add(dev, chip);
	if (ret)
		return ret;

	tach = devm_kzalloc(dev, sizeof(*tach), GFP_KERNEL);
	if (!tach)
		return -ENOMEM;

	/* The overlay reserves an unused interrupt on the virtual GIC. */
	tach->irq = platform_get_irq(pdev, 0);
	if (tach->irq < 0)
		return tach->irq;
	INIT_DELAYED_WORK(&tach->work, sim_pulse);
	schedule_delayed_work(&tach->work, HZ);
	return devm_add_action_or_reset(dev, sim_stop, tach);
}

static const struct of_device_id sim_match[] = {
	{ .compatible = "test,fan-sim" },
	{ .compatible = "test,cell" },
	{}
};

static struct platform_driver sim_driver = {
	.probe = sim_probe,
	.driver = {
		.name = "fan-sim",
		.of_match_table = sim_match,
	},
};
module_platform_driver(sim_driver);

MODULE_IMPORT_NS("PWM");
MODULE_DESCRIPTION("Monterey QEMU temperature, PWM and tachometer fixture");
MODULE_LICENSE("GPL");
