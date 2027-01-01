// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2020 Oplus. All rights reserved.
 * Ported to Linux 6.18 (gpiod + proc_ops) for SM8250 OPLUS devices (SN100T).
 */

#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define NFCC_MAGIC			0xE9
#define NFC_SET_PWR			_IOW(NFCC_MAGIC, 0x01, unsigned int)
#define ESE_SET_PWR			_IOW(NFCC_MAGIC, 0x02, unsigned int)
#define ESE_GET_PWR			_IOR(NFCC_MAGIC, 0x03, unsigned int)
#define SET_RX_BLOCK			_IOW(NFCC_MAGIC, 0x04, unsigned int)
#define SET_EMULATOR_TEST_POINT		_IOW(NFCC_MAGIC, 0x05, unsigned int)
#define NFCC_GET_INFO			_IOW(NFCC_MAGIC, 0x09, unsigned int)
#define NFCC_INITIAL_CORE_RESET_NTF	_IOW(NFCC_MAGIC, 0x10, unsigned int)

#define DEV_COUNT			1
#define DEVICE_NAME			"nq-nci"
#define CLASS_NAME			"nqx"

#define MAX_BUFFER_SIZE			558
#define WAKEUP_SRC_TIMEOUT		2000
#define NCI_HEADER_LEN			3
#define NCI_PAYLOAD_IDX			3
#define MAX_RETRY_COUNT			3
#define NCI_GET_FW_CMD_LEN		8
#define NCI_GET_FW_RSP_LEN		14
#define MAX_IRQ_WAIT_TIME		90
#define COLD_RESET_CMD_LEN		3
#define COLD_RESET_RSP_LEN		4
#define COLD_RESET_CMD_GID		0x2F
#define COLD_RESET_CMD_PAYLOAD_LEN	0x00
#define COLD_RESET_RSP_GID		0x4F
#define COLD_RESET_OID			0x1E

#define NFC_VDDIO_MIN			1650000
#define NFC_VDDIO_MAX			1950000
#define NFC_CURRENT_MAX			157000

struct nqx_devinfo {
	unsigned char chip_type;
	unsigned char rom_version;
	unsigned char fw_major;
	unsigned char fw_minor;
};

union nqx_uinfo {
	unsigned int i;
	struct nqx_devinfo info;
};

enum ese_ioctl_request {
	ESE_POWER_ON = 0,
	ESE_POWER_OFF,
	ESE_COLD_RESET,
	ESE_POWER_STATE,
};

enum nfcc_ioctl_request {
	NFC_POWER_OFF = 0,
	NFC_POWER_ON,
	NFC_FW_DWL_VEN_TOGGLE,
	NFC_ISO_RESET,
	NFC_FW_DWL_HIGH,
	NFC_HARD_RESET,
	NFC_FW_DWL_LOW,
	NFC_ENABLE,
	NFC_DISABLE,
};

enum nfcc_chip_variant {
	NFCC_NQ_210 = 0x48,
	NFCC_NQ_220 = 0x58,
	NFCC_NQ_310 = 0x40,
	NFCC_NQ_330 = 0x51,
	NFCC_SN100_A = 0xa3,
	NFCC_SN100_B = 0xa4,
	NFCC_PN66T = 0x18,
	NFCC_NOT_SUPPORTED = 0xFF,
};

struct nqx_dev {
	wait_queue_head_t read_wq;
	wait_queue_head_t cold_reset_read_wq;
	struct mutex read_mutex;
	struct mutex spi_mutex;
	struct mutex dev_ref_mutex;
	struct i2c_client *client;
	dev_t devno;
	struct class *nqx_class;
	struct device *nqx_device;
	struct cdev c_dev;
	union nqx_uinfo nqx_info;

	struct gpio_desc *irq_gpiod;
	struct gpio_desc *en_gpiod;
	struct gpio_desc *firm_gpiod;
	struct gpio_desc *clkreq_gpiod;
	struct gpio_desc *ese_gpiod;

	bool nfc_ven_enabled;
	bool spi_ven_enabled;
	bool nfc_enabled;
	bool irq_enabled;
	bool irq_wake_up;
	bool cold_reset_rsp_pending;
	bool is_vreg_enabled;
	bool is_ese_session_active;
	bool clk_run;
	u8 cold_reset_status;
	spinlock_t irq_enabled_lock;
	unsigned int count_irq;
	unsigned int dev_ref_count;
	unsigned int core_reset_ntf;

	struct clk *s_clk;
	struct regulator *reg;
	size_t kbuflen;
	u8 *kbuf;
};

static struct gpio_desc *g_disable_ctrl_gpiod;
static struct proc_dir_entry *g_oplus_nfc_dir;

static int oplus_nfc_chipset_show(struct seq_file *s, void *v)
{
	seq_puts(s, "SN100T");
	return 0;
}

static int oplus_nfc_chipset_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_nfc_chipset_show, NULL);
}

static const struct proc_ops oplus_nfc_chipset_fops = {
	.proc_open = oplus_nfc_chipset_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int nqx_irq_line_high(struct nqx_dev *nqx_dev)
{
	bool state = false;

	if (nqx_dev->irq_gpiod)
		return gpiod_get_value_cansleep(nqx_dev->irq_gpiod) > 0;

	if (nqx_dev->client->irq > 0 &&
	    !irq_get_irqchip_state(nqx_dev->client->irq,
				   IRQCHIP_STATE_LINE_LEVEL, &state))
		return state ? 1 : 0;

	return 0;
}

static void nqx_disable_irq(struct nqx_dev *nqx_dev)
{
	unsigned long flags;

	spin_lock_irqsave(&nqx_dev->irq_enabled_lock, flags);
	if (nqx_dev->irq_enabled) {
		disable_irq_nosync(nqx_dev->client->irq);
		nqx_dev->irq_enabled = false;
	}
	spin_unlock_irqrestore(&nqx_dev->irq_enabled_lock, flags);
}

static void nqx_enable_irq(struct nqx_dev *nqx_dev)
{
	unsigned long flags;

	spin_lock_irqsave(&nqx_dev->irq_enabled_lock, flags);
	if (!nqx_dev->irq_enabled) {
		nqx_dev->irq_enabled = true;
		enable_irq(nqx_dev->client->irq);
	}
	spin_unlock_irqrestore(&nqx_dev->irq_enabled_lock, flags);
}

static irqreturn_t nqx_dev_irq_handler(int irq, void *dev_id)
{
	struct nqx_dev *nqx_dev = dev_id;
	unsigned long flags;

	if (device_may_wakeup(&nqx_dev->client->dev))
		pm_wakeup_event(&nqx_dev->client->dev, WAKEUP_SRC_TIMEOUT);

	nqx_disable_irq(nqx_dev);
	spin_lock_irqsave(&nqx_dev->irq_enabled_lock, flags);
	nqx_dev->count_irq++;
	spin_unlock_irqrestore(&nqx_dev->irq_enabled_lock, flags);
	wake_up(&nqx_dev->read_wq);

	return IRQ_HANDLED;
}

static int nqx_clock_select(struct nqx_dev *nqx_dev)
{
	int r = 0;

	if (!nqx_dev->s_clk)
		return 0;

	if (!nqx_dev->clk_run) {
		r = clk_prepare_enable(nqx_dev->s_clk);
		if (!r)
			nqx_dev->clk_run = true;
	}
	return r;
}

static int nqx_clock_deselect(struct nqx_dev *nqx_dev)
{
	if (!nqx_dev->s_clk)
		return 0;

	if (nqx_dev->clk_run) {
		clk_disable_unprepare(nqx_dev->s_clk);
		nqx_dev->clk_run = false;
	}
	return 0;
}

static int nqx_standby_write(struct nqx_dev *nqx_dev,
			     const unsigned char *buf, size_t len)
{
	int ret = -EINVAL;
	int retry_cnt;

	for (retry_cnt = 1; retry_cnt <= MAX_RETRY_COUNT; retry_cnt++) {
		ret = i2c_master_send(nqx_dev->client, buf, len);
		if (ret < 0)
			usleep_range(1000, 1100);
		else if (ret == (int)len)
			break;
	}
	return ret;
}

static int is_data_available_for_read(struct nqx_dev *nqx_dev)
{
	nqx_enable_irq(nqx_dev);
	return wait_event_interruptible_timeout(nqx_dev->read_wq,
						!nqx_dev->irq_enabled,
						msecs_to_jiffies(MAX_IRQ_WAIT_TIME));
}

static int send_cold_reset_cmd(struct nqx_dev *nqx_dev)
{
	int ret;
	char *cmd;

	if (nqx_dev->firm_gpiod && gpiod_get_value_cansleep(nqx_dev->firm_gpiod))
		return -EBUSY;
	if (!gpiod_get_value_cansleep(nqx_dev->en_gpiod))
		return -ENODEV;

	cmd = kzalloc(COLD_RESET_CMD_LEN, GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	cmd[0] = COLD_RESET_CMD_GID;
	cmd[1] = COLD_RESET_OID;
	cmd[2] = COLD_RESET_CMD_PAYLOAD_LEN;
	ret = nqx_standby_write(nqx_dev, cmd, COLD_RESET_CMD_LEN);
	kfree(cmd);
	return ret;
}

static void read_cold_reset_rsp(struct nqx_dev *nqx_dev, bool is_nfc_enabled,
				char *header)
{
	int ret;
	char *rsp = kzalloc(COLD_RESET_RSP_LEN, GFP_KERNEL);

	if (!rsp)
		return;

	if (!is_nfc_enabled) {
		ret = i2c_master_recv(nqx_dev->client, rsp, NCI_HEADER_LEN);
		if (ret != NCI_HEADER_LEN)
			goto out;
	} else {
		memcpy(rsp, header, NCI_HEADER_LEN);
	}

	if ((NCI_HEADER_LEN + rsp[2]) > COLD_RESET_RSP_LEN)
		goto out;

	ret = i2c_master_recv(nqx_dev->client, &rsp[NCI_PAYLOAD_IDX], rsp[2]);
	if (ret == rsp[2])
		nqx_dev->cold_reset_status = rsp[NCI_PAYLOAD_IDX];
out:
	kfree(rsp);
}

static ssize_t nfc_read(struct file *filp, char __user *buf,
			size_t count, loff_t *offset)
{
	struct nqx_dev *nqx_dev = filp->private_data;
	unsigned char *tmp;
	int ret;

	if (!nqx_dev)
		return -ENODEV;

	if (count > nqx_dev->kbuflen)
		count = nqx_dev->kbuflen;

	mutex_lock(&nqx_dev->read_mutex);

	if (!nqx_irq_line_high(nqx_dev)) {
		if (filp->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto err;
		}
		while (1) {
			ret = 0;
			nqx_enable_irq(nqx_dev);
			if (!nqx_irq_line_high(nqx_dev)) {
				ret = wait_event_interruptible(nqx_dev->read_wq,
							       !nqx_dev->irq_enabled);
			}
			if (ret)
				goto err;
			nqx_disable_irq(nqx_dev);

			if (nqx_irq_line_high(nqx_dev))
				break;
			if (!gpiod_get_value_cansleep(nqx_dev->en_gpiod)) {
				ret = -EIO;
				goto err;
			}
		}
	}

	if (!gpiod_get_value_cansleep(nqx_dev->en_gpiod)) {
		ret = -EIO;
		goto err;
	}

	tmp = nqx_dev->kbuf;
	if (!tmp) {
		ret = -ENODEV;
		goto err;
	}
	memset(tmp, 0, count);

	ret = i2c_master_recv(nqx_dev->client, tmp, count);
	if (ret < 0) {
		dev_err(&nqx_dev->client->dev, "%s: i2c_master_recv returned %d\n",
			__func__, ret);
		goto err;
	}
	if (ret > (int)count) {
		ret = -EIO;
		goto err;
	}

	if (nqx_dev->cold_reset_rsp_pending &&
	    tmp[0] == COLD_RESET_RSP_GID &&
	    tmp[1] == COLD_RESET_OID) {
		read_cold_reset_rsp(nqx_dev, true, tmp);
		nqx_dev->cold_reset_rsp_pending = false;
		wake_up_interruptible(&nqx_dev->cold_reset_read_wq);
		mutex_unlock(&nqx_dev->read_mutex);
		return 0;
	}

	if (copy_to_user(buf, tmp, ret)) {
		ret = -EFAULT;
		goto err;
	}
	mutex_unlock(&nqx_dev->read_mutex);
	return ret;

err:
	mutex_unlock(&nqx_dev->read_mutex);
	return ret;
}

static ssize_t nfc_write(struct file *filp, const char __user *buf,
			 size_t count, loff_t *offset)
{
	struct nqx_dev *nqx_dev = filp->private_data;
	char *tmp;
	int ret = 0;
	int retrycount;

	if (!nqx_dev)
		return -ENODEV;
	if (count > nqx_dev->kbuflen)
		return -ENOMEM;

	tmp = memdup_user(buf, count);
	if (IS_ERR(tmp))
		return PTR_ERR(tmp);

	/*
	 * Wait briefly if NFCC IRQ is asserted to avoid colliding with a
	 * concurrent incoming NCI packet on the I2C bus.
	 */
	for (retrycount = 0; retrycount < 5; retrycount++) {
		if (!nqx_irq_line_high(nqx_dev))
			break;
		usleep_range(3000, 3100);
	}

	for (retrycount = 0; retrycount < MAX_RETRY_COUNT; retrycount++) {
		ret = i2c_master_send(nqx_dev->client, tmp, count);
		if (ret == (int)count)
			break;
		if (ret < 0)
			usleep_range(3000, 3100);
		else
			break;
	}

	if (ret != (int)count) {
		dev_err(&nqx_dev->client->dev, "%s: failed to write %d\n",
			__func__, ret);
		ret = -EIO;
		goto out_free;
	}
	usleep_range(1000, 1100);

out_free:
	kfree(tmp);
	return ret;
}

static int sn100_ese_pwr(struct nqx_dev *nqx_dev, unsigned long arg)
{
	int r = -1;

	mutex_lock(&nqx_dev->spi_mutex);

	if (arg == ESE_POWER_ON) {
		nqx_dev->nfc_ven_enabled = !!gpiod_get_value_cansleep(nqx_dev->en_gpiod);
		nqx_dev->spi_ven_enabled = true;
		if (!nqx_dev->nfc_ven_enabled) {
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
			usleep_range(1000, 1100);
		}
		nqx_dev->is_ese_session_active = true;
		r = 0;
	} else if (arg == ESE_POWER_OFF) {
		nqx_dev->spi_ven_enabled = false;
		if (!nqx_dev->nfc_ven_enabled) {
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
			usleep_range(1000, 1100);
		}
		nqx_dev->is_ese_session_active = false;
		r = 0;
	} else if (arg == ESE_COLD_RESET) {
		nqx_dev->cold_reset_status = EIO;
		r = send_cold_reset_cmd(nqx_dev);
		if (r <= 0) {
			r = nqx_dev->cold_reset_status;
			goto out;
		}
		nqx_dev->cold_reset_rsp_pending = true;
		if (nqx_dev->nfc_enabled) {
			wait_event_interruptible(nqx_dev->cold_reset_read_wq,
						 !nqx_dev->cold_reset_rsp_pending);
		} else {
			r = is_data_available_for_read(nqx_dev);
			if (r <= 0) {
				nqx_disable_irq(nqx_dev);
				nqx_dev->cold_reset_rsp_pending = false;
				r = nqx_dev->cold_reset_status;
				goto out;
			}
			read_cold_reset_rsp(nqx_dev, false, NULL);
			nqx_dev->cold_reset_rsp_pending = false;
		}
		r = nqx_dev->cold_reset_status;
	} else if (arg == ESE_POWER_STATE) {
		r = gpiod_get_value_cansleep(nqx_dev->en_gpiod);
		nqx_dev->spi_ven_enabled = !!r;
	}

out:
	mutex_unlock(&nqx_dev->spi_mutex);
	return r;
}

static int nfc_open(struct inode *inode, struct file *filp)
{
	struct nqx_dev *nqx_dev = container_of(inode->i_cdev,
					       struct nqx_dev, c_dev);

	filp->private_data = nqx_dev;
	nqx_dev->count_irq = 0;

	mutex_lock(&nqx_dev->dev_ref_mutex);
	if (nqx_dev->dev_ref_count == 0) {
		nqx_enable_irq(nqx_dev);
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 0);
			usleep_range(20000, 20100);
		}
	}
	nqx_dev->dev_ref_count++;
	mutex_unlock(&nqx_dev->dev_ref_mutex);
	return 0;
}

static int nfc_close(struct inode *inode, struct file *filp)
{
	struct nqx_dev *nqx_dev = container_of(inode->i_cdev,
					       struct nqx_dev, c_dev);

	mutex_lock(&nqx_dev->dev_ref_mutex);
	if (nqx_dev->dev_ref_count == 1) {
		nqx_disable_irq(nqx_dev);
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 0);
			usleep_range(20000, 20100);
		}
	}
	if (nqx_dev->dev_ref_count > 0)
		nqx_dev->dev_ref_count--;
	mutex_unlock(&nqx_dev->dev_ref_mutex);
	filp->private_data = NULL;
	return 0;
}

static int nfc_ioctl_power_states(struct file *filp, unsigned long arg)
{
	int r = 0;
	struct nqx_dev *nqx_dev = filp->private_data;

	mutex_lock(&nqx_dev->spi_mutex);

	if (arg == NFC_POWER_OFF) {
		nqx_disable_irq(nqx_dev);
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 0);
			usleep_range(20000, 20100);
		}
		if (!nqx_dev->spi_ven_enabled) {
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
			usleep_range(20000, 20100);
		}
		nqx_clock_deselect(nqx_dev);
		nqx_dev->nfc_ven_enabled = false;
	} else if (arg == NFC_POWER_ON) {
		nqx_enable_irq(nqx_dev);
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 0);
			usleep_range(20000, 20100);
		}
		if (!gpiod_get_value_cansleep(nqx_dev->en_gpiod) &&
		    !nqx_dev->spi_ven_enabled) {
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
			usleep_range(20000, 20100);
		}
		nqx_clock_select(nqx_dev);
		nqx_dev->nfc_ven_enabled = true;
	} else if (arg == NFC_FW_DWL_VEN_TOGGLE) {
		if (nqx_dev->spi_ven_enabled) {
			r = -EBUSY;
			goto out;
		}
		gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
		usleep_range(20000, 20100);
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 1);
			usleep_range(20000, 20100);
		}
		gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
		usleep_range(20000, 20100);
		gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
		usleep_range(20000, 20100);
	} else if (arg == NFC_FW_DWL_HIGH) {
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 1);
			usleep_range(20000, 20100);
		}
	} else if (arg == NFC_HARD_RESET) {
		if (!nqx_dev->spi_ven_enabled) {
			msleep(20);
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
			msleep(20);
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
			msleep(20);
		}
	} else if (arg == NFC_FW_DWL_LOW) {
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 0);
			usleep_range(20000, 20100);
		}
	} else if (arg == NFC_ENABLE) {
		if (!gpiod_get_value_cansleep(nqx_dev->en_gpiod)) {
			gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
			usleep_range(20000, 20100);
		}
		nqx_clock_select(nqx_dev);
		nqx_dev->nfc_ven_enabled = true;
		nqx_dev->nfc_enabled = true;
	} else if (arg == NFC_DISABLE) {
		nqx_clock_deselect(nqx_dev);
		nqx_dev->nfc_enabled = false;
	} else {
		r = -ENOIOCTLCMD;
	}

out:
	mutex_unlock(&nqx_dev->spi_mutex);
	return r;
}

static long nfc_ioctl(struct file *pfile, unsigned int cmd, unsigned long arg)
{
	struct nqx_dev *nqx_dev = pfile->private_data;

	if (!nqx_dev)
		return -ENODEV;

	switch (cmd) {
	case NFC_SET_PWR:
		return nfc_ioctl_power_states(pfile, arg);
	case ESE_SET_PWR:
		return sn100_ese_pwr(nqx_dev, arg);
	case ESE_GET_PWR:
		return sn100_ese_pwr(nqx_dev, ESE_POWER_STATE);
	case SET_RX_BLOCK:
	case SET_EMULATOR_TEST_POINT:
		return 0;
	case NFCC_INITIAL_CORE_RESET_NTF:
		return nqx_dev->core_reset_ntf;
	case NFCC_GET_INFO:
		return nqx_dev->nqx_info.i;
	default:
		return -ENOIOCTLCMD;
	}
}

#ifdef CONFIG_COMPAT
static long nfc_compat_ioctl(struct file *pfile, unsigned int cmd,
			     unsigned long arg)
{
	return nfc_ioctl(pfile, cmd, (unsigned long)(compat_u64)arg);
}
#endif

static const struct file_operations nfc_dev_fops = {
	.owner = THIS_MODULE,
	.read = nfc_read,
	.write = nfc_write,
	.open = nfc_open,
	.release = nfc_close,
	.unlocked_ioctl = nfc_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = nfc_compat_ioctl,
#endif
};

static int nfcc_hw_check(struct i2c_client *client, struct nqx_dev *nqx_dev)
{
	static const u8 get_fw_cmd[NCI_GET_FW_CMD_LEN] = {
		0x00, 0x04, 0xF1, 0x00, 0x00, 0x00, 0x6E, 0xEF
	};
	u8 *cmd;
	u8 *rsp;
	int ret = -ENXIO;
	int retry;

	cmd = kmemdup(get_fw_cmd, NCI_GET_FW_CMD_LEN, GFP_KERNEL);
	rsp = kzalloc(NCI_GET_FW_RSP_LEN, GFP_KERNEL);
	if (!cmd || !rsp) {
		kfree(cmd);
		kfree(rsp);
		return -ENOMEM;
	}

	nqx_clock_select(nqx_dev);

	for (retry = 0; retry < MAX_RETRY_COUNT; retry++) {
		if (nqx_dev->firm_gpiod) {
			gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 1);
			usleep_range(20000, 20100);
		}
		gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
		usleep_range(20000, 20100);
		gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
		usleep_range(20000, 20100);

		ret = i2c_master_send(client, cmd, NCI_GET_FW_CMD_LEN);
		if (ret < 0) {
			dev_warn(&client->dev, "nq-nci hw_check send retry=%d err=%d\n",
				 retry, ret);
			continue;
		}
		msleep(50);
		ret = i2c_master_recv(client, rsp, NCI_GET_FW_RSP_LEN);
		if (ret >= 0) {
			dev_info(&client->dev, "SN100T FW: %02x.%02x.%02x\n",
				 rsp[4], rsp[7], rsp[6]);
			nqx_dev->nqx_info.info.rom_version = rsp[4];
			nqx_dev->nqx_info.info.fw_major = rsp[7];
			nqx_dev->nqx_info.info.fw_minor = rsp[6];
			ret = 0;
			break;
		}
		dev_warn(&client->dev, "nq-nci hw_check recv retry=%d err=%d\n",
			 retry, ret);
	}

	if (nqx_dev->firm_gpiod) {
		gpiod_set_value_cansleep(nqx_dev->firm_gpiod, 0);
		usleep_range(20000, 20100);
	}
	nqx_clock_deselect(nqx_dev);
	kfree(rsp);
	kfree(cmd);
	return ret;
}

static int nfcc_reboot(struct notifier_block *notifier, unsigned long val,
		       void *v)
{
	if (g_disable_ctrl_gpiod)
		gpiod_set_value_cansleep(g_disable_ctrl_gpiod, 1);
	return NOTIFY_OK;
}

static struct notifier_block nfcc_notifier = {
	.notifier_call = nfcc_reboot,
};

static int nqx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct nqx_dev *nqx_dev;
	int r;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	nqx_dev = devm_kzalloc(dev, sizeof(*nqx_dev), GFP_KERNEL);
	if (!nqx_dev)
		return -ENOMEM;

	nqx_dev->client = client;
	nqx_dev->kbuflen = MAX_BUFFER_SIZE;
	nqx_dev->kbuf = devm_kzalloc(dev, MAX_BUFFER_SIZE, GFP_KERNEL);
	if (!nqx_dev->kbuf)
		return -ENOMEM;

	nqx_dev->en_gpiod = devm_gpiod_get(dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(nqx_dev->en_gpiod))
		return dev_err_probe(dev, PTR_ERR(nqx_dev->en_gpiod),
				     "failed to get enable gpio\n");
	g_disable_ctrl_gpiod = nqx_dev->en_gpiod;

	nqx_dev->firm_gpiod = devm_gpiod_get_optional(dev, "firmware", GPIOD_OUT_LOW);
	if (IS_ERR(nqx_dev->firm_gpiod))
		return dev_err_probe(dev, PTR_ERR(nqx_dev->firm_gpiod),
				     "failed to get firmware gpio\n");

	nqx_dev->clkreq_gpiod = devm_gpiod_get_optional(dev, "clock-request", GPIOD_IN);
	if (IS_ERR(nqx_dev->clkreq_gpiod))
		return dev_err_probe(dev, PTR_ERR(nqx_dev->clkreq_gpiod),
				     "failed to get clock-request gpio\n");

	nqx_dev->irq_gpiod = devm_gpiod_get_optional(dev, "irq", GPIOD_IN);
	if (IS_ERR(nqx_dev->irq_gpiod)) {
		dev_warn(dev, "irq gpio unavailable (%ld), falling back to irqchip state\n",
			 PTR_ERR(nqx_dev->irq_gpiod));
		nqx_dev->irq_gpiod = NULL;
	}

	if (client->irq <= 0 && nqx_dev->irq_gpiod)
		client->irq = gpiod_to_irq(nqx_dev->irq_gpiod);
	if (client->irq <= 0)
		return dev_err_probe(dev, -EINVAL, "no NFC IRQ configured\n");

	nqx_dev->s_clk = devm_clk_get_optional(dev, "ref");
	if (IS_ERR(nqx_dev->s_clk))
		return dev_err_probe(dev, PTR_ERR(nqx_dev->s_clk),
				     "failed to get ref clk\n");
	if (!nqx_dev->s_clk) {
		nqx_dev->s_clk = devm_clk_get_optional(dev, "ref_clk");
		if (IS_ERR(nqx_dev->s_clk))
			nqx_dev->s_clk = NULL;
	}

	init_waitqueue_head(&nqx_dev->read_wq);
	init_waitqueue_head(&nqx_dev->cold_reset_read_wq);
	mutex_init(&nqx_dev->read_mutex);
	mutex_init(&nqx_dev->spi_mutex);
	mutex_init(&nqx_dev->dev_ref_mutex);
	spin_lock_init(&nqx_dev->irq_enabled_lock);

	r = alloc_chrdev_region(&nqx_dev->devno, 0, DEV_COUNT, DEVICE_NAME);
	if (r < 0)
		return r;

	nqx_dev->nqx_class = class_create(CLASS_NAME);
	if (IS_ERR(nqx_dev->nqx_class)) {
		r = PTR_ERR(nqx_dev->nqx_class);
		goto err_class;
	}

	cdev_init(&nqx_dev->c_dev, &nfc_dev_fops);
	r = cdev_add(&nqx_dev->c_dev, nqx_dev->devno, DEV_COUNT);
	if (r < 0)
		goto err_cdev;

	nqx_dev->nqx_device = device_create(nqx_dev->nqx_class, NULL,
					    nqx_dev->devno, nqx_dev, DEVICE_NAME);
	if (IS_ERR(nqx_dev->nqx_device)) {
		r = PTR_ERR(nqx_dev->nqx_device);
		goto err_device;
	}

	nqx_dev->irq_enabled = true;
	r = devm_request_irq(dev, client->irq, nqx_dev_irq_handler,
			     IRQF_TRIGGER_HIGH, client->name, nqx_dev);
	if (r)
		goto err_irq;
	nqx_disable_irq(nqx_dev);

	r = nfcc_hw_check(client, nqx_dev);
	if (r)
		dev_warn(dev, "nfcc_hw_check returned %d (keeping /dev/nq-nci active)\n", r);

	/*
	 * SN100T keeps VEN asserted after probe (1 -> 0 -> 1 reset pulse) so
	 * eSE remains powered and NXP HAL's NFC_ENABLE (which does not toggle
	 * VEN) communicates with an active controller.
	 */
	gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
	usleep_range(20000, 20100);
	gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
	usleep_range(20000, 20100);
	gpiod_set_value_cansleep(nqx_dev->en_gpiod, 1);
	usleep_range(20000, 20100);
	nqx_dev->nfc_ven_enabled = true;

	nqx_dev->nqx_info.info.chip_type = NFCC_SN100_B;

	if (!g_oplus_nfc_dir) {
		g_oplus_nfc_dir = proc_mkdir("oplus_nfc", NULL);
		if (g_oplus_nfc_dir)
			proc_create("chipset", 0444, g_oplus_nfc_dir,
				    &oplus_nfc_chipset_fops);
	}

	register_reboot_notifier(&nfcc_notifier);
	device_init_wakeup(dev, true);
	i2c_set_clientdata(client, nqx_dev);

	dev_info(dev, "nq-nci: SN100T probed successfully (/dev/%s, irq=%d)\n",
		 DEVICE_NAME, client->irq);
	return 0;

err_irq:
	device_destroy(nqx_dev->nqx_class, nqx_dev->devno);
err_device:
	cdev_del(&nqx_dev->c_dev);
err_cdev:
	class_destroy(nqx_dev->nqx_class);
err_class:
	unregister_chrdev_region(nqx_dev->devno, DEV_COUNT);
	return r;
}

static void nqx_remove(struct i2c_client *client)
{
	struct nqx_dev *nqx_dev = i2c_get_clientdata(client);

	if (!nqx_dev)
		return;

	gpiod_set_value_cansleep(nqx_dev->en_gpiod, 0);
	nqx_clock_deselect(nqx_dev);
	unregister_reboot_notifier(&nfcc_notifier);
	device_destroy(nqx_dev->nqx_class, nqx_dev->devno);
	cdev_del(&nqx_dev->c_dev);
	class_destroy(nqx_dev->nqx_class);
	unregister_chrdev_region(nqx_dev->devno, DEV_COUNT);
	if (g_oplus_nfc_dir) {
		remove_proc_subtree("oplus_nfc", NULL);
		g_oplus_nfc_dir = NULL;
	}
}

static int nqx_suspend(struct device *device)
{
	struct i2c_client *client = to_i2c_client(device);
	struct nqx_dev *nqx_dev = i2c_get_clientdata(client);

	if (device_may_wakeup(&client->dev) && nqx_dev->irq_enabled) {
		if (!enable_irq_wake(client->irq))
			nqx_dev->irq_wake_up = true;
	}
	return 0;
}

static int nqx_resume(struct device *device)
{
	struct i2c_client *client = to_i2c_client(device);
	struct nqx_dev *nqx_dev = i2c_get_clientdata(client);

	if (device_may_wakeup(&client->dev) && nqx_dev->irq_wake_up) {
		if (!disable_irq_wake(client->irq))
			nqx_dev->irq_wake_up = false;
	}
	return 0;
}

static const struct dev_pm_ops nfc_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(nqx_suspend, nqx_resume)
};

static const struct of_device_id msm_match_table[] = {
	{ .compatible = "nxp,sn100t" },
	{ .compatible = "qcom,nq-nci" },
	{}
};
MODULE_DEVICE_TABLE(of, msm_match_table);

static const struct i2c_device_id nqx_id[] = {
	{ "nqx-i2c", 0 },
	{ "sn100t", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, nqx_id);

static struct i2c_driver nqx_driver = {
	.id_table = nqx_id,
	.probe = nqx_probe,
	.remove = nqx_remove,
	.driver = {
		.name = "nq-nci",
		.of_match_table = msm_match_table,
		.pm = &nfc_pm_ops,
	},
};

module_i2c_driver(nqx_driver);

MODULE_DESCRIPTION("NXP SN100T / QCOM nq-nci NFC driver for SM8250 Linux 6.18");
MODULE_LICENSE("GPL");
