// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/kthread.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/pm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/time64.h>
#include <linux/wait.h>
#include <linux/regulator/consumer.h>
#include "syncboss.h"
#include "syncboss_camera.h"
#include "syncboss_protocol.h"

static const struct of_device_id oculus_syncboss_table[] = {
	{ .compatible = "oculus,syncboss" },
	{ },
};
/*
 * Logging Notes
 *  ================
 * In order to turn on verbose logging of every non-empty packet that
 * goes back-and-forth, you must use the dyndbg mechanism to enable
 * these logs.
 *
 * The simplest way to enable all of the syncboss verbose debug prints
 * is to run:
 *   echo module syncboss +p > /sys/kernel/debug/dynamic_debug/control
 *
 * For more info, see:
 *   http://lxr.free-electrons.com/source/Documentation/dynamic-debug-howto.txt
 */

#define SYNCBOSS_DEVICE_NAME "syncboss0"
#define SYNCBOSS_STREAM_DEVICE_NAME "syncboss_stream0"
#define SYNCBOSS_CONTROL_DEVICE_NAME "syncboss_control0"
#define SYNCBOSS_POWERSTATE_DEVICE_NAME "syncboss_powerstate0"
#define SYNCBOSS_NSYNC_DEVICE_NAME "syncboss_nsync0"

#define SYNCBOSS_DEFAULT_TRANSACTION_PERIOD_NS 0
#define SYNCBOSS_DEFAULT_MIN_TIME_BETWEEN_TRANSACTIONS_NS 0
#define SYNCBOSS_DEFAULT_SPI_MAX_CLK_RATE 8000000
#define SYNCBOSS_SCHEDULING_SLOP_US 5
/*
 * The max amount of time we give SyncBoss to wake or enter its sleep state.
 */
#define SYNCBOSS_SLEEP_WAKE_TIMEOUT_MS 2000
#define SYNCBOSS_SLEEP_WAKE_TIMEOUT_WITH_GRACE_MS 5000

/* The amount of time we should hold the reset line low when doing a reset. */
#define SYNCBOSS_RESET_TIME_MS 5

#define SPI_DATA_MAGIC_NUM 0xDEFEC8ED

#define SYNCBOSS_MISCFIFO_SIZE 1024

#define SYNCBOSS_NSYNC_MISCFIFO_SIZE 256

#define SYNCBOSS_DEFAULT_POLL_PRIO 52

/*
 * These are SPI message types that the driver explicitly monitors and
 * sends to SyncBoss firmware. They must be kept in sync.
 */
#define SYNCBOSS_GET_DATA_MESSAGE_TYPE 2
#define SYNCBOSS_SET_DATA_MESSAGE_TYPE 3
#define SYNCBOSS_CAMERA_PROBE_MESSAGE_TYPE 40
#define SYNCBOSS_CAMERA_RELEASE_MESSAGE_TYPE 41
#define SYNCBOSS_SHUTDOWN_MESSAGE_TYPE 90
#define SYNCBOSS_PROX_ENABLE_MESSAGE_TYPE 203
#define SYNCBOSS_PROX_DISABLE_MESSAGE_TYPE 204
#define SYNCBOSS_SET_PROX_CAL_MESSAGE_TYPE 205
#define SYNCBOSS_PROXSTATE_MESSAGE_TYPE 207
#define SYNCBOSS_SET_PROX_CONFIG_VERSION_MESSAGE_TYPE 212
#define SYNCBOSS_WAKEUP_REASON_MESSAGE_TYPE 244

#define INVALID_PROX_CAL_VALUE -1
#define INVALID_POWERSTATE_VALUE -1

#define DEFAULT_PROX_CONFIG_VERSION_VALUE 1

/*
 * The amount of time to hold the wake-lock when syncboss wakes up the
 * AP.  This allows user-space code to have time to react before the
 * system automatically goes back to sleep.
 */
#define SYNCBOSS_WAKEUP_EVENT_DURATION_MS 2000

/*
 * The amount of time to suppress spurious SPI errors after a syncboss
 * reset
 */
#define SYNCBOSS_RESET_SPI_SETTLING_TIME_MS 100

/*
 * Size of the maximum data packet expected to be transferred by this driver
 */
#define SYNCBOSS_MAX_DATA_PKT_SIZE 255

/*
 * Maximum pending messages enqueued by syncboss_write()
 */
#define MAX_MSG_QUEUE_ITEMS 100

/* The version of the header the driver is currently using */
#define SYNCBOSS_DRIVER_HEADER_CURRENT_VERSION SYNCBOSS_DRIVER_HEADER_VERSION_V1

static int syncboss_on_camera_probe(struct syncboss_dev_data *devdata);
static void syncboss_on_camera_release(struct syncboss_dev_data *devdata);
static ssize_t syncboss_write(struct file *filp, const char __user *buf,
			      size_t count, loff_t *f_pos);
static int wait_for_syncboss_wake_state(struct syncboss_dev_data *devdata,
					bool state);

/*
 * This is a function that miscfifo calls to determine if it should
 * send a given packet to a given client.
 */
static bool should_send_stream_packet(const void *context,
				      const u8 *header, size_t header_len,
				      const u8 *payload, size_t payload_len)
{
	const struct syncboss_driver_stream_type_filter *filter = context;
	const struct syncboss_driver_data_header_t *hdr = (const void *)payload;
	const struct syncboss_data *packet;

	if (!filter || !filter->num_selected)
		return true;

	/* miscfifo passes the complete record, including the driver prefix. */
	if (!hdr || payload_len < sizeof(*hdr) ||
	    hdr->header_length < sizeof(*hdr) ||
	    hdr->header_length + sizeof(*packet) > payload_len)
		return false;

	packet = (const void *)(payload + hdr->header_length);
	return memchr(filter->selected_types, packet->type, filter->num_selected);
}

static int read_cal_int(struct syncboss_dev_data *devdata,
			const char *cal_file_name)
{
	int status = 0;
	u32 temp_parse = 0;
	const struct firmware *fw = NULL;
	char tempstr[16] = {0};

	status = request_firmware(&fw, cal_file_name, &devdata->spi->dev);
	if (status != 0) {
		dev_err(&devdata->spi->dev,
			"request_firmware() returned %d. Please ensure %s is present",
			status, cal_file_name);
		return status;
	}

	if (fw->size >= sizeof(tempstr)) {
		dev_err(&devdata->spi->dev,
			"Unexpected size for %s (size is %zd)",
			cal_file_name, fw->size);
		status = -EINVAL;
		goto error;
	}

	/* Copy to temp buffer to ensure null-termination */
	memcpy(tempstr, fw->data, fw->size);
	tempstr[fw->size] = '\0';

	status = kstrtou32(tempstr, /*base */10, &temp_parse);
	if (status < 0) {
		dev_err(&devdata->spi->dev, "Failed to parse integer out of %s",
			tempstr);
		goto error;
	}

	status = temp_parse;

error:
	release_firmware(fw);
	return status;
}

static int prox_cal_valid(struct syncboss_dev_data *devdata)
{
	/*
	 * Note: There are cases in the factory where they need to
	 * just set prox_canc without setting the other values.  Given
	 * this use-case, we consider a prox cal "valid" if anything
	 * is >= zero.
	 */
	return (devdata->prox_canc >= 0) || (devdata->prox_thdl >= 0)
		|| (devdata->prox_thdh >= 0);
}

static void read_prox_cal(struct syncboss_dev_data *devdata)
{
	/* If prox doesn't require calibration, use dummy values. */
	if (devdata->has_no_prox_cal) {
		devdata->prox_config_version = 0;
		devdata->prox_canc = 0;
		devdata->prox_thdl = 0;
		return;
	}

	devdata->prox_config_version = read_cal_int(devdata,
						    "PROX_PS_CAL_VERSION");
	devdata->prox_canc = read_cal_int(devdata, "PROX_PS_CANC");
	devdata->prox_thdl = read_cal_int(devdata, "PROX_PS_THDL");
	devdata->prox_thdh = read_cal_int(devdata, "PROX_PS_THDH");

	if (!prox_cal_valid(devdata)) {
		dev_err(&devdata->spi->dev,
			"Failed read prox calibration data (ver: %u, canc: %d, thdl: %d, thdh: %d)",
			devdata->prox_config_version, devdata->prox_canc,
			devdata->prox_thdl, devdata->prox_thdh);
		return;
	}

	dev_info(&devdata->spi->dev,
		 "Prox cal read: canc: %d, thdl: %d, thdh: %d",
		 devdata->prox_canc, devdata->prox_thdl, devdata->prox_thdh);
}

static void syncboss_inc_mcu_client_count_locked(struct syncboss_dev_data *devdata)
{
	lockdep_assert_held(&devdata->state_mutex);
	BUG_ON(devdata->mcu_client_count < 0);

	if (devdata->mcu_client_count++ == 0) {
		dev_info(&devdata->spi->dev, "Releasing MCU from reset");
		gpiod_set_value_cansleep(devdata->gpio_reset, 0);
		/*
		 * Wait for syncboss to be awake after reset.
		 *
		 * Ignoring the return value here because wait_for_syncboss_wake_state logs
		 * its own errors. Also, current callers eventually double-check the state.
		 *
		 * We double-check the state already after all current calls to this
		 * function prior to requiring a particular state. If we add cases where
		 * this is not true or if there is long-running work that can be done in
		 * parallel with waiting for syncboss to be awake, we may want to propagate
		 * a reset_released signal to callers so they can choose when to execute
		 * the wait.
		 */
		wait_for_syncboss_wake_state(devdata, true);
	}
}

static void syncboss_dec_mcu_client_count_locked(struct syncboss_dev_data *devdata)
{
	lockdep_assert_held(&devdata->state_mutex);
	BUG_ON(devdata->mcu_client_count < 1);

	if (--devdata->mcu_client_count == 0) {
		dev_info(&devdata->spi->dev, "Asserting MCU reset");
		gpiod_set_value_cansleep(devdata->gpio_reset, 1);
	}
}

static int start_streaming_locked(struct syncboss_dev_data *devdata);
static void stop_streaming_locked(struct syncboss_dev_data *devdata);

static int syncboss_inc_streaming_client_count_locked(struct syncboss_dev_data *devdata)
{
	int status = 0;

	/* Note: Must be called under the state_mutex lock! */
	lockdep_assert_held(&devdata->state_mutex);
	BUG_ON(devdata->streaming_client_count < 0);

	/*
	 * The first time a client opens a handle to the driver, read
	 * the prox sensor calibration.  We do it here as opposed to
	 * in the SPI transfer thread because request_firmware must be
	 * called in a user-context.  We read the calibration every
	 * time to support the factory case where prox calibration is
	 * being modified and we don't want to force a headset reboot
	 * for the new calibration to take effect.
	 */
	if (devdata->has_prox)
		read_prox_cal(devdata);

	if (devdata->streaming_client_count == 0) {
		syncboss_inc_mcu_client_count_locked(devdata);

		dev_info(&devdata->spi->dev, "Starting streaming thread work");
		status = start_streaming_locked(devdata);
		if (status)
			syncboss_dec_mcu_client_count_locked(devdata);
	}

	if (!status)
		++devdata->streaming_client_count;

	return status;
}

static int syncboss_dec_streaming_client_count_locked(struct syncboss_dev_data *devdata)
{
	/* Note: Must be called under the state_mutex lock! */
	lockdep_assert_held(&devdata->state_mutex);
	BUG_ON(devdata->streaming_client_count < 1);

	--devdata->streaming_client_count;
	if (devdata->streaming_client_count == 0) {
		dev_info(&devdata->spi->dev, "Stopping streaming thread work");
		stop_streaming_locked(devdata);

		syncboss_dec_mcu_client_count_locked(devdata);
	}
	return 0;
}

static bool syncboss_ready(struct syncboss_dev_data *devdata)
{
	/* Pair with probe publishing the initialized FIFOs and IRQs. */
	return smp_load_acquire(&devdata->ready);
}

static int syncboss_open(struct inode *inode, struct file *f)
{
	int status;
	struct syncboss_dev_data *devdata =
	    container_of(f->private_data, struct syncboss_dev_data, misc);

	if (!syncboss_ready(devdata))
		return -ENODEV;

	dev_info(&devdata->spi->dev, "SyncBoss handle opened (%s)",
		 current->comm);

	status = mutex_lock_interruptible(&devdata->state_mutex);
	if (status)
		return status;

	status = syncboss_inc_streaming_client_count_locked(devdata);

	mutex_unlock(&devdata->state_mutex);

	return status;
}

static int signal_powerstate_event(struct syncboss_dev_data *devdata, int evt)
{
	int status = 0;
	bool should_update_last_evt = true;

	struct syncboss_driver_data_header_driver_message_t msg = {
		.header = {
			.header_version = SYNCBOSS_DRIVER_HEADER_CURRENT_VERSION,
			.header_length = sizeof(struct syncboss_driver_data_header_driver_message_t),
			.from_driver = true,
		},
		.driver_message_type = SYNCBOSS_DRIVER_MESSAGE_POWERSTATE_MSG,
		.driver_message_data = evt,
	};

	if ((evt == SYNCBOSS_PROX_EVENT_SYSTEM_UP) &&
	    devdata->eat_next_system_up_event) {
		/* This is a manual reset, so no need to notify clients */
		dev_info(&devdata->spi->dev, "Eating prox system_up event on reset..yum!");
		devdata->eat_next_system_up_event = false;
		/* We don't want anyone who opens a powerstate handle to see this event. */
		should_update_last_evt = false;
	} else if (evt == SYNCBOSS_PROX_EVENT_PROX_ON && devdata->eat_prox_on_events) {
		dev_info(&devdata->spi->dev, "Sensor still covered. Eating prox_on event..yum!");
	} else if (devdata->silence_all_powerstate_events) {
		dev_info(&devdata->spi->dev, "Silencing powerstate event %d", evt);
		/* We don't want anyone who opens a powerstate handle to see this event. */
		should_update_last_evt = false;
	} else {
		if (evt == SYNCBOSS_PROX_EVENT_PROX_OFF && devdata->eat_prox_on_events) {
			dev_info(&devdata->spi->dev, "prox_off received. Resuming handling of prox_on events.");
			devdata->eat_prox_on_events = false;
		}

		status = miscfifo_send_buf(&devdata->powerstate_fifo, (u8 *) &msg, sizeof(msg));
		if (status < 0)
			dev_warn_ratelimited(&devdata->spi->dev, "powerstate fifo error (%d)", status);
	}

	if (should_update_last_evt)
		devdata->powerstate_last_evt = evt;

	return status;
}

static void powerstate_enable_locked(struct syncboss_dev_data *devdata);
static void powerstate_disable_locked(struct syncboss_dev_data *devdata);

static int syncboss_powerstate_open(struct inode *inode, struct file *f)
{
	int status;
	struct syncboss_dev_data *devdata =
		container_of(f->private_data, struct syncboss_dev_data,
			     misc_powerstate);

	if (!syncboss_ready(devdata))
		return -ENODEV;

	dev_info(&devdata->spi->dev, "SyncBoss powerstate handle opened (%s)",
		 current->comm);

	status = mutex_lock_interruptible(&devdata->state_mutex);
	if (status)
		return status;

	status = miscfifo_fop_open(f, &devdata->powerstate_fifo);
	if (status)
		goto out;

	++devdata->powerstate_client_count;

	/* Send the last powerstate_event */
	if (devdata->powerstate_last_evt != INVALID_POWERSTATE_VALUE) {
		dev_info(&devdata->spi->dev,
			 "Signaling powerstate_last_evt (%d)",
			 devdata->powerstate_last_evt);
		signal_powerstate_event(devdata, devdata->powerstate_last_evt);
	}

	if (devdata->powerstate_client_count == 1) {
		syncboss_inc_mcu_client_count_locked(devdata);

		if (devdata->has_prox)
			read_prox_cal(devdata);

		dev_info(&devdata->spi->dev, "Enabling powerstate events");
		powerstate_enable_locked(devdata);
	}

out:
	mutex_unlock(&devdata->state_mutex);
	return status;
}

static int syncboss_powerstate_release(struct inode *inode, struct file *file)
{
	struct miscfifo_client *client = file->private_data;
	struct miscfifo *mf = client->mf;
	struct syncboss_dev_data *devdata =
		container_of(mf, struct syncboss_dev_data,
			     powerstate_fifo);

	mutex_lock(&devdata->state_mutex);

	--devdata->powerstate_client_count;

	if (devdata->powerstate_client_count == 0) {
		dev_info(&devdata->spi->dev, "Disabling powerstate events");
		powerstate_disable_locked(devdata);
		syncboss_dec_mcu_client_count_locked(devdata);
	}

	mutex_unlock(&devdata->state_mutex);

	return miscfifo_fop_release(inode, file);
}

static int syncboss_stream_open(struct inode *inode, struct file *f)
{
	int status = 0;
	struct syncboss_dev_data *devdata =
		container_of(f->private_data, struct syncboss_dev_data,
			     misc_stream);

	if (!syncboss_ready(devdata))
		return -ENODEV;

	dev_info(&devdata->spi->dev, "SyncBoss stream handle opened (%s)",
		 current->comm);

	status = miscfifo_fop_open(f, &devdata->stream_fifo);
	if (status != 0)
		return status;

	return status;
}

static int syncboss_set_stream_type_filter(
	struct syncboss_dev_data *devdata,
	struct file *file,
	const struct syncboss_driver_stream_type_filter __user *filter)
{
	int status;
	struct device *dev = &devdata->spi->dev;
	struct syncboss_driver_stream_type_filter *new_filter = NULL;
	struct syncboss_driver_stream_type_filter *existing_filter;

	new_filter = devm_kzalloc(dev, sizeof(*new_filter), GFP_KERNEL);
	if (!new_filter)
		return -ENOMEM;

	status = copy_from_user(new_filter, filter, sizeof(*new_filter));
	if (status != 0) {
		dev_err(dev, "Failed to copy %d bytes from user stream filter\n",
			status);
		devm_kfree(dev, new_filter);
		return -EFAULT;
	}

	/* Sanity check new_filter */
	if (new_filter->num_selected > SYNCBOSS_MAX_FILTERED_TYPES) {
		dev_err(dev, "Sanity check of user stream filter failed (num_selected = %d)\n",
			new_filter->num_selected);
		devm_kfree(dev, new_filter);
		return -EINVAL;
	}

	existing_filter = miscfifo_fop_xchg_context(file, new_filter);
	if (existing_filter)
		devm_kfree(dev, existing_filter);
	return 0;
}

static long syncboss_stream_ioctl(struct file *file, unsigned int cmd,
				  unsigned long arg)
{
	struct miscfifo_client *client = file->private_data;
	struct syncboss_dev_data *devdata =
		container_of(client->mf, struct syncboss_dev_data, stream_fifo);

	switch (cmd) {
	case SYNCBOSS_SET_STREAMFILTER_IOCTL:
		return syncboss_set_stream_type_filter(devdata, file,
			(struct syncboss_driver_stream_type_filter *)arg);
	default:
		dev_err(&devdata->spi->dev, "Unrecognized IOCTL %ul\n", cmd);
		return -EINVAL;
	}
	return 0;
}

static int syncboss_stream_release(struct inode *inode, struct file *file)
{
	int status = 0;
	struct miscfifo_client *client = file->private_data;
	struct syncboss_dev_data *devdata =
		container_of(client->mf, struct syncboss_dev_data, stream_fifo);
	struct syncboss_driver_stream_type_filter *stream_type_filter = NULL;

	stream_type_filter = miscfifo_fop_xchg_context(file, NULL);
	if (stream_type_filter)
		devm_kfree(&devdata->spi->dev, stream_type_filter);

	status = miscfifo_fop_release(inode, file);
	return status;
}

static int syncboss_control_open(struct inode *inode, struct file *f)
{
	struct syncboss_dev_data *devdata =
		container_of(f->private_data, struct syncboss_dev_data,
			     misc_control);

	if (!syncboss_ready(devdata))
		return -ENODEV;

	dev_info(&devdata->spi->dev, "SyncBoss control handle opened (%s)",
		 current->comm);
	return miscfifo_fop_open(f, &devdata->control_fifo);
}

static s64 ktime_get_ms(void)
{
	return ktime_to_ms(ktime_get());
}

void syncboss_pin_reset(struct syncboss_dev_data *devdata)
{
	if (!devdata->gpio_reset) {
		dev_err(&devdata->spi->dev,
			"Cannot reset SyncBoss since reset pin was not specified in device tree");
		return;
	}

	dev_info(&devdata->spi->dev, "Pin-resetting SyncBoss");

	gpiod_set_value_cansleep(devdata->gpio_reset, 1);
	msleep(SYNCBOSS_RESET_TIME_MS);

	/*
	 * Since we're triggering a reset, no need to notify clients
	 * when syncboss comes back up.
	 */
	devdata->eat_next_system_up_event = true;
	devdata->last_reset_time_ms = ktime_get_ms();
	gpiod_set_value_cansleep(devdata->gpio_reset, 0);
}

static int syncboss_release(struct inode *inode, struct file *f)
{
	struct syncboss_dev_data *devdata =
		container_of(f->private_data, struct syncboss_dev_data, misc);

	mutex_lock(&devdata->state_mutex);

	syncboss_dec_streaming_client_count_locked(devdata);
	mutex_unlock(&devdata->state_mutex);

	dev_info(&devdata->spi->dev, "SyncBoss handle closed");
	return 0;
}

static irqreturn_t isr_primary_nsync(int irq, void *p)
{
	struct syncboss_dev_data *devdata = (struct syncboss_dev_data *)p;

	atomic_long_set(&devdata->nsync_irq_timestamp, ktime_get_ns());

	return IRQ_WAKE_THREAD;
}

static irqreturn_t isr_thread_nsync(int irq, void *p)
{
	struct syncboss_dev_data *devdata = (struct syncboss_dev_data *)p;
	struct syncboss_nsync_event event = {
		.timestamp = atomic_long_read(&devdata->nsync_irq_timestamp),
		.count = ++(devdata->nsync_irq_count),
	};

	int status = miscfifo_send_buf(
			&devdata->nsync_fifo,
			(void *)&event,
			sizeof(event));
	if (status < 0)
		dev_warn_ratelimited(
			&devdata->spi->dev,
			"NSYNC fifo send failure: %d\n", status);

	return IRQ_HANDLED;
}

static int syncboss_nsync_open(struct inode *inode, struct file *f)
{
	int status;
	struct syncboss_dev_data *devdata =
		container_of(f->private_data, struct syncboss_dev_data,
			     misc_nsync);

	if (!syncboss_ready(devdata))
		return -ENODEV;


	status = mutex_lock_interruptible(&devdata->state_mutex);
	if (status)
		return status;

	++devdata->nsync_client_count;
	if (devdata->nsync_client_count == 1) {
		devdata->nsync_irq_count = 0;
		devdata->nsync_irq = gpiod_to_irq(devdata->gpio_nsync);
		if (devdata->nsync_irq < 0) {
			status = devdata->nsync_irq;
			goto out;
		}
		irq_set_status_flags(devdata->nsync_irq, IRQ_DISABLE_UNLAZY);
		status = devm_request_threaded_irq(
			&devdata->spi->dev, devdata->nsync_irq, isr_primary_nsync,
			isr_thread_nsync, IRQF_ONESHOT | IRQF_TRIGGER_RISING,
			devdata->misc_nsync.name, devdata);

		if (status < 0) {
			dev_err(&devdata->spi->dev, "SyncBoss nsync IRQ request failed (%d)",
				status);
			goto out;
		}
	}

	status = miscfifo_fop_open(f, &devdata->nsync_fifo);
	if (status < 0) {
		if (devdata->nsync_client_count == 1)
			devm_free_irq(&devdata->spi->dev, devdata->nsync_irq, devdata);
		goto out;
	}

	dev_info(&devdata->spi->dev, "SyncBoss nsync handle opened (%s)",
		 current->comm);
out:
	if (status < 0)
		--devdata->nsync_client_count;

	mutex_unlock(&devdata->state_mutex);
	return status;
}

static int syncboss_nsync_release(struct inode *inode, struct file *file)
{
	int status;
	struct miscfifo_client *client = file->private_data;
	struct syncboss_dev_data *devdata =
		container_of(client->mf, struct syncboss_dev_data, nsync_fifo);

	mutex_lock(&devdata->state_mutex);

	status = miscfifo_fop_release(inode, file);
	if (status)
		goto out;

	--devdata->nsync_client_count;
	if (devdata->nsync_client_count == 0)
		devm_free_irq(&devdata->spi->dev, devdata->nsync_irq, devdata);

	dev_info(&devdata->spi->dev, "SyncBoss nsync handle closed (%s)",
		 current->comm);

out:
	mutex_unlock(&devdata->state_mutex);
	return status;
}

static const struct file_operations fops = {
	.open = syncboss_open,
	.release = syncboss_release,
	.read = NULL,
	.write = syncboss_write,
	.poll = NULL
};

static const struct file_operations stream_fops = {
	.open = syncboss_stream_open,
	.release = syncboss_stream_release,
	.read = miscfifo_fop_read,
	.poll = miscfifo_fop_poll,
	.unlocked_ioctl = syncboss_stream_ioctl
};

static const struct file_operations control_fops = {
	.open = syncboss_control_open,
	.release = miscfifo_fop_release,
	.read = miscfifo_fop_read,
	.poll = miscfifo_fop_poll
};

static const struct file_operations powerstate_fops = {
	.open = syncboss_powerstate_open,
	.release = syncboss_powerstate_release,
	.read = miscfifo_fop_read,
	.write = NULL,
	.poll = miscfifo_fop_poll
};

static const struct file_operations nsync_fops = {
	.open = syncboss_nsync_open,
	.release = syncboss_nsync_release,
	.read = miscfifo_fop_read,
	.write = NULL,
	.poll = miscfifo_fop_poll
};

static inline u8 calculate_checksum(const struct syncboss_transaction *trans, size_t len)
{
	const u8 *buf = (u8 *)trans;
	size_t x;
	u8 sum = 0;

	for (x = 0; x < len; ++x)
		sum += buf[x];
	return 0 - sum;
}

/*
 * Snoop the write and perform any actions necessary before sending the message
 * on to the MCU.
 *
 * This *MUST* be called atomically with enqueueing the snooped packed in queue_tx_packet()
 * (ie. before releasing msg_queue_lock).
 */
static int syncboss_snoop_write_locked(struct syncboss_dev_data *devdata, u8 packet_type)
{
	switch (packet_type) {
	case SYNCBOSS_CAMERA_PROBE_MESSAGE_TYPE:
		return syncboss_on_camera_probe(devdata);
	case SYNCBOSS_CAMERA_RELEASE_MESSAGE_TYPE:
		syncboss_on_camera_release(devdata);
		break;
	default:
		break;
	}
	return 0;
}

static unsigned long copy_buffer(void *dest, const void *src, size_t count, bool from_user)
{
	if (from_user)
		return copy_from_user(dest, src, count);

	memcpy(dest, src, count);
	return 0;
}

/*
 * Queue a packet for transmission to the MCU.
 * Packets queued before the kthread has been created will be queued until it has been.
 * Packets queued while streaming is stopped will wake the kthread and be sent immediately.
 * Packets in the queue will be discarded when streaming stops.
 * Responses to any command packets will not be received until the thread is woken (ex.
 * streaming is started).
 */
static ssize_t queue_tx_packet(struct syncboss_dev_data *devdata, const void *buf, size_t count, bool from_user)
{
	int status = 0;
	struct syncboss_msg *smsg = NULL;
	struct spi_transfer *spi_xfer = NULL;
	void *dest;
	u8 packet_type;

	if (!count || count > MAX_TRANSACTION_DATA_LENGTH ||
	    count + sizeof(struct transaction_header) > devdata->transaction_length) {
		dev_err(&devdata->spi->dev, "write is larger than max transaction length!\n");
		return -EINVAL;
	}

	/*
	 * Combine this command in the same transaction as the previous one
	 * if there is room.
	 */
	mutex_lock(&devdata->msg_queue_lock);
	if (!list_empty(&devdata->msg_queue_list)) {
		smsg = list_last_entry(&devdata->msg_queue_list, struct syncboss_msg, list);
		if (smsg->transaction_bytes + count <= devdata->transaction_length) {
			dest = smsg->tx.data.raw_data + smsg->transaction_bytes
					- sizeof(struct transaction_header);
			if (copy_buffer(dest, buf, count, from_user)) {
				dev_err(&devdata->spi->dev, "copy_buffer to existing smsg failed!\n");
				mutex_unlock(&devdata->msg_queue_lock);
				return -EINVAL;
			}
			packet_type = ((struct syncboss_data *)dest)->type;
			status = syncboss_snoop_write_locked(devdata, packet_type);
			if (status) {
				memset(dest, 0, count);
				mutex_unlock(&devdata->msg_queue_lock);
				return status;
			}
			smsg->transaction_bytes += count;

			mutex_unlock(&devdata->msg_queue_lock);

			return count;
		}
		smsg = NULL;
	}
	mutex_unlock(&devdata->msg_queue_lock);

	/*
	 * If we're here, we can't combine transactions. Create a new one, in
	 * its own message.
	 */
	if (devdata->msg_queue_item_count > MAX_MSG_QUEUE_ITEMS) {
		dev_warn_ratelimited(&devdata->spi->dev, "msg queue is full\n");
		status = -EBUSY;
		goto err;
	}

	smsg = kzalloc(sizeof(*smsg), GFP_KERNEL | GFP_DMA);
	if (!smsg) {
		status = -ENOMEM;
		goto err;
	}

	dest = &smsg->tx.data.raw_data;
	if (copy_buffer(dest, buf, count, from_user)) {
		dev_err(&devdata->spi->dev, "copy_buffer failed!\n");
		status = -EINVAL;
		goto err;
	}
	smsg->transaction_bytes = sizeof(smsg->tx.header) + count;
	smsg->tx.header.magic_num = SPI_DATA_MAGIC_NUM;

	spi_xfer = &smsg->spi_xfer;
	spi_xfer->tx_buf = &smsg->tx;
	spi_xfer->rx_buf = devdata->rx_elem->buf;
	spi_xfer->len = devdata->transaction_length;
	spi_xfer->bits_per_word = 8;
	spi_xfer->speed_hz = devdata->spi_max_clk_rate;

	spi_message_init(&smsg->spi_msg);
	spi_message_add_tail(spi_xfer, &smsg->spi_msg);
	smsg->spi_msg.spi = devdata->spi;

	/* Enqueue the new message */
	mutex_lock(&devdata->msg_queue_lock);
	/* Check the count again, this time under the lock in case it changed. */
	if (devdata->msg_queue_item_count > MAX_MSG_QUEUE_ITEMS) {
		dev_warn(&devdata->spi->dev, "msg queue is now full\n");
		status = -EBUSY;
		goto err_locked;
	}
	packet_type = ((struct syncboss_data *)dest)->type;
	status = syncboss_snoop_write_locked(devdata, packet_type);
	if (status)
		goto err_locked;

	list_add_tail(&smsg->list, &devdata->msg_queue_list);
	devdata->msg_queue_item_count++;

	/*
	 * Wake the kthread if one has been started. If streaming is stopped
	 * it may be asleep.
	 */
	if (devdata->worker)
		wake_up_process(devdata->worker);

	mutex_unlock(&devdata->msg_queue_lock);

	return count;

err_locked:
	mutex_unlock(&devdata->msg_queue_lock);
err:
	kfree(smsg);
	return status;
}

static int distribute_packet(struct syncboss_dev_data *devdata,
			     const struct syncboss_data *packet)
{
	const struct syncboss_driver_data_header_t header = {
		.header_version = SYNCBOSS_DRIVER_HEADER_CURRENT_VERSION,
		.header_length = sizeof(struct syncboss_driver_data_header_t),
		.from_driver = false
	};

	/*
	 * Stream packets are known by their zero sequence id.  All
	 * other packets are control packets
	 */
	struct miscfifo *fifo_to_use = NULL;
	const char *fifo_name;
	int status = 0;
	size_t payload_size = sizeof(*packet) + packet->data_len;

	struct {
		struct syncboss_driver_data_header_t header;
		u8 payload[SYNCBOSS_MAX_DATA_PKT_SIZE];
	} __packed uapi_pkt;

	if (packet->sequence_id == 0) {
		switch (packet->type) {
		case SYNCBOSS_PROXSTATE_MESSAGE_TYPE:
			if (!packet->data_len)
				return -EINVAL;
			signal_powerstate_event(devdata,
					  packet->data[0] ?
					  SYNCBOSS_PROX_EVENT_PROX_ON :
					  SYNCBOSS_PROX_EVENT_PROX_OFF);
			return 0;
		case SYNCBOSS_WAKEUP_REASON_MESSAGE_TYPE:
			if (!packet->data_len)
				return -EINVAL;
			signal_powerstate_event(devdata, packet->data[0]);
			return 0;
		default:
			break;
		}

		fifo_to_use = &devdata->stream_fifo;
		fifo_name = "stream";
	} else {
		fifo_to_use = &devdata->control_fifo;
		fifo_name = "control";
	}

	if (sizeof(header) + payload_size > U8_MAX) {
		dev_warn_ratelimited(&devdata->spi->dev,
				     "%s rx packet is too big [id=%d seq=%d sz=%d]",
				     fifo_name,
				     (int) packet->type,
				     (int) packet->sequence_id,
				     (int) packet->data_len);
		return -EINVAL;
	}

	/* arrange |header|payload| in a single buffer */
	uapi_pkt.header = header;
	memcpy(uapi_pkt.payload, packet, payload_size);

	status = miscfifo_send_buf(fifo_to_use,
				  (u8 *)&uapi_pkt,
				  sizeof(uapi_pkt.header) + payload_size);

	if (status < 0)
		dev_warn_ratelimited(&devdata->spi->dev, "uapi %s fifo error (%d)",
				     fifo_name, status);
	return status;
}

static bool recent_reset_event(struct syncboss_dev_data *devdata)
{
	s64 current_time_ms = ktime_get_ms();

	if ((current_time_ms - devdata->last_reset_time_ms) <=
	    SYNCBOSS_RESET_SPI_SETTLING_TIME_MS)
		return true;
	return false;
}

static bool spi_nrf_sanity_check_trans(struct syncboss_dev_data *devdata)
{
	const struct syncboss_transaction *trans = (struct syncboss_transaction *)devdata->rx_elem->buf;

	if (trans->header.magic_num != SPI_DATA_MAGIC_NUM) {
		/*
		 * To avoid noise in the log, only log an error if we
		 * haven't recently reset the mcu
		 */
		if (!recent_reset_event(devdata))
			dev_err_ratelimited(&devdata->spi->dev,
					    "Bad magic number detected: 0x%08x",
					    trans->header.magic_num);
		++devdata->stats.num_bad_magic_numbers;
		return false;
	}

	if (calculate_checksum(trans, devdata->transaction_length) != 0) {
		dev_err_ratelimited(&devdata->spi->dev, "Bad checksum detected");
		++devdata->stats.num_bad_checksums;
		return false;
	}

	/* If we've made it this far, the magic number and checksum
	 * look good, so this is most likely valid data.
	 */
	return true;
}

static int process_rx_data(struct syncboss_dev_data *devdata,
			    u64 prev_transaction_start_time_ns,
			    u64 prev_transaction_end_time_ns)
{
	struct rx_history_elem *rx_elem = devdata->rx_elem;
	const struct syncboss_transaction *trans = (struct syncboss_transaction *) rx_elem->buf;
	const struct syncboss_data *current_packet;
	const uint8_t *trans_end;

	if (!spi_nrf_sanity_check_trans(devdata)) {
		/*
		 * To avoid noise in the log, only log an error if we
		 * haven't recently reset the mcu
		 */
		if (!recent_reset_event(devdata))
			dev_warn_ratelimited(&devdata->spi->dev, "SPI transaction rejected by SyncBoss");
		devdata->stats.num_rejected_transactions++;
		return -EIO;
	}

	/*
	 * Bail if there's no data in the packet (other than the magic
	 * number and checksum)
	 */
	if (devdata->transaction_length == sizeof(trans->header) || !trans->data.type)
		return 0;

	/*
	 * See "logging notes" section at the top of
	 * this file
	 */
#if defined(CONFIG_DYNAMIC_DEBUG)
	print_hex_dump_bytes("syncboss received: ",
			     DUMP_PREFIX_OFFSET,
			     rx_elem->buf,
			     devdata->transaction_length);
#endif

	rx_elem->rx_ctr = ++devdata->transaction_ctr;
	rx_elem->transaction_start_time_ns = prev_transaction_start_time_ns;
	rx_elem->transaction_end_time_ns = prev_transaction_end_time_ns;
	rx_elem->transaction_length = devdata->transaction_length;

	/*
	 * Iterate over the packets and distribute them to either the
	 * stream or control fifos
	 */
	current_packet = &trans->data.syncboss_data;
	trans_end = (uint8_t *)trans + devdata->transaction_length;
	while (trans_end - (const u8 *)current_packet >= sizeof(*current_packet) &&
	       current_packet->type != 0) {
		/*
		 * Sanity check that the packet is entirely contained
		 * within the rx buffer and doesn't overflow
		 */
		if (current_packet->data_len > trans_end - current_packet->data) {
			dev_err_ratelimited(&devdata->spi->dev, "Data packet overflow");
			break;
		}
		distribute_packet(devdata, current_packet);
		/* Next packet */
		current_packet = (const struct syncboss_data *)(current_packet->data +
							       current_packet->data_len);
	}

	return 0;
}

static void maybe_sleep(u64 prev_transaction_start_time_ns, u64 prev_transaction_end_time_ns,
				 u64 transaction_period_ns, u64 min_time_between_transactions_ns)
{
	u64 time_to_wait_us;
	u64 period_requirement_ns = 0;
	u64 setup_requirement_ns = 0;
	u64 now_ns;
	u64 time_since_prev_transaction_start_ns;
	u64 time_since_prev_transaction_end_ns;

	if (prev_transaction_start_time_ns == 0)
		return;

	now_ns = ktime_get_boottime_ns();
	time_since_prev_transaction_start_ns = now_ns - prev_transaction_start_time_ns;
	time_since_prev_transaction_end_ns = now_ns - prev_transaction_end_time_ns;

	if (time_since_prev_transaction_start_ns < transaction_period_ns)
		period_requirement_ns = transaction_period_ns - time_since_prev_transaction_start_ns;

	if (time_since_prev_transaction_end_ns < min_time_between_transactions_ns)
		setup_requirement_ns = min_time_between_transactions_ns - time_since_prev_transaction_end_ns;

	time_to_wait_us = max(period_requirement_ns, setup_requirement_ns) / NSEC_PER_USEC;

	if (time_to_wait_us <= 0)
		return;

	if (time_to_wait_us < 10) {
		/*
		 * Delays of less than about 10us are not worth
		 * a context switch.
		 */
		udelay(time_to_wait_us);
	} else {
		/*
		 * For longer delays sleep. Use usleep_range() to
		 * allow wake-ups to be coalesced.
		 */
		usleep_range(time_to_wait_us - SYNCBOSS_SCHEDULING_SLOP_US,
			     time_to_wait_us + SYNCBOSS_SCHEDULING_SLOP_US);
	}
}

/*
 * Sleep the spi_transfer_thread if the message queue is empty,
 * waiting until a messages to be sent is enqueued. Must be
 * called from the spi_transfer_thread.
 */
static void sleep_if_msg_queue_empty(struct syncboss_dev_data *devdata)
{
	mutex_lock(&devdata->msg_queue_lock);
	if (list_empty(&devdata->msg_queue_list)) {
		/*
		 * queue_tx_packet holds the msg_queue_lock while
		 * queueing a packet and waking this SPI transfer
		 * thread. Make sure we set the task state under
		 * the protection of that same lock, so we don't
		 * stomp on a parallel attempt by queue_tx_packet()
		 * to wake this thread.
		 */
		set_current_state(TASK_INTERRUPTIBLE);
		mutex_unlock(&devdata->msg_queue_lock);

		/* kthread_stop() can race with setting TASK_INTERRUPTIBLE. */
		if (!kthread_should_stop())
			schedule();
		__set_current_state(TASK_RUNNING);
	} else {
		mutex_unlock(&devdata->msg_queue_lock);
	}
}

static int syncboss_spi_transfer_thread(void *ptr)
{
	int status;
	struct spi_device *spi = (struct spi_device *)ptr;
	struct syncboss_dev_data *devdata =
		(struct syncboss_dev_data *)dev_get_drvdata(&spi->dev);
	struct syncboss_msg *smsg = NULL;
	u64 prev_transaction_start_time_ns = 0;
	u64 prev_transaction_end_time_ns = 0;
	u32 spi_max_clk_rate = 0;
	u16 transaction_length = 0;
	int transaction_period_ns = 0;
	int min_time_between_transactions_ns = 0;
	struct sched_param sched_settings = {
		.sched_priority = devdata->poll_prio
	};

	status = sched_setscheduler(devdata->worker, SCHED_FIFO, &sched_settings);
	if (status) {
		dev_warn(&spi->dev, "Failed to set SCHED_FIFO. (%d)", status);
	}

	spi_max_clk_rate = devdata->spi_max_clk_rate;
	transaction_length = devdata->transaction_length;
	transaction_period_ns = devdata->next_stream_settings.transaction_period_ns;
	min_time_between_transactions_ns =
		devdata->next_stream_settings.min_time_between_transactions_ns;

	dev_info(&spi->dev, "Entering SPI transfer loop");
	dev_info(&spi->dev, "  Max Clk Rate            : %d Hz",
		 spi_max_clk_rate);
	dev_info(&spi->dev, "  Trans. Len              : %d",
		 transaction_length);
	dev_info(&spi->dev, "  Trans. Period           : %d us",
		 transaction_period_ns / 1000);
	dev_info(&spi->dev, "  Min time between trans. : %d us",
		 min_time_between_transactions_ns / 1000);

	while (!kthread_should_stop()) {
		if (smsg == NULL) {
			/*
			 * Optimization: use mutex_trylock() to avoid sleeping while we wait for
			 *   for potentially low-priority userspace threads to finish enqueueing
			 *   messages. If a writer is in the process of enqueueing a message, it's
			 *   better to send the 'default_smsg' tha wait for the lock to be released.
			 *
			 * Assumptions:
			 *   1) Low SPI read latency and consistent periodicity is more important
			 *      than write latency.
			 *   2) Writes (messages from the msg_queue_list) are relatively infrequent,
			 *      so starvation of messages from the msg_queue_list will not occur.
			 */
			if (mutex_trylock(&devdata->msg_queue_lock)) {
				smsg = list_first_entry_or_null(&devdata->msg_queue_list, struct syncboss_msg, list);
				if (smsg) {
					list_del(&smsg->list);
					devdata->msg_queue_item_count--;
					smsg->tx.header.checksum = calculate_checksum(&smsg->tx, transaction_length);
				}
				mutex_unlock(&devdata->msg_queue_lock);
			}
			if (smsg == NULL) {
				smsg = devdata->default_smsg;
			}
		}

		/*
		 * If streaming is stopped and there's no queued message to send,
		 * go to sleep until something is queued or this thread is asked to
		 * stop.
		 */
		if (!READ_ONCE(devdata->is_streaming) && smsg == devdata->default_smsg) {
			sleep_if_msg_queue_empty(devdata);

			/* We're awake! Handle any newly queued messages. */
			smsg = NULL;
			continue;
		}

		smsg->spi_xfer.speed_hz = spi_max_clk_rate;
		smsg->spi_xfer.len = transaction_length;

		/*
		 * Check if we have to wait a bit before initiating the next SPI
		 * transaction
		 */
		maybe_sleep(prev_transaction_start_time_ns, prev_transaction_end_time_ns,
			    transaction_period_ns, min_time_between_transactions_ns);

#if defined(CONFIG_DYNAMIC_DEBUG)
		if (smsg != devdata->default_smsg) {
			/*
			 * See "logging notes" section at the top of this
			 * file
			 */
			print_hex_dump_bytes("syncboss sending: ",
					    DUMP_PREFIX_OFFSET, &smsg->tx,
					    transaction_length);
		}
#endif

		prev_transaction_start_time_ns = ktime_get_boottime_ns();
		status = spi_sync(spi, &smsg->spi_msg);
		prev_transaction_end_time_ns = ktime_get_boottime_ns();

		if (status != 0) {
			dev_err(&spi->dev, "spi_sync failed with error %d", status);

			if (status == -ETIMEDOUT) {
				/* Retry if needed and keep going */
				continue;
			}

			break;
		}

		status = process_rx_data(devdata,
					 prev_transaction_start_time_ns,
					 prev_transaction_end_time_ns);
		if (status < 0) {
			/* Retry the transaction */
			continue;
		}

		/* Remove the completed message from the queue. */
		if (smsg != devdata->default_smsg)
			kfree(smsg);
		smsg = NULL;
	}

	if (smsg != devdata->default_smsg)
		kfree(smsg);

	while (!kthread_should_stop())
		msleep_interruptible(1);

	dev_info(&spi->dev, "Streaming thread stopped");
	return status;
}

static void push_prox_cal_and_enable_wake(struct syncboss_dev_data *devdata,
					  bool enable)
{
	u8 message_buf[sizeof(struct syncboss_data) +
		       sizeof(struct prox_config_data)] = {};
	struct syncboss_data *message = (struct syncboss_data *)message_buf;
	struct prox_config_version *prox_cfg_version =
		(struct prox_config_version *)message->data;
	struct prox_config_data *prox_cal =
		(struct prox_config_data *)message->data;
	size_t data_len = 0;

	if (!devdata->has_prox)
		return;
	else if (!prox_cal_valid(devdata)) {
		dev_warn(&devdata->spi->dev,
			 "Not pushing prox cal since it's invalid");
		return;
	}

	if (enable)
		dev_info(&devdata->spi->dev,
			 "Pushing prox cal to device and enabling prox wakeup");
	else
		dev_info(&devdata->spi->dev, "Disabling prox wakeup");

	if (enable) {
		/* Only set prox config / calibration if we're enabling prox */

		/* Set prox config version */
		message->type = SYNCBOSS_SET_DATA_MESSAGE_TYPE;
		message->sequence_id = 0;
		message->data_len = sizeof(*prox_cfg_version);

		prox_cfg_version->type =
			SYNCBOSS_SET_PROX_CONFIG_VERSION_MESSAGE_TYPE;
		prox_cfg_version->config_version = devdata->prox_config_version;

		data_len = sizeof(struct syncboss_data) + message->data_len;
		queue_tx_packet(devdata, message, data_len, /* from_user */ false);

		/* Set prox calibration */
		message->type = SYNCBOSS_SET_DATA_MESSAGE_TYPE;
		message->sequence_id = 0;
		message->data_len = sizeof(*prox_cal);

		prox_cal->type = SYNCBOSS_SET_PROX_CAL_MESSAGE_TYPE;
		prox_cal->prox_thdh = (u16)devdata->prox_thdh;
		prox_cal->prox_thdl = (u16)devdata->prox_thdl;
		prox_cal->prox_canc = (u16)devdata->prox_canc;

		data_len = sizeof(struct syncboss_data) + message->data_len;
		queue_tx_packet(devdata, message, data_len, /* from_user */ false);

	}

	/* Enable or disable prox */
	message->type = enable ? SYNCBOSS_PROX_ENABLE_MESSAGE_TYPE :
		SYNCBOSS_PROX_DISABLE_MESSAGE_TYPE;
	message->sequence_id = 0;
	message->data_len = 0;

	data_len = sizeof(struct syncboss_data) + message->data_len;
	queue_tx_packet(devdata, message, data_len, /* from_user */ false);
}

static bool is_mcu_awake(const struct syncboss_dev_data *devdata)
{
	if (devdata->gpio_wakeup)
		return gpiod_get_value_cansleep(devdata->gpio_wakeup) == 1;
	return true;
}

static int wait_for_syncboss_wake_state(struct syncboss_dev_data *devdata,
					bool awake)
{
	const s64 starttime = ktime_get_ms();
	const s64 deadline = starttime + SYNCBOSS_SLEEP_WAKE_TIMEOUT_WITH_GRACE_MS;
	s64 now;
	s64 elapsed;
	const char *awakestr = awake ? "awake" : "asleep";
	s32 *stat = awake ? &devdata->stats.last_awake_dur_ms : &devdata->stats.last_asleep_dur_ms;

	dev_info(&devdata->spi->dev, "Waiting for syncboss to be %s", awakestr);
	for (now = starttime; now < deadline; now = ktime_get_ms()) {
		if (is_mcu_awake(devdata) == awake) {
			elapsed = ktime_get_ms() - starttime;
			if (elapsed > SYNCBOSS_SLEEP_WAKE_TIMEOUT_MS) {
				WARN(true, "SyncBoss %s took too long (after %lldms)",
				     awakestr, elapsed);
			} else {
				dev_info(&devdata->spi->dev,
					 "SyncBoss is %s (after %lldms)",
					 awakestr, elapsed);

			}

			*stat = elapsed;
			return 0;
		}
		msleep(20);
	}

	elapsed = ktime_get_ms() - starttime;
	WARN(true, "SyncBoss failed to %s within %lldms.", awakestr, elapsed);
	*stat = -1;
	return -ETIMEDOUT;
}

static int create_default_smsg_locked(struct syncboss_dev_data *devdata)
{
	struct syncboss_msg *default_smsg;
	struct spi_transfer *spi_xfer;

	default_smsg = kzalloc(sizeof(*devdata->default_smsg), GFP_KERNEL | GFP_DMA);
	if (!default_smsg)
		return -ENOMEM;

	default_smsg->tx.header.magic_num = SPI_DATA_MAGIC_NUM;
	default_smsg->tx.header.checksum = calculate_checksum(&default_smsg->tx,
						devdata->transaction_length);

	spi_xfer = &default_smsg->spi_xfer;
	spi_xfer->tx_buf = &default_smsg->tx;
	spi_xfer->rx_buf = devdata->rx_elem->buf;
	spi_xfer->len = devdata->transaction_length;
	spi_xfer->bits_per_word = 8;
	spi_message_init(&default_smsg->spi_msg);
	spi_message_add_tail(spi_xfer, &default_smsg->spi_msg);
	default_smsg->spi_msg.spi = devdata->spi;

	devdata->default_smsg = default_smsg;

	return 0;
}

static void destroy_default_smsg_locked(struct syncboss_dev_data *devdata)
{
	kfree(devdata->default_smsg);
	devdata->default_smsg = NULL;
}

static void query_wake_reason(struct syncboss_dev_data *devdata)
{
	u8 message_buf[sizeof(struct syncboss_data) + 1] = {};
	struct syncboss_data *message = (struct syncboss_data *)message_buf;
	size_t data_len;

	message->type = SYNCBOSS_GET_DATA_MESSAGE_TYPE;
	message->sequence_id = 0;
	message->data_len = 1;
	message->data[0] = SYNCBOSS_WAKEUP_REASON_MESSAGE_TYPE;

	data_len = sizeof(struct syncboss_data) + message->data_len;
	queue_tx_packet(devdata, message, data_len, /* from_user */ false);
}

static int send_dummy_smsg(struct syncboss_dev_data *devdata)
{
	int status;
	struct spi_transfer *spi_xfer;
	struct syncboss_msg *dummy_smsg;

	dummy_smsg = kzalloc(sizeof(*dummy_smsg), GFP_KERNEL | GFP_DMA);
	if (!dummy_smsg)
		return -ENOMEM;

	spi_xfer = &dummy_smsg->spi_xfer;
	spi_xfer->tx_buf = &dummy_smsg->tx;
	spi_xfer->len = devdata->transaction_length;
	spi_xfer->bits_per_word = 8;
	spi_xfer->speed_hz = devdata->spi_max_clk_rate;
	spi_message_init(&dummy_smsg->spi_msg);
	spi_message_add_tail(spi_xfer, &dummy_smsg->spi_msg);
	dummy_smsg->spi_msg.spi = devdata->spi;

	status = spi_sync(devdata->spi, &dummy_smsg->spi_msg);
	kfree(dummy_smsg);
	return status;
}

static int wake_mcu_if_asleep(struct syncboss_dev_data *devdata)
{
	int status = 0;
	bool mcu_awake = is_mcu_awake(devdata);

	if (mcu_awake)
		return 0;

	/*
	 * If supported, attempt to wake the MCU by sending it a dummy SPI
	 * transaction. The MCU will wake on CS toggle.
	 */
	if (devdata->has_wake_on_spi && !devdata->force_reset_on_open) {
		dev_info(&devdata->spi->dev,
			 "Attempting to wake MCU by sending a dummy SPI transaction (mcu awake: %d)",
			 !!mcu_awake);

		status = send_dummy_smsg(devdata);
		if (status)
			dev_err(&devdata->spi->dev, "Failed to send dummy SPI transaction: %d", status);
		else
			status = wait_for_syncboss_wake_state(devdata, true);

		if (status)
			dev_warn(&devdata->spi->dev, "MCU failed to wake on SPI. Falling back to pin reset.");
		else
			mcu_awake = true;
	}

	/*
	 * Wake on SPI is either not supported or failed, or a force reset was requested.
	 * Try a pin reset.
	 */
	if (!mcu_awake || devdata->force_reset_on_open) {
		dev_info(&devdata->spi->dev,
			 "Force-resetting MCU (mcu awake: %d, force on open: %d)",
			 !!mcu_awake,
			 !!devdata->force_reset_on_open);
		syncboss_pin_reset(devdata);

		status = wait_for_syncboss_wake_state(devdata, true);
	}

	return status;
}

static int start_streaming_locked(struct syncboss_dev_data *devdata)
{
	int status = 0;

	if (devdata->is_streaming) {
		dev_warn(&devdata->spi->dev, "streaming already started");
		return 0;
	}

	if (devdata->hall_sensor) {
		status = regulator_enable(devdata->hall_sensor);
		if (status < 0) {
			dev_err(&devdata->spi->dev,
					"Failed to enable hall sensor power: %d",
					status);
			goto error;
		}
	}

	if (devdata->mcu_core) {
		status = regulator_enable(devdata->mcu_core);
		if (status < 0) {
			dev_err(&devdata->spi->dev,
					"Failed to enable MCU power: %d",
					status);
			goto error;
		}
	}

	if (devdata->imu_core) {
		status = regulator_enable(devdata->imu_core);
		if (status < 0) {
			dev_err(&devdata->spi->dev,
					"Failed to enable IMU power: %d",
					status);
			goto error;
		}
	}

	if (devdata->mag_core) {
		status = regulator_enable(devdata->mag_core);
		if (status < 0) {
			dev_err(&devdata->spi->dev,
					"Failed to enable mag power: %d",
					status);
			goto disable_imu;
		}
	}

	if (devdata->rf_amp) {
		status = regulator_enable(devdata->rf_amp);
		if (status < 0) {
			dev_err(&devdata->spi->dev,
					"Failed to enable rf amp power: %d",
					status);
			goto disable_mag;
		}
	}

	status = wake_mcu_if_asleep(devdata);
	if (status)
		goto disable_mag;

	if (devdata->next_stream_settings.transaction_length <
	    sizeof(struct transaction_header) + sizeof(struct syncboss_data)) {
		dev_err(&devdata->spi->dev,
				"Transaction too short for a shutdown command");
		status = -EINVAL;
		goto disable_mag;
	}

	devdata->transaction_length = devdata->next_stream_settings.transaction_length;
	devdata->spi_max_clk_rate = devdata->next_stream_settings.spi_max_clk_rate;
	status = create_default_smsg_locked(devdata);
	if (status)
		goto disable_mag;

	devdata->force_reset_on_open = false;

	dev_info(&devdata->spi->dev, "Starting stream");

	devdata->transaction_ctr = 0;

	/*
	 * The worker thread should not be running yet, so the worker
	 * should always be null here
	 */
	BUG_ON(devdata->worker != NULL);

	devdata->worker = kthread_create(syncboss_spi_transfer_thread,
					 devdata->spi, "syncboss:spi_thread");
	if (IS_ERR(devdata->worker)) {
		status = PTR_ERR(devdata->worker);
		dev_err(&devdata->spi->dev, "Failed to start kernel thread. (%d)",
			status);
		devdata->worker = NULL;
		goto error_after_prepare_msg;
	}

	dev_info(&devdata->spi->dev, "Setting SPI thread cpu affinity: %*pb",
		cpumask_pr_args(&devdata->cpu_affinity));
	kthread_bind_mask(devdata->worker, &devdata->cpu_affinity);

	WRITE_ONCE(devdata->is_streaming, true);
	wake_up_process(devdata->worker);

	push_prox_cal_and_enable_wake(devdata, devdata->powerstate_events_enabled);

	/* Ask for the wake reason so powerstate0 has something to report */
	if (devdata->has_wake_reasons)
		query_wake_reason(devdata);

	return 0;

error_after_prepare_msg:
	destroy_default_smsg_locked(devdata);
disable_mag:
	regulator_disable(devdata->mag_core);
disable_imu:
	regulator_disable(devdata->imu_core);
error:
	return status;
}

static void shutdown_syncboss_mcu_locked(struct syncboss_dev_data *devdata)
{
	int is_asleep = 0;
	struct syncboss_data message = {
		.type = SYNCBOSS_SHUTDOWN_MESSAGE_TYPE,
		.sequence_id = 0,
		.data_len = 0
	};

	/* Note: Must be called under the state_mutex lock! */
	lockdep_assert_held(&devdata->state_mutex);

	dev_info(&devdata->spi->dev, "Telling SyncBoss to go to sleep");

	/* Send command to put the MCU to sleep */
	queue_tx_packet(devdata, &message, sizeof(message), /* from_user */ false);

	/*
	 * Wait for shutdown.  The gpio_wakeup line will go low when things are
	 * fully shut down
	 */
	is_asleep = (wait_for_syncboss_wake_state(devdata,
						  /*awake*/false) == 0);

	if (!is_asleep) {
		dev_err(&devdata->spi->dev,
			"SyncBoss failed to sleep within %dms. Forcing reset on next open.",
			SYNCBOSS_SLEEP_WAKE_TIMEOUT_WITH_GRACE_MS);
		devdata->force_reset_on_open = true;
	}
}

static void syncboss_on_camera_release(struct syncboss_dev_data *devdata)
{
	dev_info(&devdata->spi->dev, "Turning off cameras");

	devdata->cameras_enabled = false;
#ifdef CONFIG_SYNCBOSS_CAMERA_CONTROL
	disable_cameras();
#endif
}

static void stop_streaming_locked(struct syncboss_dev_data *devdata)
{
	int status;
	struct syncboss_msg *smsg, *temp_smsg;

	if (!devdata->is_streaming) {
		dev_warn(&devdata->spi->dev, "streaming already stopped");
		return;
	}

	dev_info(&devdata->spi->dev, "Stopping stream");
	WRITE_ONCE(devdata->is_streaming, false);

	/* Tell syncboss to go to sleep */
	shutdown_syncboss_mcu_locked(devdata);

	if (devdata->cameras_enabled) {
		dev_warn(&devdata->spi->dev,
			"Cameras still enabled at shutdown. Manually forcing camera release");
		syncboss_on_camera_release(devdata);
	}

	kthread_stop(devdata->worker);
	devdata->worker = NULL;
	/*
	 * Now that device comm is totally down, signal the SYSTEM_DOWN
	 * event
	 */
	if (devdata->has_prox)
		signal_powerstate_event(devdata, SYNCBOSS_PROX_EVENT_SYSTEM_DOWN);

	/* Discard and free and pending messages that were to be sent */
	mutex_lock(&devdata->msg_queue_lock);
	list_for_each_entry_safe(smsg, temp_smsg, &devdata->msg_queue_list, list) {
		list_del(&smsg->list);
		--devdata->msg_queue_item_count;
		kfree(smsg);
	}
	BUG_ON(devdata->msg_queue_item_count != 0);
	mutex_unlock(&devdata->msg_queue_lock);

	destroy_default_smsg_locked(devdata);

	/*
	 * Clear any unread fifo events that userspace has not yet read, so these
	 * don't get confused for messages from the new streaming session once
	 * streaming is resumed.
	 */
	miscfifo_clear(&devdata->stream_fifo);
	miscfifo_clear(&devdata->control_fifo);

	if (devdata->rf_amp) {
		status = regulator_disable(devdata->rf_amp);
		if (status < 0) {
			dev_warn(&devdata->spi->dev,
					"Failed to disable rf amp power: %d",
					status);
		}
	}

	if (devdata->mcu_core) {
		status = regulator_disable(devdata->mcu_core);
		if (status < 0) {
			dev_warn(&devdata->spi->dev,
					"Failed to disable MCU power: %d",
					status);
		}
	}

	if (devdata->imu_core) {
		status = regulator_disable(devdata->imu_core);
		if (status < 0) {
			dev_warn(&devdata->spi->dev,
					"Failed to disable IMU power: %d",
					status);
		}
	}

	if (devdata->mag_core) {
		status = regulator_disable(devdata->mag_core);
		if (status < 0) {
			dev_warn(&devdata->spi->dev,
					"Failed to disable mag power: %d",
					status);
		}
	}

	if (devdata->hall_sensor) {
		status = regulator_disable(devdata->hall_sensor);
		if (status < 0) {
			dev_warn(&devdata->spi->dev,
					"Failed to disable hall sensor power: %d",
					status);
		}
	}
}

static void powerstate_set_enable_locked(struct syncboss_dev_data *devdata, bool enable)
{
	int status = 0;
	bool must_wake_syncboss = !devdata->is_streaming;

	if (must_wake_syncboss) {
		/*
		 * We're about to wake up syncboss, and then shut it
		 * down again.  If we don't silence the powerstate messages,
		 * the user will get a confusing stream of messages
		 * during this process.
		 */
		devdata->silence_all_powerstate_events = true;

		status = start_streaming_locked(devdata);
		if (status)
			goto error;
	}

	push_prox_cal_and_enable_wake(devdata, enable);

	devdata->powerstate_events_enabled = enable;

error:
	/*
	 * Note: We can stop streaming immediately since the stop
	 * streaming impl sends a sleep command to SyncBoss and waits
	 * for it to sleep.  This means our prox settings are ensured
	 * to get over as well.
	 */
	if (must_wake_syncboss)
		stop_streaming_locked(devdata);

	devdata->silence_all_powerstate_events = false;
}

static void powerstate_enable_locked(struct syncboss_dev_data *devdata)
{
	powerstate_set_enable_locked(devdata, true);
}

static void powerstate_disable_locked(struct syncboss_dev_data *devdata)
{
	powerstate_set_enable_locked(devdata, false);
}

static irqreturn_t isr_primary_wakeup(int irq, void *p)
{
	return IRQ_WAKE_THREAD;
}

static irqreturn_t isr_thread_wakeup(int irq, void *p)
{
	struct syncboss_dev_data *devdata = (struct syncboss_dev_data *)p;

	dev_info(&devdata->spi->dev, "SyncBoss driver wakeup received");

	/* SyncBoss just woke up, so set the last_reset_time_ms */
	devdata->last_reset_time_ms = ktime_get_ms();

	/*
	 * Wake up any thread that might be waiting on power state
	 * transitions
	 */
	if (devdata->has_prox)
		signal_powerstate_event(devdata, SYNCBOSS_PROX_EVENT_SYSTEM_UP);

	if (devdata->has_wake_reasons)
		query_wake_reason(devdata);

	/*
	 * Hold the wake-lock for a short period of time (which should
	 * allow time for clients to open a handle to syncboss)
	 */
	pm_wakeup_dev_event(&devdata->spi->dev, SYNCBOSS_WAKEUP_EVENT_DURATION_MS,
			    pm_suspend_in_progress() && device_may_wakeup(&devdata->spi->dev));
	return IRQ_HANDLED;
}

static irqreturn_t timesync_irq_handler(int irq, void *p)
{
	const u64 timestamp_ns = ktime_to_ns(ktime_get());
	struct syncboss_dev_data *devdata = (struct syncboss_dev_data *) p;

	atomic64_set(&devdata->last_te_timestamp_ns, timestamp_ns);
	return IRQ_HANDLED;
}

#ifdef CONFIG_PM
static void do_syncboss_resume_work(struct work_struct *work);
#endif

static int init_syncboss_dev_data(struct syncboss_dev_data *devdata,
				   struct spi_device *spi)
{
	struct device_node *node = spi->dev.of_node;

	devdata->spi = spi;

	devdata->streaming_client_count = 0;
	devdata->next_avail_seq_num = 1;
	devdata->next_stream_settings.transaction_period_ns = SYNCBOSS_DEFAULT_TRANSACTION_PERIOD_NS;
	devdata->next_stream_settings.min_time_between_transactions_ns =
		SYNCBOSS_DEFAULT_MIN_TIME_BETWEEN_TRANSACTIONS_NS;
	devdata->next_stream_settings.spi_max_clk_rate = SYNCBOSS_DEFAULT_SPI_MAX_CLK_RATE;
	devdata->transaction_ctr = 0;
	devdata->poll_prio = SYNCBOSS_DEFAULT_POLL_PRIO;

	devdata->prox_canc = INVALID_PROX_CAL_VALUE;
	devdata->prox_thdl = INVALID_PROX_CAL_VALUE;
	devdata->prox_thdh = INVALID_PROX_CAL_VALUE;
	devdata->prox_config_version = DEFAULT_PROX_CONFIG_VERSION_VALUE;
	devdata->powerstate_last_evt = INVALID_POWERSTATE_VALUE;

	cpumask_setall(&devdata->cpu_affinity);
	dev_info(&devdata->spi->dev, "Initial SPI thread cpu affinity: %*pb\n",
		cpumask_pr_args(&devdata->cpu_affinity));

#ifdef CONFIG_PM
	INIT_WORK(&devdata->resume_work, do_syncboss_resume_work);
#endif
	init_completion(&devdata->pm_resume_completion);
	complete_all(&devdata->pm_resume_completion);

	devdata->gpio_reset = devm_gpiod_get(&spi->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(devdata->gpio_reset))
		return PTR_ERR(devdata->gpio_reset);

	devdata->gpio_wakeup = devm_gpiod_get(&spi->dev, "wakeup", GPIOD_IN);
	if (IS_ERR(devdata->gpio_wakeup))
		return PTR_ERR(devdata->gpio_wakeup);

	devdata->gpio_timesync = devm_gpiod_get(&spi->dev, "timesync", GPIOD_IN);
	if (IS_ERR(devdata->gpio_timesync))
		return PTR_ERR(devdata->gpio_timesync);

	devdata->gpio_nsync = devm_gpiod_get_optional(&spi->dev, "nsync", GPIOD_IN);
	if (IS_ERR(devdata->gpio_nsync))
		return PTR_ERR(devdata->gpio_nsync);

	devdata->imu_core = devm_regulator_get(&spi->dev, "oculus,imu-core");
	if (IS_ERR(devdata->imu_core))
		return PTR_ERR(devdata->imu_core);

	devdata->mag_core = devm_regulator_get(&spi->dev, "oculus,mag-core");
	if (IS_ERR(devdata->mag_core))
		return PTR_ERR(devdata->mag_core);

	devdata->syncboss_pm_workqueue = create_singlethread_workqueue("syncboss_pm_workqueue");
	if (!devdata->syncboss_pm_workqueue)
		return -ENOMEM;

	devdata->has_prox = of_property_read_bool(node, "oculus,syncboss-has-prox");
	devdata->has_no_prox_cal = of_property_read_bool(node, "oculus,syncboss-has-no-prox-cal");
	devdata->has_wake_on_spi = of_property_read_bool(node, "oculus,syncboss-has-wake-on-spi");
	devdata->has_wake_reasons = of_property_read_bool(node, "oculus,syncboss-has-wake-reasons");

	dev_info(&devdata->spi->dev, "has-prox: %s",
		 devdata->has_prox ? "true" : "false");
	dev_info(&devdata->spi->dev, "has-wake-reasons: %s",
		 devdata->has_wake_reasons ? "true" : "false");
	mutex_init(&devdata->state_mutex);

	return 0;
}

static int syncboss_probe(struct spi_device *spi)
{
	struct syncboss_dev_data *devdata;
	struct device *dev = &spi->dev;

	int status = 0;

	spi->rt = true;
	status = spi_setup(spi);
	if (status)
		return status;

	devdata = devm_kzalloc(dev, sizeof(*devdata), GFP_KERNEL);
	if (!devdata) {
		status = -ENOMEM;
		goto error;
	}

	status = init_syncboss_dev_data(devdata, spi);
	if (status < 0)
		goto error;

	devdata->rx_elem = devm_kzalloc(dev, sizeof(*devdata->rx_elem),
					GFP_KERNEL | GFP_DMA);
	if (!devdata->rx_elem) {
		status = -ENOMEM;
		goto error_after_devdata_init;
	}

	mutex_init(&devdata->msg_queue_lock);
	INIT_LIST_HEAD(&devdata->msg_queue_list);

	dev_set_drvdata(dev, devdata);

	/* misc dev stuff */
	devdata->misc.name = SYNCBOSS_DEVICE_NAME;
	devdata->misc.minor = MISC_DYNAMIC_MINOR;
	devdata->misc.fops = &fops;

	status = misc_register(&devdata->misc);
	if (status < 0) {
		dev_err(dev, "%s failed to register misc device, error %d",
			__func__, status);
		goto error_after_devdata_init;
	}

	devdata->stream_fifo.config.kfifo_size = SYNCBOSS_MISCFIFO_SIZE;
	devdata->stream_fifo.config.filter_fn = should_send_stream_packet;
	status = devm_miscfifo_register(dev, &devdata->stream_fifo);
	if (status < 0) {
		dev_err(dev, "%s failed to register miscfifo device, error %d",
			__func__, status);
		goto error_after_misc_register;
	}

	devdata->misc_stream.name = SYNCBOSS_STREAM_DEVICE_NAME;
	devdata->misc_stream.minor = MISC_DYNAMIC_MINOR;
	devdata->misc_stream.fops = &stream_fops;

	status = misc_register(&devdata->misc_stream);
	if (status < 0) {
		dev_err(dev, "%s failed to register misc device, error %d",
			__func__, status);
		goto error_after_misc_register;
	}

	devdata->control_fifo.config.kfifo_size = SYNCBOSS_MISCFIFO_SIZE;
	status = devm_miscfifo_register(dev, &devdata->control_fifo);
	if (status < 0) {
		dev_err(dev, "%s failed to register miscfifo device, error %d",
			__func__, status);
		goto error_after_stream_register;
	}

	devdata->misc_control.name = SYNCBOSS_CONTROL_DEVICE_NAME;
	devdata->misc_control.minor = MISC_DYNAMIC_MINOR;
	devdata->misc_control.fops = &control_fops;

	status = misc_register(&devdata->misc_control);
	if (status < 0) {
		dev_err(dev, "%s failed to register misc device, error %d",
			__func__, status);
		goto error_after_stream_register;
	}

	devdata->powerstate_fifo.config.kfifo_size = SYNCBOSS_MISCFIFO_SIZE;
	status = devm_miscfifo_register(dev, &devdata->powerstate_fifo);
	if (status < 0) {
		dev_err(dev,
			"%s failed to register miscfifo device, error %d",
			__func__, status);
		goto error_after_control_register;
	}

	devdata->misc_powerstate.name = SYNCBOSS_POWERSTATE_DEVICE_NAME;
	devdata->misc_powerstate.minor = MISC_DYNAMIC_MINOR;
	devdata->misc_powerstate.fops = &powerstate_fops;

	status = misc_register(&devdata->misc_powerstate);
	if (status < 0) {
		dev_err(dev, "%s failed to register misc device, error %d",
			__func__, status);
		goto error_after_control_register;
	}

	/* Set up TE timestamp before sysfs nodes get enabled */
	atomic64_set(&devdata->last_te_timestamp_ns, ktime_to_ns(ktime_get()));

	if (devdata->gpio_nsync) {
		devdata->nsync_fifo.config.kfifo_size = SYNCBOSS_NSYNC_MISCFIFO_SIZE;
		status = devm_miscfifo_register(dev, &devdata->nsync_fifo);
		if (status)
			goto error_after_powerstate_register;

		devdata->misc_nsync.name = SYNCBOSS_NSYNC_DEVICE_NAME;
		devdata->misc_nsync.minor = MISC_DYNAMIC_MINOR;
		devdata->misc_nsync.fops = &nsync_fops;

		status = misc_register(&devdata->misc_nsync);
		if (status < 0) {
			dev_err(dev, "Failed to register misc nsync device, error %d",
					status);
			goto error_after_powerstate_register;
		}
	}

	status = syncboss_init_sysfs_attrs(devdata);
	if (status < 0)
		goto error_after_nsync_register;

	/* Init interrupts */
	devdata->wakeup_irq = gpiod_to_irq(devdata->gpio_wakeup);
	if (devdata->wakeup_irq < 0) {
		status = devdata->wakeup_irq;
		goto error_after_sysfs;
	}
	irq_set_status_flags(devdata->wakeup_irq, IRQ_DISABLE_UNLAZY);
	status =
		devm_request_threaded_irq(dev, devdata->wakeup_irq,
					  isr_primary_wakeup, isr_thread_wakeup,
					  IRQF_ONESHOT | IRQF_TRIGGER_RISING,
					  devdata->misc.name, devdata);
	if (status < 0) {
		dev_err(dev, "%s failed to setup syncboss wakeup, error %d", __func__,
			status);
		goto error_after_sysfs;
	}

	if (devdata->gpio_timesync) {
		devdata->timesync_irq = gpiod_to_irq(devdata->gpio_timesync);
		if (devdata->timesync_irq < 0) {
			status = devdata->timesync_irq;
			goto error_after_sysfs;
		}
		status = devm_request_irq(&spi->dev, devdata->timesync_irq,
				timesync_irq_handler,
				IRQF_TRIGGER_RISING,
				devdata->misc.name, devdata);
		if (status < 0) {
			dev_err(dev, "%s failed to setup syncboss timesync, error %d",
				__func__, status);
			goto error_after_sysfs;
		}
	}

	/*
	 * Init device as a wakeup source (so wake interrupts can hold
	 * the wake lock)
	 */
	status = device_init_wakeup(dev, true);
	if (status)
		goto error_after_sysfs;
	/* Publish all probe state before accepting misc opens. */
	smp_store_release(&devdata->ready, true);

	return 0;

error_after_sysfs:
	syncboss_deinit_sysfs_attrs(devdata);
error_after_nsync_register:
	if (devdata->gpio_nsync)
		misc_deregister(&devdata->misc_nsync);
error_after_powerstate_register:
	misc_deregister(&devdata->misc_powerstate);
error_after_control_register:
	misc_deregister(&devdata->misc_control);
error_after_stream_register:
	misc_deregister(&devdata->misc_stream);
error_after_misc_register:
	misc_deregister(&devdata->misc);
error_after_devdata_init:
	destroy_workqueue(devdata->syncboss_pm_workqueue);
error:
	return status;
}

static void syncboss_remove(struct spi_device *spi)
{
	struct syncboss_dev_data *devdata = NULL;

	devdata = (struct syncboss_dev_data *)dev_get_drvdata(&spi->dev);

	device_init_wakeup(&spi->dev, false);
	flush_workqueue(devdata->syncboss_pm_workqueue);
	destroy_workqueue(devdata->syncboss_pm_workqueue);

	syncboss_deinit_sysfs_attrs(devdata);

	misc_deregister(&devdata->misc_stream);
	misc_deregister(&devdata->misc_control);
	misc_deregister(&devdata->misc_powerstate);
	misc_deregister(&devdata->misc);
	if (devdata->gpio_nsync)
		misc_deregister(&devdata->misc_nsync);
}

static int syncboss_on_camera_probe(struct syncboss_dev_data *devdata)
{
#ifdef CONFIG_SYNCBOSS_CAMERA_CONTROL
	int ret = enable_cameras();

	if (ret)
		return ret;
#endif
	devdata->cameras_enabled = true;
	return 0;
}

static ssize_t syncboss_write(struct file *filp, const char __user *buf,
			      size_t count, loff_t *f_pos)
{
	struct syncboss_dev_data *devdata =
		container_of(filp->private_data, struct syncboss_dev_data,
			     misc);

	return queue_tx_packet(devdata, buf, count, /* from_user */ true);
}

#ifdef CONFIG_PM
static int syncboss_suspend(struct device *dev)
{
	struct syncboss_dev_data *devdata =
		(struct syncboss_dev_data *)dev_get_drvdata(dev);

	if (!completion_done(&devdata->pm_resume_completion)) {
		int ret;

		dev_warn(dev, "Trying to suspend before previous syncboss resume has completed. Waiting for that to finish.\n");
		ret = wait_for_completion_timeout(&devdata->pm_resume_completion,
			msecs_to_jiffies(SYNCBOSS_SLEEP_WAKE_TIMEOUT_MS));
		if (ret <= 0) {
			dev_err(dev, "Aborting suspend due unexpectedly-long in-progress resume.\n");
			return -EBUSY;
		}
	}

	if (!mutex_trylock(&devdata->state_mutex)) {
		dev_info(dev, "Aborting suspend due to in-progress syncboss state change.\n");
		return -EBUSY;
	}

	/* Fail before stopping the stream if the wake line cannot be armed. */
	if (device_may_wakeup(dev)) {
		int ret = enable_irq_wake(devdata->wakeup_irq);

		if (ret) {
			mutex_unlock(&devdata->state_mutex);
			return ret;
		}
		devdata->wake_armed = true;
	}

	if (devdata->streaming_client_count > 0) {
		dev_info(dev, "Stopping streaming for suspend");

		if (devdata->powerstate_last_evt == SYNCBOSS_PROX_EVENT_PROX_ON) {
			/*
			 * Handle the case where we suspend while the prox is still covered (ex. device
			 * is put into suspend by a button press, or goes into suspend after a long period
			 * of no motion).
			 *
			 * In this scenario, a PROX_ON event will be emitted when we start streaming and
			 * re-enable MCU prox events upon resume from suspend, even if the prox sensor
			 * state hasn't physically changed.
			 *
			 * To prevent such a PROX_ON from waking the whole system and turning on the
			 * display, etc, swallow all PROX_ON events received until at least one
			 * PROX_OFF event has been reported, indicating the persistent obstruction has
			 * been cleared.
			 */
			dev_info(dev, "Ignoring prox_on events until the next prox_off");
			devdata->eat_prox_on_events = true;
		}

		stop_streaming_locked(devdata);
	}
	mutex_unlock(&devdata->state_mutex);

	return 0;
}

static void do_syncboss_resume_work(struct work_struct *work)
{
	struct syncboss_dev_data *devdata =
		container_of(work, struct syncboss_dev_data, resume_work);
	struct device *dev = &devdata->spi->dev;
	int status;

	mutex_lock(&devdata->state_mutex);
	if (devdata->streaming_client_count > 0) {
		dev_info(dev, "Resuming streaming after suspend");
		status = start_streaming_locked(devdata);
		if (status)
			dev_err(dev, "%s: failed to resume streaming (%d)", __func__, status);
	}

	mutex_unlock(&devdata->state_mutex);

	complete_all(&devdata->pm_resume_completion);
}

static int syncboss_resume(struct device *dev)
{
	struct syncboss_dev_data *devdata = dev_get_drvdata(dev);

	if (devdata->wake_armed) {
		disable_irq_wake(devdata->wakeup_irq);
		devdata->wake_armed = false;
	}

	reinit_completion(&devdata->pm_resume_completion);
	queue_work(devdata->syncboss_pm_workqueue, &devdata->resume_work);

	return 0;
}

#else
static int syncboss_suspend(struct device *dev)
{
	return 0;
}

static int syncboss_resume(struct device *dev)
{
	return 0;
}
#endif

static const struct dev_pm_ops syncboss_pm_ops = {
	.suspend = syncboss_suspend,
	.resume  = syncboss_resume,
};

/* SPI Driver Info */
static const struct spi_device_id syncboss_ids[] = {
	{ "syncboss" },
	{ }
};

static struct spi_driver oculus_syncboss_driver = {
	.id_table = syncboss_ids,
	.driver = {
		.name = "oculus_syncboss",
		.owner = THIS_MODULE,
		.of_match_table = oculus_syncboss_table,
		.pm = &syncboss_pm_ops,
		.suppress_bind_attrs = true,
		.probe_type = PROBE_PREFER_ASYNCHRONOUS
	},
	.probe	= syncboss_probe,
	.remove = syncboss_remove
};

static int __init syncboss_init(void)
{
	return spi_register_driver(&oculus_syncboss_driver);
}

static void __exit syncboss_exit(void)
{
	spi_unregister_driver(&oculus_syncboss_driver);
}

module_init(syncboss_init);
module_exit(syncboss_exit);
MODULE_DESCRIPTION("SYNCBOSS");
MODULE_LICENSE("GPL v2");
