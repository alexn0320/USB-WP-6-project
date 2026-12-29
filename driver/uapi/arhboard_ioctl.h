/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
* The interface between the arhboard driver and user space: ioctl numbers
* and their structures. Shared by the driver and by programs, so it only
* uses the __u8 ... __u32 types.
*
* The values here are in the byte order of the machine: the driver converts
* them from the device's little-endian structures.
*/
#ifndef ARHBOARD_IOCTL_H
#define ARHBOARD_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ARHBOARD_LABEL_LEN 16

/* GET_INFO: what the board says about itself */
struct arhboard_info {
	__u32 magic; /* "ARH" + one character per project */
	__u16 protocol_version; /* major in the high byte, minor in the low byte */
	__u16 firmware_version;
	__u32 capabilities; /* bits defined by the project */
	__u8 device_specific[3];
	__u8 event_queue_len; /* unread events the board keeps */
};

/* GET_BOARD_STATUS */
struct arhboard_status {
	__u32 uptime_ms; /* since power-up */
	__u16 events_dropped; /* lost because the board's queue was full */
	__u8 events_queued; /* waiting to be read, now */
	__u8 button_down; /* 1 while the button is held */
};

/* GET_LABEL: always ends with '\0' */
struct arhboard_label {
	char label[ARHBOARD_LABEL_LEN + 1];
};

#define ARHBOARD_IOC_MAGIC 0xB8
#define ARHBOARD_IOC_GET_INFO _IOR(ARHBOARD_IOC_MAGIC, 1, struct arhboard_info)
#define ARHBOARD_IOC_GET_STATUS \
	_IOR(ARHBOARD_IOC_MAGIC, 2, struct arhboard_status)
#define ARHBOARD_IOC_GET_LABEL \
	_IOR(ARHBOARD_IOC_MAGIC, 3, struct arhboard_label)
/* Flash the LED: 1 to 10 times. Anything else is refused by the board (EPIPE). */
#define ARHBOARD_IOC_IDENTIFY _IOW(ARHBOARD_IOC_MAGIC, 4, __u32)

#endif
