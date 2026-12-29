/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 */

#ifndef BTFM_SLIM_H
#define BTFM_SLIM_H

#include <linux/mutex.h>
#include <linux/slimbus.h>
#include <linux/sm8250_btpower.h>

#define BTFMSLIM_DBG(fmt, arg...)  pr_debug("%s: " fmt "\n", __func__, ## arg)
#define BTFMSLIM_INFO(fmt, arg...) pr_info("%s: " fmt "\n", __func__, ## arg)
#define BTFMSLIM_ERR(fmt, arg...)  pr_err("%s: " fmt "\n", __func__, ## arg)

#define SLIM_SLAVE_COMPATIBLE_STR	"btfmslim_slave"
#define SLIM_SLAVE_REG_OFFSET		0x0000
#define SLIM_SLAVE_RXPORT		NULL
#define SLIM_SLAVE_TXPORT		NULL
#define SLIM_SLAVE_INIT			NULL
#define SLIM_SLAVE_PORT_EN		NULL

#define SLIM_SLAVE_RW_MAX_TRIES		3
#define SLIM_SLAVE_PRESENT_TIMEOUT	100

#define PGD	1
#define IFD	0

enum {
	BTFM_FM_SLIM_TX = 0,
	BTFM_BT_SCO_SLIM_TX,
	BTFM_BT_SCO_A2DP_SLIM_RX,
	BTFM_BT_SPLIT_A2DP_SLIM_RX,
	BTFM_SLIM_NUM_CODEC_DAIS
};

#define BTFM_SLIM_PGD_PORT_LAST		0xFF

struct btfmslim_ch {
	int id;
	char *name;
	u16 port;
	u8 ch;
	u32 rate;
	struct slim_stream_runtime *stream;
};

struct btfmslim {
	struct device *dev;
	struct slim_device *slim_pgd;
	struct slim_device *slim_ifd;
	struct mutex io_lock;
	struct mutex xfer_lock;
	u8 enabled;
	unsigned int active_streams;

	u32 num_rx_port;
	u32 num_tx_port;
	u32 sample_rate;

	struct btfmslim_ch *rx_chs;
	struct btfmslim_ch *tx_chs;

	int (*vendor_init)(struct btfmslim *btfmslim);
	int (*vendor_port_en)(struct btfmslim *btfmslim, u8 port_num,
			      u8 rxport, u8 enable);
};

extern int btfm_feedback_ch_setting;

int btfm_slim_hw_init(struct btfmslim *btfmslim);
int btfm_slim_hw_deinit(struct btfmslim *btfmslim);

int btfm_slim_write(struct btfmslim *btfmslim,
		    u16 reg, int bytes, void *src, u8 pgd);
int btfm_slim_read(struct btfmslim *btfmslim,
		   u16 reg, int bytes, void *dest, u8 pgd);

int btfm_slim_enable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
			u8 rxport, u32 rates, u8 grp, u8 nchan);
int btfm_slim_disable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
			 u8 rxport, u8 grp, u8 nchan);

int btfm_slim_register_codec(struct device *dev);
void btfm_slim_unregister_codec(struct device *dev);

#endif /* BTFM_SLIM_H */
