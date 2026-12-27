// SPDX-License-Identifier: GPL-2.0-only
/* Compile against either the original Oculus header or exported Linux headers. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/ioctl.h>
#include <linux/syncboss.h>

#define CHECK(expr) _Static_assert(expr, #expr)

CHECK(SYNCBOSS_MAX_TRANSACTION_LENGTH == 512);
CHECK(sizeof(struct rx_history_elem) == 537);
CHECK(offsetof(struct rx_history_elem, buf) == 25);
CHECK(sizeof(struct syncboss_driver_data_header_t) == 3);
CHECK(offsetof(struct syncboss_driver_data_header_t, from_driver) == 2);
CHECK(sizeof(struct syncboss_driver_data_header_driver_message_t) == 11);
CHECK(offsetof(struct syncboss_driver_data_header_driver_message_t, driver_message_type) == 3);
CHECK(offsetof(struct syncboss_driver_data_header_driver_message_t, driver_message_data) == 7);
CHECK(sizeof(struct syncboss_driver_stream_type_filter) == 17);
CHECK(offsetof(struct syncboss_driver_stream_type_filter, num_selected) == 16);
CHECK(SYNCBOSS_SET_STREAMFILTER_IOCTL == 0x40110a01);
CHECK(sizeof(struct syncboss_nsync_event) == 16);
CHECK(SYNCBOSS_DRIVER_HEADER_VERSION_V1 == 1);
CHECK(SYNCBOSS_DRIVER_MESSAGE_POWERSTATE_MSG == 2);
CHECK(SYNCBOSS_PROX_EVENT_SYSTEM_UP == 0);
CHECK(SYNCBOSS_PROX_EVENT_SYSTEM_DOWN == 1);
CHECK(SYNCBOSS_PROX_EVENT_PROX_ON == 2);
CHECK(SYNCBOSS_PROX_EVENT_PROX_OFF == 3);
