// SPDX-License-Identifier: GPL-2.0-only
/*
 * SM8250 RMNET_CTL MHI transport + minimal QMAP control-command handler.
 *
 * History: this file started life as a discard/logging binder for the
 * SDX55M RMNET_CTL channel (chan 109/110): it posted receive buffers and
 * dropped every frame the modem sent.  That left the modem-side control
 * state machine without the ACKs the Qualcomm host stack exchanges on
 * this channel, which correlates with the observed ctnet teardown wedge
 * (qcril WDS calls timing out with rc=-3 after the first teardown).
 *
 * This revision keeps the proven upstream-ABI MHI transport from the
 * stub and adds the control-plane behaviour of the Qualcomm reference
 * stack, adapted to the upstream MHI client ABI used on this device:
 *
 *   transport   ~ datarmnet/core/rmnet_ctl_mhi.c
 *                 (mhi_queue_transfer -> mhi_queue_buf,
 *                  mhi_get_no_free_descriptors -> mhi_get_free_desc_count,
 *                  skb-ownership -> kmalloc'd frames freed in ul_cb)
 *   endpoint    ~ datarmnet/core/rmnet_ctl_client.c, collapsed: this
 *                 module is the only RMNET_CTL client, so the generic
 *                 RCU client registry is replaced by a direct call from
 *                 the DL callback into the handler below.
 *   commands    ~ datarmnet/core/rmnet_qmap.c + dfc_qmap.c semantics for
 *                 the frames the modem can send to a software-QMAP host
 *                 that has not enabled the DFC QMI service:
 *                   - validate cd_bit and pkt_len (else drop, no ACK)
 *                   - QMAP_DFC_IND (11): ACK in-band ONLY (hardened
 *                     stage 1b).  Both 4.19 stock dfc_qmap_handle_ind
 *                     and datarmnet return QMAP_CMD_ACK; 4.19 sends it
 *                     in-band on the data dev.  Stage 1 (ctl ACK)
 *                     proved insufficient on device (rx_dfc_ind=35 =
 *                     tx_ack=35 yet deactivate wedged 128 s) and ctl
 *                     ACKs are now suspected of worse (H1), so IND
 *                     ACKs -- valid and short-frame INVALID alike --
 *                     go only via dev_queue_xmit() on rmnet_mhi0;
 *                     failure counts tx_inband_err and drops.
 *                     Stage 2a: before the ACK is queued, the IND's
 *                     zero-grant / tx-down state is applied to the
 *                     matching rmnet_data* netdev (see "Stage 2a DFC
 *                     flow control" below); byte-budget grant
 *                     enforcement is still not done.
 *                   - QMAP_DFC_END_MARKER (13) REQUEST: ACK in-band
 *                     ONLY (4.19 sends the confirm in-band via
 *                     rmnet_map_tx_qmap_cmd()).  Short-frame INVALID
 *                     stays on ctl (4.19 send_cmd path for non-IND).
 *                   - QMAP_DFC_CONFIG (10) ACK: record, no reply;
 *                     REQUEST: UNSUPPORTED (vendor default case)
 *                   - QMAP_DFC_QUERY (12) ACK: record, no reply;
 *                     REQUEST: no reply (vendor returns DONE)
 *                   - QMAP_LL_SWITCH(_STATUS) (25/26), POWERSAVE (14)
 *                     and unknown REQUESTs: UNSUPPORTED ACK on ctl
 *                   - short IND/END_MARKER frames: INVALID ACK,
 *                     mirroring the vendor length checks
 *
 * ACK frames are a byte copy of the received frame with cmd_type
 * replaced.  In-band ACKs are queued with dev_queue_xmit() on
 * rmnet_mhi0 (looked up by name per ACK, reference released after
 * xmit -- no cached netdev pointer, so physical-driver unload/reload
 * cannot stale it); ctl ACKs are queued on the RMNET_CTL UL channel
 * with mhi_queue_buf(), exactly as rmnet_qmap_cmd_handler() does
 * with its skb.  UNSUPPORTED/INVALID protocol replies stay on ctl.
 *
 * Counters are exposed read-only at
 * /sys/kernel/debug/sm8250_rmnet_ctl/stats.
 */
#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/debugfs.h>
#include <linux/jiffies.h>
#include <linux/mod_devicetable.h>
#include <linux/mhi.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <net/rtnetlink.h>

#include "rmnet_config.h"

#define RMNET_CTL_MRU		256
#define SM8250_RMNET_CTL_DBGFS	"sm8250_rmnet_ctl"

/* QMAP control-command protocol (datarmnet/core/rmnet_qmap.h). */
#define QMAP_HDR_LEN		sizeof(struct qmap_hdr)
#define QMAP_CMD_REQUEST	0
#define QMAP_CMD_ACK		1
#define QMAP_CMD_UNSUPPORTED	2
#define QMAP_CMD_INVALID	3

#define QMAP_DFC_CONFIG		10
#define QMAP_DFC_IND		11
#define QMAP_DFC_QUERY		12
#define QMAP_DFC_END_MARKER	13
#define QMAP_DFC_POWERSAVE	14
#define QMAP_LL_SWITCH		25
#define QMAP_LL_SWITCH_STATUS	26

/* Qualcomm IFLA_RMNET_DFC_QOS uses tcmsg as a client control message. */
#define RMNET_DFC_FLOW_ACTIVATE		1
#define RMNET_DFC_FLOW_DEACTIVATE	2
#define RMNET_DFC_CLIENT_SETUP	4
#define RMNET_DFC_CLIENT_DELETE	5
#define RMNET_DFC_MODE_MASK	GENMASK(3, 0)
#define RMNET_DFC_MODE_SA	4
#define RMNET_DFC_POWERSAVE	BIT(4)
#define RMNET_DFC_QMAP		BIT(5)

/* QMI WDA power-collapse protocol (4.19 wda_qmi.c / qmi_rmnet.c). */
#define WDA_SERVICE_ID_V01			0x1a
#define WDA_SERVICE_VERS_V01			0x01
#define QMI_WDA_SET_POWERSAVE_CONFIG_REQ_V01	0x002d
#define QMI_WDA_SET_POWERSAVE_CONFIG_REQ_LEN	18
#define QMI_WDA_SET_POWERSAVE_CONFIG_RESP_LEN	14
#define QMI_WDA_SET_POWERSAVE_MODE_REQ_V01	0x002e
#define QMI_WDA_SET_POWERSAVE_MODE_REQ_LEN	4
#define QMI_WDA_SET_POWERSAVE_MODE_RESP_LEN	7
#define WDA_DATA_POWERSAVE_CONFIG_FLOW_CTL_V01	0x02
#define WDA_DATA_POWERSAVE_CONFIG_ALL_MASK_V01	0x7fffffff

struct wda_data_ep_id_v01 {
	s32 ep_type;
	u32 iface_id;
};

struct wda_set_powersave_config_req_v01 {
	struct wda_data_ep_id_v01 ep_id;
	u8 req_data_cfg_valid;
	s32 req_data_cfg;
};

struct wda_set_powersave_config_resp_v01 {
	struct qmi_response_type_v01 resp;
	u8 data_cfg_valid;
	s32 data_cfg;
};

struct wda_set_powersave_mode_req_v01 {
	u8 powersave_control_flag;
};

struct wda_set_powersave_mode_resp_v01 {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info wda_data_ep_id_v01_ei[] = {
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(s32),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct wda_data_ep_id_v01, ep_type),
	},
	{
		.data_type	= QMI_UNSIGNED_4_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u32),
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
		.offset		= offsetof(struct wda_data_ep_id_v01, iface_id),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_config_req_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct wda_data_ep_id_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x01,
		.offset		= offsetof(struct wda_set_powersave_config_req_v01,
					   ep_id),
		.ei_array	= wda_data_ep_id_v01_ei,
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct wda_set_powersave_config_req_v01,
					   req_data_cfg_valid),
	},
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(s32),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct wda_set_powersave_config_req_v01,
					   req_data_cfg),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_config_resp_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x02,
		.offset		= offsetof(struct wda_set_powersave_config_resp_v01,
					   resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct wda_set_powersave_config_resp_v01,
					   data_cfg_valid),
	},
	{
		.data_type	= QMI_SIGNED_4_BYTE_ENUM,
		.elem_len	= 1,
		.elem_size	= sizeof(s32),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct wda_set_powersave_config_resp_v01,
					   data_cfg),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_mode_req_v01_ei[] = {
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x01,
		.offset		= offsetof(struct wda_set_powersave_mode_req_v01,
					   powersave_control_flag),
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info wda_set_powersave_mode_resp_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x02,
		.offset		= offsetof(struct wda_set_powersave_mode_resp_v01,
					   resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{
		.data_type	= QMI_EOTI,
		.array_type	= NO_ARRAY,
		.tlv_type	= QMI_COMMON_TLV_TYPE,
	},
};

/* Sizes of the vendor dfc_qmap.c payload structs (header included). */
#define RMNET_QMAP_DFC_IND_LEN		32
#define RMNET_QMAP_END_MARKER_REQ_LEN	20

struct qmap_hdr {
	u8	cd_pad;
	u8	mux_id;
	__be16	pkt_len;
} __aligned(1);

struct qmap_cmd_hdr {
	u8	pad_len:6;
	u8	reserved_bit:1;
	u8	cd_bit:1;
	u8	mux_id;
	__be16	pkt_len;
	u8	cmd_name;
	u8	cmd_type:2;
	u8	reserved:6;
	u16	reserved2;
	__be32	tx_id;
} __aligned(1);

struct qmap_dfc_config {
	struct qmap_cmd_hdr hdr;
	u8 version;
	u8 indication;
	u8 reserved;
	u8 tx_info;
	__be32 ep_type;
	__be32 iface_id;
	__be32 reserved2;
} __aligned(1);

struct rmnet_ctl_stats {
	atomic64_t rx_pkts;
	atomic64_t rx_invalid;
	atomic64_t rx_err;
	atomic64_t rx_dfc_ind;
	atomic64_t rx_dfc_ind_short;
	atomic64_t rx_end_marker;
	atomic64_t rx_end_marker_short;
	atomic64_t rx_dfc_config_ack;
	atomic64_t rx_dfc_config_req;
	atomic64_t tx_dfc_config;
	atomic64_t tx_dfc_config_resend;
	atomic64_t rx_dfc_query_ack;
	atomic64_t rx_dfc_query_req;
	atomic64_t rx_powersave_req;
	atomic64_t rx_ll_req;
	atomic64_t rx_unknown_req;
	atomic64_t rx_other;
	atomic64_t tx_ack;
	atomic64_t tx_unsupported;
	atomic64_t tx_invalid;
	atomic64_t tx_err;
	atomic64_t tx_pkts;
	atomic64_t tx_inband_ack;
	atomic64_t tx_inband_invalid;
	atomic64_t tx_inband_err;
	atomic64_t tx_ctl_fallback;
	atomic64_t rx_ind_txinfo;
	atomic64_t rx_ind_tx_down;
	atomic64_t rx_ind_grant_bytes;
	/* Stage 2a */
	atomic64_t rx_ind_zero_grant;
	atomic64_t rx_ind_all_bearer;
	atomic64_t rx_ind_tcp_bidir;
	atomic64_t fc_stop_cnt;
	atomic64_t fc_wake_cnt;
	atomic64_t fc_pause_timeout;
	atomic64_t fc_miss_dev;
	atomic64_t fc_tx_during_pause;
	atomic64_t fc_pause_max_ms;
	atomic64_t fc_last_ntxq;	/* sum num_tx_queues, last stop */
	atomic64_t fc_last_real_ntxq;	/* sum real_num_tx_queues, last stop */
	/* QMI WDA power-collapse stats */
	atomic64_t ps_enter_cnt;
	atomic64_t ps_exit_cnt;
	atomic64_t ps_err_cnt;
};

/* qmap_dfc_ind field offsets from frame start (4.19 dfc_qmap.c). */
#define RMNET_IND_OFF_FLAGS	17	/* tx_info_valid:1 tx_info:1 rx_bytes_valid:1 */
#define RMNET_IND_OFF_BEARER	18
#define RMNET_IND_OFF_ANC		19	/* tcp_bidir:1 bearer_status:3 */
#define RMNET_IND_OFF_GRANT	20	/* __be32 */
#define RMNET_IND_TX_INFO_VALID	BIT(0)
#define RMNET_IND_TX_INFO		BIT(1)
#define RMNET_IND_TCP_BIDIR	BIT(0)
#define RMNET_BEARER_ALL		0xff

/*
 * Prefix of 5.15 rmnet_config.h struct rmnet_priv
 * ({ u8 mux_id; struct net_device *real_dev; ... }).  Only read after
 * rtnl_link_ops->kind == "rmnet" AND real_dev == rmnet_mhi0 have been
 * checked, so there is no symbol dependency on rmnet.ko (which loads
 * after this module).
 */
struct rmnet_priv_head {
	u8 mux_id;
	struct net_device *real_dev;
};

/*
 * Stage 2a DFC flow control.
 *
 * Upstream 5.15 rmnet has no bearer->mq_idx map, no TCP-ACK queue and no
 * qos_info, so the 4.19 per-bearer netif_tx_stop_queue(mq_idx) cannot be
 * reproduced; queue selection on rmnet_data* is plain XPS/skb_tx_hash
 * (TCP ACKs share queues with data).  Bearer state is therefore tracked
 * per (mux, bearer) exactly like 4.19 dfc_update_fc_map() /
 * dfc_all_bearer_flow_ctl(), and the matching rmnet_data* netdev has ALL
 * every TX queue it has (dev->num_tx_queues, read at run time) stopped
 * while any known bearer of that mux is paused.
 *
 * A pause ends only on valid permission for every blocking bearer
 * (grant > 0 / tx-up per bearer, or a 0xff grant), or on reset/removal
 * cleanup.  The watchdog (fc_pause_timeout_ms) is diagnostic only: it
 * reports a long pause once per episode and never clears bearer state
 * or wakes queues.  fc_enable=0 only suppresses new stops.
 */
#define RMNET_FC_MAX_MUX		8
#define RMNET_FC_NBEARER		256
#define RMNET_FC_NFLOW			16

/* A connection that uses a bearer, set by netmgrd */
struct rmnet_fc_flow {
	bool used;
	u8 bearer;
	u32 id;
	int ip_type;
};

struct rmnet_fc_mux {
	bool used;
	bool stopped;			/* our stop is applied to the netdev */
	u8 mux_id;
	bool wd_reported;		/* watchdog report done this episode */
	unsigned long stop_jiffies;
	u64 tx_pkts_at_stop;
	DECLARE_BITMAP(known, RMNET_FC_NBEARER);	/* seen with grant > 0 */
	DECLARE_BITMAP(paused, RMNET_FC_NBEARER);	/* grant == 0 or tx_off */
	DECLARE_BITMAP(tx_off, RMNET_FC_NBEARER);	/* tx-down indicated */
	struct rmnet_fc_flow flow[RMNET_FC_NFLOW];
};

struct sm8250_rmnet_ctl {
	struct mhi_device *mhi_dev;
	struct list_head node;
	atomic_t tx_id;
	unsigned long dfc_clients;
	spinlock_t dfc_cfg_lock; /* protects dfc_cfg_* resend state */
	struct qmap_dfc_config dfc_cfg_last;
	bool dfc_cfg_valid;
	bool dfc_cfg_acked;
	bool dfc_cfg_resent;
	spinlock_t rx_lock;
	spinlock_t tx_lock;
	atomic_t in_reset;
	struct rmnet_ctl_stats stats;
	struct dentry *dbgfs_dir;
	/* Stage 2a: fc_lock protects fc_mux[] and fc_dying. */
	spinlock_t fc_lock;
	bool fc_dying;
	atomic_t fc_flush;		/* force-wake request (fatal error) */
	struct delayed_work fc_work;
	struct notifier_block netdev_nb;
	bool netdev_nb_registered;
	struct rmnet_fc_mux fc_mux[RMNET_FC_MAX_MUX];
	/* QMI WDA power-collapse state */
	struct mutex wda_lock;
	struct workqueue_struct *wda_wq;
	struct qmi_handle wda_qmi;
	struct sockaddr_qrtr wda_sq;
	struct work_struct wda_cfg_work;
	struct delayed_work ps_work;
	bool wda_qmi_inited;
	bool wda_requested;
	bool wda_ready;
	bool wda_dying;
	bool ps_enabled;
	bool ps_ignore_grant;
	u32 wda_ep_type;
	u32 wda_iface_id;
	u32 wda_data_cfg;
	u64 ps_last_rx_pkts;
	u64 ps_last_tx_pkts;
	bool ps_dl_msg_active;
};

/* Serialize client requests with removal of the matching MHI channel. */
static LIST_HEAD(rmnet_ctl_devices);
static DEFINE_MUTEX(rmnet_ctl_lock);

/* Lockless hot-path wakeup signal from rmnet TX/RX into WDA powersave. */
static atomic_t rmnet_ps_active_flag = ATOMIC_INIT(0);
static struct sm8250_rmnet_ctl __rcu *rmnet_ps_ctx;

static bool ps_enable = true;
module_param(ps_enable, bool, 0644);
MODULE_PARM_DESC(ps_enable,
		 "Enable QMI WDA (0x2D/0x2E) power-collapse to suppress idle DFC wakeups (default true)");

static unsigned int ps_idle_ms = 500;
module_param(ps_idle_ms, uint, 0644);
MODULE_PARM_DESC(ps_idle_ms,
		 "Idle interval in ms without rmnet data before entering WDA powersave (clamped 200..30000)");

static bool fc_enable = true;
module_param(fc_enable, bool, 0644);
MODULE_PARM_DESC(fc_enable,
		 "Apply new QMAP DFC zero-grant/tx-down stops to rmnet_data* (0 = no new stops; existing pauses still need a grant)");

static unsigned int fc_pause_timeout_ms = 2000;
module_param(fc_pause_timeout_ms, uint, 0644);
MODULE_PARM_DESC(fc_pause_timeout_ms,
		 "Warn when a mux is flow-disabled longer than this (clamped 100..30000 ms)");

static unsigned int fc_recover_timeout_ms = 10000;
module_param(fc_recover_timeout_ms, uint, 0644);
MODULE_PARM_DESC(fc_recover_timeout_ms,
		 "Force-wake a stalled mux after this duration without grant (0 = disabled, else 2000..60000 ms)");

static unsigned long rmnet_fc_timeout_jiffies(void)
{
	unsigned int ms = READ_ONCE(fc_pause_timeout_ms);

	return msecs_to_jiffies(clamp_t(unsigned int, ms, 100, 30000));
}

static unsigned long rmnet_fc_recover_jiffies(void)
{
	unsigned int ms = READ_ONCE(fc_recover_timeout_ms);

	if (!ms)
		return 0;
	return msecs_to_jiffies(clamp_t(unsigned int, ms, 2000, 60000));
}

/*
 * Stop or wake every TX queue of each rmnet_data* netdev that sits on
 * rmnet_mhi0 with @mux_id.  rmnet_mhi0 itself is never touched (the
 * in-band DFC ACK goes out on it).  Called with fc_lock held (BH off).
 * The netdevs are only dereferenced inside this RCU section; no pointer
 * or reference is kept.  Returns the number of matching netdevs; fills
 * the sum of their tx_packets, num_tx_queues and real_num_tx_queues.
 */
static int rmnet_fc_apply(u8 mux_id, bool stop, u64 *tx_pkts,
			unsigned int *ntxq, unsigned int *real_ntxq)
{
	struct net_device *real_dev;
	struct net_device *vnd;
	int matched = 0;

	*tx_pkts = 0;
	*ntxq = 0;
	*real_ntxq = 0;
	rcu_read_lock();
	real_dev = dev_get_by_name_rcu(&init_net, "rmnet_mhi0");
	if (!real_dev)
		goto out;
	for_each_netdev_rcu(&init_net, vnd) {
		const struct rmnet_priv_head *priv;
		struct rtnl_link_stats64 st;

		if (vnd == real_dev)
			continue;
		if (!vnd->rtnl_link_ops || !vnd->rtnl_link_ops->kind ||
		    strcmp(vnd->rtnl_link_ops->kind, "rmnet"))
			continue;
		priv = netdev_priv(vnd);
		if (priv->real_dev != real_dev || priv->mux_id != mux_id)
			continue;

		matched++;
		*ntxq += vnd->num_tx_queues;
		*real_ntxq += vnd->real_num_tx_queues;
		if (stop)
			netif_tx_stop_all_queues(vnd);
		else
			netif_tx_wake_all_queues(vnd);
		dev_get_stats(vnd, &st);
		*tx_pkts += st.tx_packets;
	}
out:
	rcu_read_unlock();
	return matched;
}

/* Called with fc_lock held.  Bring the netdev in line with slot state. */
static void rmnet_fc_sync(struct sm8250_rmnet_ctl *ctx, struct rmnet_fc_mux *m,
			const char *why)
{
	bool want_stop = !bitmap_empty(m->paused, RMNET_FC_NBEARER) &&
			 !ctx->fc_dying;
	unsigned int ntxq, real_ntxq;
	u64 tx_pkts;
	int n;

	/* fc_enable gates only new stops, never releases a pause. */
	if (!m->stopped && !READ_ONCE(fc_enable))
		want_stop = false;
	if (want_stop == m->stopped)
		return;

	n = rmnet_fc_apply(m->mux_id, want_stop, &tx_pkts, &ntxq, &real_ntxq);
	if (want_stop) {
		if (!n) {
			/* No rmnet_data* for this mux (yet): stay running;
			 * the next IND re-evaluates.
			 */
			atomic64_inc(&ctx->stats.fc_miss_dev);
			return;
		}
		m->stopped = true;
		m->wd_reported = false;
		m->stop_jiffies = jiffies;
		m->tx_pkts_at_stop = tx_pkts;
		atomic64_inc(&ctx->stats.fc_stop_cnt);
		atomic64_set(&ctx->stats.fc_last_ntxq, ntxq);
		atomic64_set(&ctx->stats.fc_last_real_ntxq, real_ntxq);
		/* Keeps an earlier pending deadline; the work re-arms. */
		queue_delayed_work(system_wq, &ctx->fc_work,
				   rmnet_fc_timeout_jiffies());
	} else {
		u64 ms = jiffies_to_msecs(jiffies - m->stop_jiffies);

		m->stopped = false;
		atomic64_inc(&ctx->stats.fc_wake_cnt);
		if (ms > atomic64_read(&ctx->stats.fc_pause_max_ms))
			atomic64_set(&ctx->stats.fc_pause_max_ms, ms);
		if (n && tx_pkts > m->tx_pkts_at_stop)
			atomic64_add(tx_pkts - m->tx_pkts_at_stop,
				     &ctx->stats.fc_tx_during_pause);
	}
	dev_info_ratelimited(&ctx->mhi_dev->dev,
			     "RMNET_CTL DFC %s mux=%u ndev=%d txq=%u/%u (%s)\n",
			     want_stop ? "STOP" : "WAKE", m->mux_id, n,
			     real_ntxq, ntxq, why);
}

static struct rmnet_fc_mux *rmnet_fc_find(struct sm8250_rmnet_ctl *ctx, u8 mux_id,
				      bool create)
{
	struct rmnet_fc_mux *free_slot = NULL;
	int i;

	for (i = 0; i < RMNET_FC_MAX_MUX; i++) {
		struct rmnet_fc_mux *m = &ctx->fc_mux[i];

		if (m->used && m->mux_id == mux_id)
			return m;
		if (!m->used && !free_slot)
			free_slot = m;
	}
	if (!create)
		return NULL;
	if (!free_slot) {
		atomic64_inc(&ctx->stats.fc_miss_dev);
		return NULL;
	}
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->used = true;
	free_slot->mux_id = mux_id;
	return free_slot;
}

/*
 * Apply one QMAP DFC IND (already length-checked, >= 32 B) to the bearer
 * state of its mux.  Semantics follow 4.19:
 *   tx_info_valid: dfc_update_tx_link_status() -- tx-down pauses, tx-up
 *     resumes; grant is ignored.  Only known bearers (0xff = all known).
 *   grant, bearer 0xff: dfc_all_bearer_flow_ctl() -- every known bearer
 *     takes the grant (0 pauses, >0 resumes all except tx-down ones).
 *   grant, bearer b: dfc_update_fc_map() -- unknown bearer with grant 0
 *     is ignored, grant > 0 registers it; grant > 0 while tx_off is
 *     ignored.
 * Runs in the MHI DL callback (tasklet / softirq).
 */
static void rmnet_fc_handle_ind(struct sm8250_rmnet_ctl *ctx, const u8 *ind,
			      u8 mux_id)
{
	u8 flags = ind[RMNET_IND_OFF_FLAGS];
	u8 bearer = ind[RMNET_IND_OFF_BEARER];
	struct rmnet_fc_mux *m;
	__be32 grant_be;
	u32 grant;

	memcpy(&grant_be, ind + RMNET_IND_OFF_GRANT, sizeof(grant_be));
	grant = ntohl(grant_be);

	spin_lock_bh(&ctx->fc_lock);
	if (ctx->fc_dying || READ_ONCE(ctx->ps_ignore_grant))
		goto unlock;

	if (flags & RMNET_IND_TX_INFO_VALID) {
		bool tx_up = flags & RMNET_IND_TX_INFO;
		unsigned int b;

		m = rmnet_fc_find(ctx, mux_id, false);
		if (!m)
			goto unlock;
		for_each_set_bit(b, m->known, RMNET_FC_NBEARER) {
			if (bearer != RMNET_BEARER_ALL && b != bearer)
				continue;
			if (tx_up) {
				clear_bit(b, m->tx_off);
				clear_bit(b, m->paused);
			} else {
				set_bit(b, m->tx_off);
				set_bit(b, m->paused);
			}
		}
		rmnet_fc_sync(ctx, m, tx_up ? "tx-up" : "tx-down");
		goto unlock;
	}

	if (bearer == RMNET_BEARER_ALL) {
		m = rmnet_fc_find(ctx, mux_id, false);
		if (!m)
			goto unlock;
		if (grant)	/* tx-down bearers stay paused */
			bitmap_copy(m->paused, m->tx_off, RMNET_FC_NBEARER);
		else
			bitmap_copy(m->paused, m->known, RMNET_FC_NBEARER);
		rmnet_fc_sync(ctx, m, grant ? "grant-all" : "zero-grant-all");
		goto unlock;
	}

	m = rmnet_fc_find(ctx, mux_id, grant > 0);
	if (!m)
		goto unlock;
	if (!test_bit(bearer, m->known)) {
		if (!grant)
			goto unlock;
		set_bit(bearer, m->known);
	}
	if (grant) {
		if (test_bit(bearer, m->tx_off))
			goto unlock;
		clear_bit(bearer, m->paused);
	} else {
		set_bit(bearer, m->paused);
	}
	rmnet_fc_sync(ctx, m, grant ? "grant" : "zero-grant");
unlock:
	spin_unlock_bh(&ctx->fc_lock);
}

/*
 * Reset/removal cleanup only (modem gone or module leaving): drop all
 * bearer state and wake.  Called with fc_lock held.  Never used by the
 * watchdog.
 */
static void rmnet_fc_force_wake(struct sm8250_rmnet_ctl *ctx, struct rmnet_fc_mux *m,
			      const char *why)
{
	bitmap_zero(m->paused, RMNET_FC_NBEARER);
	bitmap_zero(m->tx_off, RMNET_FC_NBEARER);
	rmnet_fc_sync(ctx, m, why);
}

/*
 * Diagnostic watchdog (process context, system_wq).  For each mux
 * stopped longer than fc_pause_timeout_ms it bumps fc_pause_timeout and
 * logs once per pause episode; it never clears bearer state or wakes
 * queues.  Work is bounded: it re-arms only for muxes still stopped and
 * not yet reported, so each episode costs at most one deadline run (plus
 * one re-arm per other mux with a later deadline).  The fatal-error
 * flush (fc_flush) is the only wake done here: reset cleanup.
 */
static void rmnet_fc_work_fn(struct work_struct *work)
{
	struct sm8250_rmnet_ctl *ctx = container_of(to_delayed_work(work),
						 struct sm8250_rmnet_ctl, fc_work);
	unsigned long timeout = rmnet_fc_timeout_jiffies();
	unsigned long recover = rmnet_fc_recover_jiffies();
	unsigned long next = 0;
	bool flush = atomic_xchg(&ctx->fc_flush, 0);
	bool rearm = false;
	int i;

	spin_lock_bh(&ctx->fc_lock);
	for (i = 0; i < RMNET_FC_MAX_MUX; i++) {
		struct rmnet_fc_mux *m = &ctx->fc_mux[i];
		unsigned long warn_deadline, rec_deadline;

		if (!m->used || !m->stopped)
			continue;
		if (flush) {
			rmnet_fc_force_wake(ctx, m, "reset");
			continue;
		}
		if (recover) {
			rec_deadline = m->stop_jiffies + recover;
			if (time_after_eq(jiffies, rec_deadline)) {
				atomic64_inc(&ctx->stats.fc_pause_timeout);
				dev_warn(&ctx->mhi_dev->dev,
					 "RMNET_CTL DFC mux=%u stalled >= %u ms without grant; force-waking queues\n",
					 m->mux_id, jiffies_to_msecs(recover));
				rmnet_fc_force_wake(ctx, m, "wd-timeout");
				continue;
			}
		}
		if (!m->wd_reported) {
			warn_deadline = m->stop_jiffies + timeout;
			if (time_after_eq(jiffies, warn_deadline)) {
				m->wd_reported = true;
				atomic64_inc(&ctx->stats.fc_pause_timeout);
				dev_warn(&ctx->mhi_dev->dev,
					 "RMNET_CTL DFC mux=%u paused > %u ms awaiting grant\n",
					 m->mux_id, jiffies_to_msecs(timeout));
			} else if (!rearm || time_before(warn_deadline, next)) {
				next = warn_deadline;
				rearm = true;
			}
		}
		if (recover && m->stopped) {
			rec_deadline = m->stop_jiffies + recover;
			if (!rearm || time_before(rec_deadline, next)) {
				next = rec_deadline;
				rearm = true;
			}
		}
	}
	if (rearm && !ctx->fc_dying)
		queue_delayed_work(system_wq, &ctx->fc_work,
				   time_after(next, jiffies) ?
				   next - jiffies : 0);
	spin_unlock_bh(&ctx->fc_lock);
}

static int rmnet_fc_netdev_event(struct notifier_block *nb,
				 unsigned long event, void *ptr)
{
	struct sm8250_rmnet_ctl *ctx = container_of(nb, struct sm8250_rmnet_ctl,
						    netdev_nb);
	struct net_device *vnd = netdev_notifier_info_to_dev(ptr);
	const struct rmnet_priv_head *priv;
	struct rmnet_fc_mux *m;

	if (event != NETDEV_DOWN && event != NETDEV_UNREGISTER &&
	    event != NETDEV_UP)
		return NOTIFY_DONE;

	if (!vnd || !net_eq(dev_net(vnd), &init_net))
		return NOTIFY_DONE;
	if (!vnd->rtnl_link_ops || !vnd->rtnl_link_ops->kind ||
	    strcmp(vnd->rtnl_link_ops->kind, "rmnet"))
		return NOTIFY_DONE;

	priv = netdev_priv(vnd);
	if (!priv->real_dev || strcmp(priv->real_dev->name, "rmnet_mhi0"))
		return NOTIFY_DONE;

	spin_lock_bh(&ctx->fc_lock);
	if (!ctx->fc_dying) {
		m = rmnet_fc_find(ctx, priv->mux_id, false);
		if (m) {
			if (event == NETDEV_DOWN || event == NETDEV_UNREGISTER) {
				bitmap_zero(m->known, RMNET_FC_NBEARER);
				rmnet_fc_force_wake(ctx, m,
						    event == NETDEV_DOWN ?
						    "ndev-down" : "ndev-unreg");
			} else if (m->stopped) {
				rmnet_fc_force_wake(ctx, m, "ndev-up");
			}
		}
	}
	spin_unlock_bh(&ctx->fc_lock);

	return NOTIFY_DONE;
}

static unsigned int rmnet_fc_paused_now(struct sm8250_rmnet_ctl *ctx)
{
	unsigned int n = 0;
	int i;

	spin_lock_bh(&ctx->fc_lock);
	for (i = 0; i < RMNET_FC_MAX_MUX; i++)
		n += ctx->fc_mux[i].used && ctx->fc_mux[i].stopped;
	spin_unlock_bh(&ctx->fc_lock);
	return n;
}

static unsigned long rmnet_ps_idle_jiffies(void)
{
	unsigned int ms = READ_ONCE(ps_idle_ms);

	return msecs_to_jiffies(clamp_t(unsigned int, ms, 200, 30000));
}

static void rmnet_ps_get_data_packets(u64 *rx_pkts, u64 *tx_pkts)
{
	struct net_device *real_dev;
	struct net_device *vnd;

	*rx_pkts = 0;
	*tx_pkts = 0;
	rcu_read_lock();
	real_dev = dev_get_by_name_rcu(&init_net, "rmnet_mhi0");
	if (!real_dev)
		goto out;
	for_each_netdev_rcu(&init_net, vnd) {
		const struct rmnet_priv_head *priv;
		struct rtnl_link_stats64 st;

		if (vnd == real_dev)
			continue;
		if (!vnd->rtnl_link_ops || !vnd->rtnl_link_ops->kind ||
		    strcmp(vnd->rtnl_link_ops->kind, "rmnet"))
			continue;
		priv = netdev_priv(vnd);
		if (priv->real_dev != real_dev)
			continue;
		dev_get_stats(vnd, &st);
		*rx_pkts += st.rx_packets;
		*tx_pkts += st.tx_packets;
	}
out:
	rcu_read_unlock();
}

static void rmnet_fc_wake_all(struct sm8250_rmnet_ctl *ctx, const char *why)
{
	int i;

	spin_lock_bh(&ctx->fc_lock);
	if (!ctx->fc_dying) {
		for (i = 0; i < RMNET_FC_MAX_MUX; i++)
			if (ctx->fc_mux[i].used && ctx->fc_mux[i].stopped)
				rmnet_fc_force_wake(ctx, &ctx->fc_mux[i], why);
	}
	spin_unlock_bh(&ctx->fc_lock);
}

static int rmnet_wda_send_powersave_config(struct sm8250_rmnet_ctl *ctx)
{
	struct wda_set_powersave_config_req_v01 req = {};
	struct wda_set_powersave_config_resp_v01 resp = {};
	struct qmi_txn txn;
	int ret;

	ret = qmi_txn_init(&ctx->wda_qmi, &txn,
			   wda_set_powersave_config_resp_v01_ei, &resp);
	if (ret < 0)
		return ret;

	req.ep_id.ep_type = (s32)ctx->wda_ep_type;
	req.ep_id.iface_id = ctx->wda_iface_id;
	req.req_data_cfg_valid = 1;
	req.req_data_cfg = WDA_DATA_POWERSAVE_CONFIG_ALL_MASK_V01;

	ret = qmi_send_request(&ctx->wda_qmi, &ctx->wda_sq, &txn,
			       QMI_WDA_SET_POWERSAVE_CONFIG_REQ_V01,
			       QMI_WDA_SET_POWERSAVE_CONFIG_REQ_LEN,
			       wda_set_powersave_config_req_v01_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, msecs_to_jiffies(1000));
	if (ret < 0)
		return ret;
	if (resp.resp.result != QMI_RESULT_SUCCESS_V01)
		return -EIO;

	ctx->wda_data_cfg = resp.data_cfg_valid ? (u32)resp.data_cfg : 0;
	return 0;
}

static int rmnet_wda_send_powersave_mode(struct sm8250_rmnet_ctl *ctx,
					 u8 enable, unsigned int timeout_ms)
{
	struct wda_set_powersave_mode_req_v01 req = {
		.powersave_control_flag = enable,
	};
	struct wda_set_powersave_mode_resp_v01 resp = {};
	struct qmi_txn txn;
	int ret;

	ret = qmi_txn_init(&ctx->wda_qmi, &txn,
			   wda_set_powersave_mode_resp_v01_ei, &resp);
	if (ret < 0)
		return ret;

	ret = qmi_send_request(&ctx->wda_qmi, &ctx->wda_sq, &txn,
			       QMI_WDA_SET_POWERSAVE_MODE_REQ_V01,
			       QMI_WDA_SET_POWERSAVE_MODE_REQ_LEN,
			       wda_set_powersave_mode_req_v01_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		return ret;
	}

	ret = qmi_txn_wait(&txn, msecs_to_jiffies(timeout_ms));
	if (ret < 0)
		return ret;
	if (resp.resp.result != QMI_RESULT_SUCCESS_V01)
		return -EIO;

	return 0;
}

/* Caller must hold ctx->wda_lock. */
static int rmnet_wda_enter_ps_locked(struct sm8250_rmnet_ctl *ctx)
{
	int rc;

	if (!ctx->wda_ready || ctx->ps_enabled || ctx->wda_dying ||
	    atomic_read(&ctx->in_reset))
		return 0;

	rc = rmnet_wda_send_powersave_mode(ctx, 1, 1000);
	if (rc) {
		atomic64_inc(&ctx->stats.ps_err_cnt);
		dev_warn_ratelimited(&ctx->mhi_dev->dev,
				     "RMNET_CTL WDA powersave enter failed: %d\n",
				     rc);
		return rc;
	}

	ctx->ps_enabled = true;
	WRITE_ONCE(ctx->ps_ignore_grant, true);
	/* Ensure ps_enabled/ps_ignore_grant are visible before arming wakeup flag. */
	smp_wmb();
	atomic_set(&rmnet_ps_active_flag, 1);
	rmnet_fc_wake_all(ctx, "powersave");
	atomic64_inc(&ctx->stats.ps_enter_cnt);
	return 0;
}

/* Caller must hold ctx->wda_lock. */
static int rmnet_wda_exit_ps_locked(struct sm8250_rmnet_ctl *ctx)
{
	int rc;

	if (!ctx->ps_enabled)
		return 0;

	WRITE_ONCE(ctx->ps_ignore_grant, false);
	if (ctx->wda_ready && !ctx->wda_dying && !atomic_read(&ctx->in_reset)) {
		rc = rmnet_wda_send_powersave_mode(ctx, 0, 1000);
		if (rc) {
			atomic64_inc(&ctx->stats.ps_err_cnt);
			dev_warn_ratelimited(&ctx->mhi_dev->dev,
					     "RMNET_CTL WDA powersave exit failed: %d\n",
					     rc);
			return rc;
		}
	}

	ctx->ps_enabled = false;
	atomic_set(&rmnet_ps_active_flag, 0);
	atomic64_inc(&ctx->stats.ps_exit_cnt);
	return 0;
}

static void rmnet_wda_cfg_work_fn(struct work_struct *work)
{
	struct sm8250_rmnet_ctl *ctx = container_of(work, struct sm8250_rmnet_ctl,
						    wda_cfg_work);
	int rc;

	mutex_lock(&ctx->wda_lock);
	if (ctx->wda_dying || !ctx->wda_requested || !ctx->wda_sq.sq_port ||
	    atomic_read(&ctx->in_reset)) {
		mutex_unlock(&ctx->wda_lock);
		return;
	}

	rc = rmnet_wda_send_powersave_config(ctx);
	if (rc) {
		atomic64_inc(&ctx->stats.ps_err_cnt);
		dev_warn(&ctx->mhi_dev->dev,
			 "RMNET_CTL WDA powersave config failed: %d (ep=%u iface=%u)\n",
			 rc, ctx->wda_ep_type, ctx->wda_iface_id);
		mutex_unlock(&ctx->wda_lock);
		return;
	}

	ctx->wda_ready = true;
	ctx->ps_enabled = false;
	WRITE_ONCE(ctx->ps_ignore_grant, false);
	atomic_set(&rmnet_ps_active_flag, 0);
	rmnet_ps_get_data_packets(&ctx->ps_last_rx_pkts, &ctx->ps_last_tx_pkts);
	ctx->ps_dl_msg_active = false;
	dev_info(&ctx->mhi_dev->dev,
		 "RMNET_CTL WDA powersave configured ep=%u iface=%u cfg=0x%x\n",
		 ctx->wda_ep_type, ctx->wda_iface_id, ctx->wda_data_cfg);
	if (READ_ONCE(ps_enable) && ctx->wda_wq)
		mod_delayed_work(ctx->wda_wq, &ctx->ps_work,
				 rmnet_ps_idle_jiffies());
	mutex_unlock(&ctx->wda_lock);
}

static void rmnet_wda_ps_work_fn(struct work_struct *work)
{
	struct sm8250_rmnet_ctl *ctx = container_of(to_delayed_work(work),
						    struct sm8250_rmnet_ctl,
						    ps_work);
	u64 rx = 0, tx = 0;
	u64 rxd, txd;
	bool dl_msg;

	mutex_lock(&ctx->wda_lock);
	if (ctx->wda_dying || !ctx->wda_ready || atomic_read(&ctx->in_reset)) {
		mutex_unlock(&ctx->wda_lock);
		return;
	}

	if (!READ_ONCE(ps_enable)) {
		if (ctx->ps_enabled)
			rmnet_wda_exit_ps_locked(ctx);
		mutex_unlock(&ctx->wda_lock);
		return;
	}

	if (ctx->ps_enabled) {
		if (rmnet_wda_exit_ps_locked(ctx) == 0) {
			rmnet_ps_get_data_packets(&ctx->ps_last_rx_pkts,
						  &ctx->ps_last_tx_pkts);
			ctx->ps_dl_msg_active = false;
		}
		if (!ctx->wda_dying && ctx->wda_wq)
			mod_delayed_work(ctx->wda_wq, &ctx->ps_work,
					 rmnet_ps_idle_jiffies());
		mutex_unlock(&ctx->wda_lock);
		return;
	}

	rmnet_ps_get_data_packets(&rx, &tx);
	rxd = rx - ctx->ps_last_rx_pkts;
	txd = tx - ctx->ps_last_tx_pkts;
	ctx->ps_last_rx_pkts = rx;
	ctx->ps_last_tx_pkts = tx;

	dl_msg = ctx->ps_dl_msg_active;
	ctx->ps_dl_msg_active = false;

	if (!rxd && !txd) {
		if (!dl_msg && rmnet_fc_paused_now(ctx))
			goto rearm;
		if (rmnet_wda_enter_ps_locked(ctx) == 0) {
			mutex_unlock(&ctx->wda_lock);
			return;
		}
	}

rearm:
	if (!ctx->wda_dying && ctx->wda_wq)
		mod_delayed_work(ctx->wda_wq, &ctx->ps_work,
				 rmnet_ps_idle_jiffies());
	mutex_unlock(&ctx->wda_lock);
}

static int rmnet_wda_new_server(struct qmi_handle *qmi,
				struct qmi_service *svc)
{
	struct sm8250_rmnet_ctl *ctx = container_of(qmi, struct sm8250_rmnet_ctl,
						    wda_qmi);

	ctx->wda_sq.sq_family = AF_QIPCRTR;
	ctx->wda_sq.sq_node = svc->node;
	ctx->wda_sq.sq_port = svc->port;
	if (!READ_ONCE(ctx->wda_dying) && ctx->wda_wq)
		queue_work(ctx->wda_wq, &ctx->wda_cfg_work);
	return 0;
}

static void rmnet_wda_del_server(struct qmi_handle *qmi,
				 struct qmi_service *svc)
{
	struct sm8250_rmnet_ctl *ctx = container_of(qmi, struct sm8250_rmnet_ctl,
						    wda_qmi);

	WRITE_ONCE(ctx->wda_ready, false);
	WRITE_ONCE(ctx->ps_enabled, false);
	WRITE_ONCE(ctx->ps_ignore_grant, false);
	atomic_set(&rmnet_ps_active_flag, 0);
	ctx->wda_sq.sq_port = 0;
}

static const struct qmi_ops rmnet_wda_qmi_ops = {
	.new_server = rmnet_wda_new_server,
	.del_server = rmnet_wda_del_server,
};

static int rmnet_wda_init_client(struct sm8250_rmnet_ctl *ctx,
				 u32 ep_type, u32 iface_id)
{
	int rc = 0;

	mutex_lock(&ctx->wda_lock);
	ctx->wda_ep_type = ep_type;
	ctx->wda_iface_id = iface_id;
	ctx->wda_requested = true;

	if (!ctx->wda_qmi_inited && !ctx->wda_dying) {
		rc = qmi_handle_init(&ctx->wda_qmi,
				     QMI_WDA_SET_POWERSAVE_CONFIG_RESP_LEN,
				     &rmnet_wda_qmi_ops, NULL);
		if (rc < 0) {
			dev_warn(&ctx->mhi_dev->dev,
				 "RMNET_CTL WDA qmi_handle_init failed: %d\n",
				 rc);
			goto out;
		}
		rc = qmi_add_lookup(&ctx->wda_qmi, WDA_SERVICE_ID_V01,
				    WDA_SERVICE_VERS_V01, 0);
		if (rc < 0) {
			dev_warn(&ctx->mhi_dev->dev,
				 "RMNET_CTL WDA qmi_add_lookup failed: %d\n",
				 rc);
			qmi_handle_release(&ctx->wda_qmi);
			goto out;
		}
		ctx->wda_qmi_inited = true;
	} else if (ctx->wda_sq.sq_port && !ctx->wda_ready && ctx->wda_wq) {
		queue_work(ctx->wda_wq, &ctx->wda_cfg_work);
	}
out:
	mutex_unlock(&ctx->wda_lock);
	return rc;
}

void sm8250_rmnet_ctl_data_activity(void)
{
	struct sm8250_rmnet_ctl *ctx;

	if (likely(!atomic_read(&rmnet_ps_active_flag)))
		return;
	if (!atomic_xchg(&rmnet_ps_active_flag, 0))
		return;

	rcu_read_lock();
	ctx = rcu_dereference(rmnet_ps_ctx);
	if (ctx && !ctx->wda_dying && ctx->wda_wq)
		mod_delayed_work(ctx->wda_wq, &ctx->ps_work, 0);
	rcu_read_unlock();
}
EXPORT_SYMBOL_GPL(sm8250_rmnet_ctl_data_activity);

/* Queue a command or reply on the RMNET_CTL UL channel. */
static int sm8250_rmnet_ctl_tx_frame(struct sm8250_rmnet_ctl *ctx,
				     const void *data, size_t len, u8 cmd_type)
{
	struct mhi_device *mhi_dev = ctx->mhi_dev;
	void *buf;
	int rc;

	buf = kmemdup(data, len, GFP_ATOMIC);
	if (!buf) {
		atomic64_inc(&ctx->stats.tx_err);
		return -ENOMEM;
	}
	/* cmd_type occupies the low two bits of byte 5. */
	((u8 *)buf)[5] = (((u8 *)buf)[5] & 0xfc) | (cmd_type & 0x03);

	spin_lock_bh(&ctx->tx_lock);
	rc = mhi_queue_buf(mhi_dev, DMA_TO_DEVICE, buf, len, MHI_EOT);
	spin_unlock_bh(&ctx->tx_lock);
	if (rc) {
		kfree(buf);
		atomic64_inc(&ctx->stats.tx_err);
		dev_err_ratelimited(&mhi_dev->dev,
				    "RMNET_CTL tx queue failed: %d\n", rc);
		return rc;
	}
	atomic64_inc(&ctx->stats.tx_pkts);
	if (cmd_type == QMAP_CMD_ACK)
		atomic64_inc(&ctx->stats.tx_ack);
	else if (cmd_type == QMAP_CMD_UNSUPPORTED)
		atomic64_inc(&ctx->stats.tx_unsupported);
	else if (cmd_type == QMAP_CMD_INVALID)
		atomic64_inc(&ctx->stats.tx_invalid);
	return 0;
}

static void rmnet_dfc_maybe_resend_config(struct sm8250_rmnet_ctl *ctx)
{
	struct qmap_dfc_config cfg;
	bool do_resend = false;
	u32 tx_id;
	int rc;

	if (atomic_read(&ctx->in_reset))
		return;

	spin_lock_bh(&ctx->dfc_cfg_lock);
	if (ctx->dfc_cfg_valid && !ctx->dfc_cfg_acked && !ctx->dfc_cfg_resent) {
		cfg = ctx->dfc_cfg_last;
		ctx->dfc_cfg_resent = true;
		do_resend = true;
	}
	spin_unlock_bh(&ctx->dfc_cfg_lock);

	if (!do_resend)
		return;

	tx_id = (u32)atomic_inc_return(&ctx->tx_id);
	cfg.hdr.tx_id = htonl(tx_id);
	rc = sm8250_rmnet_ctl_tx_frame(ctx, &cfg, sizeof(cfg), QMAP_CMD_REQUEST);
	if (!rc) {
		atomic64_inc(&ctx->stats.tx_dfc_config);
		atomic64_inc(&ctx->stats.tx_dfc_config_resend);
	} else if (rc == -EAGAIN) {
		spin_lock_bh(&ctx->dfc_cfg_lock);
		ctx->dfc_cfg_resent = false;
		spin_unlock_bh(&ctx->dfc_cfg_lock);
	}
	dev_info_ratelimited(&ctx->mhi_dev->dev,
			     "RMNET_CTL resend DFC_CONFIG ep=%u iface=%u tx_id=%u rc=%d\n",
			     ntohl(cfg.ep_type), ntohl(cfg.iface_id), tx_id, rc);
}

static int rmnet_dfc_client_change(struct sm8250_rmnet_ctl *ctx,
				   const struct tcmsg *tcm)
{
	/* The vendor ABI maps instance zero and nonzero to separate clients. */
	unsigned long client = BIT(!!tcm->tcm_handle);
	struct qmap_dfc_config config = {};
	u32 tx_id;
	int rc;

	if (tcm->tcm_family == RMNET_DFC_CLIENT_DELETE) {
		ctx->dfc_clients &= ~client;
		if (!ctx->dfc_clients) {
			spin_lock_bh(&ctx->dfc_cfg_lock);
			ctx->dfc_cfg_valid = false;
			ctx->dfc_cfg_acked = false;
			ctx->dfc_cfg_resent = false;
			spin_unlock_bh(&ctx->dfc_cfg_lock);
		}
		dev_info(&ctx->mhi_dev->dev,
			 "RMNET_CTL dfc client delete handle=%u clients=0x%lx\n",
			 tcm->tcm_handle, ctx->dfc_clients);
		return 0;
	}
	if (tcm->tcm_family != RMNET_DFC_CLIENT_SETUP ||
	    !(tcm->tcm_ifindex & RMNET_DFC_QMAP) ||
	    (tcm->tcm_ifindex & RMNET_DFC_MODE_MASK) != RMNET_DFC_MODE_SA)
		return -EOPNOTSUPP;
	if (atomic_read(&ctx->in_reset))
		return -ENETDOWN;
	if (ctx->dfc_clients & client) {
		if ((tcm->tcm_ifindex & RMNET_DFC_POWERSAVE) &&
		    !tcm->tcm_handle && !ctx->wda_qmi_inited)
			rmnet_wda_init_client(ctx, tcm->tcm_info,
					      tcm->tcm_parent);
		return 0;
	}

	/* Subscribe to grants and TX link changes on the negotiated endpoint.
	 * CONFIG goes over RMNET_CTL. IND and END_MARKER ACKs stay in-band.
	 */
	BUILD_BUG_ON(sizeof(config) != 28);
	tx_id = (u32)atomic_inc_return(&ctx->tx_id);
	config.hdr.cd_bit = 1;
	config.hdr.pkt_len = htons(sizeof(config) - QMAP_HDR_LEN);
	config.hdr.cmd_name = QMAP_DFC_CONFIG;
	config.hdr.tx_id = htonl(tx_id);
	config.version = 1;
	config.indication = QMAP_DFC_IND;
	config.tx_info = 1;
	config.ep_type = htonl(tcm->tcm_info);
	config.iface_id = htonl(tcm->tcm_parent);

	rc = sm8250_rmnet_ctl_tx_frame(ctx, &config, sizeof(config), QMAP_CMD_REQUEST);
	dev_info(&ctx->mhi_dev->dev,
		 "RMNET_CTL tx DFC_CONFIG h=%u idx=0x%x ep=%u iface=%u tx_id=%u rc=%d\n",
		 tcm->tcm_handle, tcm->tcm_ifindex,
		 tcm->tcm_info, tcm->tcm_parent, tx_id, rc);
	if (!rc) {
		atomic64_inc(&ctx->stats.tx_dfc_config);
		ctx->dfc_clients |= client;
		spin_lock_bh(&ctx->dfc_cfg_lock);
		ctx->dfc_cfg_last = config;
		ctx->dfc_cfg_valid = true;
		ctx->dfc_cfg_acked = false;
		ctx->dfc_cfg_resent = false;
		spin_unlock_bh(&ctx->dfc_cfg_lock);
		if ((tcm->tcm_ifindex & RMNET_DFC_POWERSAVE) && !tcm->tcm_handle)
			rmnet_wda_init_client(ctx, tcm->tcm_info,
					      tcm->tcm_parent);
	}
	return rc;
}

/* Forget a bearer that no flow uses, no grant will ever end its pause */
static void rmnet_fc_put_bearer(struct sm8250_rmnet_ctl *ctx, struct rmnet_fc_mux *m,
				u8 bearer)
{
	int i;

	for (i = 0; i < RMNET_FC_NFLOW; i++)
		if (m->flow[i].used && m->flow[i].bearer == bearer)
			return;

	clear_bit(bearer, m->known);
	clear_bit(bearer, m->paused);
	clear_bit(bearer, m->tx_off);
	rmnet_fc_sync(ctx, m, "bearer removed");
}

/* tcm__pad1: bearer, tcm_parent: flow, tcm_ifindex: IP type */
static int rmnet_fc_flow_change(struct sm8250_rmnet_ctl *ctx, u8 mux_id,
				const struct tcmsg *tcm)
{
	bool add = tcm->tcm_family == RMNET_DFC_FLOW_ACTIVATE;
	struct rmnet_fc_flow *flow = NULL, *free = NULL;
	u8 bearer = tcm->tcm__pad1;
	struct rmnet_fc_mux *m;
	int i, rc = 0;

	spin_lock_bh(&ctx->fc_lock);
	if (ctx->fc_dying)
		goto unlock;
	m = rmnet_fc_find(ctx, mux_id, add);
	if (!m)
		goto unlock;

	for (i = 0; i < RMNET_FC_NFLOW; i++) {
		struct rmnet_fc_flow *f = &m->flow[i];

		if (!f->used) {
			if (!free)
				free = f;
		} else if (f->id == tcm->tcm_parent && f->ip_type == tcm->tcm_ifindex) {
			flow = f;
			break;
		}
	}

	if (!add) {
		if (flow) {
			bearer = flow->bearer;
			flow->used = false;
		}
		rmnet_fc_put_bearer(ctx, m, bearer);
	} else if (flow) {
		u8 old = flow->bearer;

		/* The flow has moved to another bearer */
		flow->bearer = bearer;
		if (old != bearer)
			rmnet_fc_put_bearer(ctx, m, old);
	} else if (free) {
		free->used = true;
		free->bearer = bearer;
		free->id = tcm->tcm_parent;
		free->ip_type = tcm->tcm_ifindex;
	} else {
		rc = -ENOSPC;
	}
unlock:
	spin_unlock_bh(&ctx->fc_lock);
	return rc;
}

int sm8250_rmnet_ctl_change_link(struct net_device *real_dev, u8 mux_id,
				 const struct tcmsg *tcm)
{
	struct device *dev = real_dev->dev.parent;
	struct sm8250_rmnet_ctl *ctx;

	/* Use the same physical link as the in-band ACK and queue handlers. */
	if (!dev || !net_eq(dev_net(real_dev), &init_net) ||
	    strcmp(real_dev->name, "rmnet_mhi0"))
		return -EOPNOTSUPP;

	guard(mutex)(&rmnet_ctl_lock);
	list_for_each_entry(ctx, &rmnet_ctl_devices, node) {
		if (dev->bus == ctx->mhi_dev->dev.bus &&
		    dev->parent == ctx->mhi_dev->dev.parent &&
		    !strcmp(to_mhi_device(dev)->name, "IP_HW0")) {
			if (tcm->tcm_family == RMNET_DFC_FLOW_ACTIVATE ||
			    tcm->tcm_family == RMNET_DFC_FLOW_DEACTIVATE)
				return rmnet_fc_flow_change(ctx, mux_id, tcm);
			return rmnet_dfc_client_change(ctx, tcm);
		}
	}
	return -ENODEV;
}
EXPORT_SYMBOL_GPL(sm8250_rmnet_ctl_change_link);

/*
 * Stage 1b: send an ACK in-band on the physical data netdev
 * (rmnet_mhi0, IP_HW0), mirroring 4.19 dfc_qmap_send_inband_ack()
 * which dev_queue_xmit()s the (cmd_type-patched) frame on the real
 * device.  The netdev is looked up by name on every ACK and the
 * reference is dropped right after xmit, so no stale-pointer or
 * unload-order coupling to sm8250_mhi_net is introduced; no helper
 * export from sm8250_mhi_net is needed.  dev_queue_xmit() consumes
 * the skb in all paths.  Returns 0 on success, negative errno when
 * the netdev is absent or queueing failed; every failure path is
 * counted in tx_inband_err.  Hardened stage 1b: IND and END_MARKER
 * ACKs (including short-IND INVALID, matching 4.19 where IND replies
 * are always in-band) never fall back to the ctl channel -- on-device
 * stage 1 ctl ACKs did not complete teardown and are suspected of
 * worse (H1).  Callers pass allow_ctl_fallback=false for those; a
 * failed in-band attempt is dropped after counting.  END_MARKER
 * short-frame INVALID and CONFIG/QUERY/UNKNOWN replies stay on ctl,
 * matching 4.19 dfc_qmap_send_cmd().
 */
static int sm8250_rmnet_ctl_tx_inband(struct sm8250_rmnet_ctl *ctx,
				   const void *data, size_t len, u8 ack_type)
{
	struct mhi_device *mhi_dev = ctx->mhi_dev;
	struct net_device *dev;
	struct sk_buff *skb;
	int rc;

	dev = dev_get_by_name(&init_net, "rmnet_mhi0");
	if (!dev) {
		atomic64_inc(&ctx->stats.tx_inband_err);
		return -ENODEV;
	}

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb) {
		dev_put(dev);
		atomic64_inc(&ctx->stats.tx_inband_err);
		return -ENOMEM;
	}
	skb_put_data(skb, data, len);
	/* cmd_type occupies the low two bits of byte 5. */
	skb->data[5] = (skb->data[5] & 0xfc) | (ack_type & 0x03);
	skb->protocol = htons(ETH_P_MAP);
	skb->dev = dev;

	rc = dev_queue_xmit(skb);
	dev_put(dev);
	if (rc == NET_XMIT_SUCCESS || rc == NET_XMIT_CN) {
		if (ack_type == QMAP_CMD_ACK)
			atomic64_inc(&ctx->stats.tx_inband_ack);
		else if (ack_type == QMAP_CMD_INVALID)
			atomic64_inc(&ctx->stats.tx_inband_invalid);
		return 0;
	}
	atomic64_inc(&ctx->stats.tx_inband_err);
	dev_err_ratelimited(&mhi_dev->dev,
			    "RMNET_CTL in-band ack xmit failed: %d\n", rc);
	return rc ? rc : -EIO;
}

static void sm8250_rmnet_ctl_send_ack(struct sm8250_rmnet_ctl *ctx,
				   const void *data, size_t len,
				   u8 ack_type, bool prefer_inband,
				   bool allow_ctl_fallback)
{
	if (prefer_inband &&
	    !sm8250_rmnet_ctl_tx_inband(ctx, data, len, ack_type))
		return;
	if (prefer_inband) {
		/* In-band was attempted and failed (already counted in
		 * tx_inband_err).  Hardened stage 1b callers for IND /
		 * END_MARKER pass allow_ctl_fallback=false: drop here,
		 * never ACK those commands on the ctl channel.
		 */
		if (!allow_ctl_fallback)
			return;
		atomic64_inc(&ctx->stats.tx_ctl_fallback);
	}
	sm8250_rmnet_ctl_tx_frame(ctx, data, len, ack_type);
}

static void rmnet_qmap_cmd_handler(struct sm8250_rmnet_ctl *ctx,
				 const void *data, size_t len)
{
	struct mhi_device *mhi_dev = ctx->mhi_dev;
	const struct qmap_cmd_hdr *cmd = data;
	u8 cmd_name;
	u8 cmd_type;

	if (len < sizeof(*cmd) || !cmd->cd_bit ||
	    len != (size_t)ntohs(cmd->pkt_len) + QMAP_HDR_LEN) {
		atomic64_inc(&ctx->stats.rx_invalid);
		dev_info_ratelimited(&mhi_dev->dev,
				     "RMNET_CTL drop invalid len=%zu cd=%u pkt_len=%u\n",
				     len, len >= 1 ? cmd->cd_bit : 0,
				     len >= sizeof(*cmd) ?
				     ntohs(cmd->pkt_len) : 0);
		return;
	}

	cmd_name = cmd->cmd_name;
	cmd_type = cmd->cmd_type;

	if (cmd_name != QMAP_DFC_IND)
		dev_info_ratelimited(&mhi_dev->dev,
				     "RMNET_CTL rx len=%zu cmd=%u type=%u mux=%u tx_id=%08x\n",
				     len, cmd_name, cmd_type, cmd->mux_id,
				     ntohl(cmd->tx_id));

	switch (cmd_name) {
	case QMAP_DFC_IND:
		if (cmd_type != QMAP_CMD_REQUEST) {
			atomic64_inc(&ctx->stats.rx_other);
			return;
		}
		if (len < RMNET_QMAP_DFC_IND_LEN) {
			/* 4.19: IND replies (incl. INVALID) are always
			 * in-band.  Hardened stage 1b: in-band only, no
			 * ctl fallback (failure counts tx_inband_err).
			 */
			atomic64_inc(&ctx->stats.rx_dfc_ind_short);
			sm8250_rmnet_ctl_send_ack(ctx, data, len,
					       QMAP_CMD_INVALID, true, false);
			return;
		}
		/* Vendor: handle_ind returns QMAP_CMD_ACK.  Hardened
		 * stage 1b sends it in-band ONLY (4.19 stock behaviour;
		 * no ctl fallback).  Stage 2a applies the zero-grant /
		 * tx-down state to rmnet_data* BEFORE the ACK is queued
		 * (4.19 dfc_qmap_handle_ind() order); the ACK is sent
		 * for every IND regardless of the flow-control outcome.
		 * qmap_dfc_ind payload (offset from frame start):
		 *   flags @17: tx_info_valid=bit0, tx_info=bit1,
		 *              rx_bytes_valid=bit2
		 *   bearer_id @18 (0xff = all bearers of the mux)
		 *   tcp_bidir @19 bit0
		 *   grant @20: __be32 (ignored when tx_info_valid)
		 */
		rmnet_dfc_maybe_resend_config(ctx);
		atomic64_inc(&ctx->stats.rx_dfc_ind);
		if (((const u8 *)data)[17] & 0x01) {
			atomic64_inc(&ctx->stats.rx_ind_txinfo);
			if (!(((const u8 *)data)[17] & 0x02))
				atomic64_inc(&ctx->stats.rx_ind_tx_down);
		} else {
			__be32 grant_be;

			memcpy(&grant_be, (const u8 *)data + 20, sizeof(grant_be));
			atomic64_add(ntohl(grant_be),
				     &ctx->stats.rx_ind_grant_bytes);
			if (!grant_be)
				atomic64_inc(&ctx->stats.rx_ind_zero_grant);
		}
		if (((const u8 *)data)[RMNET_IND_OFF_BEARER] == RMNET_BEARER_ALL)
			atomic64_inc(&ctx->stats.rx_ind_all_bearer);
		if (((const u8 *)data)[RMNET_IND_OFF_ANC] & RMNET_IND_TCP_BIDIR)
			atomic64_inc(&ctx->stats.rx_ind_tcp_bidir);
		rmnet_fc_handle_ind(ctx, data, cmd->mux_id);
		WRITE_ONCE(ctx->ps_dl_msg_active, true);
		sm8250_rmnet_ctl_send_ack(ctx, data, len, QMAP_CMD_ACK,
				       true, false);
		return;
	case QMAP_DFC_END_MARKER:
		if (cmd_type != QMAP_CMD_REQUEST) {
			atomic64_inc(&ctx->stats.rx_other);
			return;
		}
		if (len < RMNET_QMAP_END_MARKER_REQ_LEN) {
			atomic64_inc(&ctx->stats.rx_end_marker_short);
			sm8250_rmnet_ctl_tx_frame(ctx, data, len,
					       QMAP_CMD_INVALID);
			return;
		}
		atomic64_inc(&ctx->stats.rx_end_marker);
		/* 4.19 sends end-marker confirm in-band.  Hardened
		 * stage 1b: in-band ONLY, no ctl fallback.  (Short-frame
		 * INVALID above stays on ctl, per 4.19 send_cmd path.)
		 */
		sm8250_rmnet_ctl_send_ack(ctx, data, len, QMAP_CMD_ACK,
				       true, false);
		return;
	case QMAP_DFC_CONFIG:
		if (cmd_type == QMAP_CMD_ACK) {
			spin_lock_bh(&ctx->dfc_cfg_lock);
			ctx->dfc_cfg_acked = true;
			spin_unlock_bh(&ctx->dfc_cfg_lock);
			atomic64_inc(&ctx->stats.rx_dfc_config_ack);
			dev_info(&mhi_dev->dev,
				 "RMNET_CTL rx DFC_CONFIG ACK tx_id=%u\n",
				 ntohl(cmd->tx_id));
			return;
		}
		if (cmd_type == QMAP_CMD_REQUEST) {
			atomic64_inc(&ctx->stats.rx_dfc_config_req);
			sm8250_rmnet_ctl_tx_frame(ctx, data, len,
					       QMAP_CMD_UNSUPPORTED);
			return;
		}
		atomic64_inc(&ctx->stats.rx_other);
		return;
	case QMAP_DFC_QUERY:
		if (cmd_type == QMAP_CMD_ACK) {
			atomic64_inc(&ctx->stats.rx_dfc_query_ack);
			return;
		}
		atomic64_inc(&ctx->stats.rx_dfc_query_req);
		return;
	case QMAP_DFC_POWERSAVE:
		if (cmd_type == QMAP_CMD_REQUEST) {
			atomic64_inc(&ctx->stats.rx_powersave_req);
			sm8250_rmnet_ctl_tx_frame(ctx, data, len,
					       QMAP_CMD_UNSUPPORTED);
			return;
		}
		atomic64_inc(&ctx->stats.rx_other);
		return;
	case QMAP_LL_SWITCH:
	case QMAP_LL_SWITCH_STATUS:
		if (cmd_type == QMAP_CMD_REQUEST) {
			atomic64_inc(&ctx->stats.rx_ll_req);
			sm8250_rmnet_ctl_tx_frame(ctx, data, len,
					       QMAP_CMD_UNSUPPORTED);
			return;
		}
		atomic64_inc(&ctx->stats.rx_other);
		return;
	default:
		if (cmd_type == QMAP_CMD_REQUEST) {
			atomic64_inc(&ctx->stats.rx_unknown_req);
			dev_info_ratelimited(&mhi_dev->dev,
					     "RMNET_CTL unsupported cmd=%u len=%zu tx_id=%08x\n",
					     cmd_name, len,
					     ntohl(cmd->tx_id));
			sm8250_rmnet_ctl_tx_frame(ctx, data, len,
					       QMAP_CMD_UNSUPPORTED);
			return;
		}
		atomic64_inc(&ctx->stats.rx_other);
		return;
	}
}

static void sm8250_rmnet_ctl_refill(struct sm8250_rmnet_ctl *ctx, gfp_t gfp, void *reuse)
{
	int n = mhi_get_free_desc_count(ctx->mhi_dev, DMA_FROM_DEVICE);
	int i, rc;

	if (!n && reuse) {
		kfree(reuse);
		return;
	}
	for (i = 0; i < n; i++) {
		void *buf = reuse ? reuse : kmalloc(RMNET_CTL_MRU, gfp);
		reuse = NULL;
		if (!buf)
			return;
		spin_lock_bh(&ctx->rx_lock);
		rc = mhi_queue_buf(ctx->mhi_dev, DMA_FROM_DEVICE, buf,
				   RMNET_CTL_MRU, MHI_EOT);
		spin_unlock_bh(&ctx->rx_lock);
		if (rc) {
			kfree(buf);
			return;
		}
	}
}

static void sm8250_rmnet_ctl_dl_cb(struct mhi_device *mhi_dev,
				struct mhi_result *res)
{
	struct sm8250_rmnet_ctl *ctx = dev_get_drvdata(&mhi_dev->dev);

	if (!ctx) {
		kfree(res->buf_addr);
		return;
	}
	if (res->transaction_status == -ENOTCONN) {
		kfree(res->buf_addr);
		return;
	}
	if (!res->transaction_status && res->bytes_xferd) {
		atomic64_inc(&ctx->stats.rx_pkts);
		rmnet_qmap_cmd_handler(ctx, res->buf_addr, res->bytes_xferd);
	} else {
		atomic64_inc(&ctx->stats.rx_err);
	}
	sm8250_rmnet_ctl_refill(ctx, GFP_ATOMIC, res->buf_addr);
}

static void sm8250_rmnet_ctl_ul_cb(struct mhi_device *mhi_dev,
				struct mhi_result *res)
{
	kfree(res->buf_addr);
}

static void sm8250_rmnet_ctl_status_cb(struct mhi_device *mhi_dev,
				    enum mhi_callback mhi_cb)
{
	struct sm8250_rmnet_ctl *ctx = dev_get_drvdata(&mhi_dev->dev);

	if (!ctx || mhi_cb != MHI_CB_FATAL_ERROR)
		return;
	atomic_inc(&ctx->in_reset);
	WRITE_ONCE(ctx->wda_ready, false);
	WRITE_ONCE(ctx->ps_enabled, false);
	WRITE_ONCE(ctx->ps_ignore_grant, false);
	atomic_set(&rmnet_ps_active_flag, 0);
	/* Modem gone: release any DFC pause from process context. */
	atomic_set(&ctx->fc_flush, 1);
	spin_lock_bh(&ctx->fc_lock);
	if (!ctx->fc_dying)
		mod_delayed_work(system_wq, &ctx->fc_work, 0);
	spin_unlock_bh(&ctx->fc_lock);
}

static int rmnet_ctl_stats_show(struct seq_file *seq, void *arg)
{
	struct sm8250_rmnet_ctl *ctx = seq->private;
	struct rmnet_ctl_stats *s = &ctx->stats;

	seq_printf(seq, "rx_pkts=%lld\n", (long long)atomic64_read(&s->rx_pkts));
	seq_printf(seq, "rx_invalid=%lld\n", (long long)atomic64_read(&s->rx_invalid));
	seq_printf(seq, "rx_err=%lld\n", (long long)atomic64_read(&s->rx_err));
	seq_printf(seq, "rx_dfc_ind=%lld\n", (long long)atomic64_read(&s->rx_dfc_ind));
	seq_printf(seq, "rx_dfc_ind_short=%lld\n", (long long)atomic64_read(&s->rx_dfc_ind_short));
	seq_printf(seq, "rx_end_marker=%lld\n", (long long)atomic64_read(&s->rx_end_marker));
	seq_printf(seq, "rx_end_marker_short=%lld\n", (long long)atomic64_read(&s->rx_end_marker_short));
	seq_printf(seq, "rx_dfc_config_ack=%lld\n", (long long)atomic64_read(&s->rx_dfc_config_ack));
	seq_printf(seq, "rx_dfc_config_req=%lld\n", (long long)atomic64_read(&s->rx_dfc_config_req));
	seq_printf(seq, "tx_dfc_config=%lld\n", (long long)atomic64_read(&s->tx_dfc_config));
	seq_printf(seq, "tx_dfc_config_resend=%lld\n",
		   (long long)atomic64_read(&s->tx_dfc_config_resend));
	seq_printf(seq, "rx_dfc_query_ack=%lld\n", (long long)atomic64_read(&s->rx_dfc_query_ack));
	seq_printf(seq, "rx_dfc_query_req=%lld\n", (long long)atomic64_read(&s->rx_dfc_query_req));
	seq_printf(seq, "rx_powersave_req=%lld\n", (long long)atomic64_read(&s->rx_powersave_req));
	seq_printf(seq, "rx_ll_req=%lld\n", (long long)atomic64_read(&s->rx_ll_req));
	seq_printf(seq, "rx_unknown_req=%lld\n", (long long)atomic64_read(&s->rx_unknown_req));
	seq_printf(seq, "rx_other=%lld\n", (long long)atomic64_read(&s->rx_other));
	seq_printf(seq, "tx_pkts=%lld\n", (long long)atomic64_read(&s->tx_pkts));
	seq_printf(seq, "tx_ack=%lld\n", (long long)atomic64_read(&s->tx_ack));
	seq_printf(seq, "tx_unsupported=%lld\n", (long long)atomic64_read(&s->tx_unsupported));
	seq_printf(seq, "tx_invalid=%lld\n", (long long)atomic64_read(&s->tx_invalid));
	seq_printf(seq, "tx_err=%lld\n", (long long)atomic64_read(&s->tx_err));
	seq_printf(seq, "tx_inband_ack=%lld\n", (long long)atomic64_read(&s->tx_inband_ack));
	seq_printf(seq, "tx_inband_invalid=%lld\n", (long long)atomic64_read(&s->tx_inband_invalid));
	seq_printf(seq, "tx_inband_err=%lld\n", (long long)atomic64_read(&s->tx_inband_err));
	seq_printf(seq, "tx_ctl_fallback=%lld\n", (long long)atomic64_read(&s->tx_ctl_fallback));
	seq_printf(seq, "rx_ind_txinfo=%lld\n", (long long)atomic64_read(&s->rx_ind_txinfo));
	seq_printf(seq, "rx_ind_tx_down=%lld\n", (long long)atomic64_read(&s->rx_ind_tx_down));
	seq_printf(seq, "rx_ind_grant_bytes=%lld\n", (long long)atomic64_read(&s->rx_ind_grant_bytes));
	seq_printf(seq, "rx_ind_zero_grant=%lld\n", (long long)atomic64_read(&s->rx_ind_zero_grant));
	seq_printf(seq, "rx_ind_all_bearer=%lld\n", (long long)atomic64_read(&s->rx_ind_all_bearer));
	seq_printf(seq, "rx_ind_tcp_bidir=%lld\n", (long long)atomic64_read(&s->rx_ind_tcp_bidir));
	seq_printf(seq, "fc_stop_cnt=%lld\n", (long long)atomic64_read(&s->fc_stop_cnt));
	seq_printf(seq, "fc_wake_cnt=%lld\n", (long long)atomic64_read(&s->fc_wake_cnt));
	seq_printf(seq, "fc_pause_timeout=%lld\n", (long long)atomic64_read(&s->fc_pause_timeout));
	seq_printf(seq, "fc_miss_dev=%lld\n", (long long)atomic64_read(&s->fc_miss_dev));
	seq_printf(seq, "fc_tx_during_pause=%lld\n", (long long)atomic64_read(&s->fc_tx_during_pause));
	seq_printf(seq, "fc_pause_max_ms=%lld\n", (long long)atomic64_read(&s->fc_pause_max_ms));
	seq_printf(seq, "fc_last_ntxq=%lld\n", (long long)atomic64_read(&s->fc_last_ntxq));
	seq_printf(seq, "fc_last_real_ntxq=%lld\n", (long long)atomic64_read(&s->fc_last_real_ntxq));
	seq_printf(seq, "fc_paused_now=%u\n", rmnet_fc_paused_now(ctx));
	seq_printf(seq, "in_reset=%d\n", atomic_read(&ctx->in_reset));
	seq_printf(seq, "wda_ready=%d\n", READ_ONCE(ctx->wda_ready));
	seq_printf(seq, "wda_data_cfg=0x%x\n", READ_ONCE(ctx->wda_data_cfg));
	seq_printf(seq, "ps_enabled=%d\n", READ_ONCE(ctx->ps_enabled));
	seq_printf(seq, "ps_enter_cnt=%lld\n", (long long)atomic64_read(&s->ps_enter_cnt));
	seq_printf(seq, "ps_exit_cnt=%lld\n", (long long)atomic64_read(&s->ps_exit_cnt));
	seq_printf(seq, "ps_err_cnt=%lld\n", (long long)atomic64_read(&s->ps_err_cnt));
	return 0;
}

static int rmnet_ctl_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, rmnet_ctl_stats_show, inode->i_private);
}

static const struct file_operations rmnet_ctl_stats_fops = {
	.owner = THIS_MODULE,
	.open = rmnet_ctl_stats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void rmnet_ctl_stats_init(struct rmnet_ctl_stats *s)
{
	atomic64_set(&s->rx_pkts, 0);
	atomic64_set(&s->rx_invalid, 0);
	atomic64_set(&s->rx_err, 0);
	atomic64_set(&s->rx_dfc_ind, 0);
	atomic64_set(&s->rx_dfc_ind_short, 0);
	atomic64_set(&s->rx_end_marker, 0);
	atomic64_set(&s->rx_end_marker_short, 0);
	atomic64_set(&s->rx_dfc_config_ack, 0);
	atomic64_set(&s->rx_dfc_config_req, 0);
	atomic64_set(&s->tx_dfc_config, 0);
	atomic64_set(&s->tx_dfc_config_resend, 0);
	atomic64_set(&s->rx_dfc_query_ack, 0);
	atomic64_set(&s->rx_dfc_query_req, 0);
	atomic64_set(&s->rx_powersave_req, 0);
	atomic64_set(&s->rx_ll_req, 0);
	atomic64_set(&s->rx_unknown_req, 0);
	atomic64_set(&s->rx_other, 0);
	atomic64_set(&s->tx_ack, 0);
	atomic64_set(&s->tx_unsupported, 0);
	atomic64_set(&s->tx_invalid, 0);
	atomic64_set(&s->tx_err, 0);
	atomic64_set(&s->tx_pkts, 0);
	atomic64_set(&s->tx_inband_ack, 0);
	atomic64_set(&s->tx_inband_invalid, 0);
	atomic64_set(&s->tx_inband_err, 0);
	atomic64_set(&s->tx_ctl_fallback, 0);
	atomic64_set(&s->rx_ind_txinfo, 0);
	atomic64_set(&s->rx_ind_tx_down, 0);
	atomic64_set(&s->rx_ind_grant_bytes, 0);
	atomic64_set(&s->rx_ind_zero_grant, 0);
	atomic64_set(&s->rx_ind_all_bearer, 0);
	atomic64_set(&s->rx_ind_tcp_bidir, 0);
	atomic64_set(&s->fc_stop_cnt, 0);
	atomic64_set(&s->fc_wake_cnt, 0);
	atomic64_set(&s->fc_pause_timeout, 0);
	atomic64_set(&s->fc_miss_dev, 0);
	atomic64_set(&s->fc_tx_during_pause, 0);
	atomic64_set(&s->fc_pause_max_ms, 0);
	atomic64_set(&s->fc_last_ntxq, 0);
	atomic64_set(&s->fc_last_real_ntxq, 0);
	atomic64_set(&s->ps_enter_cnt, 0);
	atomic64_set(&s->ps_exit_cnt, 0);
	atomic64_set(&s->ps_err_cnt, 0);
}

static int sm8250_rmnet_ctl_probe(struct mhi_device *mhi_dev,
			       const struct mhi_device_id *id)
{
	struct sm8250_rmnet_ctl *ctx;
	int rc;

	ctx = devm_kzalloc(&mhi_dev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->mhi_dev = mhi_dev;
	atomic_set(&ctx->tx_id, 0);
	spin_lock_init(&ctx->dfc_cfg_lock);
	spin_lock_init(&ctx->rx_lock);
	spin_lock_init(&ctx->tx_lock);
	atomic_set(&ctx->in_reset, 0);
	spin_lock_init(&ctx->fc_lock);
	atomic_set(&ctx->fc_flush, 0);
	INIT_DELAYED_WORK(&ctx->fc_work, rmnet_fc_work_fn);
	mutex_init(&ctx->wda_lock);
	INIT_WORK(&ctx->wda_cfg_work, rmnet_wda_cfg_work_fn);
	INIT_DELAYED_WORK(&ctx->ps_work, rmnet_wda_ps_work_fn);
	ctx->wda_wq = alloc_ordered_workqueue("sm8250_rmnet_wda", WQ_MEM_RECLAIM);
	if (!ctx->wda_wq)
		dev_warn(&mhi_dev->dev, "failed to alloc wda_wq; WDA powersave disabled\n");
	rmnet_ctl_stats_init(&ctx->stats);
	dev_set_drvdata(&mhi_dev->dev, ctx);

	rc = mhi_prepare_for_transfer(mhi_dev);
	if (rc) {
		if (ctx->wda_wq) {
			destroy_workqueue(ctx->wda_wq);
			ctx->wda_wq = NULL;
		}
		dev_err(&mhi_dev->dev, "mhi_prepare_for_transfer failed: %d\n", rc);
		return rc;
	}
	sm8250_rmnet_ctl_refill(ctx, GFP_KERNEL, NULL);

	mutex_lock(&rmnet_ctl_lock);
	list_add(&ctx->node, &rmnet_ctl_devices);
	rcu_assign_pointer(rmnet_ps_ctx, ctx);
	mutex_unlock(&rmnet_ctl_lock);

	ctx->netdev_nb.notifier_call = rmnet_fc_netdev_event;
	rc = register_netdevice_notifier(&ctx->netdev_nb);
	if (rc)
		dev_warn(&mhi_dev->dev, "failed to register netdev notifier: %d\n", rc);
	else
		ctx->netdev_nb_registered = true;

	ctx->dbgfs_dir = debugfs_create_dir(SM8250_RMNET_CTL_DBGFS, NULL);
	if (!IS_ERR_OR_NULL(ctx->dbgfs_dir) &&
	    !debugfs_create_file("stats", 0444, ctx->dbgfs_dir, ctx,
				 &rmnet_ctl_stats_fops))
		dev_warn(&mhi_dev->dev, "failed to create debugfs stats\n");

	dev_info(&mhi_dev->dev, "sm8250_rmnet_ctl probed\n");
	return 0;
}

static void sm8250_rmnet_ctl_remove(struct mhi_device *mhi_dev)
{
	struct sm8250_rmnet_ctl *ctx = dev_get_drvdata(&mhi_dev->dev);

	if (ctx) {
		int i;

		mutex_lock(&rmnet_ctl_lock);
		list_del(&ctx->node);
		if (rcu_dereference_protected(rmnet_ps_ctx,
					      lockdep_is_held(&rmnet_ctl_lock)) == ctx)
			RCU_INIT_POINTER(rmnet_ps_ctx, NULL);
		mutex_unlock(&rmnet_ctl_lock);

		atomic_set(&rmnet_ps_active_flag, 0);
		WRITE_ONCE(ctx->wda_dying, true);
		WRITE_ONCE(ctx->wda_ready, false);
		WRITE_ONCE(ctx->ps_enabled, false);
		WRITE_ONCE(ctx->ps_ignore_grant, false);
		synchronize_rcu();

		cancel_work_sync(&ctx->wda_cfg_work);
		cancel_delayed_work_sync(&ctx->ps_work);
		if (ctx->wda_qmi_inited) {
			qmi_handle_release(&ctx->wda_qmi);
			ctx->wda_qmi_inited = false;
		}
		/* Drain any work queued by new_server before release finished. */
		cancel_work_sync(&ctx->wda_cfg_work);
		cancel_delayed_work_sync(&ctx->ps_work);
		if (ctx->wda_wq) {
			destroy_workqueue(ctx->wda_wq);
			ctx->wda_wq = NULL;
		}

		/* No new DFC stop or watchdog arm after this point. */
		spin_lock_bh(&ctx->fc_lock);
		ctx->fc_dying = true;
		spin_unlock_bh(&ctx->fc_lock);
		if (ctx->netdev_nb_registered) {
			unregister_netdevice_notifier(&ctx->netdev_nb);
			ctx->netdev_nb_registered = false;
		}
		cancel_delayed_work_sync(&ctx->fc_work);
		spin_lock_bh(&ctx->fc_lock);
		for (i = 0; i < RMNET_FC_MAX_MUX; i++)
			if (ctx->fc_mux[i].used && ctx->fc_mux[i].stopped)
				rmnet_fc_force_wake(ctx, &ctx->fc_mux[i],
						  "remove");
		spin_unlock_bh(&ctx->fc_lock);
		if (ctx->dbgfs_dir)
			debugfs_remove_recursive(ctx->dbgfs_dir);
	}
	mhi_unprepare_from_transfer(mhi_dev);
	dev_set_drvdata(&mhi_dev->dev, NULL);
	dev_info(&mhi_dev->dev, "sm8250_rmnet_ctl removed\n");
}

static const struct mhi_device_id sm8250_rmnet_ctl_match[] = {
	{ .chan = "RMNET_CTL" },
	{}
};
MODULE_DEVICE_TABLE(mhi, sm8250_rmnet_ctl_match);

static struct mhi_driver sm8250_rmnet_ctl_driver = {
	.probe = sm8250_rmnet_ctl_probe,
	.remove = sm8250_rmnet_ctl_remove,
	.dl_xfer_cb = sm8250_rmnet_ctl_dl_cb,
	.ul_xfer_cb = sm8250_rmnet_ctl_ul_cb,
	.status_cb = sm8250_rmnet_ctl_status_cb,
	.id_table = sm8250_rmnet_ctl_match,
	.driver = {
		.name = "sm8250_rmnet_ctl",
		.owner = THIS_MODULE,
	},
};
module_mhi_driver(sm8250_rmnet_ctl_driver);

MODULE_DESCRIPTION("SM8250 upstream-ABI MHI RMNET_CTL transport + QMAP ctl ACK handler");
MODULE_LICENSE("GPL v2");
