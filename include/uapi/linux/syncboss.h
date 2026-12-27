/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_SYNCBOSS_H
#define _UAPI_LINUX_SYNCBOSS_H

#include <linux/ioctl.h>
#include <linux/major.h>
#include <linux/types.h>

#define SYNCBOSS_MAX_TRANSACTION_LENGTH 512
#define SYNCBOSS_DRIVER_HEADER_VERSION_V1 1

// An element in our history of received data from the syncboss.
struct rx_history_elem {
	// A counter that increases with each transaction that is made
	__u64 rx_ctr;
	// Timestamp of the start of the transaction
	__u64 transaction_start_time_ns;
	// Timestamp of the end of the transaction
	__u64 transaction_end_time_ns;
	// Number of bytes stored in buf
	__u8 transaction_length;
	// Transaction rx data
	__u8 buf[SYNCBOSS_MAX_TRANSACTION_LENGTH];
} __attribute__((packed));

struct syncboss_driver_data_header_t {
	__u8 header_version;
	__u8 header_length;
	__u8 from_driver;
} __attribute__((packed));

struct syncboss_driver_data_header_driver_message_t {
	struct syncboss_driver_data_header_t header;
	__u32 driver_message_type;
	__u32 driver_message_data;
} __attribute__((packed));

/* Max number of stream events to filter */
#define SYNCBOSS_MAX_FILTERED_TYPES 16

/* Struct passed to SYNCBOSS_SET_STREAMFILTER_IOCTL which is used to
 * specify the set of desired stream event types a client is
 * interested in.
 */
struct syncboss_driver_stream_type_filter {
	__u8 selected_types[SYNCBOSS_MAX_FILTERED_TYPES];
	__u8 num_selected;
} __attribute__((packed));

struct syncboss_nsync_event {
	__u64 timestamp;
	__u64 count;
} __attribute__((packed));

#define SYNCBOSS_DRIVER_MESSAGE_POWERSTATE_MSG 2

#define SYNCBOSS_PROX_EVENT_SYSTEM_UP 0
#define SYNCBOSS_PROX_EVENT_SYSTEM_DOWN 1
#define SYNCBOSS_PROX_EVENT_PROX_ON 2
#define SYNCBOSS_PROX_EVENT_PROX_OFF 3

/* ioctl used to set per-client stream filter */
#define SYNCBOSS_SET_STREAMFILTER_IOCTL \
	_IOW(MISC_MAJOR, 1, struct syncboss_driver_stream_type_filter)

#endif
