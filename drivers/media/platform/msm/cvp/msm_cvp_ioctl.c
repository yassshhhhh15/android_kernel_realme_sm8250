// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 */

#include <linux/of.h>
#include "cvp_private.h"
#include "cvp_hfi_api.h"
#include "msm_cvp_internal.h"

#define CVP_LEGACY_DATA_OFFSET 12

static bool cvp_uses_legacy_uapi(struct msm_cvp_inst *inst)
{
	return inst && inst->core && inst->core->resources.pdev &&
		of_device_is_compatible(inst->core->resources.pdev->dev.of_node,
					"qcom,kona-cvp");
}

static void __user *cvp_user_data_ptr(unsigned long arg, bool legacy)
{
	size_t off = legacy ? CVP_LEGACY_DATA_OFFSET :
			      offsetof(struct cvp_kmd_arg, data);

	return (void __user *)(arg + off);
}

static int _get_pkt_hdr_from_user(void __user *udata,
		struct cvp_hal_session_cmd_pkt *pkt_hdr)
{
	struct cvp_kmd_hfi_packet __user *u = udata;
	struct cvp_hfi_msg_session_hdr *hdr;

	hdr = (struct cvp_hfi_msg_session_hdr *)pkt_hdr;

	if (get_user(pkt_hdr->size, &u->pkt_data[0]))
		return -EFAULT;

	if (get_user(pkt_hdr->packet_type, &u->pkt_data[1]))
		return -EFAULT;

	if (get_pkt_index(pkt_hdr) < 0) {
		dprintk(CVP_ERR, "user mode provides incorrect hfi\n");
		goto set_default_pkt_hdr;
	}

	if (pkt_hdr->size > MAX_HFI_PKT_SIZE*sizeof(unsigned int)) {
		dprintk(CVP_ERR, "user HFI packet too large %x\n",
				pkt_hdr->size);
		return -EINVAL;
	}

	return 0;

set_default_pkt_hdr:
	pkt_hdr->size = get_msg_size(hdr);
	return 0;
}

static int _get_fence_pkt_hdr_from_user(void __user *udata,
		struct cvp_hal_session_cmd_pkt *pkt_hdr)
{
	u32 __user *u = udata;

	if (get_user(pkt_hdr->size, &u[0]))
		return -EFAULT;

	if (get_user(pkt_hdr->packet_type, &u[1]))
		return -EFAULT;

	if (pkt_hdr->size > (MAX_HFI_PKT_SIZE*sizeof(unsigned int)))
		return -EINVAL;

	return 0;
}

/* Size is in unit of u32 */
static int _copy_pkt_from_user(struct cvp_kmd_arg *kp,
		void __user *udata,
		unsigned int size)
{
	struct cvp_kmd_hfi_packet *k;
	struct cvp_kmd_hfi_packet __user *u = udata;
	int i;

	k = &kp->data.hfi_pkt;
	for (i = 0; i < size; i++)
		if (get_user(k->pkt_data[i], &u->pkt_data[i]))
			return -EFAULT;

	return 0;
}

static int _copy_synx_data_from_user(
	struct cvp_kmd_hfi_synx_packet *k,
	struct cvp_kmd_hfi_synx_packet __user *u)
{
	int i;

	for (i = 0; i < MAX_FENCE_DATA_SIZE; i++) {
		if (get_user(k->fence_data[i], &u->fence_data[i]))
			return -EFAULT;
	}

	return 0;
}

/* Size is in unit of u32 */
static int _copy_fence_data_from_user_deprecate(
	struct cvp_kmd_hfi_fence_packet *k,
	struct cvp_kmd_hfi_fence_packet __user *u)
{
	int i;

	for (i = 0; i < MAX_HFI_FENCE_SIZE; i++) {
		if (get_user(k->fence_data[i], &u->fence_data[i]))
			return -EFAULT;
	}

	if (get_user(k->frame_id, &u->frame_id)) {
		dprintk(CVP_ERR, "Failed to get frame id from fence pkt\n");
		return -EFAULT;
	}

	return 0;
}

static int _copy_fence_pkt_from_user(struct cvp_kmd_arg *kp,
		void __user *udata, bool legacy)
{
	struct cvp_kmd_hfi_synx_packet *k;
	struct cvp_kmd_hfi_synx_packet __user *u;
	struct cvp_kmd_hfi_fence_packet __user *u1;
	int i;

	if (legacy) {
		struct cvp_kmd_hfi_fence_packet *kf = &kp->data.hfi_fence_pkt;
		u32 __user *uw = udata;

		for (i = 0; i < MAX_HFI_FENCE_OFFSET; i++)
			if (get_user(kf->pkt_data[i], &uw[i]))
				return -EFAULT;
		for (i = 0; i < MAX_HFI_FENCE_SIZE; i++)
			if (get_user(kf->fence_data[i],
				     &uw[MAX_HFI_FENCE_OFFSET + i]))
				return -EFAULT;
		kf->frame_id = 0;
		return 0;
	}

	k = &kp->data.hfi_synx_pkt;
	u = udata;
	u1 = udata;

	for (i = 0; i < MAX_HFI_PKT_SIZE; i++)
		if (get_user(k->pkt_data[i], &u->pkt_data[i]))
			return -EFAULT;

	if (get_user(k->fence_data[0], &u->fence_data[0]))
		return -EFAULT;

	if (k->fence_data[0] == 0xFEEDFACE)
		return _copy_synx_data_from_user(k, u);
	else
		return _copy_fence_data_from_user_deprecate(
				(struct cvp_kmd_hfi_fence_packet *)k, u1);
}

static int _copy_frameid_from_user(struct cvp_kmd_arg *kp,
		void __user *udata, bool legacy)
{
	if (legacy) {
		if (copy_from_user(&kp->data.frame_id, udata,
				   sizeof(kp->data.frame_id))) {
			dprintk(CVP_ERR, "Failed to get frame id from user\n");
			return -EFAULT;
		}
		return 0;
	}

	if (get_user(kp->data.frame_id, (__u64 __user *)udata)) {
		dprintk(CVP_ERR, "Failed to get frame id from user\n");
		return -EFAULT;
	}

	return 0;
}

static int _copy_sysprop_from_user(struct cvp_kmd_arg *kp,
		void __user *udata)
{
	struct cvp_kmd_sys_properties *k;
	struct cvp_kmd_sys_properties __user *u = udata;

	k = &kp->data.sys_properties;

	if (get_user(k->prop_num, &u->prop_num))
		return -EFAULT;

	if (k->prop_num < 1 || k->prop_num > 32) {
		dprintk(CVP_ERR, "Num of prop out of range %d\n", k->prop_num);
		return -EFAULT;
	}

	return _copy_pkt_from_user(kp, udata,
		1 + k->prop_num * (sizeof(struct cvp_kmd_sys_property) >> 2));
}

static int _copy_pkt_to_user(struct cvp_kmd_arg *kp,
		void __user *udata,
		unsigned int size)
{
	struct cvp_kmd_hfi_packet *k;
	struct cvp_kmd_hfi_packet __user *u = udata;
	int i;

	k = &kp->data.hfi_pkt;
	for (i = 0; i < size; i++)
		if (put_user(k->pkt_data[i], &u->pkt_data[i]))
			return -EFAULT;

	return 0;
}

static int _copy_fence_pkt_to_user(struct cvp_kmd_arg *kp,
		void __user *udata)
{
	struct cvp_kmd_hfi_synx_packet *k;
	u32 __user *u = udata;
	int i;

	k = &kp->data.hfi_synx_pkt;
	for (i = 0; i < MAX_HFI_PKT_SIZE; i++) {
		if (put_user(k->pkt_data[i], &u[i]))
			return -EFAULT;
	}

	return 0;
}

static int _copy_sysprop_to_user(struct cvp_kmd_arg *kp,
		void __user *udata)
{
	struct cvp_kmd_sys_properties *k;
	struct cvp_kmd_sys_properties __user *u = udata;
	u32 count, i;

	k = &kp->data.sys_properties;
	count = min_t(u32, k->prop_num, MAX_KMD_PROP_NUM_PER_PACKET);

	for (i = 0; i < count; i++)
		if (put_user(k->prop_data[i].data, &u->prop_data[i].data))
			return -EFAULT;

	return 0;
}

static void print_hfi_short(struct cvp_kmd_arg __user *up, void __user *udata)
{
	struct cvp_kmd_hfi_packet __user *pkt = udata;
	unsigned int words[5];

	if (get_user(words[0], &up->type) ||
			get_user(words[1], &up->buf_offset) ||
			get_user(words[2], &up->buf_num) ||
			get_user(words[3], &pkt->pkt_data[0]) ||
			get_user(words[4], &pkt->pkt_data[1]))
		dprintk(CVP_ERR, "Failed to print ioctl cmd\n");

	dprintk(CVP_HFI, "IOCTL cmd type %#x, offset %d, num %d, pkt %d %#x\n",
			words[0], words[1], words[2], words[3], words[4]);
}

static int _copy_session_ctrl_to_user(
	struct cvp_kmd_session_control *k,
	struct cvp_kmd_session_control __user *u)
{
	int i;

	if (put_user(k->ctrl_type, &u->ctrl_type))
		return -EFAULT;
	for (i = 0; i < 8; i++)
		if (put_user(k->ctrl_data[i], &u->ctrl_data[i]))
			return -EFAULT;
	return 0;
}

static int _get_session_ctrl_from_user(
	struct cvp_kmd_session_control *k,
	struct cvp_kmd_session_control __user *u)
{
	int i;

	if (get_user(k->ctrl_type, &u->ctrl_type))
		return -EFAULT;

	for (i = 0; i < 8; i++)
		if (get_user(k->ctrl_data[i], &u->ctrl_data[i]))
			return -EFAULT;
	return 0;
}

static int _get_session_info_from_user(
	struct cvp_kmd_session_info *k,
	struct cvp_kmd_session_info __user *u)
{
	int i;

	if (get_user(k->session_id, &u->session_id))
		return -EFAULT;

	for (i = 0; i < 10; i++)
		if (get_user(k->reserved[i], &u->reserved[i]))
			return -EFAULT;
	return 0;
}

static int convert_from_user(struct cvp_kmd_arg *kp,
		unsigned long arg,
		struct msm_cvp_inst *inst)
{
	int rc = 0;
	int i;
	struct cvp_kmd_arg __user *up = (struct cvp_kmd_arg __user *)arg;
	bool legacy = cvp_uses_legacy_uapi(inst);
	void __user *udata = cvp_user_data_ptr(arg, legacy);
	struct cvp_hal_session_cmd_pkt pkt_hdr;
	int pkt_idx;

	if (!kp || !up) {
		dprintk(CVP_ERR, "%s: invalid params\n", __func__);
		return -EINVAL;
	}

	if (legacy)
		pr_info_once("CVP_IOCTL: legacy SM8250 UAPI active (data_off=%d)\n",
			     CVP_LEGACY_DATA_OFFSET);

	print_hfi_short(up, udata);

	if (get_user(kp->type, &up->type))
		return -EFAULT;

	if (get_user(kp->buf_offset, &up->buf_offset) ||
		get_user(kp->buf_num, &up->buf_num))
		return -EFAULT;

	switch (kp->type) {
	case CVP_KMD_GET_SESSION_INFO:
	{
		struct cvp_kmd_session_info *k;
		struct cvp_kmd_session_info __user *u = udata;

		k = &kp->data.session;
		if (_get_session_info_from_user(k, u)) {
			dprintk(CVP_ERR, "fail to get sess info\n");
			return -EFAULT;
		}

		break;
	}
	case CVP_KMD_REGISTER_BUFFER:
	{
		struct cvp_kmd_buffer *k;
		struct cvp_kmd_buffer __user *u = udata;

		k = &kp->data.regbuf;
		if (get_user(k->type, &u->type) ||
			get_user(k->index, &u->index) ||
			get_user(k->fd, &u->fd) ||
			get_user(k->size, &u->size) ||
			get_user(k->offset, &u->offset) ||
			get_user(k->pixelformat, &u->pixelformat) ||
			get_user(k->flags, &u->flags))
			return -EFAULT;
		for (i = 0; i < 5; i++)
			if (get_user(k->reserved[i], &u->reserved[i]))
				return -EFAULT;
		break;
	}
	case CVP_KMD_UNREGISTER_BUFFER:
	{
		struct cvp_kmd_buffer *k;
		struct cvp_kmd_buffer __user *u = udata;

		k = &kp->data.unregbuf;
		if (get_user(k->type, &u->type) ||
			get_user(k->index, &u->index) ||
			get_user(k->fd, &u->fd) ||
			get_user(k->size, &u->size) ||
			get_user(k->offset, &u->offset) ||
			get_user(k->pixelformat, &u->pixelformat) ||
			get_user(k->flags, &u->flags))
			return -EFAULT;
		for (i = 0; i < 5; i++)
			if (get_user(k->reserved[i], &u->reserved[i]))
				return -EFAULT;
		break;
	}
	case CVP_KMD_SEND_CMD_PKT:
	{
		if (_get_pkt_hdr_from_user(udata, &pkt_hdr)) {
			dprintk(CVP_ERR, "Invalid syscall: %x, %x, %x\n",
				kp->type, pkt_hdr.size, pkt_hdr.packet_type);
			return -EFAULT;
		}

		rc = _copy_pkt_from_user(kp, udata, (pkt_hdr.size >> 2));
		break;
	}
	case CVP_KMD_SEND_FENCE_CMD_PKT:
	{
		if (_get_fence_pkt_hdr_from_user(udata, &pkt_hdr)) {
			dprintk(CVP_ERR, "Invalid syscall: %x, %x, %x\n",
				kp->type, pkt_hdr.size, pkt_hdr.packet_type);
			return -EFAULT;
		}
		dprintk(CVP_HFI, "system call cmd pkt: %d 0x%x\n",
				pkt_hdr.size, pkt_hdr.packet_type);

		pkt_idx = get_pkt_index(&pkt_hdr);
		if (pkt_idx < 0) {
			dprintk(CVP_ERR, "%s incorrect packet %d, %x\n",
				__func__,
				pkt_hdr.size,
				pkt_hdr.packet_type);
			return -EFAULT;
		}

		rc = _copy_fence_pkt_from_user(kp, udata, legacy);
		break;
	}
	case CVP_KMD_RECEIVE_MSG_PKT:
		break;
	case CVP_KMD_SESSION_CONTROL:
	{
		struct cvp_kmd_session_control *k;
		struct cvp_kmd_session_control __user *u = udata;

		k = &kp->data.session_ctrl;
		rc = _get_session_ctrl_from_user(k, u);
		break;
	}
	case CVP_KMD_GET_SYS_PROPERTY:
	{
		if (_copy_sysprop_from_user(kp, udata)) {
			dprintk(CVP_ERR, "Failed to get sysprop from user\n");
			return -EFAULT;
		}
		break;
	}
	case CVP_KMD_SET_SYS_PROPERTY:
	{
		if (_copy_sysprop_from_user(kp, udata)) {
			dprintk(CVP_ERR, "Failed to set sysprop from user\n");
			return -EFAULT;
		}
		break;
	}
	case CVP_KMD_FLUSH_ALL:
	case CVP_KMD_UPDATE_POWER:
		break;
	case CVP_KMD_FLUSH_FRAME:
	{
		if (_copy_frameid_from_user(kp, udata, legacy))
			return -EFAULT;
		break;
	}
	default:
		dprintk(CVP_ERR, "%s: unknown cmd type 0x%x\n",
			__func__, kp->type);
		rc = -EINVAL;
		break;
	}

	return rc;
}

static int _put_user_session_info(
		struct cvp_kmd_session_info *k,
		struct cvp_kmd_session_info __user *u)
{
	int i;

	if (put_user(k->session_id, &u->session_id))
		return -EFAULT;

	for (i = 0; i < 10; i++)
		if (put_user(k->reserved[i], &u->reserved[i]))
			return -EFAULT;

	return 0;
}

static int convert_to_user(struct cvp_kmd_arg *kp, unsigned long arg,
		struct msm_cvp_inst *inst)
{
	int rc = 0;
	int i, size;
	struct cvp_kmd_arg __user *up = (struct cvp_kmd_arg __user *)arg;
	bool legacy = cvp_uses_legacy_uapi(inst);
	void __user *udata = cvp_user_data_ptr(arg, legacy);
	struct cvp_hal_session_cmd_pkt pkt_hdr;

	if (!kp || !up) {
		dprintk(CVP_ERR, "%s: invalid params\n", __func__);
		return -EINVAL;
	}

	if (put_user(kp->type, &up->type))
		return -EFAULT;

	switch (kp->type) {
	case CVP_KMD_RECEIVE_MSG_PKT:
	{
		struct cvp_kmd_hfi_packet *k;
		struct cvp_kmd_hfi_packet __user *u = udata;
		struct cvp_hfi_msg_session_hdr *hdr;

		k = &kp->data.hfi_pkt;
		hdr = (struct cvp_hfi_msg_session_hdr *)k;
		size = get_msg_size(hdr) >> 2;
		for (i = 0; i < size; i++)
			if (put_user(k->pkt_data[i], &u->pkt_data[i]))
				return -EFAULT;
		break;
	}
	case CVP_KMD_GET_SESSION_INFO:
	{
		struct cvp_kmd_session_info *k;
		struct cvp_kmd_session_info __user *u = udata;

		k = &kp->data.session;
		if (_put_user_session_info(k, u)) {
			dprintk(CVP_ERR, "fail to copy sess info to user\n");
			return -EFAULT;
		}

		break;
	}
	case CVP_KMD_REGISTER_BUFFER:
	{
		struct cvp_kmd_buffer *k;
		struct cvp_kmd_buffer __user *u = udata;

		k = &kp->data.regbuf;
		if (put_user(k->type, &u->type) ||
			put_user(k->index, &u->index) ||
			put_user(k->fd, &u->fd) ||
			put_user(k->size, &u->size) ||
			put_user(k->offset, &u->offset) ||
			put_user(k->pixelformat, &u->pixelformat) ||
			put_user(k->flags, &u->flags))
			return -EFAULT;
		for (i = 0; i < 5; i++)
			if (put_user(k->reserved[i], &u->reserved[i]))
				return -EFAULT;
		break;
	}
	case CVP_KMD_UNREGISTER_BUFFER:
	{
		struct cvp_kmd_buffer *k;
		struct cvp_kmd_buffer __user *u = udata;

		k = &kp->data.unregbuf;
		if (put_user(k->type, &u->type) ||
			put_user(k->index, &u->index) ||
			put_user(k->fd, &u->fd) ||
			put_user(k->size, &u->size) ||
			put_user(k->offset, &u->offset) ||
			put_user(k->pixelformat, &u->pixelformat) ||
			put_user(k->flags, &u->flags))
			return -EFAULT;
		for (i = 0; i < 5; i++)
			if (put_user(k->reserved[i], &u->reserved[i]))
				return -EFAULT;
		break;
	}
	case CVP_KMD_SEND_CMD_PKT:
	{
		if (_get_pkt_hdr_from_user(udata, &pkt_hdr))
			return -EFAULT;

		dprintk(CVP_HFI, "Send user cmd pkt: %d %d\n",
				pkt_hdr.size, pkt_hdr.packet_type);
		rc = _copy_pkt_to_user(kp, udata, (pkt_hdr.size >> 2));
		break;
	}
	case CVP_KMD_SEND_FENCE_CMD_PKT:
	{
		if (_get_fence_pkt_hdr_from_user(udata, &pkt_hdr))
			return -EFAULT;

		dprintk(CVP_HFI, "Send user cmd pkt: %d %d\n",
				pkt_hdr.size, pkt_hdr.packet_type);

		rc = _copy_fence_pkt_to_user(kp, udata);
		break;
	}
	case CVP_KMD_SESSION_CONTROL:
	{
		struct cvp_kmd_session_control *k;
		struct cvp_kmd_session_control __user *u = udata;

		k = &kp->data.session_ctrl;
		rc = _copy_session_ctrl_to_user(k, u);
		break;
	}
	case CVP_KMD_GET_SYS_PROPERTY:
	{
		if (_copy_sysprop_to_user(kp, udata)) {
			dprintk(CVP_ERR, "Fail to copy sysprop to user\n");
			return -EFAULT;
		}
		break;
	}
	case CVP_KMD_FLUSH_ALL:
	case CVP_KMD_FLUSH_FRAME:
	case CVP_KMD_SET_SYS_PROPERTY:
	case CVP_KMD_UPDATE_POWER:
		break;
	default:
		dprintk(CVP_ERR, "%s: unknown cmd type 0x%x\n",
			__func__, kp->type);
		rc = -EINVAL;
		break;
	}

	return rc;
}

static long cvp_ioctl(struct msm_cvp_inst *inst,
	unsigned int cmd, unsigned long arg)
{
	int rc;
	struct cvp_kmd_arg *karg;

	if (!inst) {
		dprintk(CVP_ERR, "%s: invalid params\n", __func__);
		return -EINVAL;
	}

	karg = kzalloc(sizeof(*karg), GFP_KERNEL);
	if (!karg)
		return -ENOMEM;

	if (convert_from_user(karg, arg, inst)) {
		dprintk(CVP_ERR, "%s: failed to get from user cmd %x\n",
			__func__, karg->type);
		kfree(karg);
		return -EFAULT;
	}

	rc = msm_cvp_private((void *)inst, cmd, karg);
	if (rc) {
		dprintk(CVP_ERR, "%s: failed cmd type %x %d\n",
			__func__, karg->type, rc);
		kfree(karg);
		return rc;
	}

	if (convert_to_user(karg, arg, inst)) {
		dprintk(CVP_ERR, "%s: failed to copy to user cmd %x\n",
			__func__, karg->type);
		kfree(karg);
		return -EFAULT;
	}

	kfree(karg);
	return rc;
}

long cvp_unblocked_ioctl(struct file *filp,
		unsigned int cmd, unsigned long arg)
{
	struct msm_cvp_inst *inst;

	if (!filp || !filp->private_data) {
		dprintk(CVP_ERR, "%s: invalid params\n", __func__);
		return -EINVAL;
	}

	inst = filp->private_data;
	return cvp_ioctl(inst, cmd, arg);
}

long cvp_compat_ioctl(struct file *filp,
		unsigned int cmd, unsigned long arg)
{
	struct msm_cvp_inst *inst;

	if (!filp || !filp->private_data) {
		dprintk(CVP_ERR, "%s: invalid params\n", __func__);
		return -EINVAL;
	}

	inst = filp->private_data;
	return cvp_ioctl(inst, cmd, (unsigned long)compat_ptr(arg));
}
