// SPDX-License-Identifier: GPL-2.0
/*
* arhboard: a driver for any lab board, which uses only the requests
* and events that every board has (section 4 of every board's spec).
*
*   /dev/arhboardN
*   read()   waits for the next event, and returns it as one line of text
*   write()  sets the label of the board
*   ioctl()  GET_INFO, GET_STATUS, GET_LABEL, IDENTIFY
*
* Every transfer is synchronous: each file operation does its own USB
* transfers, and returns. The driver does nothing in the background.
*/

#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/usb.h>

#include "arhboard_ioctl.h"

#define ARHBOARD_MINOR_BASE 192

/* The endpoints of every board: the addresses which lsusb -v shows */
#define EP_DATA_OUT 0x01 /* bulk OUT */
#define EP_DATA_IN 0x81 /* bulk IN */
#define EP_EVENT 0x82 /* interrupt IN: one event of 8 bytes */

/* For usb_check_*_endpoints(): lists of addresses, which end with 0 */
static const u8 arhboard_bulk_eps[] = { EP_DATA_OUT, EP_DATA_IN, 0 };
static const u8 arhboard_int_eps[] = { EP_EVENT, 0 };

/* Vendor requests, all to interface 0 */
#define REQ_GET_INFO 0x00
#define REQ_IDENTIFY 0xE0
#define REQ_GET_BOARD_STATUS 0xE1
#define REQ_SET_LABEL 0xE2
#define REQ_GET_LABEL 0xE3

#define REQTYPE_IN \
	(USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_INTERFACE) /* 0xC1 */
#define REQTYPE_OUT \
	(USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_INTERFACE) /* 0x41 */

#define CTRL_TIMEOUT_MS 1000
/* A long wait is a loop of waits this long: see arhboard_read(). */
#define SLICE_MS 100

/* What the board sends, exactly as it is on the wire: little-endian */
struct wire_info {
	__le32 magic;
	__le16 protocol_version;
	__le16 firmware_version;
	__le32 capabilities;
	u8 device_specific[3];
	u8 event_queue_len;
};

struct wire_status {
	__le32 uptime_ms;
	__le16 events_dropped;
	u8 events_queued;
	u8 button_down;
};

struct wire_event {
	u8 type;
	u8 arg;
	__le16 seq;
	__le32 time_ms;
};

static_assert(sizeof(struct wire_info) == 16);
static_assert(sizeof(struct wire_status) == 8);
static_assert(sizeof(struct wire_event) == 8);

#define MAGIC_ARH 0x00485241 /* "ARH" in the low three bytes */
#define CTRL_BUF_LEN 16

/* Everything the driver knows about one board */
struct arhboard {
	struct usb_device *udev;
	struct usb_interface *intf;
	struct kref kref; /* probe() holds one reference, each open file one */

	struct mutex ctrl_lock; /* control transfers, ctrl_buf */
	u8 *ctrl_buf; /* kmalloc()ed: the controller reads it by DMA */

	struct mutex ev_lock; /* the event endpoint, ev_buf */
	u8 *ev_buf;

	bool gone; /* unplugged: written under both locks */
};

static struct usb_driver arhboard_driver;

static void arhboard_delete(struct kref *kref)
{
	struct arhboard *dev = container_of(kref, struct arhboard, kref);

	kfree(dev->ev_buf);
	kfree(dev->ctrl_buf);
	usb_put_intf(dev->intf);
	usb_put_dev(dev->udev);
	kfree(dev);
}

/*
 * Control transfers. The caller holds ctrl_lock (or is probe(), before the
 * device can be opened). The data is in dev->ctrl_buf.
 */
static int arhboard_ctrl_in(struct arhboard *dev, u8 request, u16 len)
{
	int ret = usb_control_msg(dev->udev, usb_rcvctrlpipe(dev->udev, 0),
				  request, REQTYPE_IN, 0, 0, dev->ctrl_buf, len,
				  CTRL_TIMEOUT_MS);
	if (ret < 0)
		return ret; /* -EPIPE: the board refused (STALL) */
	if (ret != len)
		return -EPROTO; /* a short answer is an error too */
	return 0;
}

static int arhboard_ctrl_out(struct arhboard *dev, u8 request, u16 value,
			     u16 len)
{
	int ret = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
				  request, REQTYPE_OUT, value, 0,
				  len ? dev->ctrl_buf : NULL, len,
				  CTRL_TIMEOUT_MS);
	if (ret < 0)
		return ret;
	if (ret != len)
		return -EPROTO;
	return 0;
}

static void info_from_wire(struct arhboard_info *info,
			   const struct wire_info *w)
{
	info->magic = le32_to_cpu(w->magic);
	info->protocol_version = le16_to_cpu(w->protocol_version);
	info->firmware_version = le16_to_cpu(w->firmware_version);
	info->capabilities = le32_to_cpu(w->capabilities);
	memcpy(info->device_specific, w->device_specific,
	       sizeof(info->device_specific));
	info->event_queue_len = w->event_queue_len;
}

static int arhboard_open(struct inode *inode, struct file *file)
{
	struct usb_interface *intf;
	struct arhboard *dev;

	intf = usb_find_interface(&arhboard_driver, iminor(inode));
	if (!intf)
		return -ENODEV;
	dev = usb_get_intfdata(intf);
	if (!dev)
		return -ENODEV;

	kref_get(&dev->kref);
	file->private_data = dev;
	return 0;
}

static int arhboard_release(struct inode *inode, struct file *file)
{
	struct arhboard *dev = file->private_data;

	kref_put(&dev->kref, arhboard_delete);
	return 0;
}

/*
 * Wait for the next event, and return it as one line of text. The board keeps
 * the events until we read them, so nothing is lost while nobody reads.
 *
 * The wait is a loop of short transfers: between two of them, the lock is
 * free (disconnect() can take it), and we look for Ctrl+C and O_NONBLOCK.
 */
static ssize_t arhboard_read(struct file *file, char __user *ubuf, size_t count,
			     loff_t *ppos)
{
	struct arhboard *dev = file->private_data;
	struct wire_event *wev = (struct wire_event *)dev->ev_buf;
	char line[64];
	int len = 0;
	int actual;
	int ret;

	for (;;) {
		if (mutex_lock_interruptible(&dev->ev_lock))
			return -ERESTARTSYS;
		if (dev->gone) {
			ret = -ENODEV;
		} else {
			ret = usb_interrupt_msg(
				dev->udev, usb_rcvintpipe(dev->udev, EP_EVENT),
				dev->ev_buf, sizeof(*wev), &actual, SLICE_MS);
			if (ret == 0 && actual != sizeof(*wev))
				ret = -EPROTO;
			if (ret == 0)
				len = scnprintf(line, sizeof(line),
						"seq=%u time=%u type=0x%02x "
						"arg=%u\n",
						le16_to_cpu(wev->seq),
						le32_to_cpu(wev->time_ms),
						wev->type, wev->arg);
		}
		mutex_unlock(&dev->ev_lock);

		if (ret != -ETIMEDOUT)
			break;
		/* No event in this slice */
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (signal_pending(current))
			return -ERESTARTSYS;
	}
	if (ret)
		return ret;

	if (count < len)
		return -EINVAL; /* one event per read(), and it must fit */
	if (copy_to_user(ubuf, line, len))
		return -EFAULT;
	return len;
}

/* Set the label: up to 16 bytes, a final '\n' is dropped */
static ssize_t arhboard_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct arhboard *dev = file->private_data;
	char label[ARHBOARD_LABEL_LEN + 1] = {};
	size_t len = count;
	int ret;

	if (len > ARHBOARD_LABEL_LEN + 1)
		return -EINVAL;
	if (copy_from_user(label, ubuf, len))
		return -EFAULT;
	if (len > 0 && label[len - 1] == '\n')
		len--;
	if (len > ARHBOARD_LABEL_LEN)
		return -EINVAL;

	mutex_lock(&dev->ctrl_lock);
	if (dev->gone) {
		ret = -ENODEV;
	} else {
		memset(dev->ctrl_buf, 0,
		       ARHBOARD_LABEL_LEN); /* padded with '\0' */
		memcpy(dev->ctrl_buf, label, len);
		ret = arhboard_ctrl_out(dev, REQ_SET_LABEL, 0,
					ARHBOARD_LABEL_LEN);
	}
	mutex_unlock(&dev->ctrl_lock);

	return ret ? ret : count;
}

static long arhboard_ioctl(struct file *file, unsigned int cmd,
			   unsigned long arg)
{
	struct arhboard *dev = file->private_data;
	void __user *uarg = (void __user *)arg;
	union {
		struct arhboard_info info;
		struct arhboard_status status;
		struct arhboard_label label;
	} out = {}; /* zeroed: no kernel memory leaks to user space */
	size_t out_len = 0;
	u32 flashes;
	int ret;

	/* Read the argument before taking the lock */
	if (cmd == ARHBOARD_IOC_IDENTIFY) {
		if (copy_from_user(&flashes, uarg, sizeof(flashes)))
			return -EFAULT;
		if (flashes > U16_MAX) /* it travels in wValue, 16 bits */
			return -EINVAL;
	}

	mutex_lock(&dev->ctrl_lock);
	if (dev->gone) {
		ret = -ENODEV;
		goto out_unlock;
	}

	switch (cmd) {
	case ARHBOARD_IOC_GET_INFO:
		ret = arhboard_ctrl_in(dev, REQ_GET_INFO,
				       sizeof(struct wire_info));
		if (ret)
			break;
		info_from_wire(&out.info, (struct wire_info *)dev->ctrl_buf);
		out_len = sizeof(out.info);
		break;

	case ARHBOARD_IOC_GET_STATUS: {
		struct wire_status *w = (struct wire_status *)dev->ctrl_buf;

		ret = arhboard_ctrl_in(dev, REQ_GET_BOARD_STATUS, sizeof(*w));
		if (ret)
			break;
		out.status.uptime_ms = le32_to_cpu(w->uptime_ms);
		out.status.events_dropped = le16_to_cpu(w->events_dropped);
		out.status.events_queued = w->events_queued;
		out.status.button_down = w->button_down;
		out_len = sizeof(out.status);
		break;
	}

	case ARHBOARD_IOC_GET_LABEL:
		ret = arhboard_ctrl_in(dev, REQ_GET_LABEL, ARHBOARD_LABEL_LEN);
		if (ret)
			break;
		/* out.label.label[16] stays '\0' */
		memcpy(out.label.label, dev->ctrl_buf, ARHBOARD_LABEL_LEN);
		out_len = sizeof(out.label);
		break;

	case ARHBOARD_IOC_IDENTIFY:
		/* No data stage: the number travels in wValue */
		ret = arhboard_ctrl_out(dev, REQ_IDENTIFY, flashes, 0);
		break;

	default:
		ret = -ENOTTY;
		break;
	}

out_unlock:
	mutex_unlock(&dev->ctrl_lock);

	if (ret == 0 && out_len && copy_to_user(uarg, &out, out_len))
		ret = -EFAULT;
	return ret;
}

static const struct file_operations arhboard_fops = {
	.owner = THIS_MODULE,
	.open = arhboard_open,
	.release = arhboard_release,
	.read = arhboard_read,
	.write = arhboard_write,
	.unlocked_ioctl = arhboard_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static char *arhboard_devnode(const struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return NULL;
}

/* /dev/arhboard0, /dev/arhboard1, ...: major 180, minors from 192 */
static struct usb_class_driver arhboard_class = {
	.name = "arhboard%d",
	.devnode = arhboard_devnode,
	.fops = &arhboard_fops,
	.minor_base = ARHBOARD_MINOR_BASE,
};

static int arhboard_probe(struct usb_interface *intf,
			  const struct usb_device_id *id)
{
	struct arhboard_info info;
	struct arhboard *dev;
	int ret;

	/* Does the interface have the endpoints which we expect? */
	if (!usb_check_bulk_endpoints(intf, arhboard_bulk_eps) ||
	    !usb_check_int_endpoints(intf, arhboard_int_eps)) {
		dev_err(&intf->dev, "unexpected endpoints\n");
		return -ENODEV;
	}

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	kref_init(&dev->kref);
	mutex_init(&dev->ctrl_lock);
	mutex_init(&dev->ev_lock);
	dev->udev = usb_get_dev(interface_to_usbdev(intf));
	dev->intf = usb_get_intf(intf);

	dev->ctrl_buf = kmalloc(CTRL_BUF_LEN, GFP_KERNEL);
	dev->ev_buf = kmalloc(sizeof(struct wire_event), GFP_KERNEL);
	if (!dev->ctrl_buf || !dev->ev_buf) {
		ret = -ENOMEM;
		goto err;
	}

	/* Is it really a lab board? */
	ret = arhboard_ctrl_in(dev, REQ_GET_INFO, sizeof(struct wire_info));
	if (ret) {
		dev_err(&intf->dev, "GET_INFO failed: %pe\n", ERR_PTR(ret));
		goto err;
	}
	info_from_wire(&info, (struct wire_info *)dev->ctrl_buf);
	if ((info.magic & 0x00ffffff) != MAGIC_ARH) {
		dev_err(&intf->dev, "not a lab board (magic 0x%08x)\n",
			info.magic);
		ret = -ENODEV;
		goto err;
	}

	usb_set_intfdata(intf, dev);
	ret = usb_register_dev(intf, &arhboard_class);
	if (ret) {
		dev_err(&intf->dev, "no minor number: %pe\n", ERR_PTR(ret));
		usb_set_intfdata(intf, NULL);
		goto err;
	}

	dev_info(&intf->dev,
		 "project '%c', protocol %u.%u, firmware %u.%u, "
		 "/dev/arhboard%d\n",
		 (char)(info.magic >> 24), info.protocol_version >> 8,
		 info.protocol_version & 0xff, info.firmware_version >> 8,
		 info.firmware_version & 0xff,
		 intf->minor - ARHBOARD_MINOR_BASE);
	return 0;

err:
	kref_put(&dev->kref, arhboard_delete);
	return ret;
}

static void arhboard_disconnect(struct usb_interface *intf)
{
	struct arhboard *dev = usb_get_intfdata(intf);

	/* No new open() from now on */
	usb_deregister_dev(intf, &arhboard_class);
	usb_set_intfdata(intf, NULL);

	/*
	 * Calls already running notice within one slice. Taking each lock
	 * waits for the transfer which holds it, if any.
	 */
	mutex_lock(&dev->ctrl_lock);
	mutex_lock(&dev->ev_lock);
	dev->gone = true;
	mutex_unlock(&dev->ev_lock);
	mutex_unlock(&dev->ctrl_lock);

	dev_info(&intf->dev, "unplugged\n");
	/* Freed now, or at the last close() */
	kref_put(&dev->kref, arhboard_delete);
}

/* The seven lab boards: vendor 0xcafe, one product ID per project */
static const struct usb_device_id arhboard_ids[] = {
	{ USB_DEVICE(0xcafe, 0x4301) }, /* CC-1 */
	{ USB_DEVICE(0xcafe, 0x4302) }, /* EL-2 */
	{ USB_DEVICE(0xcafe, 0x4303) }, /* FV-3 */
	{ USB_DEVICE(0xcafe, 0x4304) }, /* MB-4 */
	{ USB_DEVICE(0xcafe, 0x4305) }, /* TW-5 */
	{ USB_DEVICE(0xcafe, 0x4306) }, /* WP-6 */
	{ USB_DEVICE(0xcafe, 0x4307) }, /* BP-7 */
	{}
};
MODULE_DEVICE_TABLE(usb, arhboard_ids);

static struct usb_driver arhboard_driver = {
	.name = "arhboard",
	.probe = arhboard_probe,
	.disconnect = arhboard_disconnect,
	.id_table = arhboard_ids,
};

module_usb_driver(arhboard_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("OS Lab");
MODULE_DESCRIPTION("Example USB driver for any lab board");
