// SPDX-License-Identifier: GPL-2.0
/*
 * Gadget Function Driver for MTP
 *
 * Copyright (C) 2010 Google, Inc.
 * Author: Mike Lockwood <lockwood@android.com>
 */

#include <linux/delay.h>
#include <linux/cleanup.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/rwsem.h>
#include <linux/seq_file.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/usb.h>
#include <linux/usb/ch9.h>
#include <linux/usb/f_mtp.h>
#include <linux/configfs.h>
#include <linux/usb/composite.h>

#include "../configfs.h"
#include "f_mtp.h"

#define MTP_RX_BUFFER_INIT_SIZE	1048576
#define MTP_TX_BUFFER_INIT_SIZE	1048576
#define MTP_BULK_BUFFER_SIZE	16384
#define MTP_MIN_REQ_LEN		1024
#define INTR_BUFFER_SIZE	28
#define MAX_INST_NAME_LEN	40
#define MTP_MAX_FILE_SIZE	0xffffffffULL

#define INTERFACE_STRING_INDEX	0

#define STATE_OFFLINE		0
#define STATE_READY		1
#define STATE_BUSY		2
#define STATE_CANCELED		3
#define STATE_ERROR		4

#define MTP_TX_REQ_MAX		8
#define RX_REQ_MAX		2
#define INTR_REQ_MAX		5

#define MTP_OS_STRING_ID	0xee

#define MTP_REQ_CANCEL			0x64
#define MTP_REQ_GET_EXT_EVENT_DATA	0x65
#define MTP_REQ_RESET			0x66
#define MTP_REQ_GET_DEVICE_STATUS	0x67

#define MTP_RESPONSE_OK			0x2001
#define MTP_RESPONSE_DEVICE_BUSY	0x2019
#define DRIVER_NAME			"mtp"

unsigned int mtp_rx_req_len = MTP_RX_BUFFER_INIT_SIZE;
module_param(mtp_rx_req_len, uint, 0444);

unsigned int mtp_tx_req_len = MTP_TX_BUFFER_INIT_SIZE;
module_param(mtp_tx_req_len, uint, 0444);

unsigned int mtp_tx_reqs = MTP_TX_REQ_MAX;
module_param(mtp_tx_reqs, uint, 0444);

static const char mtp_shortname[] = DRIVER_NAME "_usb";

struct mtp_dev;

struct mtp_rx_req {
	struct usb_request *req;
	struct mtp_dev *dev;
	bool busy;
	bool done;
};

struct mtp_dev {
	struct usb_composite_dev *cdev;
	spinlock_t lock;

	struct usb_ep *ep_in;
	struct usb_ep *ep_out;
	struct usb_ep *ep_intr;

	int state;
	atomic_t open_excl;
	atomic_t ioctl_excl;

	struct list_head tx_idle;
	struct list_head intr_idle;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
	wait_queue_head_t intr_wq;
	struct mtp_rx_req rx_req[RX_REQ_MAX];
	unsigned int tx_req_len;
	unsigned int rx_req_len;

	struct workqueue_struct *wq;
	struct work_struct send_file_work;
	struct work_struct receive_file_work;
	struct file *xfer_file;
	loff_t xfer_file_offset;
	int64_t xfer_file_length;
	unsigned int xfer_send_header;
	uint16_t xfer_command;
	uint32_t xfer_transaction_id;
	int xfer_result;
	struct mutex read_mutex;
	struct rw_semaphore xfer_sem;
	struct kref ref;
};

static struct usb_interface_descriptor mtp_interface_desc = {
	.bLength		= USB_DT_INTERFACE_SIZE,
	.bDescriptorType	= USB_DT_INTERFACE,
	.bNumEndpoints		= 3,
	.bInterfaceClass	= USB_CLASS_VENDOR_SPEC,
	.bInterfaceSubClass	= USB_SUBCLASS_VENDOR_SPEC,
};

static struct usb_interface_descriptor ptp_interface_desc = {
	.bLength		= USB_DT_INTERFACE_SIZE,
	.bDescriptorType	= USB_DT_INTERFACE,
	.bNumEndpoints		= 3,
	.bInterfaceClass	= USB_CLASS_STILL_IMAGE,
	.bInterfaceSubClass	= 1,
	.bInterfaceProtocol	= 1,
};

static const struct usb_endpoint_descriptor mtp_ss_in_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(1024),
};

static const struct usb_endpoint_descriptor mtp_ss_out_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(1024),
};

static const struct usb_endpoint_descriptor mtp_hs_in_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(512),
};

static const struct usb_endpoint_descriptor mtp_hs_out_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
	.wMaxPacketSize		= cpu_to_le16(512),
};

static const struct usb_endpoint_descriptor mtp_fs_in_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
};

static const struct usb_endpoint_descriptor mtp_fs_out_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_OUT,
	.bmAttributes		= USB_ENDPOINT_XFER_BULK,
};

static const struct usb_endpoint_descriptor mtp_intr_desc = {
	.bLength		= USB_DT_ENDPOINT_SIZE,
	.bDescriptorType	= USB_DT_ENDPOINT,
	.bEndpointAddress	= USB_DIR_IN,
	.bmAttributes		= USB_ENDPOINT_XFER_INT,
	.wMaxPacketSize		= cpu_to_le16(INTR_BUFFER_SIZE),
	.bInterval		= 6,
};

static const struct usb_ss_ep_comp_descriptor mtp_ss_bulk_comp_desc = {
	.bLength		= USB_DT_SS_ENDPOINT_COMP,
	.bDescriptorType	= USB_DT_SS_ENDPOINT_COMP,
	.bMaxBurst		= 15,
};

static const struct usb_ss_ep_comp_descriptor mtp_intr_ss_comp_desc = {
	.bLength		= USB_DT_SS_ENDPOINT_COMP,
	.bDescriptorType	= USB_DT_SS_ENDPOINT_COMP,
	.wBytesPerInterval	= cpu_to_le16(INTR_BUFFER_SIZE),
};

static u8 mtp_os_string[] = {
	18,
	USB_DT_STRING,
	'M', 0, 'S', 0, 'F', 0, 'T', 0, '1', 0, '0', 0, '0', 0,
	1,
	0
};

struct mtp_ext_config_desc_header {
	__le32 dwLength;
	__u16 bcdVersion;
	__le16 wIndex;
	__u8 bCount;
	__u8 reserved[7];
};

struct mtp_ext_config_desc_function {
	__u8 bFirstInterfaceNumber;
	__u8 bInterfaceCount;
	__u8 compatibleID[8];
	__u8 subCompatibleID[8];
	__u8 reserved[6];
};

struct mtp_ext_config_desc {
	struct mtp_ext_config_desc_header header;
	struct mtp_ext_config_desc_function function;
};

static struct mtp_ext_config_desc mtp_ext_config_desc = {
	.header = {
		.dwLength = cpu_to_le32(sizeof(struct mtp_ext_config_desc)),
		.bcdVersion = cpu_to_le16(0x0100),
		.wIndex = cpu_to_le16(4),
		.bCount = 1,
	},
	.function = {
		.bFirstInterfaceNumber = 0,
		.bInterfaceCount = 1,
		.compatibleID = { 'M', 'T', 'P' },
	},
};

struct mtp_device_status {
	__le16 wLength;
	__le16 wCode;
};

struct mtp_data_header {
	__le32 length;
	__le16 type;
	__le16 command;
	__le32 transaction_id;
};

struct mtp_instance {
	struct usb_function_instance func_inst;
	const char *name;
	struct mtp_dev *dev;
	struct usb_function function;
	bool mtp_config;
	struct usb_interface_descriptor interface_desc;
	struct usb_endpoint_descriptor fs_in_desc;
	struct usb_endpoint_descriptor fs_out_desc;
	struct usb_endpoint_descriptor hs_in_desc;
	struct usb_endpoint_descriptor hs_out_desc;
	struct usb_endpoint_descriptor ss_in_desc;
	struct usb_endpoint_descriptor ss_out_desc;
	struct usb_endpoint_descriptor intr_desc;
	struct usb_ss_ep_comp_descriptor ss_in_comp_desc;
	struct usb_ss_ep_comp_descriptor ss_out_comp_desc;
	struct usb_ss_ep_comp_descriptor intr_ss_comp_desc;
	struct usb_descriptor_header *fs_descs[5];
	struct usb_descriptor_header *hs_descs[5];
	struct usb_descriptor_header *ss_descs[8];
	struct usb_string string_defs[2];
	struct usb_gadget_strings string_table;
	struct usb_gadget_strings *strings[2];
	char mtp_ext_compat_id[16];
	struct usb_os_desc mtp_os_desc;
	atomic_t function_allocated;
};

static DEFINE_MUTEX(mtp_lifecycle_lock);
static DEFINE_SPINLOCK(mtp_dev_lock);
static struct mtp_dev *_mtp_dev;
static unsigned int mtp_instance_count;

static inline struct mtp_instance *func_to_mtp_instance(struct usb_function *f)
{
	return container_of(f, struct mtp_instance, function);
}

static void mtp_dev_release(struct kref *ref);
static void mtp_free(struct usb_function *f);

static struct usb_request *mtp_request_new(struct usb_ep *ep, int buffer_size)
{
	struct usb_request *req;

	req = usb_ep_alloc_request(ep, GFP_KERNEL);
	if (!req)
		return NULL;

	req->buf = kmalloc(buffer_size, GFP_KERNEL);
	if (!req->buf) {
		usb_ep_free_request(ep, req);
		return NULL;
	}

	return req;
}

static void mtp_request_free(struct usb_request *req, struct usb_ep *ep)
{
	if (req) {
		kfree(req->buf);
		usb_ep_free_request(ep, req);
	}
}

static inline int mtp_lock(atomic_t *excl)
{
	if (atomic_inc_return(excl) == 1)
		return 0;

	atomic_dec(excl);
	return -1;
}

static inline void mtp_unlock(atomic_t *excl)
{
	atomic_dec(excl);
}

static void mtp_req_put(struct mtp_dev *dev, struct list_head *head,
			struct usb_request *req)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	list_add_tail(&req->list, head);
	spin_unlock_irqrestore(&dev->lock, flags);
}

static struct usb_request *mtp_req_get(struct mtp_dev *dev,
				       struct list_head *head)
{
	unsigned long flags;
	struct usb_request *req = NULL;

	spin_lock_irqsave(&dev->lock, flags);
	if (!list_empty(head)) {
		req = list_first_entry(head, struct usb_request, list);
		list_del(&req->list);
	}
	spin_unlock_irqrestore(&dev->lock, flags);

	return req;
}

static void mtp_complete_in(struct usb_ep *ep, struct usb_request *req)
{
	struct mtp_dev *dev = req->context;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	if (req->status && dev->state != STATE_OFFLINE &&
	    dev->state != STATE_CANCELED)
		dev->state = STATE_ERROR;
	spin_unlock_irqrestore(&dev->lock, flags);

	mtp_req_put(dev, &dev->tx_idle, req);
	wake_up(&dev->write_wq);
}

static void mtp_complete_out(struct usb_ep *ep, struct usb_request *req)
{
	struct mtp_rx_req *slot = req->context;
	struct mtp_dev *dev = slot->dev;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	slot->done = true;
	if (req->status && dev->state != STATE_OFFLINE &&
	    dev->state != STATE_CANCELED)
		dev->state = STATE_ERROR;
	spin_unlock_irqrestore(&dev->lock, flags);

	wake_up(&dev->read_wq);
}

static void mtp_complete_intr(struct usb_ep *ep, struct usb_request *req)
{
	struct mtp_dev *dev = req->context;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	if (req->status && dev->state != STATE_OFFLINE &&
	    dev->state != STATE_CANCELED)
		dev->state = STATE_ERROR;
	spin_unlock_irqrestore(&dev->lock, flags);

	mtp_req_put(dev, &dev->intr_idle, req);
	wake_up(&dev->intr_wq);
}

static int mtp_rx_submit(struct mtp_dev *dev, struct mtp_rx_req *slot,
			 unsigned int length)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dev->lock, flags);
	if (slot->busy) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -EBUSY;
	}
	slot->done = false;
	slot->busy = true;
	spin_unlock_irqrestore(&dev->lock, flags);

	slot->req->length = length;
	ret = usb_ep_queue(dev->ep_out, slot->req, GFP_KERNEL);
	if (!ret)
		return 0;

	spin_lock_irqsave(&dev->lock, flags);
	slot->busy = false;
	slot->done = false;
	spin_unlock_irqrestore(&dev->lock, flags);
	return ret;
}

static int mtp_rx_finish(struct mtp_dev *dev, struct mtp_rx_req *slot,
			 bool cancel, unsigned int *actual)
{
	unsigned long flags;
	bool busy;
	bool done;
	int status;

	spin_lock_irqsave(&dev->lock, flags);
	busy = slot->busy;
	done = slot->done;
	if (!busy) {
		spin_unlock_irqrestore(&dev->lock, flags);
		*actual = 0;
		return 0;
	}
	spin_unlock_irqrestore(&dev->lock, flags);

	if (cancel && !done)
		usb_ep_dequeue(dev->ep_out, slot->req);
	if (!done)
		wait_event(dev->read_wq, READ_ONCE(slot->done));

	spin_lock_irqsave(&dev->lock, flags);
	status = slot->req->status;
	*actual = slot->req->actual;
	slot->busy = false;
	slot->done = false;
	spin_unlock_irqrestore(&dev->lock, flags);
	return status;
}

static void mtp_free_requests(struct mtp_dev *dev)
{
	struct usb_request *req;
	unsigned int actual;
	int i;

	for (i = 0; i < RX_REQ_MAX; i++) {
		mtp_rx_finish(dev, &dev->rx_req[i], true, &actual);
		mtp_request_free(dev->rx_req[i].req, dev->ep_out);
		dev->rx_req[i].req = NULL;
		dev->rx_req[i].dev = NULL;
		dev->rx_req[i].busy = false;
		dev->rx_req[i].done = false;
	}

	while ((req = mtp_req_get(dev, &dev->tx_idle)))
		mtp_request_free(req, dev->ep_in);

	while ((req = mtp_req_get(dev, &dev->intr_idle)))
		mtp_request_free(req, dev->ep_intr);
}

static int mtp_create_bulk_endpoints(struct mtp_instance *fi_mtp)
{
	struct mtp_dev *dev = fi_mtp->dev;
	struct usb_composite_dev *cdev = dev->cdev;
	unsigned int tx_len;
	unsigned int rx_len;
	unsigned int tx_reqs;
	struct usb_request *req;
	int i;

	dev->ep_in = usb_ep_autoconfig(cdev->gadget, &fi_mtp->fs_in_desc);
	if (!dev->ep_in)
		goto fail;

	dev->ep_out = usb_ep_autoconfig(cdev->gadget, &fi_mtp->fs_out_desc);
	if (!dev->ep_out)
		goto fail;

	dev->ep_intr = usb_ep_autoconfig(cdev->gadget, &fi_mtp->intr_desc);
	if (!dev->ep_intr)
		goto fail;

	dev->ep_in->driver_data = dev;
	dev->ep_out->driver_data = dev;
	dev->ep_intr->driver_data = dev;

	fi_mtp->hs_in_desc.bEndpointAddress =
		fi_mtp->fs_in_desc.bEndpointAddress;
	fi_mtp->hs_out_desc.bEndpointAddress =
		fi_mtp->fs_out_desc.bEndpointAddress;
	fi_mtp->ss_in_desc.bEndpointAddress =
		fi_mtp->fs_in_desc.bEndpointAddress;
	fi_mtp->ss_out_desc.bEndpointAddress =
		fi_mtp->fs_out_desc.bEndpointAddress;

	if (!mtp_tx_reqs)
		tx_reqs = MTP_TX_REQ_MAX;
	else
		tx_reqs = min_t(unsigned int, mtp_tx_reqs, MTP_TX_REQ_MAX);
	tx_len = clamp_t(unsigned int, mtp_tx_req_len,
			 MTP_MIN_REQ_LEN, MTP_TX_BUFFER_INIT_SIZE);
	tx_len = round_down(tx_len, MTP_MIN_REQ_LEN);
	rx_len = clamp_t(unsigned int, mtp_rx_req_len,
			 MTP_MIN_REQ_LEN, MTP_RX_BUFFER_INIT_SIZE);
	rx_len = round_down(rx_len, MTP_MIN_REQ_LEN);

retry_tx_alloc:
	for (i = 0; i < tx_reqs; i++) {
		req = mtp_request_new(dev->ep_in, tx_len);
		if (!req) {
			if (tx_len <= MTP_BULK_BUFFER_SIZE)
				goto fail_requests;
			mtp_free_requests(dev);
			tx_len = MTP_BULK_BUFFER_SIZE;
			goto retry_tx_alloc;
		}
		req->complete = mtp_complete_in;
		req->context = dev;
		mtp_req_put(dev, &dev->tx_idle, req);
	}

retry_rx_alloc:
	for (i = 0; i < RX_REQ_MAX; i++) {
		req = mtp_request_new(dev->ep_out, rx_len);
		if (!req) {
			if (rx_len <= MTP_BULK_BUFFER_SIZE)
				goto fail_requests;
			while (i--)
				mtp_request_free(dev->rx_req[i].req,
						 dev->ep_out);
			memset(dev->rx_req, 0, sizeof(dev->rx_req));
			rx_len = MTP_BULK_BUFFER_SIZE;
			goto retry_rx_alloc;
		}
		req->complete = mtp_complete_out;
		dev->rx_req[i].req = req;
		dev->rx_req[i].dev = dev;
		dev->rx_req[i].busy = false;
		dev->rx_req[i].done = false;
		req->context = &dev->rx_req[i];
	}

	for (i = 0; i < INTR_REQ_MAX; i++) {
		req = mtp_request_new(dev->ep_intr, INTR_BUFFER_SIZE);
		if (!req)
			goto fail_requests;
		req->complete = mtp_complete_intr;
		req->context = dev;
		mtp_req_put(dev, &dev->intr_idle, req);
	}

	dev->tx_req_len = tx_len;
	dev->rx_req_len = rx_len;
	return 0;

fail_requests:
	mtp_free_requests(dev);
fail:
	dev->ep_in = NULL;
	dev->ep_out = NULL;
	dev->ep_intr = NULL;
	return -ENODEV;
}

static ssize_t mtp_read_online(struct mtp_dev *dev, char __user *buf,
			       size_t count)
{
	struct usb_composite_dev *cdev;
	struct usb_ep *ep_out;
	struct usb_request *req;
	struct mtp_rx_req *read_slot;
	ssize_t r = count;
	ssize_t xfer;
	size_t len;
	unsigned int actual;
	unsigned long flags;
	int ret, status, state;

	if (!count)
		return 0;

	guard(rwsem_read)(&dev->xfer_sem);
	cdev = READ_ONCE(dev->cdev);
	ep_out = READ_ONCE(dev->ep_out);

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->state == STATE_OFFLINE) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -EAGAIN;
	}
	if (!cdev || !ep_out) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -ENODEV;
	}

	len = ALIGN(count, ep_out->maxpacket);
	if (len > dev->rx_req_len) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -EINVAL;
	}

	if (ep_out->desc) {
		len = usb_ep_align_maybe(cdev->gadget, ep_out, count);
		if (len > MTP_BULK_BUFFER_SIZE) {
			spin_unlock_irqrestore(&dev->lock, flags);
			return -EINVAL;
		}
	}
	if (dev->state == STATE_CANCELED) {
		dev->state = STATE_READY;
		spin_unlock_irqrestore(&dev->lock, flags);
		return -ECANCELED;
	}
	dev->state = STATE_BUSY;
	spin_unlock_irqrestore(&dev->lock, flags);

	mutex_lock(&dev->read_mutex);
requeue_req:
	read_slot = &dev->rx_req[0];
	req = read_slot->req;
	if (!req) {
		r = -ENODEV;
		goto done_unlock;
	}
	ret = mtp_rx_submit(dev, read_slot, len);
	if (ret < 0) {
		r = -EIO;
		goto done_unlock;
	}

	ret = wait_event_interruptible(dev->read_wq,
			READ_ONCE(read_slot->done) ||
			READ_ONCE(dev->state) != STATE_BUSY);
	status = mtp_rx_finish(dev, read_slot, true, &actual);

	spin_lock_irqsave(&dev->lock, flags);
	state = dev->state;
	if (state == STATE_CANCELED) {
		r = -ECANCELED;
		spin_unlock_irqrestore(&dev->lock, flags);
		goto done_unlock;
	}
	if (state == STATE_OFFLINE) {
		r = status ? status : -ESHUTDOWN;
		spin_unlock_irqrestore(&dev->lock, flags);
		goto done_unlock;
	}
	spin_unlock_irqrestore(&dev->lock, flags);
	if (ret < 0) {
		r = ret;
		goto done_unlock;
	}
	if (status) {
		r = status;
		goto done_unlock;
	}
	if (state != STATE_BUSY) {
		r = -EIO;
		goto done_unlock;
	}
	if (!actual)
		goto requeue_req;

	xfer = min_t(ssize_t, actual, count);
	r = xfer;
	if (copy_to_user(buf, req->buf, xfer))
		r = -EFAULT;

done_unlock:
	mutex_unlock(&dev->read_mutex);
	spin_lock_irq(&dev->lock);
	if (dev->state == STATE_CANCELED)
		r = -ECANCELED;
	else if (dev->state != STATE_OFFLINE)
		dev->state = STATE_READY;
	spin_unlock_irq(&dev->lock);

	return r;
}

static ssize_t mtp_read(struct file *fp, char __user *buf,
			size_t count, loff_t *pos)
{
	struct mtp_dev *dev = fp->private_data;
	ssize_t ret;

	for (;;) {
		ret = mtp_read_online(dev, buf, count);
		if (ret != -EAGAIN)
			return ret;
		ret = wait_event_interruptible(dev->read_wq,
					       READ_ONCE(dev->state) !=
					       STATE_OFFLINE);
		if (ret < 0)
			return ret;
	}
}

static ssize_t mtp_write(struct file *fp, const char __user *buf,
			 size_t count, loff_t *pos)
{
	struct mtp_dev *dev = fp->private_data;
	struct usb_request *req = NULL;
	ssize_t r = count;
	unsigned int xfer;
	bool send_zlp = false;
	int ret;

	guard(rwsem_read)(&dev->xfer_sem);
	spin_lock_irq(&dev->lock);
	if (dev->state == STATE_CANCELED) {
		dev->state = STATE_READY;
		spin_unlock_irq(&dev->lock);
		return -ECANCELED;
	}
	if (dev->state == STATE_OFFLINE || !dev->ep_in) {
		spin_unlock_irq(&dev->lock);
		return -ENODEV;
	}
	dev->state = STATE_BUSY;
	spin_unlock_irq(&dev->lock);

	if (!(count & (dev->ep_in->maxpacket - 1)))
		send_zlp = true;

	while (count || send_zlp) {
		if (!count)
			send_zlp = false;

		if (dev->state != STATE_BUSY) {
			r = -EIO;
			break;
		}

		req = NULL;
		ret = wait_event_interruptible(dev->write_wq,
			((req = mtp_req_get(dev, &dev->tx_idle)) ||
			 READ_ONCE(dev->state) != STATE_BUSY));
		if (READ_ONCE(dev->state) != STATE_BUSY) {
			if (READ_ONCE(dev->state) == STATE_CANCELED)
				r = -ECANCELED;
			else if (READ_ONCE(dev->state) == STATE_OFFLINE)
				r = -ESHUTDOWN;
			else
				r = -EIO;
			break;
		}
		if (!req) {
			if (!ret)
				ret = -EIO;
			r = ret;
			break;
		}

		xfer = min_t(size_t, count, dev->tx_req_len);
		if (xfer && copy_from_user(req->buf, buf, xfer)) {
			r = -EFAULT;
			break;
		}

		req->length = xfer;
		ret = usb_ep_queue(dev->ep_in, req, GFP_KERNEL);
		if (ret < 0) {
			r = -EIO;
			break;
		}
		req = NULL;
		buf += xfer;
		count -= xfer;
	}

	if (req)
		mtp_req_put(dev, &dev->tx_idle, req);

	spin_lock_irq(&dev->lock);
	if (dev->state == STATE_CANCELED)
		r = -ECANCELED;
	else if (dev->state != STATE_OFFLINE)
		dev->state = STATE_READY;
	spin_unlock_irq(&dev->lock);

	return r;
}

static void mtp_mark_transfer_error(struct mtp_dev *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->state != STATE_OFFLINE && dev->state != STATE_CANCELED)
		dev->state = STATE_ERROR;
	spin_unlock_irqrestore(&dev->lock, flags);
}

static void send_file_work(struct work_struct *data)
{
	struct mtp_dev *dev = container_of(data, struct mtp_dev,
					   send_file_work);
	struct usb_request *req = NULL;
	struct mtp_data_header *header;
	struct file *filp;
	loff_t offset;
	int64_t count;
	int xfer, ret, hdr_size;
	int r = 0;
	bool send_zlp = false;

	filp = dev->xfer_file;
	offset = dev->xfer_file_offset;
	count = dev->xfer_file_length;

	if (count < 0) {
		dev->xfer_result = -EINVAL;
		return;
	}

	if (dev->xfer_send_header) {
		hdr_size = sizeof(struct mtp_data_header);
		if (count > MTP_MAX_FILE_SIZE - hdr_size) {
			dev->xfer_result = -EFBIG;
			return;
		}
		count += hdr_size;
	} else {
		hdr_size = 0;
	}

	if (!(count & (dev->ep_in->maxpacket - 1)))
		send_zlp = true;

	while (count > 0 || send_zlp) {
		if (!count)
			send_zlp = false;

		req = NULL;
		ret = wait_event_interruptible(dev->write_wq,
			((req = mtp_req_get(dev, &dev->tx_idle)) ||
			 READ_ONCE(dev->state) != STATE_BUSY));
		if (READ_ONCE(dev->state) != STATE_BUSY) {
			if (READ_ONCE(dev->state) == STATE_CANCELED)
				r = -ECANCELED;
			else if (READ_ONCE(dev->state) == STATE_OFFLINE)
				r = -ESHUTDOWN;
			else
				r = -EIO;
			break;
		}
		if (!req) {
			if (!ret)
				ret = -EIO;
			r = ret;
			break;
		}

		xfer = min_t(int64_t, count, dev->tx_req_len);

		if (hdr_size) {
			header = req->buf;
			header->length = cpu_to_le32(min_t(int64_t, count,
							  MTP_MAX_FILE_SIZE));
			header->type = cpu_to_le16(2);
			header->command = cpu_to_le16(dev->xfer_command);
			header->transaction_id =
				cpu_to_le32(dev->xfer_transaction_id);
		}

		ret = kernel_read(filp, req->buf + hdr_size,
				  xfer - hdr_size, &offset);
		if (ret < 0) {
			r = ret;
			break;
		}
		if (!ret && xfer > hdr_size) {
			r = -EIO;
			break;
		}

		xfer = ret + hdr_size;
		hdr_size = 0;
		req->length = xfer;
		ret = usb_ep_queue(dev->ep_in, req, GFP_KERNEL);
		if (ret < 0) {
			mtp_mark_transfer_error(dev);
			r = -EIO;
			break;
		}

		req = NULL;
		count -= xfer;
	}

	if (req)
		mtp_req_put(dev, &dev->tx_idle, req);

	dev->xfer_result = r;
}

static int mtp_kernel_write_all(struct file *filp, const void *buf,
				size_t count, loff_t *offset)
{
	size_t done = 0;
	ssize_t ret;

	while (done < count) {
		ret = kernel_write(filp, buf + done, count - done, offset);
		if (ret < 0)
			return ret;
		if (!ret)
			return -EIO;
		done += ret;
	}

	return 0;
}

static void receive_file_work(struct work_struct *data)
{
	struct mtp_dev *dev = container_of(data, struct mtp_dev,
					   receive_file_work);
	struct mtp_rx_req *read_slot = NULL;
	struct mtp_rx_req *write_slot = NULL;
	struct file *filp;
	loff_t offset;
	int64_t count;
	unsigned int actual;
	unsigned int request_len;
	int ret, status, cur_buf = 0;
	int r = 0;

	filp = dev->xfer_file;
	offset = dev->xfer_file_offset;
	count = dev->xfer_file_length;

	if (count < 0) {
		dev->xfer_result = -EINVAL;
		return;
	}

	mutex_lock(&dev->read_mutex);
	if (READ_ONCE(dev->state) == STATE_OFFLINE) {
		r = -ESHUTDOWN;
		goto done;
	}

	while (count > 0 || write_slot) {
		if (count > 0) {
			read_slot = &dev->rx_req[cur_buf];
			cur_buf = (cur_buf + 1) % RX_REQ_MAX;
			request_len = dev->rx_req_len;
			if (count != 0xffffffff)
				request_len = min_t(int64_t, count,
						    request_len);
			ret = mtp_rx_submit(dev, read_slot, request_len);
			if (ret < 0) {
				r = -EIO;
				mtp_mark_transfer_error(dev);
				break;
			}
		}

		if (write_slot) {
			ret = mtp_kernel_write_all(filp,
						   write_slot->req->buf,
						   write_slot->req->actual,
						   &offset);
			if (ret < 0) {
				r = ret;
				mtp_mark_transfer_error(dev);
				if (read_slot) {
					mtp_rx_finish(dev, read_slot, true,
						      &actual);
					read_slot = NULL;
				}
				break;
			}
			write_slot = NULL;
		}

		if (read_slot) {
			ret = wait_event_interruptible(dev->read_wq,
				READ_ONCE(read_slot->done) ||
				READ_ONCE(dev->state) != STATE_BUSY);
			request_len = read_slot->req->length;
			if (!READ_ONCE(read_slot->done) || ret < 0 ||
			    READ_ONCE(dev->state) != STATE_BUSY) {
				status = mtp_rx_finish(dev, read_slot, true,
						       &actual);
				if (READ_ONCE(dev->state) == STATE_CANCELED)
					r = -ECANCELED;
				else if (READ_ONCE(dev->state) == STATE_OFFLINE)
					r = status ? status : -ESHUTDOWN;
				else if (ret < 0)
					r = ret;
				else
					r = status ? status : -EIO;
				read_slot = NULL;
				break;
			}
			status = mtp_rx_finish(dev, read_slot, false, &actual);
			if (READ_ONCE(dev->state) == STATE_CANCELED) {
				r = -ECANCELED;
				read_slot = NULL;
				break;
			}
			if (READ_ONCE(dev->state) == STATE_OFFLINE) {
				r = status ? status : -ESHUTDOWN;
				read_slot = NULL;
				break;
			}
			if (status) {
				r = status;
				mtp_mark_transfer_error(dev);
				read_slot = NULL;
				break;
			}

			if (count == 0xffffffff) {
				if (actual < request_len)
					count = 0;
			} else {
				count -= actual;
				if (actual < request_len && count != 0) {
					r = -EIO;
					mtp_mark_transfer_error(dev);
					read_slot = NULL;
					break;
				}
			}
			write_slot = read_slot;
			read_slot = NULL;
		}
	}

done:
	if (read_slot)
		mtp_rx_finish(dev, read_slot, true, &actual);
	mutex_unlock(&dev->read_mutex);
	dev->xfer_result = r;
}

static int mtp_send_event(struct mtp_dev *dev, struct mtp_event *event)
{
	struct usb_request *req;
	int ret;
	size_t length = event->length;

	if (length > INTR_BUFFER_SIZE)
		return -EINVAL;

	guard(rwsem_read)(&dev->xfer_sem);
	if (dev->state == STATE_OFFLINE)
		return -ENODEV;

	ret = wait_event_interruptible_timeout(dev->intr_wq,
			((req = mtp_req_get(dev, &dev->intr_idle)) ||
			 dev->state == STATE_OFFLINE),
			msecs_to_jiffies(1000));
	if (!req) {
		if (dev->state == STATE_OFFLINE)
			return -ENODEV;
		return ret ? ret : -ETIME;
	}

	if (copy_from_user(req->buf, (void __user *)event->data, length)) {
		mtp_req_put(dev, &dev->intr_idle, req);
		return -EFAULT;
	}
	req->length = length;
	ret = usb_ep_queue(dev->ep_intr, req, GFP_KERNEL);
	if (ret)
		mtp_req_put(dev, &dev->intr_idle, req);

	return ret;
}

static long mtp_send_receive_ioctl(struct file *fp, unsigned int code,
				   struct mtp_file_range *mfr)
{
	struct mtp_dev *dev = fp->private_data;
	struct usb_ep *ep;
	struct file *filp;
	struct work_struct *work;
	int ret = -EINVAL;

	if (mtp_lock(&dev->ioctl_excl))
		return -EBUSY;

	guard(rwsem_read)(&dev->xfer_sem);
	ep = READ_ONCE(dev->ep_out);
	if (code == MTP_SEND_FILE || code == MTP_SEND_FILE_WITH_HEADER)
		ep = READ_ONCE(dev->ep_in);

	spin_lock_irq(&dev->lock);
	if (dev->state == STATE_CANCELED) {
		dev->state = STATE_READY;
		spin_unlock_irq(&dev->lock);
		ret = -ECANCELED;
		goto out;
	}
	if (dev->state == STATE_OFFLINE || !READ_ONCE(dev->cdev) || !ep) {
		spin_unlock_irq(&dev->lock);
		ret = -ENODEV;
		goto out;
	}
	dev->state = STATE_BUSY;
	spin_unlock_irq(&dev->lock);

	filp = fget(mfr->fd);
	if (!filp) {
		ret = -EBADF;
		goto fail;
	}

	dev->xfer_file = filp;
	dev->xfer_file_offset = mfr->offset;
	dev->xfer_file_length = mfr->length;
	dev->xfer_send_header = 0;

	if (code == MTP_SEND_FILE_WITH_HEADER) {
		work = &dev->send_file_work;
		dev->xfer_send_header = 1;
		dev->xfer_command = mfr->command;
		dev->xfer_transaction_id = mfr->transaction_id;
	} else if (code == MTP_SEND_FILE) {
		work = &dev->send_file_work;
	} else {
		work = &dev->receive_file_work;
	}

	queue_work(dev->wq, work);
	flush_work(work);
	fput(filp);
	ret = dev->xfer_result;

fail:
	spin_lock_irq(&dev->lock);
	if (dev->state == STATE_CANCELED)
		ret = -ECANCELED;
	else if (dev->state != STATE_OFFLINE)
		dev->state = STATE_READY;
	spin_unlock_irq(&dev->lock);
out:
	mtp_unlock(&dev->ioctl_excl);
	return ret;
}

static long mtp_ioctl(struct file *fp, unsigned int code, unsigned long value)
{
	struct mtp_dev *dev = fp->private_data;
	struct mtp_file_range mfr;
	struct mtp_event event;
	int ret;

	switch (code) {
	case MTP_SEND_FILE:
	case MTP_RECEIVE_FILE:
	case MTP_SEND_FILE_WITH_HEADER:
		if (copy_from_user(&mfr, (void __user *)value, sizeof(mfr)))
			return -EFAULT;
		return mtp_send_receive_ioctl(fp, code, &mfr);
	case MTP_SEND_EVENT:
		if (mtp_lock(&dev->ioctl_excl))
			return -EBUSY;
		if (copy_from_user(&event, (void __user *)value, sizeof(event)))
			ret = -EFAULT;
		else
			ret = mtp_send_event(dev, &event);
		mtp_unlock(&dev->ioctl_excl);
		return ret;
	default:
		return -EINVAL;
	}
}

#ifdef CONFIG_COMPAT
static long compat_mtp_ioctl(struct file *fp, unsigned int code,
			     unsigned long value)
{
	struct mtp_dev *dev = fp->private_data;
	struct mtp_file_range mfr;
	struct __compat_mtp_file_range cmfr;
	struct mtp_event event;
	struct __compat_mtp_event cevent;
	unsigned int cmd;
	int ret;

	switch (code) {
	case COMPAT_MTP_SEND_FILE:
		cmd = MTP_SEND_FILE;
		break;
	case COMPAT_MTP_RECEIVE_FILE:
		cmd = MTP_RECEIVE_FILE;
		break;
	case COMPAT_MTP_SEND_FILE_WITH_HEADER:
		cmd = MTP_SEND_FILE_WITH_HEADER;
		break;
	case COMPAT_MTP_SEND_EVENT:
		cmd = MTP_SEND_EVENT;
		break;
	default:
		return -ENOIOCTLCMD;
	}

	if (cmd != MTP_SEND_EVENT) {
		if (copy_from_user(&cmfr, (void __user *)value, sizeof(cmfr)))
			return -EFAULT;
		mfr.fd = cmfr.fd;
		mfr.offset = cmfr.offset;
		mfr.length = cmfr.length;
		mfr.command = cmfr.command;
		mfr.transaction_id = cmfr.transaction_id;
		return mtp_send_receive_ioctl(fp, cmd, &mfr);
	}

	if (mtp_lock(&dev->ioctl_excl))
		return -EBUSY;
	if (copy_from_user(&cevent, (void __user *)value, sizeof(cevent))) {
		ret = -EFAULT;
		goto out;
	}
	event.length = cevent.length;
	event.data = compat_ptr(cevent.data);
	ret = mtp_send_event(dev, &event);
out:
	mtp_unlock(&dev->ioctl_excl);
	return ret;
}
#endif

static int mtp_open(struct inode *ip, struct file *fp)
{
	struct mtp_dev *dev;
	unsigned long flags;

	spin_lock(&mtp_dev_lock);
	dev = _mtp_dev;
	if (dev)
		kref_get(&dev->ref);
	spin_unlock(&mtp_dev_lock);
	if (!dev)
		return -ENODEV;

	if (mtp_lock(&dev->open_excl)) {
		kref_put(&dev->ref, mtp_dev_release);
		return -EBUSY;
	}

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->state != STATE_OFFLINE)
		dev->state = STATE_READY;
	spin_unlock_irqrestore(&dev->lock, flags);

	fp->private_data = dev;
	return 0;
}

static int mtp_release(struct inode *ip, struct file *fp)
{
	struct mtp_dev *dev = fp->private_data;

	mtp_unlock(&dev->open_excl);
	kref_put(&dev->ref, mtp_dev_release);
	return 0;
}

static const struct file_operations mtp_fops = {
	.owner		= THIS_MODULE,
	.read		= mtp_read,
	.write		= mtp_write,
	.unlocked_ioctl	= mtp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= compat_mtp_ioctl,
#endif
	.open		= mtp_open,
	.release	= mtp_release,
};

static struct miscdevice mtp_device = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= mtp_shortname,
	.fops	= &mtp_fops,
};

static int mtp_ctrlrequest(struct usb_function *f,
			   const struct usb_ctrlrequest *ctrl)
{
	struct mtp_instance *fi_mtp = func_to_mtp_instance(f);
	struct mtp_dev *dev = fi_mtp->dev;
	struct usb_composite_dev *cdev = f->config->cdev;
	int value = -EOPNOTSUPP;
	u16 w_index = le16_to_cpu(ctrl->wIndex);
	u16 w_value = le16_to_cpu(ctrl->wValue);
	u16 w_length = le16_to_cpu(ctrl->wLength);
	unsigned long flags;

	if (ctrl->bRequestType ==
			(USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE) &&
	    ctrl->bRequest == USB_REQ_GET_DESCRIPTOR &&
	    (w_value >> 8) == USB_DT_STRING &&
	    (w_value & 0xff) == MTP_OS_STRING_ID) {
		value = min_t(u16, w_length, sizeof(mtp_os_string));
		memcpy(cdev->req->buf, mtp_os_string, value);
	} else if ((ctrl->bRequestType & USB_TYPE_MASK) == USB_TYPE_VENDOR) {
		if (ctrl->bRequest == 1 &&
		    (ctrl->bRequestType & USB_DIR_IN) &&
		    (w_index == 4 || w_index == 5)) {
			struct mtp_ext_config_desc desc = mtp_ext_config_desc;

			desc.function.bFirstInterfaceNumber =
				fi_mtp->interface_desc.bInterfaceNumber;
			value = min_t(u16, w_length, sizeof(desc));
			if (!fi_mtp->mtp_config)
				desc.function.compatibleID[0] = 'P';
			memcpy(cdev->req->buf, &desc, value);
		}
	} else if ((ctrl->bRequestType & USB_TYPE_MASK) ==
		   USB_TYPE_CLASS) {
		if (ctrl->bRequest == MTP_REQ_CANCEL &&
		    w_index == fi_mtp->interface_desc.bInterfaceNumber &&
		    w_value == 0) {
			spin_lock_irqsave(&dev->lock, flags);
			if (dev->state == STATE_BUSY) {
				dev->state = STATE_CANCELED;
				wake_up(&dev->read_wq);
				wake_up(&dev->write_wq);
				wake_up(&dev->intr_wq);
			}
			spin_unlock_irqrestore(&dev->lock, flags);
			value = w_length;
		} else if (ctrl->bRequest == MTP_REQ_GET_DEVICE_STATUS &&
			   w_index ==
				   fi_mtp->interface_desc.bInterfaceNumber &&
			   w_value == 0) {
			struct mtp_device_status *status = cdev->req->buf;

			status->wLength =
				cpu_to_le16(sizeof(struct mtp_device_status));
			spin_lock_irqsave(&dev->lock, flags);
			if (dev->state == STATE_CANCELED)
				status->wCode =
					cpu_to_le16(MTP_RESPONSE_DEVICE_BUSY);
			else
				status->wCode =
					cpu_to_le16(MTP_RESPONSE_OK);
			spin_unlock_irqrestore(&dev->lock, flags);
			value = min_t(u16, w_length, sizeof(*status));
		}
	}

	return value;
}

static int mtp_function_bind(struct usb_configuration *c,
			     struct usb_function *f)
{
	struct usb_composite_dev *cdev = c->cdev;
	struct mtp_instance *fi_mtp = func_to_mtp_instance(f);
	struct mtp_dev *dev = fi_mtp->dev;
	int id;
	int ret;

	guard(rwsem_write)(&dev->xfer_sem);
	if (dev->cdev)
		return -EBUSY;
	dev->cdev = cdev;
	dev->state = STATE_OFFLINE;
	f->strings = fi_mtp->strings;

	id = usb_interface_id(c, f);
	if (id < 0) {
		ret = id;
		goto fail;
	}
	fi_mtp->interface_desc.bInterfaceNumber = id;

	if (!fi_mtp->interface_desc.iInterface) {
		ret = usb_string_id(cdev);
		if (ret < 0)
			goto fail;
		fi_mtp->string_defs[INTERFACE_STRING_INDEX].id = ret;
		fi_mtp->interface_desc.iInterface = ret;
	}

	if (cdev->use_os_string) {
		f->os_desc_table = kzalloc(sizeof(*f->os_desc_table),
					   GFP_KERNEL);
		if (!f->os_desc_table) {
			ret = -ENOMEM;
			goto fail;
		}
		f->os_desc_n = 1;
		f->os_desc_table[0].if_id = id;
		f->os_desc_table[0].os_desc = &fi_mtp->mtp_os_desc;
	}

	ret = mtp_create_bulk_endpoints(fi_mtp);
	if (ret)
		goto fail;

	ret = usb_assign_descriptors(f, fi_mtp->fs_descs, fi_mtp->hs_descs,
				     fi_mtp->ss_descs, fi_mtp->ss_descs);
	if (ret)
		goto fail_requests;

	dev->cdev = cdev;
	return 0;

fail_requests:
	mtp_free_requests(dev);
fail:
	fi_mtp->string_defs[INTERFACE_STRING_INDEX].id = 0;
	fi_mtp->interface_desc.iInterface = 0;
	kfree(f->os_desc_table);
	f->os_desc_table = NULL;
	f->os_desc_n = 0;
	dev->ep_in = NULL;
	dev->ep_out = NULL;
	dev->ep_intr = NULL;
	dev->cdev = NULL;
	return ret;
}

static void mtp_function_unbind(struct usb_configuration *c,
				struct usb_function *f)
{
	struct mtp_instance *fi_mtp = func_to_mtp_instance(f);
	struct mtp_dev *dev = fi_mtp->dev;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->state = STATE_OFFLINE;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	wake_up(&dev->intr_wq);

	guard(rwsem_write)(&dev->xfer_sem);
	mtp_free_requests(dev);
	fi_mtp->string_defs[INTERFACE_STRING_INDEX].id = 0;
	fi_mtp->interface_desc.iInterface = 0;
	kfree(f->os_desc_table);
	f->os_desc_table = NULL;
	f->os_desc_n = 0;
	usb_free_all_descriptors(f);

	dev->ep_in = NULL;
	dev->ep_out = NULL;
	dev->ep_intr = NULL;
	dev->cdev = NULL;
}

static int mtp_function_set_alt(struct usb_function *f,
				unsigned int intf, unsigned int alt)
{
	struct mtp_instance *fi_mtp = func_to_mtp_instance(f);
	struct mtp_dev *dev = fi_mtp->dev;
	struct usb_composite_dev *cdev = f->config->cdev;
	unsigned long flags;
	int ret;

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_in);
	if (ret)
		return ret;
	ret = usb_ep_enable(dev->ep_in);
	if (ret)
		return ret;

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_out);
	if (ret)
		goto disable_in;
	ret = usb_ep_enable(dev->ep_out);
	if (ret)
		goto disable_in;

	ret = config_ep_by_speed(cdev->gadget, f, dev->ep_intr);
	if (ret)
		goto disable_out;
	ret = usb_ep_enable(dev->ep_intr);
	if (ret)
		goto disable_out;

	spin_lock_irqsave(&dev->lock, flags);
	dev->state = STATE_READY;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up(&dev->read_wq);
	return 0;

disable_out:
	usb_ep_disable(dev->ep_out);
disable_in:
	usb_ep_disable(dev->ep_in);
	return ret;
}

static void mtp_function_disable(struct usb_function *f)
{
	struct mtp_instance *fi_mtp = func_to_mtp_instance(f);
	struct mtp_dev *dev = fi_mtp->dev;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->state = STATE_OFFLINE;
	spin_unlock_irqrestore(&dev->lock, flags);
	wake_up(&dev->read_wq);
	wake_up(&dev->write_wq);
	wake_up(&dev->intr_wq);

	usb_ep_disable(dev->ep_intr);
	usb_ep_disable(dev->ep_out);
	usb_ep_disable(dev->ep_in);
}

static void mtp_dev_release(struct kref *ref)
{
	struct mtp_dev *dev = container_of(ref, struct mtp_dev, ref);

	destroy_workqueue(dev->wq);
	kfree(dev);
}

static int mtp_setup(struct mtp_instance *fi_mtp, bool mtp_config)
{
	struct mtp_dev *dev;
	int ret;

	mutex_lock(&mtp_lifecycle_lock);
	dev = _mtp_dev;
	if (!dev) {
		dev = kzalloc(sizeof(*dev), GFP_KERNEL);
		if (!dev) {
			mutex_unlock(&mtp_lifecycle_lock);
			return -ENOMEM;
		}

		kref_init(&dev->ref);
		spin_lock_init(&dev->lock);
		mutex_init(&dev->read_mutex);
		init_rwsem(&dev->xfer_sem);
		init_waitqueue_head(&dev->read_wq);
		init_waitqueue_head(&dev->write_wq);
		init_waitqueue_head(&dev->intr_wq);
		INIT_LIST_HEAD(&dev->tx_idle);
		INIT_LIST_HEAD(&dev->intr_idle);

		dev->wq = create_singlethread_workqueue("f_mtp");
		if (!dev->wq) {
			mutex_unlock(&mtp_lifecycle_lock);
			kfree(dev);
			return -ENOMEM;
		}
		INIT_WORK(&dev->send_file_work, send_file_work);
		INIT_WORK(&dev->receive_file_work, receive_file_work);

		ret = misc_register(&mtp_device);
		if (ret) {
			mutex_unlock(&mtp_lifecycle_lock);
			destroy_workqueue(dev->wq);
			kfree(dev);
			return ret;
		}

		spin_lock(&mtp_dev_lock);
		_mtp_dev = dev;
		spin_unlock(&mtp_dev_lock);
	}
	mtp_instance_count++;
	mutex_unlock(&mtp_lifecycle_lock);

	fi_mtp->dev = dev;
	fi_mtp->mtp_config = mtp_config;
	fi_mtp->interface_desc = mtp_config ? mtp_interface_desc :
						ptp_interface_desc;
	fi_mtp->fs_in_desc = mtp_fs_in_desc;
	fi_mtp->fs_out_desc = mtp_fs_out_desc;
	fi_mtp->hs_in_desc = mtp_hs_in_desc;
	fi_mtp->hs_out_desc = mtp_hs_out_desc;
	fi_mtp->ss_in_desc = mtp_ss_in_desc;
	fi_mtp->ss_out_desc = mtp_ss_out_desc;
	fi_mtp->intr_desc = mtp_intr_desc;
	fi_mtp->ss_in_comp_desc = mtp_ss_bulk_comp_desc;
	fi_mtp->ss_out_comp_desc = mtp_ss_bulk_comp_desc;
	fi_mtp->intr_ss_comp_desc = mtp_intr_ss_comp_desc;
	fi_mtp->fs_descs[0] =
		(struct usb_descriptor_header *)&fi_mtp->interface_desc;
	fi_mtp->fs_descs[1] =
		(struct usb_descriptor_header *)&fi_mtp->fs_in_desc;
	fi_mtp->fs_descs[2] =
		(struct usb_descriptor_header *)&fi_mtp->fs_out_desc;
	fi_mtp->fs_descs[3] =
		(struct usb_descriptor_header *)&fi_mtp->intr_desc;
	fi_mtp->hs_descs[0] =
		(struct usb_descriptor_header *)&fi_mtp->interface_desc;
	fi_mtp->hs_descs[1] =
		(struct usb_descriptor_header *)&fi_mtp->hs_in_desc;
	fi_mtp->hs_descs[2] =
		(struct usb_descriptor_header *)&fi_mtp->hs_out_desc;
	fi_mtp->hs_descs[3] =
		(struct usb_descriptor_header *)&fi_mtp->intr_desc;
	fi_mtp->ss_descs[0] =
		(struct usb_descriptor_header *)&fi_mtp->interface_desc;
	fi_mtp->ss_descs[1] =
		(struct usb_descriptor_header *)&fi_mtp->ss_in_desc;
	fi_mtp->ss_descs[2] =
		(struct usb_descriptor_header *)&fi_mtp->ss_in_comp_desc;
	fi_mtp->ss_descs[3] =
		(struct usb_descriptor_header *)&fi_mtp->ss_out_desc;
	fi_mtp->ss_descs[4] =
		(struct usb_descriptor_header *)&fi_mtp->ss_out_comp_desc;
	fi_mtp->ss_descs[5] =
		(struct usb_descriptor_header *)&fi_mtp->intr_desc;
	fi_mtp->ss_descs[6] =
		(struct usb_descriptor_header *)&fi_mtp->intr_ss_comp_desc;

	fi_mtp->string_defs[INTERFACE_STRING_INDEX].s = "MTP";
	fi_mtp->string_table.language = 0x0409;
	fi_mtp->string_table.strings = fi_mtp->string_defs;
	fi_mtp->strings[0] = &fi_mtp->string_table;

	fi_mtp->function.name = DRIVER_NAME;
	fi_mtp->function.bind = mtp_function_bind;
	fi_mtp->function.unbind = mtp_function_unbind;
	fi_mtp->function.set_alt = mtp_function_set_alt;
	fi_mtp->function.disable = mtp_function_disable;
	fi_mtp->function.setup = mtp_ctrlrequest;
	fi_mtp->function.free_func = mtp_free;

	return 0;
}

static void mtp_cleanup(struct mtp_dev *dev)
{
	bool last;

	mutex_lock(&mtp_lifecycle_lock);
	last = !--mtp_instance_count;
	if (last) {
		WARN_ON(_mtp_dev != dev);
		spin_lock(&mtp_dev_lock);
		_mtp_dev = NULL;
		spin_unlock(&mtp_dev_lock);
		misc_deregister(&mtp_device);
	}
	mutex_unlock(&mtp_lifecycle_lock);

	if (last)
		kref_put(&dev->ref, mtp_dev_release);
}

static void mtp_free(struct usb_function *f)
{
	struct mtp_instance *fi_mtp = func_to_mtp_instance(f);

	atomic_set(&fi_mtp->function_allocated, 0);
}

static struct mtp_instance *to_mtp_instance(struct config_item *item)
{
	return container_of(to_config_group(item), struct mtp_instance,
			    func_inst.group);
}

static void mtp_attr_release(struct config_item *item)
{
	struct mtp_instance *fi_mtp = to_mtp_instance(item);

	usb_put_function_instance(&fi_mtp->func_inst);
}

static struct configfs_item_operations mtp_item_ops = {
	.release	= mtp_attr_release,
};

static const struct config_item_type mtp_func_type = {
	.ct_item_ops	= &mtp_item_ops,
	.ct_owner	= THIS_MODULE,
};

static struct mtp_instance *to_fi_mtp(struct usb_function_instance *fi)
{
	return container_of(fi, struct mtp_instance, func_inst);
}

static int mtp_set_inst_name(struct usb_function_instance *fi,
			     const char *name)
{
	struct mtp_instance *fi_mtp = to_fi_mtp(fi);
	char *ptr;
	size_t name_len;

	name_len = strlen(name) + 1;
	if (name_len > MAX_INST_NAME_LEN)
		return -ENAMETOOLONG;

	ptr = kstrdup(name, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	kfree(fi_mtp->name);
	fi_mtp->name = ptr;
	return 0;
}

static void mtp_free_inst(struct usb_function_instance *fi)
{
	struct mtp_instance *fi_mtp = to_fi_mtp(fi);

	kfree(fi_mtp->name);
	mtp_cleanup(fi_mtp->dev);
	kfree(fi_mtp);
}

struct usb_function_instance *alloc_inst_mtp_ptp(bool mtp_config)
{
	struct mtp_instance *fi_mtp;
	struct config_group *group;
	struct usb_os_desc *descs[1];
	char *names[1];
	int ret;

	fi_mtp = kzalloc(sizeof(*fi_mtp), GFP_KERNEL);
	if (!fi_mtp)
		return ERR_PTR(-ENOMEM);
	atomic_set(&fi_mtp->function_allocated, 0);

	ret = mtp_setup(fi_mtp, mtp_config);
	if (ret) {
		kfree(fi_mtp);
		return ERR_PTR(ret);
	}

	fi_mtp->func_inst.set_inst_name = mtp_set_inst_name;
	fi_mtp->func_inst.free_func_inst = mtp_free_inst;
	fi_mtp->mtp_os_desc.ext_compat_id = fi_mtp->mtp_ext_compat_id;
	memcpy(fi_mtp->mtp_ext_compat_id, mtp_config ? "MTP" : "PTP", 3);
	INIT_LIST_HEAD(&fi_mtp->mtp_os_desc.ext_prop);
	descs[0] = &fi_mtp->mtp_os_desc;
	names[0] = "MTP";
	config_group_init_type_name(&fi_mtp->func_inst.group, "",
				    &mtp_func_type);
	group = usb_os_desc_prepare_interf_dir(&fi_mtp->func_inst.group,
					       1, descs, names, THIS_MODULE);
	if (IS_ERR(group)) {
		ret = PTR_ERR(group);
		mtp_free_inst(&fi_mtp->func_inst);
		return ERR_PTR(ret);
	}

	return &fi_mtp->func_inst;
}
EXPORT_SYMBOL_GPL(alloc_inst_mtp_ptp);

static struct usb_function_instance *mtp_alloc_inst(void)
{
	return alloc_inst_mtp_ptp(true);
}

struct usb_function *function_alloc_mtp_ptp(struct usb_function_instance *fi,
					    bool mtp_config)
{
	struct mtp_instance *fi_mtp = to_fi_mtp(fi);

	if (!fi_mtp->dev || IS_ERR(fi_mtp->dev))
		return ERR_PTR(-EINVAL);
	if (fi_mtp->mtp_config != mtp_config)
		return ERR_PTR(-EINVAL);
	if (atomic_cmpxchg(&fi_mtp->function_allocated, 0, 1))
		return ERR_PTR(-EBUSY);

	return &fi_mtp->function;
}
EXPORT_SYMBOL_GPL(function_alloc_mtp_ptp);

static struct usb_function *mtp_alloc(struct usb_function_instance *fi)
{
	return function_alloc_mtp_ptp(fi, true);
}

DECLARE_USB_FUNCTION_INIT(mtp, mtp_alloc_inst, mtp_alloc);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MTP function driver");
