/*
 * libklog: the klog driver (/dev/klog) from user space.
 *
 * Programs call these functions instead of using the driver's ioctls
 * themselves. Every function returns 0 (or a file descriptor) on success, and
 * -1 with errno set on failure, like a system call.
 */
#ifndef KLOG_H
#define KLOG_H

#include "klog_ioctl.h"

/* Opens /dev/klog for writing. Returns the file descriptor. */
int klog_open(void);

/* Closes a descriptor from klog_open(). */
void klog_close(int fd);

/* Messages written after this are printed at level (KLOG_LEVEL_*). */
int klog_set_level(int fd, unsigned int level);

/*
 * Prints msg to the kernel log. A message longer than KLOG_MAX_WRITE bytes
 * comes out as several messages.
 */
int klog_print(int fd, const char *msg);

/* "info", "warn", "err", "debug" <-> KLOG_LEVEL_*. -1 / nullptr if unknown. */
int klog_level_from_name(const char *name);
const char *klog_level_name(unsigned int level);

#endif /* KLOG_H */
