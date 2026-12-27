/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SYNCBOSS_H
#define _SYNCBOSS_H

#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <linux/syncboss.h>
#include <uapi/linux/sched/types.h>

#include "miscfifo.h"
#include "syncboss_protocol.h"

/* Device stats */
struct syncboss_stats {
	u32 num_bad_magic_numbers;
	u32 num_bad_checksums;
	u32 num_rejected_transactions;

	s32 last_awake_dur_ms;
	s32 last_asleep_dur_ms;
};

/* A message to be sent/received */
struct syncboss_msg {
	struct list_head list;
	struct spi_message spi_msg;
	struct spi_transfer spi_xfer;
	size_t transaction_bytes;
	struct syncboss_transaction tx;
};

struct syncboss_stream_settings {
	/* The desired period of subsequent SPI transactions. */
	u32 transaction_period_ns;

	/* The minimum time to wait between the end of a SPI */
	/* transaction and the start of the next SPI transaction. */
	u32 min_time_between_transactions_ns;

	/* Length of the fixed-size SPI transaction */
	u16 transaction_length;

	/* The rate to run the spi clock at (in Hz) */
	u32 spi_max_clk_rate;
};

/* Device state */
struct syncboss_dev_data {
	/* The parent SPI device */
	struct spi_device *spi;

	/* Keep misc opens out until all FIFOs and interrupts are live. */
	bool ready;

	/* This driver uses the kernel's "misc driver" feature.  This
	 * device is used for sending data to the SyncBoss
	 */
	struct miscdevice misc;

	/* In the new stream interface, we have a separate misc device
	 * just for reading stream data from the SyncBoss
	 */
	struct miscdevice misc_stream;
	/* FIFO to help push stream data from the SyncBoss to the
	 * misc_stream device.
	 */
	struct miscfifo stream_fifo;

	/* In the new stream interface, we have a separate misc device
	 * just for reading control data from the SyncBoss
	 */
	struct miscdevice misc_control;
	/* FIFO to help push control data from the SyncBoss to the
	 * misc_stream device.
	 */
	struct miscfifo control_fifo;

	/* Device to convey power state events and reasons
	 */
	struct miscdevice misc_powerstate;
	/* FIFO to help push state event data from the SyncBoss to the
	 * misc_powerstate device.
	 */
	struct miscfifo powerstate_fifo;

	/* Misc device for NSYNC
	 */
	struct miscdevice misc_nsync;
	struct miscfifo nsync_fifo;

	/* MCU power reference count */
	int mcu_client_count;

	/* Streaming client reference count */
	int streaming_client_count;

	/* nsync event client reference count */
	int nsync_client_count;

	/* Powertate event client reference count */
	int powerstate_client_count;

	/* Settings to use for next streaming session */
	struct syncboss_stream_settings next_stream_settings;

	/* Length of the SPI transactions. Not to be updated while streaming is active. */
	u16 transaction_length;

	/* The rate to run the spi clock at (in Hz). Not to be updated while streaming is active. */
	u32 spi_max_clk_rate;

	/*
	 * For long work items we don't want to monopolize the system shared workqueue with.
	 */
	struct workqueue_struct *syncboss_pm_workqueue;

	/* Used to wait for events on resume to complete before allowing suspend */
	struct completion pm_resume_completion;
	struct work_struct resume_work;
	bool wake_armed;

	/* Handle to the task that is performing the periodic SPI
	 * transactions
	 */
	struct task_struct *worker;

	/*
	 * A pointer to a default message to send/receive if
	 * the send if msg_queue_list is empty.
	 */
	struct syncboss_msg *default_smsg;

	/* Queue of messages to send and related state. */
	struct mutex msg_queue_lock;
	int msg_queue_item_count;
	struct list_head msg_queue_list;

	/* Buffer for RX data */
	struct rx_history_elem *rx_elem;

	/* The total number of SPI transactions that have ocurred so far */
	u64 transaction_ctr;

	/* Mutex that protects the state of this structure */
	struct mutex state_mutex;

	/* GPIO line for pin reset */
	struct gpio_desc *gpio_reset;
	/* GPIO line for time sync */
	struct gpio_desc *gpio_timesync;
	/* Time sync IRQ */
	int timesync_irq;
	/* AP Wakeup line  */
	struct gpio_desc *gpio_wakeup;
	/* Wakeup IRQ */
	int wakeup_irq;

	/* GPIO NSYNC */
	struct gpio_desc *gpio_nsync;
	/* NSYNC IRQ */
	int nsync_irq;

	/* Timestamp of the last NSYNC event
	 * This signal is driven by the NRF using an otherwise unused
	 * NRF->AP signal and used to synchronize time between the AP
	 * and NRF.
	 */
	atomic_long_t nsync_irq_timestamp;
	u64 nsync_irq_count;

	/* Timestamp of last TE event
	 * This signal is driven by the display hardware's TE line to
	 * the both NRF and AP. This is used to synchronize time between
	 * the AP and NRF.
	 */
	atomic64_t last_te_timestamp_ns;

	/* Regulator for the nRF */
	struct regulator *mcu_core;

	/* Regulator for IMU */
	struct regulator *imu_core;

	/* Regulator for Magnetometer */
	struct regulator *mag_core;

	/* RF Power Amplifier */
	struct regulator *rf_amp;

	/* Hall Sensor Power  */
	struct regulator *hall_sensor;

	/* CPU cores used to schedule SPI transactions */
	struct cpumask cpu_affinity;

	/* Various statistics */
	struct syncboss_stats stats;

	/* Real-Time priority to use for spi polling thread */
	int poll_prio;

	/* The next sequence number available for a control call */
	int next_avail_seq_num;

	/* True if the syncboss controlls a prox sensor */
	bool has_prox;

	/* True if prox calibration data is not required for prox to work */
	bool has_no_prox_cal;

	/* True if the MCU support querying wakeup reasons */
	bool has_wake_reasons;

	/* True if the MCU can be woken from shutdown via a SPI transaction (CS toggle) */
	bool has_wake_on_spi;

	/* prox calibration values */
	int prox_canc;
	int prox_thdl;
	int prox_thdh;

	/* prox config version */
	u8 prox_config_version;

	/* True if the cameras are in-use */
	bool cameras_enabled;

	/* Serializes powerstate delivery, open replay and the filters below. */
	struct mutex powerstate_lock;
	struct syncboss_driver_data_header_driver_message_t last_powerstate;

	/* True if we should refrain from sending the next system_up event. */
	bool eat_next_system_up_event;

	/* True if we should refrain from sending the prox_on events. */
	bool eat_prox_on_events;

	/* True if we should not send any power state events to the user */
	bool silence_all_powerstate_events;

	/* True if power state events are enabled */
	bool powerstate_events_enabled;

	/* True if streaming is running */
	bool is_streaming;

	/* The last time syncboss was reset (monotonic time in ms) */
	s64 last_reset_time_ms;

	/* True if we should force pin reset on next open. */
	bool force_reset_on_open;

};

int syncboss_init_sysfs_attrs(struct syncboss_dev_data *devdata);
void syncboss_deinit_sysfs_attrs(struct syncboss_dev_data *devdata);

void syncboss_pin_reset(struct syncboss_dev_data *devdata);

#endif
