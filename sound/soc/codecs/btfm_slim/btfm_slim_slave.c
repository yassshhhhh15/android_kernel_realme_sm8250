// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2019, The Linux Foundation. All rights reserved.
 */

#include <linux/errno.h>
#include <linux/slimbus.h>
#include "btfm_slim.h"
#include "btfm_slim_slave.h"

/* SLAVE (WCN3990/QCA6390) Port assignment */
struct btfmslim_ch slave_rxport[] = {
	{ .id = BTFM_BT_SCO_A2DP_SLIM_RX, .name = "SCO_A2P_Rx",
	  .port = SLAVE_SB_PGD_PORT_RX_SCO },
	{ .id = BTFM_BT_SPLIT_A2DP_SLIM_RX, .name = "A2P_Rx",
	  .port = SLAVE_SB_PGD_PORT_RX_A2P },
	{ .id = BTFM_SLIM_NUM_CODEC_DAIS, .name = "",
	  .port = BTFM_SLIM_PGD_PORT_LAST },
};

struct btfmslim_ch slave_txport[] = {
	{ .id = BTFM_BT_SCO_SLIM_TX, .name = "SCO_Tx",
	  .port = SLAVE_SB_PGD_PORT_TX_SCO },
	{ .id = BTFM_FM_SLIM_TX, .name = "FM_Tx1",
	  .port = SLAVE_SB_PGD_PORT_TX1_FM },
	{ .id = BTFM_FM_SLIM_TX, .name = "FM_Tx2",
	  .port = SLAVE_SB_PGD_PORT_TX2_FM },
	{ .id = BTFM_SLIM_NUM_CODEC_DAIS, .name = "",
	  .port = BTFM_SLIM_PGD_PORT_LAST },
};

int btfm_slim_slave_hw_init(struct btfmslim *btfmslim)
{
	int ret = 0;
	u8 reg_val = 0;
	u16 reg;

	if (!btfmslim)
		return -EINVAL;

	reg = SLAVE_SB_SLAVE_HW_REV_MSB;
	ret = btfm_slim_read(btfmslim, reg, 1, &reg_val, IFD);
	if (ret) {
		BTFMSLIM_ERR("failed to read (%d) reg 0x%x", ret, reg);
		return ret;
	}
	BTFMSLIM_DBG("Major Rev: 0x%x, Minor Rev: 0x%x",
		     (reg_val & 0xF0) >> 4, (reg_val & 0x0F));

	reg = SLAVE_SB_SLAVE_HW_REV_LSB;
	ret = btfm_slim_read(btfmslim, reg, 1, &reg_val, IFD);
	if (ret) {
		BTFMSLIM_ERR("failed to read (%d) reg 0x%x", ret, reg);
		return ret;
	}
	BTFMSLIM_DBG("Step Rev: 0x%x", reg_val);
	return 0;
}

static inline int is_fm_port(u8 port_num)
{
	return (port_num == SLAVE_SB_PGD_PORT_TX1_FM ||
		port_num == CHRKVER3_SB_PGD_PORT_TX1_FM ||
		port_num == CHRKVER3_SB_PGD_PORT_TX2_FM ||
		port_num == SLAVE_SB_PGD_PORT_TX2_FM);
}

int btfm_slim_slave_enable_port(struct btfmslim *btfmslim, u8 port_num,
				u8 rxport, u8 enable)
{
	int ret = 0;
	u8 reg_val = 0, en;
	u8 rxport_num = 0;
	u16 reg;
	u8 prev_reg_val = 0;

	BTFMSLIM_DBG("port(%d) enable(%d)", port_num, enable);
	if (rxport) {
		BTFMSLIM_DBG("sample rate is %u", btfmslim->sample_rate);
		if (enable) {
			if (port_num < 24) {
				rxport_num = port_num - 16;
				reg_val = 0x01 << rxport_num;
				reg = SLAVE_SB_PGD_RX_PORTn_MULTI_CHNL_0(
					rxport_num);
			} else {
				rxport_num = port_num - 24;
				reg_val = 0x01 << rxport_num;
				reg = SLAVE_SB_PGD_RX_PORTn_MULTI_CHNL_1(
					rxport_num);
			}

			if (btfmslim->sample_rate == 44100 ||
			    btfmslim->sample_rate == 88200) {
				ret = btfm_slim_read(btfmslim, reg, 1,
						     &prev_reg_val, IFD);
				if (ret < 0)
					prev_reg_val = 0;
				reg_val = prev_reg_val & ~reg_val;
			}

			ret = btfm_slim_write(btfmslim, reg, 1, &reg_val, IFD);
			if (ret) {
				BTFMSLIM_ERR("failed to write (%d) reg 0x%x",
					     ret, reg);
				goto error;
			}
		}
		reg = SLAVE_SB_PGD_PORT_RX_CFGN(port_num - 0x10);
		goto enable_disable_rxport;
	}

	if (!enable)
		goto enable_disable_txport;

	if (is_fm_port(port_num)) {
		if (port_num == CHRKVER3_SB_PGD_PORT_TX1_FM)
			reg_val = (0x1 << CHRKVER3_SB_PGD_PORT_TX1_FM);
		else if (port_num == CHRKVER3_SB_PGD_PORT_TX2_FM)
			reg_val = (0x1 << CHRKVER3_SB_PGD_PORT_TX2_FM);
		else
			reg_val = (0x1 << SLAVE_SB_PGD_PORT_TX1_FM) |
				  (0x1 << SLAVE_SB_PGD_PORT_TX2_FM);
		reg = SLAVE_SB_PGD_TX_PORTn_MULTI_CHNL_0(port_num);
		ret = btfm_slim_write(btfmslim, reg, 1, &reg_val, IFD);
		if (ret) {
			BTFMSLIM_ERR("failed to write (%d) reg 0x%x", ret, reg);
			goto error;
		}
	} else if (port_num == SLAVE_SB_PGD_PORT_TX_SCO) {
		reg_val = 0x1 << SLAVE_SB_PGD_PORT_TX_SCO;
		reg = SLAVE_SB_PGD_TX_PORTn_MULTI_CHNL_0(port_num);
		ret = btfm_slim_write(btfmslim, reg, 1, &reg_val, IFD);
		if (ret) {
			BTFMSLIM_ERR("failed to write (%d) reg 0x%x", ret, reg);
			goto error;
		}
	}

	reg_val = (SLAVE_ENABLE_OVERRUN_AUTO_RECOVERY |
		   SLAVE_ENABLE_UNDERRUN_AUTO_RECOVERY);
	reg = SLAVE_SB_PGD_PORT_TX_OR_UR_CFGN(port_num);
	ret = btfm_slim_write(btfmslim, reg, 1, &reg_val, IFD);
	if (ret) {
		BTFMSLIM_ERR("failed to write (%d) reg 0x%x", ret, reg);
		goto error;
	}

enable_disable_txport:
	reg = SLAVE_SB_PGD_PORT_TX_CFGN(port_num);

enable_disable_rxport:
	en = enable ? SLAVE_SB_PGD_PORT_ENABLE : SLAVE_SB_PGD_PORT_DISABLE;

	if (is_fm_port(port_num))
		reg_val = en | SLAVE_SB_PGD_PORT_WM_L8;
	else if (port_num == SLAVE_SB_PGD_PORT_TX_SCO)
		reg_val = enable ? en | SLAVE_SB_PGD_PORT_WM_L1 : en;
	else
		reg_val = enable ? en | SLAVE_SB_PGD_PORT_WM_LB : en;

	ret = btfm_slim_write(btfmslim, reg, 1, &reg_val, IFD);
	if (ret)
		BTFMSLIM_ERR("failed to write (%d) reg 0x%x", ret, reg);

error:
	return ret;
}
