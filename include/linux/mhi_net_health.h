/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Read-only TX health snapshot interface between sm8250_mhi_net and
 * sm8250_mhi_pci deadman monitor.
 */

#ifndef __MHI_NET_HEALTH_H__
#define __MHI_NET_HEALTH_H__

#include <linux/types.h>

struct mhi_net_tx_health {
	u64 tx_submit_ok;
	u64 tx_submit_err;
	u64 tx_complete_ok;
	u64 tx_complete_err;
	u64 tx_enotconn_cnt;
	u64 rx_packets;
	u64 last_tx_submit_ns;
	u64 last_tx_complete_ns;
	u64 ring_full_since_ns;
	u32 queue_stop_cnt;
	u32 queue_wake_cnt;
	u32 net_generation;
	int ul_free_desc;
	bool ul_ring_full;
	bool carrier_on;
	bool queue_stopped;
};

struct mhi_net_health_ops {
	int (*query)(void *priv, struct mhi_net_tx_health *out);
	void (*freeze_trace)(void *priv);
};

#if IS_ENABLED(CONFIG_SM8250_MHI_PCI)
int mhi_pci_register_net_health_ops(const struct mhi_net_health_ops *ops,
				    void *priv);
void mhi_pci_unregister_net_health_ops(const struct mhi_net_health_ops *ops,
				       void *priv);
#else
static inline int mhi_pci_register_net_health_ops(const struct mhi_net_health_ops *ops,
						  void *priv)
{
	return -ENODEV;
}

static inline void mhi_pci_unregister_net_health_ops(const struct mhi_net_health_ops *ops,
						     void *priv)
{
}
#endif

#endif /* __MHI_NET_HEALTH_H__ */
