// SPDX-License-Identifier: GPL-2.0-only
/* Shared vendor sysfs parent for the Quest 1 camera and lens drivers. */
#include <linux/device.h>
#include <linux/export.h>
#include <linux/monterey-soc.h>
#include <linux/mutex.h>

static DEFINE_MUTEX(soc_lock);
static struct device *soc;
static unsigned int users;

struct device *monterey_soc_get(void)
{
	guard(mutex)(&soc_lock);
	if (!users) {
		struct device *dev = root_device_register("soc");

		if (IS_ERR(dev))
			return dev;
		soc = dev;
	}
	users++;
	return soc;
}
EXPORT_SYMBOL_GPL(monterey_soc_get);

void monterey_soc_put(void)
{
	guard(mutex)(&soc_lock);
	if (WARN_ON(!users))
		return;
	if (!--users) {
		root_device_unregister(soc);
		soc = NULL;
	}
}
EXPORT_SYMBOL_GPL(monterey_soc_put);
