#include "klog.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static const char *const level_names[] = {
	[KLOG_LEVEL_INFO] = "info",
	[KLOG_LEVEL_WARN] = "warn",
	[KLOG_LEVEL_ERR] = "err",
	[KLOG_LEVEL_DEBUG] = "debug",
};

int klog_open(void)
{
	return open(KLOG_DEVICE, O_WRONLY | O_CLOEXEC);
}

void klog_close(int fd)
{
	close(fd);
}

int klog_set_level(int fd, unsigned int level)
{
	__u32 arg = level;

	return ioctl(fd, KLOG_IOC_SET_LEVEL, &arg);
}

int klog_print(int fd, const char *msg)
{
	size_t len = strlen(msg);

	/* The driver takes at most KLOG_MAX_WRITE bytes per write(). */
	do {
		ssize_t n = write(fd, msg, len);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		msg += n;
		len -= n;
	} while (len > 0);

	return 0;
}

int klog_level_from_name(const char *name)
{
	for (size_t i = 0; i < sizeof(level_names) / sizeof(level_names[0]);
	     i++) {
		if (!strcmp(name, level_names[i])) {
			return i;
		}
	}
	return -1;
}

const char *klog_level_name(unsigned int level)
{
	if (level >= sizeof(level_names) / sizeof(level_names[0])) {
		return nullptr;
	}
	return level_names[level];
}
