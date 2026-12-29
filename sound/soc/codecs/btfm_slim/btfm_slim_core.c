// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <sound/pcm.h>
#include <sound/soc.h>
#include "btfm_slim.h"
#include "btfm_slim_slave.h"

#define DELAY_FOR_PORT_OPEN_MS	200

static bool btfm_is_port_opening_delayed = true;

int btfm_slim_write(struct btfmslim *btfmslim,
		    u16 reg, int bytes, void *src, u8 pgd)
{
	struct slim_device *sdev;
	int ret = -EINVAL, i;
	int tries = SLIM_SLAVE_RW_MAX_TRIES;

	if (!btfmslim || !src || bytes <= 0)
		return -EINVAL;

	sdev = pgd ? btfmslim->slim_pgd : btfmslim->slim_ifd;
	if (!sdev)
		return -ENODEV;

	BTFMSLIM_DBG("Write to %s reg=0x%x len=%d", pgd ? "PGD" : "IFD",
		     reg, bytes);

	for (; tries != 0; tries--) {
		mutex_lock(&btfmslim->xfer_lock);
		ret = slim_write(sdev, SLIM_SLAVE_REG_OFFSET + reg,
				 bytes, (u8 *)src);
		mutex_unlock(&btfmslim->xfer_lock);
		if (ret == 0)
			break;
		usleep_range(5000, 5100);
	}

	if (ret) {
		BTFMSLIM_ERR("failed (%d) reg=0x%x", ret, reg);
		return ret;
	}

	for (i = 0; i < bytes; i++)
		BTFMSLIM_DBG("Write 0x%02x to reg 0x%x",
			     ((u8 *)src)[i], reg + i);
	return 0;
}

int btfm_slim_read(struct btfmslim *btfmslim,
		   u16 reg, int bytes, void *dest, u8 pgd)
{
	struct slim_device *sdev;
	int ret = -EINVAL, i;
	int tries = SLIM_SLAVE_RW_MAX_TRIES;

	if (!btfmslim || !dest || bytes <= 0)
		return -EINVAL;

	sdev = pgd ? btfmslim->slim_pgd : btfmslim->slim_ifd;
	if (!sdev)
		return -ENODEV;

	BTFMSLIM_DBG("Read from %s reg=0x%x len=%d", pgd ? "PGD" : "IFD",
		     reg, bytes);

	for (; tries != 0; tries--) {
		mutex_lock(&btfmslim->xfer_lock);
		ret = slim_read(sdev, SLIM_SLAVE_REG_OFFSET + reg,
				bytes, (u8 *)dest);
		mutex_unlock(&btfmslim->xfer_lock);
		if (ret == 0)
			break;
		usleep_range(5000, 5100);
	}

	if (ret) {
		BTFMSLIM_ERR("failed (%d) reg=0x%x", ret, reg);
		return ret;
	}

	for (i = 0; i < bytes; i++)
		BTFMSLIM_DBG("Read 0x%02x from reg 0x%x",
			     ((u8 *)dest)[i], reg + i);
	return 0;
}

static bool btfm_slim_is_sb_reset_needed(int chip_ver)
{
	switch (chip_ver) {
	case QCA_APACHE_SOC_ID_0100:
	case QCA_APACHE_SOC_ID_0110:
	case QCA_APACHE_SOC_ID_0120:
	case QCA_APACHE_SOC_ID_0121:
		return true;
	default:
		return false;
	}
}

int btfm_slim_enable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
			u8 rxport, u32 rates, u8 grp, u8 nchan)
{
	struct slim_stream_config cfg = {0};
	struct slim_stream_runtime *rt;
	unsigned int chs[2] = {0};
	unsigned long port_mask = 0;
	int chipset_ver, ret = 0, i;

	if (!btfmslim || !ch || nchan == 0 || nchan > ARRAY_SIZE(chs))
		return -EINVAL;

	if (ch->stream) {
		if (ch->rate == rates)
			return -EISCONN;
		BTFMSLIM_INFO("reconfiguring port=%d ch=%d rate %u -> %u",
			      ch->port, ch->ch, ch->rate, rates);
		btfm_slim_disable_ch(btfmslim, ch, rxport, grp, nchan);
	}

	BTFMSLIM_DBG("port: %d ch: %d rate: %u rxport: %u nchan: %u",
		     ch->port, ch->ch, rates, rxport, nchan);

	chipset_ver = btpower_get_chipset_version();
	BTFMSLIM_INFO("chipset soc version: 0x%x", chipset_ver);

	if (((rates == 8000 && btfm_feedback_ch_setting && rxport == 0) ||
	     (rxport == 1 && (rates == 44100 || rates == 88200))) &&
	    btfm_slim_is_sb_reset_needed(chipset_ver)) {
		if (!btfm_is_port_opening_delayed) {
			btfm_is_port_opening_delayed = true;
			msleep(DELAY_FOR_PORT_OPEN_MS);
		}
	}

	if (btfm_feedback_ch_setting)
		btfm_feedback_ch_setting = 0;

	for (i = 0; i < nchan; i++) {
		if (ch[i].port >= SLIM_DEVICE_MAX_PORTS)
			return -EINVAL;
		chs[i] = ch[i].ch;
		port_mask |= BIT(ch[i].port);
	}

	for (i = 0; i < nchan; i++) {
		if (btfmslim->vendor_port_en) {
			ret = btfmslim->vendor_port_en(btfmslim, ch[i].port,
						       rxport, 1);
			if (ret < 0) {
				BTFMSLIM_ERR("vendor_port_en failed ret[%d]",
					     ret);
				goto err_disable_ports;
			}
		}
	}

	rt = slim_stream_allocate(btfmslim->slim_pgd, ch->name);
	if (IS_ERR(rt)) {
		ret = PTR_ERR(rt);
		BTFMSLIM_ERR("slim_stream_allocate failed ret[%d]", ret);
		goto err_disable_ports;
	}

	cfg.rate = rates;
	cfg.bps = 16;
	cfg.ch_count = nchan;
	cfg.chs = chs;
	cfg.port_mask = port_mask;
	cfg.direction = rxport ? SNDRV_PCM_STREAM_PLAYBACK :
				 SNDRV_PCM_STREAM_CAPTURE;

	ret = slim_stream_prepare(rt, &cfg);
	if (ret) {
		BTFMSLIM_ERR("slim_stream_prepare failed ret[%d]", ret);
		goto err_free_stream;
	}

	ret = slim_stream_enable(rt);
	if (ret) {
		BTFMSLIM_ERR("slim_stream_enable failed ret[%d]", ret);
		goto err_unprepare_stream;
	}

	ch->stream = rt;
	ch->rate = rates;
	BTFMSLIM_INFO("stream enabled: port=%d ch=%d rate=%u rx=%u",
		      ch->port, ch->ch, rates, rxport);
	return 0;

err_unprepare_stream:
	slim_stream_unprepare(rt);
err_free_stream:
	slim_stream_free(rt);
err_disable_ports:
	for (i = 0; i < nchan; i++) {
		if (btfmslim->vendor_port_en)
			btfmslim->vendor_port_en(btfmslim, ch[i].port,
						 rxport, 0);
	}
	return ret;
}

int btfm_slim_disable_ch(struct btfmslim *btfmslim, struct btfmslim_ch *ch,
			 u8 rxport, u8 grp, u8 nchan)
{
	int ret = 0, i;

	if (!btfmslim || !ch)
		return -EINVAL;

	BTFMSLIM_INFO("port:%d ch:%d grp:%u nchan:%u",
		      ch->port, ch->ch, grp, nchan);
	btfm_is_port_opening_delayed = false;

	if (ch->stream) {
		ret = slim_stream_disable(ch->stream);
		if (ret)
			BTFMSLIM_ERR("slim_stream_disable failed ret[%d]", ret);

		slim_stream_unprepare(ch->stream);
		slim_stream_free(ch->stream);
		ch->stream = NULL;
		ch->rate = 0;
	}

	for (i = 0; i < nchan; i++) {
		if (btfmslim->vendor_port_en) {
			int port_ret = btfmslim->vendor_port_en(btfmslim,
								ch[i].port,
								rxport, 0);
			if (port_ret < 0) {
				BTFMSLIM_ERR("vendor_port_en disable ret[%d]",
					     port_ret);
				if (!ret)
					ret = port_ret;
			}
		}
	}

	return ret;
}

static int btfm_slim_get_logical_addr(struct slim_device *slim)
{
	int ret = -ENXIO;
	const unsigned long timeout = jiffies +
		msecs_to_jiffies(SLIM_SLAVE_PRESENT_TIMEOUT);

	if (!slim)
		return -EINVAL;

	do {
		ret = slim_get_logical_addr(slim);
		if (!ret) {
			BTFMSLIM_DBG("Assigned l-addr: 0x%x for %s",
				     slim->laddr, dev_name(&slim->dev));
			break;
		}
		usleep_range(1000, 1100);
	} while (time_before(jiffies, timeout));

	return ret;
}

static void btfm_slim_update_ports_for_chipset(struct btfmslim *btfmslim,
					       int chipset_ver)
{
	struct btfmslim_ch *tx_chs = btfmslim->tx_chs;
	int i;

	if (!tx_chs)
		return;

	if ((chipset_ver >= QCA_CHEROKEE_SOC_ID_0310) &&
	    (chipset_ver <= QCA_CHEROKEE_SOC_ID_0320_UMC)) {
		for (i = 0; (tx_chs->port != BTFM_SLIM_PGD_PORT_LAST) &&
		     (i < BTFM_SLIM_NUM_CODEC_DAIS); i++, tx_chs++) {
			if (tx_chs->port == SLAVE_SB_PGD_PORT_TX1_FM)
				tx_chs->port = CHRKVER3_SB_PGD_PORT_TX1_FM;
			else if (tx_chs->port == SLAVE_SB_PGD_PORT_TX2_FM)
				tx_chs->port = CHRKVER3_SB_PGD_PORT_TX2_FM;
		}
	}
}

int btfm_slim_hw_init(struct btfmslim *btfmslim)
{
	int ret = 0, chipset_ver;
	struct slim_device *slim_pgd;
	struct slim_device *slim_ifd;

	if (!btfmslim || !btfmslim->slim_pgd || !btfmslim->slim_ifd)
		return -EINVAL;

	slim_pgd = btfmslim->slim_pgd;
	slim_ifd = btfmslim->slim_ifd;

	mutex_lock(&btfmslim->io_lock);

	if (btfmslim->enabled) {
		btfmslim->active_streams++;
		mutex_unlock(&btfmslim->io_lock);
		return 0;
	}

	chipset_ver = btpower_get_chipset_version();
	BTFMSLIM_INFO("chipset soc version: 0x%x", chipset_ver);

	if (chipset_ver == QCA_HSP_SOC_ID_0100 ||
	    chipset_ver == QCA_HSP_SOC_ID_0110 ||
	    chipset_ver == QCA_HSP_SOC_ID_0210 ||
	    chipset_ver == QCA_HSP_SOC_ID_1211 ||
	    chipset_ver == QCA_HSP_SOC_ID_0200) {
		slim_pgd->e_addr.prod_code = 0x0221;
		slim_ifd->e_addr.prod_code = 0x0221;
	} else if (chipset_ver == QCA_HASTINGS_SOC_ID_0200) {
		slim_pgd->e_addr.prod_code = 0x0220;
		slim_ifd->e_addr.prod_code = 0x0220;
	}

	btfm_slim_update_ports_for_chipset(btfmslim, chipset_ver);

	/*
	 * Force fresh logical address lookup from ADSP Manager so a BT chip
	 * power cycle never reuses a stale cached logical address.
	 */
	slim_pgd->is_laddr_valid = false;
	slim_ifd->is_laddr_valid = false;

	ret = btfm_slim_get_logical_addr(slim_pgd);
	if (ret) {
		BTFMSLIM_ERR("failed to get PGD logical address: %d", ret);
		goto error;
	}

	ret = btfm_slim_get_logical_addr(slim_ifd);
	if (ret) {
		BTFMSLIM_ERR("failed to get IFD logical address: %d", ret);
		goto error;
	}

	if (btfmslim->vendor_init) {
		ret = btfmslim->vendor_init(btfmslim);
		if (ret)
			goto error;
	}

	btfmslim->enabled = 1;
	btfmslim->active_streams = 1;
error:
	mutex_unlock(&btfmslim->io_lock);
	return ret;
}

int btfm_slim_hw_deinit(struct btfmslim *btfmslim)
{
	if (!btfmslim)
		return -EINVAL;

	mutex_lock(&btfmslim->io_lock);
	if (!btfmslim->enabled) {
		mutex_unlock(&btfmslim->io_lock);
		return 0;
	}

	if (btfmslim->active_streams > 1) {
		btfmslim->active_streams--;
		mutex_unlock(&btfmslim->io_lock);
		return 0;
	}

	btfmslim->active_streams = 0;
	btfmslim->enabled = 0;
	if (btfmslim->slim_pgd)
		btfmslim->slim_pgd->is_laddr_valid = false;
	if (btfmslim->slim_ifd)
		btfmslim->slim_ifd->is_laddr_valid = false;
	mutex_unlock(&btfmslim->io_lock);
	return 0;
}

static int btfm_slim_probe(struct slim_device *slim)
{
	struct btfmslim *btfm_slim;
	struct device_node *ifd_np;
	int ret;

	if (!slim || !slim->ctrl)
		return -EINVAL;

	btfm_slim = kzalloc(sizeof(*btfm_slim), GFP_KERNEL);
	if (!btfm_slim)
		return -ENOMEM;

	btfm_slim->slim_pgd = slim;
	btfm_slim->dev = &slim->dev;
	btfm_slim->rx_chs = SLIM_SLAVE_RXPORT;
	btfm_slim->tx_chs = SLIM_SLAVE_TXPORT;
	btfm_slim->vendor_init = SLIM_SLAVE_INIT;
	btfm_slim->vendor_port_en = SLIM_SLAVE_PORT_EN;

	mutex_init(&btfm_slim->io_lock);
	mutex_init(&btfm_slim->xfer_lock);

	ifd_np = of_parse_phandle(slim->dev.of_node, "slim-ifc-dev", 0);
	if (!ifd_np) {
		BTFMSLIM_ERR("missing slim-ifc-dev phandle in DT");
		ret = -ENODEV;
		goto err_dealloc;
	}

	btfm_slim->slim_ifd = of_slim_get_device(slim->ctrl, ifd_np);
	of_node_put(ifd_np);
	if (!btfm_slim->slim_ifd) {
		BTFMSLIM_ERR("failed to resolve IFD slim_device");
		ret = -EPROBE_DEFER;
		goto err_dealloc;
	}

	slim->dev.platform_data = btfm_slim;
	slim_set_devicedata(slim, btfm_slim);

	ret = btfm_slim_register_codec(&slim->dev);
	if (ret)
		goto err_put_ifd;

	ret = btpower_register_slimdev(&slim->dev);
	if (ret < 0)
		dev_warn(&slim->dev,
			 "btpower_register_slimdev returned %d (continuing)\n",
			 ret);

	BTFMSLIM_INFO("probed QCA SLIMbus codec (%s)", dev_name(&slim->dev));
	return 0;

err_put_ifd:
	slim->dev.platform_data = NULL;
	slim_set_devicedata(slim, NULL);
	put_device(&btfm_slim->slim_ifd->dev);
err_dealloc:
	mutex_destroy(&btfm_slim->io_lock);
	mutex_destroy(&btfm_slim->xfer_lock);
	kfree(btfm_slim);
	return ret;
}

static void btfm_slim_remove(struct slim_device *slim)
{
	struct btfmslim *btfm_slim = slim_get_devicedata(slim);

	if (!btfm_slim)
		return;

	btfm_slim_unregister_codec(&slim->dev);
	if (btfm_slim->slim_ifd) {
		put_device(&btfm_slim->slim_ifd->dev);
		btfm_slim->slim_ifd = NULL;
	}

	mutex_destroy(&btfm_slim->io_lock);
	mutex_destroy(&btfm_slim->xfer_lock);
	slim->dev.platform_data = NULL;
	slim_set_devicedata(slim, NULL);
	kfree(btfm_slim);
}

static const struct slim_device_id btfm_slim_id[] = {
	{ 0x217, 0x220, 1, 0 }, /* QCA6390 (Hastings) PGD */
	{ 0x217, 0x221, 1, 0 }, /* WCN6855 (Hastings Prime) PGD */
	{ }
};
MODULE_DEVICE_TABLE(slim, btfm_slim_id);

static struct slim_driver btfm_slim_driver = {
	.driver = {
		.name = "btfmslim-driver",
	},
	.probe = btfm_slim_probe,
	.remove = btfm_slim_remove,
	.id_table = btfm_slim_id,
};

module_slim_driver(btfm_slim_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Qualcomm BTFM SLIMbus A2DP/SCO codec driver");
