// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/jiffies.h>
#include <linux/device/devres.h>
#include <linux/gfp.h>
#include <linux/mhi.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/pci.h>
#include <linux/qrtr.h>
#include <linux/skbuff.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/spinlock.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <net/sock.h>

#include "qrtr.h"

#define SDX55M_PCI_DEV_ID		0x0306
#define QMI_WDA_SERVICE_ID		0x1a
#define QMI_WDA_SET_DATA_FORMAT_REQ	0x0020
#define QMI_TIME_SERVICE_ID		0x16
#define QMI_TIME_TURN_ON_IND_REQ	0x0023
#define QMI_TIME_TLV_IND_ID		0x01
#define QMI_TIME_IND_QTIMER_DELTA	18
#define QMI_CTL_FLAG_RESPONSE		0x02
#define QMI_TLV_RESULT_CODE		0x02
#define WDA_TLV_COALESCING_INFO		0x1d
#define QRTR_MHI_MAX_SVC_EPS		4

static unsigned int ul_wait_ms = 200;
module_param(ul_wait_ms, uint, 0644);

static unsigned int hello_defer_ms = 5000;
module_param(hello_defer_ms, uint, 0644);

static bool wda_disable_coalescing = true;
module_param(wda_disable_coalescing, bool, 0644);
MODULE_PARM_DESC(wda_disable_coalescing,
		 "Clear SDX55M WDA coalescing_info TLV (default true)");

static bool time_block_qtimer_ind = true;
module_param(time_block_qtimer_ind, bool, 0644);
MODULE_PARM_DESC(time_block_qtimer_ind,
		 "Block SDX55M QMI_TIME QTimer delta indication (default true)");

struct qrtr_mhi_svc_ep {
	bool valid;
	u32 node;
	u32 port;
};

struct qrtr_mhi_dev {
	struct qrtr_endpoint ep;
	struct mhi_device *mhi_dev;
	struct device *dev;
	wait_queue_head_t ul_wq;
	spinlock_t hello_lock;
	struct sk_buff *held_hello;
	unsigned long hello_held_at;
	struct delayed_work hello_work;
	struct qrtr_mhi_svc_ep wda_eps[QRTR_MHI_MAX_SVC_EPS];
	struct qrtr_mhi_svc_ep time_eps[QRTR_MHI_MAX_SVC_EPS];
	bool defer_hello;
	bool rx_hello_seen;
	bool dead;
};

static bool qrtr_mhi_is_hello(const void *data, size_t len, u32 *dst_node)
{
	const u8 *p = data;

	if (len < 16)
		return false;
	if (p[0] == 1) {
		const __le32 *v1 = data;

		if (len < 32 || le32_to_cpu(v1[1]) != QRTR_TYPE_HELLO)
			return false;
		if (dst_node)
			*dst_node = le32_to_cpu(v1[6]);
		return true;
	}
	if (p[0] == 3) {
		const __le16 *v2 = (const __le16 *)(p + 8);

		if (p[1] != QRTR_TYPE_HELLO)
			return false;
		if (dst_node)
			*dst_node = le16_to_cpu(v2[2]);
		return true;
	}
	return false;
}

static struct sk_buff *qrtr_mhi_take_held_hello(struct qrtr_mhi_dev *qdev,
						bool rx_hello)
{
	struct sk_buff *skb;
	unsigned long flags;

	spin_lock_irqsave(&qdev->hello_lock, flags);
	if (rx_hello)
		WRITE_ONCE(qdev->rx_hello_seen, true);
	skb = qdev->held_hello;
	qdev->held_hello = NULL;
	spin_unlock_irqrestore(&qdev->hello_lock, flags);
	return skb;
}

/*
 * SDX55M publishes RFS/5003 on node 2 (and cellular QMI services on node 3)
 * reliably when the modem initiates the first IPCR HELLO. Hold the AP's
 * unsolicited HELLO until the modem HELLO arrives (or hello_defer_ms elapses),
 * then release it immediately before posting the modem HELLO to QRTR core.
 */
static void qrtr_mhi_rx_hello_check(struct qrtr_mhi_dev *qdev,
				    const void *data, size_t len)
{
	unsigned long flags;
	struct sk_buff *skb;
	u32 dst_node = 0;
	int rc;

	if (!qrtr_mhi_is_hello(data, len, &dst_node))
		return;

	skb = qrtr_mhi_take_held_hello(qdev, true);
	if (!skb)
		return;

	cancel_delayed_work(&qdev->hello_work);
	if (skb->sk)
		sock_hold(skb->sk);
	rc = mhi_queue_skb(qdev->mhi_dev, DMA_TO_DEVICE, skb, skb->len,
			   MHI_EOT);
	dev_info(qdev->dev,
		 "ipcr AP HELLO released on modem HELLO (dst %u) after %u ms rc=%d\n",
		 dst_node, jiffies_to_msecs(jiffies - qdev->hello_held_at), rc);
	if (!rc)
		return;

	if (skb->sk)
		sock_put(skb->sk);
	spin_lock_irqsave(&qdev->hello_lock, flags);
	if (!qdev->held_hello && !qdev->dead) {
		qdev->held_hello = skb;
		skb = NULL;
	}
	spin_unlock_irqrestore(&qdev->hello_lock, flags);
	if (skb)
		kfree_skb(skb);
	else
		schedule_delayed_work(&qdev->hello_work, 0);
}

struct qrtr_mhi_pkt_info {
	u32 type;
	u32 src_node;
	u32 src_port;
	u32 dst_node;
	u32 dst_port;
	size_t hdr_len;
	size_t payload_len;
	bool confirm_rx;
};

static bool qrtr_mhi_parse_pkt(const void *data, size_t len,
			       struct qrtr_mhi_pkt_info *info)
{
	const u8 *p = data;

	if (len < 16)
		return false;
	if (p[0] == 1) {
		if (len < 32)
			return false;
		info->type = get_unaligned_le32(p + 4);
		info->src_node = get_unaligned_le32(p + 8);
		info->src_port = get_unaligned_le32(p + 12);
		info->confirm_rx = !!get_unaligned_le32(p + 16);
		info->payload_len = get_unaligned_le32(p + 20);
		info->dst_node = get_unaligned_le32(p + 24);
		info->dst_port = get_unaligned_le32(p + 28);
		info->hdr_len = 32;
	} else if (p[0] == 3) {
		info->type = p[1];
		info->confirm_rx = !!(p[2] & BIT(0));
		info->hdr_len = 16 + p[3];
		info->payload_len = get_unaligned_le32(p + 4);
		info->src_node = get_unaligned_le16(p + 8);
		info->src_port = get_unaligned_le16(p + 10);
		info->dst_node = get_unaligned_le16(p + 12);
		info->dst_port = get_unaligned_le16(p + 14);
	} else {
		return false;
	}

	return info->hdr_len <= len && info->payload_len <= len - info->hdr_len;
}

static void qrtr_mhi_update_svc_ep(struct qrtr_mhi_svc_ep *eps, u32 type,
				   u32 node, u32 port)
{
	int i, slot = -1;

	for (i = 0; i < QRTR_MHI_MAX_SVC_EPS; i++) {
		if (eps[i].valid && eps[i].node == node &&
		    eps[i].port == port) {
			slot = i;
			break;
		}
		if (!eps[i].valid && slot < 0)
			slot = i;
	}
	if (type == QRTR_TYPE_NEW_SERVER && slot >= 0) {
		eps[slot].valid = true;
		eps[slot].node = node;
		eps[slot].port = port;
	} else if (type == QRTR_TYPE_DEL_SERVER && slot >= 0 &&
		   eps[slot].valid) {
		eps[slot].valid = false;
	}
}

static void qrtr_mhi_rx_snoop_svcs(struct qrtr_mhi_dev *qdev,
				   const void *data, size_t len)
{
	struct qrtr_mhi_pkt_info info;
	struct qrtr_ctrl_pkt pkt;
	struct qrtr_mhi_svc_ep *eps;
	unsigned long flags;
	u32 svc, node, port;

	if (!qrtr_mhi_parse_pkt(data, len, &info))
		return;
	if (info.type == QRTR_TYPE_BYE) {
		spin_lock_irqsave(&qdev->hello_lock, flags);
		memset(qdev->wda_eps, 0, sizeof(qdev->wda_eps));
		memset(qdev->time_eps, 0, sizeof(qdev->time_eps));
		spin_unlock_irqrestore(&qdev->hello_lock, flags);
		return;
	}
	if (info.type != QRTR_TYPE_NEW_SERVER &&
	    info.type != QRTR_TYPE_DEL_SERVER)
		return;
	if (info.payload_len < sizeof(pkt))
		return;

	memcpy(&pkt, (const u8 *)data + info.hdr_len, sizeof(pkt));
	svc = le32_to_cpu(pkt.server.service);
	if (svc == QMI_WDA_SERVICE_ID)
		eps = qdev->wda_eps;
	else if (svc == QMI_TIME_SERVICE_ID)
		eps = qdev->time_eps;
	else
		return;

	node = le32_to_cpu(pkt.server.node);
	port = le32_to_cpu(pkt.server.port);

	spin_lock_irqsave(&qdev->hello_lock, flags);
	qrtr_mhi_update_svc_ep(eps, info.type, node, port);
	spin_unlock_irqrestore(&qdev->hello_lock, flags);
}

static bool qrtr_mhi_is_svc_dst(struct qrtr_mhi_dev *qdev,
				const struct qrtr_mhi_svc_ep *eps,
				u32 node, u32 port)
{
	unsigned long flags;
	bool match = false;
	int i;

	spin_lock_irqsave(&qdev->hello_lock, flags);
	for (i = 0; i < QRTR_MHI_MAX_SVC_EPS; i++) {
		if (eps[i].valid && eps[i].node == node &&
		    eps[i].port == port) {
			match = true;
			break;
		}
	}
	spin_unlock_irqrestore(&qdev->hello_lock, flags);
	return match;
}

/*
 * Stock vendor netmgr_config.xml negotiates QMAPv5 with WDA TLV 0x1d
 * (coalescing_info) enabled for IP_HW0_RSC (ch104). When the host uses
 * only IP_HW0 (ch100/101), modem hardware coalescing stalls the data
 * channel under traffic. Clear TLV 0x1d in place while preserving full
 * QMAPv5 framing, UL/DL aggregation, hardware checksum offload, and DFC.
 */
static void qrtr_mhi_clear_wda_coalescing(struct qrtr_mhi_dev *qdev,
					  struct sk_buff *skb)
{
	struct qrtr_mhi_pkt_info info;
	size_t msg_end, pos;
	u16 msg_id, msg_len;
	u8 *payload;

	if (!READ_ONCE(wda_disable_coalescing) || !qdev->defer_hello)
		return;
	if (!qrtr_mhi_parse_pkt(skb->data, skb->len, &info))
		return;
	if (info.type != QRTR_TYPE_DATA ||
	    !qrtr_mhi_is_svc_dst(qdev, qdev->wda_eps,
				 info.dst_node, info.dst_port))
		return;
	if (info.payload_len < sizeof(struct qmi_header))
		return;

	payload = skb->data + info.hdr_len;
	if (payload[0] != QMI_REQUEST)
		return;
	msg_id = get_unaligned_le16(payload + 3);
	msg_len = get_unaligned_le16(payload + 5);
	msg_end = sizeof(struct qmi_header) + msg_len;
	if (msg_id != QMI_WDA_SET_DATA_FORMAT_REQ || msg_end > info.payload_len)
		return;

	if (skb_ensure_writable(skb, info.hdr_len + msg_end))
		return;
	payload = skb->data + info.hdr_len;

	pos = sizeof(struct qmi_header);
	while (pos + 3 <= msg_end) {
		u8 tlv_type = payload[pos];
		u16 tlv_len = get_unaligned_le16(payload + pos + 1);
		u8 *val = payload + pos + 3;

		if (pos + 3 + tlv_len > msg_end)
			break;
		if (tlv_type == WDA_TLV_COALESCING_INFO && tlv_len >= 2 &&
		    (val[0] || val[1])) {
			u8 old0 = val[0], old1 = val[1];

			memset(val, 0, tlv_len);
			dev_info(qdev->dev,
				 "qrtr_mhi: cleared SDX55M WDA coalescing_info (0x%02x%02x -> 0x0000)\n",
				 old0, old1);
			return;
		}
		pos += 3 + tlv_len;
	}
}

/*
 * Stock vendor time_daemon enables SDX55M QMI_TIME QTimer delta indication
 * (msg_id=0x0023, ind=18), then opens legacy /sys/bus/mhi/devices/0306_* /time
 * on every 0x0039 indication. Without that 4.19 sysfs node it replies
 * (local=0, remote=0), causing the modem to wake the AP every ~200s
 * indefinitely. Synthesize a success QMI response locally so time_daemon
 * completes init while the modem never arms indication 18.
 */
static bool qrtr_mhi_intercept_time_ind(struct qrtr_mhi_dev *qdev,
					const struct sk_buff *skb)
{
	struct qrtr_mhi_pkt_info info;
	const u8 *payload;
	size_t msg_end, pos;
	u16 txn_id, msg_id, msg_len;
	bool match = false;
	struct {
		__le32 hdr[8];
		u8 qmi[16];
	} __packed resp = { };
	int rc;

	if (!READ_ONCE(time_block_qtimer_ind) || !qdev->defer_hello)
		return false;
	if (!qrtr_mhi_parse_pkt(skb->data, skb->len, &info))
		return false;
	if (info.type != QRTR_TYPE_DATA ||
	    !qrtr_mhi_is_svc_dst(qdev, qdev->time_eps,
				 info.dst_node, info.dst_port))
		return false;
	if (info.payload_len < sizeof(struct qmi_header))
		return false;

	payload = skb->data + info.hdr_len;
	if (payload[0] != QMI_REQUEST)
		return false;
	txn_id = get_unaligned_le16(payload + 1);
	msg_id = get_unaligned_le16(payload + 3);
	msg_len = get_unaligned_le16(payload + 5);
	msg_end = sizeof(struct qmi_header) + msg_len;
	if (msg_id != QMI_TIME_TURN_ON_IND_REQ || msg_end > info.payload_len)
		return false;

	pos = sizeof(struct qmi_header);
	while (pos + 3 <= msg_end) {
		u8 tlv_type = payload[pos];
		u16 tlv_len = get_unaligned_le16(payload + pos + 1);
		const u8 *val = payload + pos + 3;

		if (pos + 3 + tlv_len > msg_end)
			break;
		if (tlv_type == QMI_TIME_TLV_IND_ID && tlv_len == 4 &&
		    get_unaligned_le32(val) == QMI_TIME_IND_QTIMER_DELTA) {
			match = true;
			break;
		}
		pos += 3 + tlv_len;
	}
	if (!match)
		return false;

	/* QRTR v1 (32 B) + QMI hdr (7 B) + result TLV (7 B) + 2 B zero pad */
	resp.hdr[0] = cpu_to_le32(1);
	resp.hdr[1] = cpu_to_le32(QRTR_TYPE_DATA);
	resp.hdr[2] = cpu_to_le32(info.dst_node);
	resp.hdr[3] = cpu_to_le32(info.dst_port);
	resp.hdr[4] = cpu_to_le32(0);
	resp.hdr[5] = cpu_to_le32(14);
	resp.hdr[6] = cpu_to_le32(info.src_node);
	resp.hdr[7] = cpu_to_le32(info.src_port);

	resp.qmi[0] = QMI_CTL_FLAG_RESPONSE;
	put_unaligned_le16(txn_id, resp.qmi + 1);
	put_unaligned_le16(QMI_TIME_TURN_ON_IND_REQ, resp.qmi + 3);
	put_unaligned_le16(7, resp.qmi + 5);
	resp.qmi[7] = QMI_TLV_RESULT_CODE;
	put_unaligned_le16(4, resp.qmi + 8);

	rc = qrtr_endpoint_post(&qdev->ep, &resp, sizeof(resp));
	if (rc) {
		dev_warn(qdev->dev,
			 "qrtr_mhi: failed to synthesize QMI_TIME ind=%u resp (rc=%d), forwarding\n",
			 QMI_TIME_IND_QTIMER_DELTA, rc);
		return false;
	}

	if (info.confirm_rx) {
		struct {
			__le32 hdr[8];
			struct qrtr_ctrl_pkt ctrl;
		} __packed resume = { };

		resume.hdr[0] = cpu_to_le32(1);
		resume.hdr[1] = cpu_to_le32(QRTR_TYPE_RESUME_TX);
		resume.hdr[2] = cpu_to_le32(info.dst_node);
		resume.hdr[3] = cpu_to_le32(QRTR_PORT_CTRL);
		resume.hdr[4] = cpu_to_le32(0);
		resume.hdr[5] = cpu_to_le32(sizeof(resume.ctrl));
		resume.hdr[6] = cpu_to_le32(info.src_node);
		resume.hdr[7] = cpu_to_le32(QRTR_PORT_CTRL);
		resume.ctrl.cmd = cpu_to_le32(QRTR_TYPE_RESUME_TX);
		resume.ctrl.client.node = cpu_to_le32(info.dst_node);
		resume.ctrl.client.port = cpu_to_le32(info.dst_port);

		rc = qrtr_endpoint_post(&qdev->ep, &resume, sizeof(resume));
		if (rc)
			dev_warn(qdev->dev,
				 "qrtr_mhi: failed to synthesize RESUME_TX (rc=%d)\n",
				 rc);
	}

	dev_info(qdev->dev,
		 "qrtr_mhi: blocked SDX55M QMI_TIME QTimer delta ind=%u (txn=%u)\n",
		 QMI_TIME_IND_QTIMER_DELTA, txn_id);
	return true;
}

/* From MHI to QRTR */
static void qcom_mhi_qrtr_dl_callback(struct mhi_device *mhi_dev,
				      struct mhi_result *mhi_res)
{
	struct qrtr_mhi_dev *qdev = dev_get_drvdata(&mhi_dev->dev);
	int rc;

	if (!qdev || (mhi_res->transaction_status && mhi_res->transaction_status != -ENOTCONN))
		return;

	/* Channel got reset. So just free the buffer */
	if (mhi_res->transaction_status == -ENOTCONN) {
		devm_free_pages(&mhi_dev->dev, (unsigned long)mhi_res->buf_addr);
		return;
	}

	if (qdev->defer_hello) {
		if (!READ_ONCE(qdev->rx_hello_seen))
			qrtr_mhi_rx_hello_check(qdev, mhi_res->buf_addr,
						mhi_res->bytes_xferd);
		qrtr_mhi_rx_snoop_svcs(qdev, mhi_res->buf_addr,
				       mhi_res->bytes_xferd);
	}

	rc = qrtr_endpoint_post(&qdev->ep, mhi_res->buf_addr,
				mhi_res->bytes_xferd);
	if (rc == -EINVAL)
		dev_err(qdev->dev, "invalid ipcrouter packet\n");

	/* Done with the buffer, now recycle it for future use */
	rc = mhi_queue_buf(mhi_dev, DMA_FROM_DEVICE, mhi_res->buf_addr,
			   mhi_dev->mhi_cntrl->buffer_len, MHI_EOT);
	if (rc)
		dev_err(&mhi_dev->dev, "Failed to recycle the buffer: %d\n", rc);
}

/* From QRTR to MHI */
static void qcom_mhi_qrtr_ul_callback(struct mhi_device *mhi_dev,
				      struct mhi_result *mhi_res)
{
	struct qrtr_mhi_dev *qdev = dev_get_drvdata(&mhi_dev->dev);
	struct sk_buff *skb = mhi_res->buf_addr;

	if (skb->sk)
		sock_put(skb->sk);
	consume_skb(skb);

	if (qdev)
		wake_up(&qdev->ul_wq);
}

static bool qrtr_mhi_ctrl_active(struct qrtr_mhi_dev *qdev)
{
	struct mhi_controller *mhi_cntrl =
		qdev->mhi_dev ? qdev->mhi_dev->mhi_cntrl : NULL;

	return mhi_cntrl && READ_ONCE(mhi_cntrl->dev_state) == MHI_STATE_M0;
}

static bool qrtr_mhi_ul_ready(struct qrtr_mhi_dev *qdev)
{
	return READ_ONCE(qdev->dead) || !qrtr_mhi_ctrl_active(qdev) ||
	       !mhi_queue_is_full(qdev->mhi_dev, DMA_TO_DEVICE);
}

static int qrtr_mhi_xmit(struct qrtr_mhi_dev *qdev, struct sk_buff *skb)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(READ_ONCE(ul_wait_ms));
	long left;
	int rc;

	if (READ_ONCE(qdev->dead) || !qrtr_mhi_ctrl_active(qdev)) {
		rc = -ENODEV;
		goto free_skb;
	}

	rc = skb_linearize(skb);
	if (rc)
		goto free_skb;

	qrtr_mhi_clear_wda_coalescing(qdev, skb);
	if (qrtr_mhi_intercept_time_ind(qdev, skb)) {
		consume_skb(skb);
		return 0;
	}

	for (;;) {
		if (skb->sk)
			sock_hold(skb->sk);
		rc = mhi_queue_skb(qdev->mhi_dev, DMA_TO_DEVICE, skb, skb->len,
				   MHI_EOT);
		if (!rc)
			return 0;
		if (skb->sk)
			sock_put(skb->sk);
		if (rc != -EAGAIN)
			goto free_skb;

		if (!skb->sk || !qdev->defer_hello || !qrtr_mhi_ctrl_active(qdev))
			goto free_skb;

		left = (long)deadline - (long)jiffies;
		if (left <= 0)
			goto free_skb;
		left = wait_event_interruptible_timeout(qdev->ul_wq,
							qrtr_mhi_ul_ready(qdev),
							left);
		if (left < 0) {
			rc = left;
			goto free_skb;
		}
		if (READ_ONCE(qdev->dead) || !qrtr_mhi_ctrl_active(qdev)) {
			rc = -ENODEV;
			goto free_skb;
		}
	}

free_skb:
	kfree_skb(skb);
	return rc;
}

static void qrtr_mhi_hello_timeout(struct work_struct *work)
{
	struct qrtr_mhi_dev *qdev = container_of(to_delayed_work(work),
						 struct qrtr_mhi_dev, hello_work);
	struct sk_buff *skb = qrtr_mhi_take_held_hello(qdev, false);

	if (!skb)
		return;
	if (!READ_ONCE(qdev->rx_hello_seen))
		dev_warn(qdev->dev,
			 "ipcr no modem HELLO within %u ms; sending AP HELLO\n",
			 jiffies_to_msecs(jiffies - qdev->hello_held_at));
	qrtr_mhi_xmit(qdev, skb);
}

/* Send data over MHI */
static int qcom_mhi_qrtr_send(struct qrtr_endpoint *ep, struct sk_buff *skb)
{
	struct qrtr_mhi_dev *qdev = container_of(ep, struct qrtr_mhi_dev, ep);
	unsigned int defer_ms = READ_ONCE(hello_defer_ms);
	unsigned long flags;
	bool held = false;

	if (qdev->defer_hello && defer_ms && !READ_ONCE(qdev->rx_hello_seen) &&
	    qrtr_mhi_is_hello(skb->data, skb->len, NULL)) {
		spin_lock_irqsave(&qdev->hello_lock, flags);
		if (!qdev->rx_hello_seen && !qdev->held_hello && !qdev->dead) {
			qdev->held_hello = skb;
			qdev->hello_held_at = jiffies;
			held = true;
		}
		spin_unlock_irqrestore(&qdev->hello_lock, flags);
		if (held) {
			dev_info(qdev->dev,
				 "ipcr holding AP HELLO until modem HELLO (max %u ms)\n",
				 defer_ms);
			schedule_delayed_work(&qdev->hello_work,
					      msecs_to_jiffies(defer_ms));
			return 0;
		}
	}

	return qrtr_mhi_xmit(qdev, skb);
}

/* Go on with fewer DL buffers than descriptors, but not with fewer than this. */
#define QRTR_MHI_MIN_DL_BUFS	8

static int qcom_mhi_qrtr_queue_dl_buffers(struct mhi_device *mhi_dev)
{
	size_t len = mhi_dev->mhi_cntrl->buffer_len;
	int total, queued, ret;
	void *buf;

	total = mhi_get_free_desc_count(mhi_dev, DMA_FROM_DEVICE);
	for (queued = 0; queued < total; queued++) {
		/*
		 * Whole pages: devm_kmalloc() adds its header to the power of
		 * two length, which doubles the contiguous memory needed.
		 */
		buf = (void *)devm_get_free_pages(&mhi_dev->dev,
						  GFP_KERNEL | __GFP_RETRY_MAYFAIL,
						  get_order(len));
		if (!buf) {
			if (queued < QRTR_MHI_MIN_DL_BUFS)
				return -ENOMEM;
			dev_warn(&mhi_dev->dev, "only %d of %d DL buffers\n",
				 queued, total);
			break;
		}

		ret = mhi_queue_buf(mhi_dev, DMA_FROM_DEVICE, buf, len, MHI_EOT);
		if (ret) {
			devm_free_pages(&mhi_dev->dev, (unsigned long)buf);
			dev_err(&mhi_dev->dev, "Failed to queue buffer: %d\n", ret);
			return ret;
		}
	}

	return 0;
}

static int qcom_mhi_qrtr_probe(struct mhi_device *mhi_dev,
			       const struct mhi_device_id *id)
{
	struct device *cdev = mhi_dev->mhi_cntrl ? mhi_dev->mhi_cntrl->cntrl_dev : NULL;
	struct qrtr_mhi_dev *qdev;
	int rc;

	qdev = devm_kzalloc(&mhi_dev->dev, sizeof(*qdev), GFP_KERNEL);
	if (!qdev)
		return -ENOMEM;

	qdev->mhi_dev = mhi_dev;
	qdev->dev = &mhi_dev->dev;
	qdev->ep.xmit = qcom_mhi_qrtr_send;
	init_waitqueue_head(&qdev->ul_wq);
	spin_lock_init(&qdev->hello_lock);
	INIT_DELAYED_WORK(&qdev->hello_work, qrtr_mhi_hello_timeout);
	if (cdev && dev_is_pci(cdev) &&
	    to_pci_dev(cdev)->device == SDX55M_PCI_DEV_ID)
		qdev->defer_hello = true;

	dev_set_drvdata(&mhi_dev->dev, qdev);

	/* start channels */
	rc = mhi_prepare_for_transfer(mhi_dev);
	if (rc)
		return rc;

	rc = qrtr_endpoint_register(&qdev->ep, QRTR_EP_NID_AUTO);
	if (rc)
		goto err_unprepare;

	rc = qcom_mhi_qrtr_queue_dl_buffers(mhi_dev);
	if (rc)
		goto err_unregister;

	device_enable_async_suspend(&mhi_dev->dev);
	dev_dbg(qdev->dev, "Qualcomm MHI QRTR driver probed\n");

	return 0;

err_unregister:
	WRITE_ONCE(qdev->dead, true);
	wake_up_all(&qdev->ul_wq);
	cancel_delayed_work_sync(&qdev->hello_work);
	kfree_skb(qrtr_mhi_take_held_hello(qdev, false));
	qrtr_endpoint_unregister(&qdev->ep);
err_unprepare:
	mhi_unprepare_from_transfer(mhi_dev);

	return rc;
}

static void qcom_mhi_qrtr_remove(struct mhi_device *mhi_dev)
{
	struct qrtr_mhi_dev *qdev = dev_get_drvdata(&mhi_dev->dev);

	WRITE_ONCE(qdev->dead, true);
	wake_up_all(&qdev->ul_wq);
	cancel_delayed_work_sync(&qdev->hello_work);
	kfree_skb(qrtr_mhi_take_held_hello(qdev, false));
	qrtr_endpoint_unregister(&qdev->ep);
	mhi_unprepare_from_transfer(mhi_dev);
	dev_set_drvdata(&mhi_dev->dev, NULL);
}

static const struct mhi_device_id qcom_mhi_qrtr_id_table[] = {
	{ .chan = "IPCR" },
	{}
};
MODULE_DEVICE_TABLE(mhi, qcom_mhi_qrtr_id_table);

static int __maybe_unused qcom_mhi_qrtr_pm_suspend_late(struct device *dev)
{
	struct mhi_device *mhi_dev = container_of(dev, struct mhi_device, dev);
	enum mhi_state state;
	enum mhi_ee_type ee;

	state = READ_ONCE(mhi_dev->mhi_cntrl->dev_state);
	ee = READ_ONCE(mhi_dev->mhi_cntrl->ee);
	if (state == MHI_STATE_M3 || state == MHI_STATE_RESET ||
	    ee == MHI_EE_NOT_SUPPORTED || ee == MHI_EE_DISABLE_TRANSITION)
		return 0;

	state = mhi_get_mhi_state(mhi_dev->mhi_cntrl);
	/*
	 * If the device is in suspend state, then no need for the
	 * client driver to unprepare the channels.
	 */
	if (state == MHI_STATE_M3)
		return 0;

	mhi_unprepare_from_transfer(mhi_dev);

	return 0;
}

static int __maybe_unused qcom_mhi_qrtr_pm_resume_early(struct device *dev)
{
	struct mhi_device *mhi_dev = container_of(dev, struct mhi_device, dev);
	enum mhi_state state;
	enum mhi_ee_type ee;
	int rc;

	state = READ_ONCE(mhi_dev->mhi_cntrl->dev_state);
	ee = READ_ONCE(mhi_dev->mhi_cntrl->ee);
	if (state == MHI_STATE_M3 || state == MHI_STATE_RESET ||
	    ee == MHI_EE_NOT_SUPPORTED || ee == MHI_EE_DISABLE_TRANSITION)
		return 0;

	state = mhi_get_mhi_state(mhi_dev->mhi_cntrl);
	/*
	 * If the device is in suspend state, we won't unprepare channels
	 * in suspend callback, therefore no need to prepare channels when
	 * resume.
	 */
	if (state == MHI_STATE_M3)
		return 0;

	rc = mhi_prepare_for_transfer(mhi_dev);
	if (rc) {
		dev_err(dev, "failed to prepare for autoqueue transfer %d\n", rc);
		return rc;
	}

	return qcom_mhi_qrtr_queue_dl_buffers(mhi_dev);
}

static const struct dev_pm_ops qcom_mhi_qrtr_pm_ops = {
	SET_LATE_SYSTEM_SLEEP_PM_OPS(qcom_mhi_qrtr_pm_suspend_late,
				     qcom_mhi_qrtr_pm_resume_early)
};

static struct mhi_driver qcom_mhi_qrtr_driver = {
	.probe = qcom_mhi_qrtr_probe,
	.remove = qcom_mhi_qrtr_remove,
	.dl_xfer_cb = qcom_mhi_qrtr_dl_callback,
	.ul_xfer_cb = qcom_mhi_qrtr_ul_callback,
	.id_table = qcom_mhi_qrtr_id_table,
	.driver = {
		.name = "qcom_mhi_qrtr",
		.pm = &qcom_mhi_qrtr_pm_ops,
	},
};

module_mhi_driver(qcom_mhi_qrtr_driver);

MODULE_AUTHOR("Chris Lew <clew@codeaurora.org>");
MODULE_AUTHOR("Manivannan Sadhasivam <manivannan.sadhasivam@linaro.org>");
MODULE_DESCRIPTION("Qualcomm IPC-Router MHI interface driver");
MODULE_LICENSE("GPL v2");
