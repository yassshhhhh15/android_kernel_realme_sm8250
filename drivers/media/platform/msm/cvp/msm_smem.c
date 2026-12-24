// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 */

#include <linux/dma-buf.h>
#include <linux/dma-direction.h>
#include <linux/iommu.h>
#include <linux/msm_dma_iommu_mapping.h>
#include <linux/ion.h>
#include <linux/msm_ion.h>
#include <linux/slab.h>
#include <linux/types.h>
#include "msm_cvp_core.h"
#include "msm_cvp_debug.h"
#include "msm_cvp_resources.h"
#include "cvp_core_hfi.h"
#include <linux/firmware/qcom/qcom_scm.h>


static int msm_dma_get_device_address(struct dma_buf *dbuf, u32 align,
	dma_addr_t *iova, u32 flags, unsigned long ion_flags,
	struct msm_cvp_platform_resources *res,
	struct cvp_dma_mapping_info *mapping_info)
{
	int rc = 0;
	struct dma_buf_attachment *attach;
	struct sg_table *table = NULL;
	struct context_bank_info *cb = NULL;
	struct scatterlist *sg;
	dma_addr_t next_iova;
	size_t mapped_size;
	unsigned int segment;

	if (!dbuf || !iova || !mapping_info) {
		dprintk(CVP_ERR, "Invalid params: %pK, %pK, %pK\n",
			dbuf, iova, mapping_info);
		return -EINVAL;
	}

	if (is_iommu_present(res)) {
		cb = msm_cvp_smem_get_context_bank((flags & SMEM_SECURE),
				res, ion_flags);
		if (!cb) {
			dprintk(CVP_ERR,
				"%s: Failed to get context bank device\n",
				 __func__);
			rc = -EIO;
			goto mem_map_failed;
		}

		/* Prepare a dma buf for dma on the given device */
		attach = dma_buf_attach(dbuf, cb->dev);
		if (IS_ERR_OR_NULL(attach)) {
			rc = PTR_ERR(attach) ?: -ENOMEM;
			dprintk(CVP_ERR, "Failed to attach dmabuf\n");
			goto mem_buf_attach_failed;
		}

		/*
		 * Get the scatterlist for the given attachment
		 * Mapping of sg is taken care by map attachment
		 */
		attach->dma_map_attrs = DMA_ATTR_DELAYED_UNMAP;
		/*
		 * We do not need dma_map function to perform cache operations
		 * on the whole buffer size and hence pass skip sync flag.
		 * We do the required cache operations separately for the
		 * required buffer size
		 */

		if (res->sys_cache_present)
			attach->dma_map_attrs |=
				DMA_ATTR_IOMMU_USE_UPSTREAM_HINT;

		table = dma_buf_map_attachment(attach, DMA_BIDIRECTIONAL);
		if (IS_ERR_OR_NULL(table)) {
			rc = PTR_ERR(table) ?: -ENOMEM;
			dprintk(CVP_ERR, "Failed to map table\n");
			goto mem_map_table_failed;
		}

		if (table->sgl) {
			if (ion_flags & ION_FLAG_CP_CAMERA) {
				*iova = sg_phys(table->sgl);
			} else {
				*iova = table->sgl->dma_address;
			}
		} else {
			dprintk(CVP_ERR, "sgl is NULL\n");
			rc = -ENOMEM;
			goto mem_map_sg_failed;
		}

		/* HFI accepts a base address, so every DMA segment must adjoin it. */
		next_iova = *iova;
		mapped_size = 0;
		for_each_sgtable_dma_sg(table, sg, segment) {
			if (!sg_dma_len(sg) || sg_dma_address(sg) != next_iova) {
				pr_err("CVP_MAP: noncontiguous exporter=%s segment=%u address=%pad expected=%pad length=%u\n",
					dbuf->exp_name, segment, &sg_dma_address(sg),
					&next_iova, sg_dma_len(sg));
				rc = -ERANGE;
				goto mem_map_sg_failed;
			}
			mapped_size += sg_dma_len(sg);
			next_iova += sg_dma_len(sg);
		}
		if (mapped_size < dbuf->size || next_iova - 1 > U32_MAX) {
			pr_err("CVP_MAP: invalid extent bytes=%zu mapped=%zu end=%pad\n",
				dbuf->size, mapped_size, &next_iova);
			rc = -ERANGE;
			goto mem_map_sg_failed;
		}
		pr_info_ratelimited("CVP_MAP: exporter=%s bytes=%zu iova=%pad mapped=%zu entries=%u original=%u secure=%u cb=%s\n",
			dbuf->exp_name, dbuf->size, iova, mapped_size,
			table->nents, table->orig_nents, !!(flags & SMEM_SECURE), cb->name);
		mapping_info->dev = cb->dev;
		mapping_info->domain = cb->domain;
		mapping_info->table = table;
		mapping_info->attach = attach;
		mapping_info->buf = dbuf;
		mapping_info->cb_info = (void *)cb;
	} else {
		dprintk(CVP_MEM, "iommu not present, use phys mem addr\n");
	}

	return 0;
mem_map_sg_failed:
	dma_buf_unmap_attachment(attach, table, DMA_BIDIRECTIONAL);
mem_map_table_failed:
	dma_buf_detach(dbuf, attach);
mem_buf_attach_failed:
mem_map_failed:
	return rc;
}

static int msm_dma_put_device_address(u32 flags,
	struct cvp_dma_mapping_info *mapping_info)
{
	int rc = 0;

	if (!mapping_info) {
		dprintk(CVP_WARN, "Invalid mapping_info\n");
		return -EINVAL;
	}

	if (!mapping_info->dev || !mapping_info->table ||
		!mapping_info->buf || !mapping_info->attach ||
		!mapping_info->cb_info) {
		dprintk(CVP_WARN, "Invalid params\n");
		return -EINVAL;
	}

	dma_buf_unmap_attachment(mapping_info->attach,
		mapping_info->table, DMA_BIDIRECTIONAL);
	dma_buf_detach(mapping_info->buf, mapping_info->attach);

	mapping_info->dev = NULL;
	mapping_info->domain = NULL;
	mapping_info->table = NULL;
	mapping_info->attach = NULL;
	mapping_info->buf = NULL;
	mapping_info->cb_info = NULL;


	return rc;
}

struct dma_buf *msm_cvp_smem_get_dma_buf(int fd)
{
	struct dma_buf *dma_buf;

	dma_buf = dma_buf_get(fd);
	if (IS_ERR_OR_NULL(dma_buf)) {
		dprintk(CVP_ERR, "Failed to get dma_buf for %d, error %ld\n",
				fd, PTR_ERR(dma_buf));
		dma_buf = NULL;
	}

	return dma_buf;
}

void msm_cvp_smem_put_dma_buf(void *dma_buf)
{
	if (!dma_buf) {
		dprintk(CVP_ERR, "%s: NULL dma_buf\n", __func__);
		return;
	}

	dma_buf_put((struct dma_buf *)dma_buf);
}

int msm_cvp_map_smem(struct msm_cvp_inst *inst,
			struct msm_cvp_smem *smem,
			const char *str)
{
	int rc = 0;

	dma_addr_t iova = 0;
	u32 temp = 0;
	u32 align = SZ_4K;
	struct dma_buf *dma_buf;
	unsigned long ion_flags = 0;

	if (!inst || !smem) {
		dprintk(CVP_ERR, "%s: Invalid params: %pK %pK\n",
				__func__, inst, smem);
		return -EINVAL;
	}

	dma_buf = smem->dma_buf;
	rc = cvp_dma_buf_get_flags_compat(dma_buf, &ion_flags);
	if (rc) {
		dprintk(CVP_ERR, "Failed to get dma buf flags: %d\n", rc);
		goto exit;
	}
	if (ion_flags & ION_FLAG_CACHED)
		smem->flags |= SMEM_CACHED;

	if (ion_flags & ION_FLAG_SECURE)
		smem->flags |= SMEM_SECURE;

	rc = msm_dma_get_device_address(dma_buf, align, &iova, smem->flags,
			ion_flags, &(inst->core->resources),
			&smem->mapping_info);
	if (rc) {
		dprintk(CVP_ERR, "Failed to get device address: %d\n", rc);
		goto exit;
	}
	temp = (u32)iova;
	if ((dma_addr_t)temp != iova) {
		dprintk(CVP_ERR, "iova(%pa) truncated to %#x", &iova, temp);
		msm_dma_put_device_address(smem->flags, &smem->mapping_info);
		rc = -EINVAL;
		goto exit;
	}

	smem->size = dma_buf->size;
	smem->device_addr = (u32)iova;

	print_smem(CVP_MEM, str, inst, smem);
	return rc;
exit:
	smem->device_addr = 0x0;
	return rc;
}

int msm_cvp_unmap_smem(struct msm_cvp_inst *inst,
		struct msm_cvp_smem *smem,
		const char *str)
{
	int rc = 0;

	if (!smem) {
		dprintk(CVP_ERR, "%s: Invalid params: %pK\n", __func__, smem);
		rc = -EINVAL;
		goto exit;
	}

	print_smem(CVP_MEM, str, inst, smem);
	rc = msm_dma_put_device_address(smem->flags, &smem->mapping_info);
	if (rc) {
		dprintk(CVP_ERR, "Failed to put device address: %d\n", rc);
		goto exit;
	}

	smem->device_addr = 0x0;

exit:
	return rc;
}

static int alloc_dma_mem(size_t size, u32 align, u32 flags, int map_kernel,
	struct msm_cvp_platform_resources *res, struct msm_cvp_smem *mem)
{
	dma_addr_t iova = 0;
	unsigned long heap_mask = 0;
	int rc = 0;
	int ion_flags = 0;
	struct dma_buf *dbuf = NULL;

	if (!res) {
		dprintk(CVP_ERR, "%s: NULL res\n", __func__);
		return -EINVAL;
	}

	align = ALIGN(align, SZ_4K);
	size = ALIGN(size, SZ_4K);

	if (is_iommu_present(res)) {
		if (flags & SMEM_ADSP) {
			dprintk(CVP_MEM, "Allocating from ADSP heap\n");
			heap_mask = ION_HEAP(ION_ADSP_HEAP_ID);
		} else {
			heap_mask = ION_HEAP(ION_SYSTEM_HEAP_ID);
		}
	} else {
		dprintk(CVP_MEM,
		"allocate shared memory from adsp heap size %zx align %d\n",
		size, align);
		heap_mask = ION_HEAP(ION_ADSP_HEAP_ID);
	}

	if (flags & SMEM_CACHED)
		ion_flags |= ION_FLAG_CACHED;

	if (flags & SMEM_NON_PIXEL)
		ion_flags |= ION_FLAG_CP_NON_PIXEL;

	if (flags & SMEM_SECURE) {
		ion_flags |= ION_FLAG_SECURE;
		heap_mask = ION_HEAP(ION_SECURE_HEAP_ID);
	}

	dbuf = cvp_ion_alloc_compat(size, heap_mask, ion_flags);
	if (IS_ERR_OR_NULL(dbuf)) {
		dprintk(CVP_ERR,
		"Failed to allocate shared memory = %x bytes, %llx, %x\n",
		size, heap_mask, ion_flags);
		rc = -ENOMEM;
		goto fail_shared_mem_alloc;
	}

	mem->flags = flags;
	mem->ion_flags = ion_flags;
	mem->size = size;
	mem->dma_buf = dbuf;
	mem->kvaddr = NULL;
	mem->device_addr = 0x0;

	rc = msm_dma_get_device_address(dbuf, align, &iova, flags,
			ion_flags, res, &mem->mapping_info);
	if (rc) {
		dprintk(CVP_ERR, "Failed to get device address: %d\n",
			rc);
		goto fail_device_address;
	}
	/* Validate the HFI address before transferring secure buffer ownership. */
	if ((dma_addr_t)(u32)iova != iova) {
		dprintk(CVP_ERR, "iova(%pa) truncated to %#x", &iova, (u32)iova);
		rc = -EINVAL;
		goto fail_put_address;
	}

	/* Internal ARP buffers are physically contiguous and inaccessible to HLOS. */
	if (flags & SMEM_SECURE) {
		struct sg_table *table = mem->mapping_info.table;
		struct qcom_scm_vmperm target = {
			.vmid = QCOM_SCM_VMID_CP_NON_PIXEL,
			.perm = QCOM_SCM_PERM_RW,
		};

		if (!(flags & SMEM_NON_PIXEL) || map_kernel ||
		    !table || !table->sgl || table->orig_nents != 1 ||
		    table->sgl->length < size) {
			rc = -EINVAL;
			goto fail_put_address;
		}
		mem->protected_phys = sg_phys(table->sgl);
		mem->protected_vmids = BIT_ULL(QCOM_SCM_VMID_HLOS);
		rc = qcom_scm_assign_mem(mem->protected_phys, size,
			&mem->protected_vmids, &target, 1);
		pr_info("CVP_PROTECT: assign phys=%pa bytes=%zu iova=%pad vmids=%#llx rc=%d\n",
			&mem->protected_phys, size, &iova, mem->protected_vmids, rc);
		if (rc) {
			mem->protected_phys = 0;
			mem->protected_vmids = 0;
			goto fail_put_address;
		}
	}

	if (map_kernel) {
		struct iosys_map map;

		rc = dma_buf_begin_cpu_access(dbuf, DMA_BIDIRECTIONAL);
		if (rc)
			goto fail_put_address;

		rc = dma_buf_vmap_unlocked(dbuf, &map);
		if (rc) {
			dprintk(CVP_ERR,
				"Failed to map shared mem in kernel: %d\n", rc);
			goto fail_cpu_access;
		}

		/* HFI queue accesses require system memory, not I/O memory. */
		if (map.is_iomem) {
			dma_buf_vunmap_unlocked(dbuf, &map);
			rc = -EINVAL;
			goto fail_cpu_access;
		}
		mem->kvaddr = map.vaddr;
	}

	mem->device_addr = (u32)iova;
	dprintk(CVP_MEM,
		"%s: dma_buf = %pK, device_addr = %x, size = %d, kvaddr = %pK, ion_flags = %#x, flags = %#lx\n",
		__func__, mem->dma_buf, mem->device_addr, mem->size,
		mem->kvaddr, mem->ion_flags, mem->flags);
	return rc;

fail_cpu_access:
	dma_buf_end_cpu_access(dbuf, DMA_BIDIRECTIONAL);
fail_put_address:
	if (mem->mapping_info.attach)
		msm_dma_put_device_address(flags, &mem->mapping_info);
fail_device_address:
	dma_buf_put(dbuf);
	mem->dma_buf = NULL;
fail_shared_mem_alloc:
	return rc;
}

static int free_dma_mem(struct msm_cvp_smem *mem)
{
	if (mem->protected_vmids) {
		struct qcom_scm_vmperm target = {
			.vmid = QCOM_SCM_VMID_HLOS,
			.perm = QCOM_SCM_PERM_RWX,
		};
		int rc = qcom_scm_assign_mem(mem->protected_phys, mem->size,
			&mem->protected_vmids, &target, 1);

		pr_info("CVP_PROTECT: reclaim phys=%pa bytes=%u rc=%d\n",
			&mem->protected_phys, mem->size, rc);
		if (rc)
			return rc;
		mem->protected_vmids = 0;
	}

	dprintk(CVP_MEM,
		"%s: dma_buf = %pK, device_addr = %x, size = %d, kvaddr = %pK, ion_flags = %#x\n",
		__func__, mem->dma_buf, mem->device_addr, mem->size,
		mem->kvaddr, mem->ion_flags);

	if (mem->device_addr) {
		msm_dma_put_device_address(mem->flags, &mem->mapping_info);
		mem->device_addr = 0x0;
	}

	if (mem->kvaddr) {
		{
			struct iosys_map map;
			iosys_map_set_vaddr(&map, mem->kvaddr);
			dma_buf_vunmap_unlocked(mem->dma_buf, &map);
		}
		mem->kvaddr = NULL;
		dma_buf_end_cpu_access(mem->dma_buf, DMA_BIDIRECTIONAL);
	}

	if (mem->dma_buf) {
		dma_buf_put(mem->dma_buf);
		mem->dma_buf = NULL;
	}

	return 0;
}

int msm_cvp_smem_alloc(size_t size, u32 align, u32 flags, int map_kernel,
		void *res, struct msm_cvp_smem *smem)
{
	int rc = 0;

	if (!smem || !size) {
		dprintk(CVP_ERR, "%s: NULL smem or %d size\n",
			__func__, (u32)size);
		return -EINVAL;
	}

	rc = alloc_dma_mem(size, align, flags, map_kernel,
				(struct msm_cvp_platform_resources *)res,
				smem);

	return rc;
}

int msm_cvp_smem_free(struct msm_cvp_smem *smem)
{
	int rc = 0;

	if (!smem) {
		dprintk(CVP_ERR, "NULL smem passed\n");
		return -EINVAL;
	}
	rc = free_dma_mem(smem);

	return rc;
};

int msm_cvp_smem_cache_operations(struct dma_buf *dbuf,
	enum smem_cache_ops cache_op, unsigned long offset, unsigned long size)
{
	int rc = 0;
	unsigned long flags = 0;

	if (!dbuf) {
		dprintk(CVP_ERR, "%s: Invalid params\n", __func__);
		return -EINVAL;
	}

	/* Return if buffer doesn't support caching */
	rc = cvp_dma_buf_get_flags_compat(dbuf, &flags);
	if (rc) {
		dprintk(CVP_ERR, "%s: dma_buf_get_flags failed, err %d\n",
			__func__, rc);
		return rc;
	} else if (!(flags & ION_FLAG_CACHED)) {
		return rc;
	}

	switch (cache_op) {
	case SMEM_CACHE_CLEAN:
	case SMEM_CACHE_CLEAN_INVALIDATE:
		rc = dma_buf_begin_cpu_access(dbuf, DMA_BIDIRECTIONAL);
		if (rc)
			break;
		rc = dma_buf_end_cpu_access(dbuf, DMA_BIDIRECTIONAL);
		break;
	case SMEM_CACHE_INVALIDATE:
		rc = dma_buf_begin_cpu_access(dbuf, DMA_FROM_DEVICE);
		if (rc)
			break;
		rc = dma_buf_end_cpu_access(dbuf, DMA_FROM_DEVICE);
		break;
	default:
		dprintk(CVP_ERR, "%s: cache (%d) operation not supported\n",
			__func__, cache_op);
		rc = -EINVAL;
		break;
	}

	return rc;
}

struct context_bank_info *msm_cvp_smem_get_context_bank(bool is_secure,
	struct msm_cvp_platform_resources *res, unsigned long ion_flags)
{
	struct context_bank_info *cb = NULL, *match = NULL;
	char *search_str;
	char *non_secure_cb = "cvp_hlos";
	char *secure_nonpixel_cb = "cvp_sec_nonpixel";
	char *secure_pixel_cb = "cvp_sec_pixel";

	if (ion_flags & ION_FLAG_CP_PIXEL)
		search_str = secure_pixel_cb;
	else if (ion_flags & ION_FLAG_CP_NON_PIXEL)
		search_str = secure_nonpixel_cb;
	else if (ion_flags & ION_FLAG_CP_CAMERA)
		search_str = secure_pixel_cb;
	else
		search_str = non_secure_cb;

	list_for_each_entry(cb, &res->context_banks, list) {
		if (cb->is_secure == is_secure &&
			!strcmp(search_str, cb->name)) {
			match = cb;
			break;
		}
	}

	if (!match)
		dprintk(CVP_ERR,
			"%s: cb not found for ion_flags %x, is_secure %d\n",
			__func__, ion_flags, is_secure);

	return match;
}

int msm_cvp_map_ipcc_regs(u32 *iova)
{
	struct context_bank_info *cb;
	struct msm_cvp_core *core;
	struct cvp_hfi_device *hfi_ops;
	struct iris_hfi_device *dev = NULL;
	phys_addr_t paddr;
	dma_addr_t addr;
	u32 size;

	core = list_first_entry(&cvp_driver->cores, struct msm_cvp_core, list);
	if (core) {
		hfi_ops = core->device;
		if (hfi_ops)
			dev = hfi_ops->hfi_device_data;
	}

	if (!dev)
		return -EINVAL;

	paddr = dev->res->ipcc_reg_base;
	size = dev->res->ipcc_reg_size;

	if (!paddr || !size)
		return -EINVAL;

	cb = msm_cvp_smem_get_context_bank(false, dev->res, 0);
	if (!cb) {
		dprintk(CVP_ERR, "%s: fail to get context bank\n", __func__);
		return -EINVAL;
	}
	addr = dma_map_resource(cb->dev, paddr, size, DMA_BIDIRECTIONAL, 0);
	if (dma_mapping_error(cb->dev, addr))
		return -EFAULT;
	if (upper_32_bits(addr)) {
		dma_unmap_resource(cb->dev, addr, size, DMA_BIDIRECTIONAL, 0);
		return -ERANGE;
	}
	dev->ipcc_dev = cb->dev;
	dev->ipcc_iova = addr;
	*iova = lower_32_bits(addr);
	return 0;
}
