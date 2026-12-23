/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef ARM_SMMU_CVP_H
#define ARM_SMMU_CVP_H

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/genalloc.h>
#include <linux/mm.h>

#define CVP_TABLE_POOL_SIZE SZ_256K

static void *arm_smmu_cvp_alloc_table(void *cookie, size_t size, gfp_t gfp)
{
	struct arm_smmu_domain *domain = cookie;
	void *pages;

	/* SCM ownership is established up front, including for atomic maps. */
	pages = (void *)gen_pool_alloc(domain->cvp_table_pool, PAGE_ALIGN(size));
	if (pages)
		memset(pages, 0, PAGE_ALIGN(size));
	return pages;
}

static void arm_smmu_cvp_free_table(void *cookie, void *pages, size_t size)
{
	struct arm_smmu_domain *domain = cookie;

	gen_pool_free(domain->cvp_table_pool, (unsigned long)pages, PAGE_ALIGN(size));
}

static void arm_smmu_cvp_release_tables(struct arm_smmu_domain *domain)
{
#if IS_REACHABLE(CONFIG_QCOM_SCM)
	struct qcom_scm_vmperm target = {
		.vmid = QCOM_SCM_VMID_HLOS,
		.perm = QCOM_SCM_PERM_RWX,
	};
	u64 source;
	int ret;

	if (!domain->cvp_table_pool)
		return;
	source = BIT_ULL(QCOM_SCM_VMID_HLOS) | BIT_ULL(domain->cvp_table_vmid);
	ret = qcom_scm_assign_mem(virt_to_phys(domain->cvp_table_pages),
		CVP_TABLE_POOL_SIZE, &source, &target, 1);
	if (ret) {
		pr_err("CVP_PGTABLE: reclaim failed rc=%d, retaining pages\n", ret);
		return;
	}
	gen_pool_destroy(domain->cvp_table_pool);
	free_pages((unsigned long)domain->cvp_table_pages, get_order(CVP_TABLE_POOL_SIZE));
	domain->cvp_table_pool = NULL;
	domain->cvp_table_pages = NULL;
#endif
}

static int arm_smmu_cvp_prepare_tables(struct arm_smmu_domain *domain,
	struct io_pgtable_cfg *cfg, struct device *dev)
{
#if IS_REACHABLE(CONFIG_QCOM_SCM)
	struct qcom_scm_vmperm targets[2] = {
		{ .vmid = QCOM_SCM_VMID_HLOS, .perm = QCOM_SCM_PERM_RW },
		{ .perm = QCOM_SCM_PERM_READ },
	};
	struct gen_pool *pool;
	void *pages;
	u64 source = BIT_ULL(QCOM_SCM_VMID_HLOS);
	bool vidc = of_device_is_compatible(dev->of_node, "qcom,msm-vidc,context-bank");
	u32 vmid;
	int ret;

	/*
	 * Even non-secure encodes use a protected non-pixel persist buffer.
	 * Its SMMU walker also needs read access to this bank's tables.
	 */
	if (vidc) {
		if (!of_property_read_bool(dev->of_node, "qcom,secure-context-bank"))
			return 0;
		if (of_property_read_u32(dev->of_node, "qcom,iommu-vmid", &vmid) ||
		    vmid != QCOM_SCM_VMID_CP_NON_PIXEL)
			return 0;
	} else {
		if (!of_device_is_compatible(dev->of_node, "qcom,msm-cvp,context-bank") ||
		    of_property_read_u32(dev->of_node, "qcom,iommu-vmid", &vmid))
			return 0;
		if (vmid != QCOM_SCM_VMID_CP_NON_PIXEL && vmid != QCOM_SCM_VMID_CP_PIXEL)
			return -EINVAL;
	}
	pool = gen_pool_create(PAGE_SHIFT, dev_to_node(dev));
	if (!pool)
		return -ENOMEM;
	pages = (void *)__get_free_pages(GFP_KERNEL | __GFP_ZERO,
		get_order(CVP_TABLE_POOL_SIZE));
	if (!pages) {
		gen_pool_destroy(pool);
		return -ENOMEM;
	}
	ret = gen_pool_add(pool, (unsigned long)pages, CVP_TABLE_POOL_SIZE,
		dev_to_node(dev));
	if (ret)
		goto fail;
	targets[1].vmid = vmid;
	ret = qcom_scm_assign_mem(virt_to_phys(pages), CVP_TABLE_POOL_SIZE,
		&source, targets, ARRAY_SIZE(targets));
	if (vidc)
		dev_info(dev, "VIDC_PGTABLE: vmid=%u share rc=%d\n", vmid, ret);
	else
		dev_info(dev, "CVP_PGTABLE: vmid=%u share rc=%d\n", vmid, ret);
	if (ret)
		goto fail;
	domain->cvp_table_pool = pool;
	domain->cvp_table_pages = pages;
	domain->cvp_table_vmid = vmid;
	cfg->alloc = arm_smmu_cvp_alloc_table;
	cfg->free = arm_smmu_cvp_free_table;
	return 0;
fail:
	gen_pool_destroy(pool);
	free_pages((unsigned long)pages, get_order(CVP_TABLE_POOL_SIZE));
	return ret;
#else
	return of_property_present(dev->of_node, "qcom,iommu-vmid") ? -EOPNOTSUPP : 0;
#endif
}
#endif
