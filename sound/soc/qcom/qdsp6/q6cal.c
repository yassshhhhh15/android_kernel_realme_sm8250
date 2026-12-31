// SPDX-License-Identifier: GPL-2.0-only
/*
 * Audio calibration of the vendor HAL
 *
 * The HAL reads the calibration from its database and hands it over through
 * /dev/msm_audio_cal, in dma-buf memory. Keep a copy of the parts that the AFE
 * driver uses. The interface is that of the 4.19 vendor kernel.
 */

#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/export.h>
#include <linux/ioctl.h>
#include <linux/iosys-map.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include "q6cal.h"

#define Q6CAL_IOC_MAGIC		'a'
#define Q6CAL_IOC_DEALLOCATE	201
#define Q6CAL_IOC_SET		203

#define Q6CAL_MAX_SIZE		SZ_256K
#define Q6CAL_NUM_INFO		4

/* The same for all types and commands, info depends on the type */
struct q6cal_msg {
	s32 data_size;
	s32 version;
	s32 cal_type;
	s32 cal_type_size;
	s32 type_version;
	s32 buffer_number;
	s32 cal_size;
	s32 mem_handle;
	s32 info[Q6CAL_NUM_INFO];
};

struct q6cal_block {
	struct list_head list;
	int type;
	int buffer;
	unsigned int generation;
	s32 info[Q6CAL_NUM_INFO];
	void *data;
	size_t size;
};

static LIST_HEAD(q6cal_blocks);
static DEFINE_MUTEX(q6cal_lock);
static unsigned int q6cal_generation;

static bool q6cal_type_used(int type)
{
	switch (type) {
	case Q6CAL_AFE_COMMON_RX:
	case Q6CAL_AFE_COMMON_TX:
	case Q6CAL_AFE_TOPOLOGY:
	case Q6CAL_AFE_CUST_TOPOLOGY:
	case Q6CAL_CORE_CUST_TOPOLOGY:
		return true;
	default:
		return false;
	}
}

static struct q6cal_block *q6cal_find(int type, int buffer)
{
	struct q6cal_block *block;

	list_for_each_entry(block, &q6cal_blocks, list)
		if (block->type == type && block->buffer == buffer)
			return block;

	return NULL;
}

static void *q6cal_copy_dmabuf(int fd, size_t size)
{
	struct dma_buf *dmabuf;
	struct iosys_map map;
	void *data;
	int ret;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return dmabuf;

	if (size > dmabuf->size) {
		data = ERR_PTR(-EINVAL);
		goto put;
	}

	ret = dma_buf_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
	if (ret) {
		data = ERR_PTR(ret);
		goto put;
	}

	ret = dma_buf_vmap_unlocked(dmabuf, &map);
	if (ret) {
		data = ERR_PTR(ret);
		goto end;
	}

	data = kvmalloc(size, GFP_KERNEL);
	if (data)
		iosys_map_memcpy_from(data, &map, 0, size);
	else
		data = ERR_PTR(-ENOMEM);

	dma_buf_vunmap_unlocked(dmabuf, &map);
end:
	dma_buf_end_cpu_access(dmabuf, DMA_FROM_DEVICE);
put:
	dma_buf_put(dmabuf);
	return data;
}

static int q6cal_set(const struct q6cal_msg *msg)
{
	struct q6cal_block *block;
	void *data = NULL;

	if (msg->cal_size < 0 || msg->cal_size > Q6CAL_MAX_SIZE)
		return -EINVAL;

	if (msg->cal_size && msg->mem_handle > 0) {
		data = q6cal_copy_dmabuf(msg->mem_handle, msg->cal_size);
		if (IS_ERR(data))
			return PTR_ERR(data);
	}

	mutex_lock(&q6cal_lock);
	block = q6cal_find(msg->cal_type, msg->buffer_number);
	if (!block) {
		block = kzalloc(sizeof(*block), GFP_KERNEL);
		if (!block) {
			mutex_unlock(&q6cal_lock);
			kvfree(data);
			return -ENOMEM;
		}
		block->type = msg->cal_type;
		block->buffer = msg->buffer_number;
		list_add_tail(&block->list, &q6cal_blocks);
	}
	kvfree(block->data);
	block->data = data;
	block->size = data ? msg->cal_size : 0;
	block->generation = ++q6cal_generation;
	memcpy(block->info, msg->info, sizeof(block->info));
	mutex_unlock(&q6cal_lock);

	pr_debug("q6cal: type %d buffer %d size %d info %#x %#x %#x %#x\n",
		 msg->cal_type, msg->buffer_number, msg->cal_size,
		 msg->info[0], msg->info[1], msg->info[2], msg->info[3]);
	return 0;
}

static void q6cal_drop(const struct q6cal_msg *msg)
{
	struct q6cal_block *block;

	mutex_lock(&q6cal_lock);
	block = q6cal_find(msg->cal_type, msg->buffer_number);
	if (block) {
		list_del(&block->list);
		kvfree(block->data);
		kfree(block);
	}
	mutex_unlock(&q6cal_lock);
}

/**
 * q6cal_ioctl() - Handle a command of the vendor HAL
 *
 * @cmd: ioctl of /dev/msm_audio_cal
 * @arg: user pointer to the message
 *
 * Return: Zero for all that is not used here, the HAL expects that.
 */
long q6cal_ioctl(unsigned int cmd, unsigned long arg)
{
	struct q6cal_msg msg = {};
	s32 size;

	if (_IOC_TYPE(cmd) != Q6CAL_IOC_MAGIC)
		return -ENOTTY;
	if (_IOC_NR(cmd) != Q6CAL_IOC_SET && _IOC_NR(cmd) != Q6CAL_IOC_DEALLOCATE)
		return 0;

	if (get_user(size, (s32 __user *)arg))
		return -EFAULT;
	if (size < (s32)offsetof(struct q6cal_msg, info))
		return -EINVAL;
	if (copy_from_user(&msg, (void __user *)arg, min_t(size_t, size, sizeof(msg))))
		return -EFAULT;
	if (!q6cal_type_used(msg.cal_type))
		return 0;

	if (_IOC_NR(cmd) == Q6CAL_IOC_SET)
		return q6cal_set(&msg);

	q6cal_drop(&msg);
	return 0;
}
EXPORT_SYMBOL_GPL(q6cal_ioctl);

/**
 * q6cal_get_afe_topology() - Get the topology of the active device
 *
 * @path: Q6CAL_PATH_RX or Q6CAL_PATH_TX
 * @top: topology and the ID of its device in the database
 *
 * Return: Zero, or -ENOENT if the HAL has set none.
 */
int q6cal_get_afe_topology(int path, struct q6cal_topology *top)
{
	struct q6cal_block *block, *last = NULL;

	mutex_lock(&q6cal_lock);
	/* info: topology, device, path, sample rate */
	list_for_each_entry(block, &q6cal_blocks, list)
		if (block->type == Q6CAL_AFE_TOPOLOGY && block->info[2] == path &&
		    (!last || block->generation > last->generation))
			last = block;
	if (last) {
		top->topology = last->info[0];
		top->acdb_id = last->info[1];
	}
	mutex_unlock(&q6cal_lock);

	return last ? 0 : -ENOENT;
}
EXPORT_SYMBOL_GPL(q6cal_get_afe_topology);

/**
 * q6cal_get_afe_common() - Get the module parameters of a device
 *
 * @path: Q6CAL_PATH_RX or Q6CAL_PATH_TX
 * @acdb_id: ID of the device in the database
 * @size: size of the parameters
 *
 * Return: A copy to be freed with kvfree(), or NULL.
 */
void *q6cal_get_afe_common(int path, int acdb_id, size_t *size)
{
	int type = path == Q6CAL_PATH_TX ? Q6CAL_AFE_COMMON_TX : Q6CAL_AFE_COMMON_RX;
	struct q6cal_block *block;
	void *data = NULL;

	mutex_lock(&q6cal_lock);
	/* info: device, path, sample rate */
	list_for_each_entry(block, &q6cal_blocks, list) {
		if (block->type != type || block->info[0] != acdb_id || !block->data)
			continue;
		data = kvmemdup(block->data, block->size, GFP_KERNEL);
		*size = block->size;
		break;
	}
	mutex_unlock(&q6cal_lock);

	return data;
}
EXPORT_SYMBOL_GPL(q6cal_get_afe_common);

/**
 * q6cal_get_cust_topologies() - Get the definitions of the vendor topologies
 *
 * @type: Q6CAL_AFE_CUST_TOPOLOGY or Q6CAL_CORE_CUST_TOPOLOGY
 * @size: size of the definitions
 * @generation: changes when the HAL sets them again
 *
 * Return: A copy to be freed with kvfree(), or NULL.
 */
void *q6cal_get_cust_topologies(int type, size_t *size, unsigned int *generation)
{
	struct q6cal_block *block;
	void *data = NULL;

	mutex_lock(&q6cal_lock);
	list_for_each_entry(block, &q6cal_blocks, list) {
		if (block->type != type || !block->data)
			continue;
		data = kvmemdup(block->data, block->size, GFP_KERNEL);
		*size = block->size;
		*generation = block->generation;
		break;
	}
	mutex_unlock(&q6cal_lock);

	return data;
}
EXPORT_SYMBOL_GPL(q6cal_get_cust_topologies);

MODULE_DESCRIPTION("Q6 audio calibration of the vendor HAL");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
