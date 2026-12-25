// SPDX-License-Identifier: GPL-2.0-only
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/sizes.h>

#include "sm8250-qtee-shmbridge.h"

static DEFINE_MUTEX(bridge_lock);
static struct qcom_tzmem_pool *qsee_pool;

#define SM8250_MAX_SHMBRIDGES		16
#define QCOM_SHM_BRIDGE_NUM_VM_SHIFT	9

/* Static CMA bridges (qseecom, qseecom_ta, user_contig) plus dynamic secure bridges. */
static struct qsee_bridge {
	phys_addr_t addr;
	size_t size;
	u32 vmid;
	u32 ref_count;
	u64 handle;
} bridges[SM8250_MAX_SHMBRIDGES];

static void sm8250_qtee_clear_pool(void *data)
{
	guard(mutex)(&bridge_lock);
	qsee_pool = NULL;
}

int sm8250_qtee_shmbridge_init(struct device *dev)
{
	const struct qcom_tzmem_pool_config config = {
		.initial_size = SZ_4M,
		.policy = QCOM_TZMEM_POLICY_STATIC,
	};
	struct qcom_tzmem_pool *pool;
	int ret;

	if (!of_machine_is_compatible("qcom,sm8250"))
		return -ENODEV;
	if (!IS_ENABLED(CONFIG_QCOM_TZMEM_MODE_SHMBRIDGE))
		return -EOPNOTSUPP;
	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	guard(mutex)(&bridge_lock);
	if (qsee_pool)
		return -EBUSY;

	pool = devm_qcom_tzmem_pool_new(dev, &config);
	if (IS_ERR(pool))
		return PTR_ERR(pool);
	ret = devm_add_action(dev, sm8250_qtee_clear_pool, NULL);
	if (ret)
		return ret;
	qsee_pool = pool;
	return 0;
}

bool sm8250_qtee_shmbridge_contains(phys_addr_t addr, size_t size)
{
	unsigned int i;

	if (!size)
		return false;

	guard(mutex)(&bridge_lock);
	for (i = 0; i < ARRAY_SIZE(bridges); i++) {
		const struct qsee_bridge *bridge = &bridges[i];

		if (bridge->size && bridge->vmid == QCOM_SCM_VMID_HLOS &&
		    addr >= bridge->addr && addr - bridge->addr < bridge->size &&
		    size <= bridge->size - (addr - bridge->addr))
			return true;
	}
	return false;
}

int qtee_shmbridge_register(phys_addr_t addr, size_t size,
			    const u32 *vmids, const u32 *perms, u32 count,
			    u32 tz_perm, u64 *handle)
{
	struct qsee_bridge *free_bridge = NULL;
	u64 new_handle = SM8250_QTEE_INVALID_HANDLE;
	phys_addr_t end;
	unsigned int i;
	int ret;

	if (!handle || !addr || !size || !IS_ALIGNED(addr, PAGE_SIZE) ||
	    !IS_ALIGNED(size, PAGE_SIZE) || check_add_overflow(addr, size - 1, &end) ||
	    end > U32_MAX)
		return -EINVAL;

	/* SM8250 uses the non-hypervisor bridge ACL (HLOS CMA or CP_CDSP secure buffers). */
	if (!vmids || !perms || count != 1 ||
	    (vmids[0] != QCOM_SCM_VMID_HLOS && vmids[0] != QCOM_SCM_VMID_CP_CDSP) ||
	    perms[0] != QCOM_SCM_PERM_RW || tz_perm != QCOM_SCM_PERM_RW)
		return -EOPNOTSUPP;

	guard(mutex)(&bridge_lock);
	if (!qsee_pool)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(bridges); i++) {
		struct qsee_bridge *bridge = &bridges[i];

		if (!bridge->size) {
			if (!free_bridge)
				free_bridge = bridge;
			continue;
		}
		if (bridge->addr == addr && bridge->size == size &&
		    bridge->vmid == vmids[0]) {
			bridge->ref_count++;
			*handle = bridge->handle;
			return 0;
		}
		if (bridge->addr <= end && addr <= bridge->addr + bridge->size - 1)
			return -EEXIST;
	}
	if (!free_bridge)
		return -ENOSPC;

	if (vmids[0] == QCOM_SCM_VMID_HLOS) {
		ret = qcom_tzmem_shm_bridge_create(addr, size, &new_handle);
	} else {
		u64 pfn_and_ns_perm = (u64)addr | perms[0];
		u64 ipfn_and_s_perm = (u64)addr | tz_perm;
		u64 size_and_flags = (u64)size | (1ULL << QCOM_SHM_BRIDGE_NUM_VM_SHIFT);

		ret = qcom_scm_shm_bridge_create(pfn_and_ns_perm, ipfn_and_s_perm,
						 size_and_flags, vmids[0],
						 &new_handle);
	}
	if (ret) {
		pr_err("qtee_shmbridge: create failed vmid=0x%x pa=%pa size=%#zx ret=%d\n",
		       vmids[0], &addr, size, ret);
		return ret < 0 ? ret : -EIO;
	}
	/* The ACK helper leaves the handle untouched if SHM Bridge is disabled. */
	if (new_handle == SM8250_QTEE_INVALID_HANDLE)
		return -EOPNOTSUPP;
	if (!new_handle)
		return -EPROTO;

	*free_bridge = (struct qsee_bridge) { addr, size, vmids[0], 1, new_handle };
	*handle = new_handle;
	return 0;
}

int qtee_shmbridge_deregister(u64 handle)
{
	unsigned int i;
	int ret;

	if (handle == SM8250_QTEE_INVALID_HANDLE)
		return 0;

	guard(mutex)(&bridge_lock);
	for (i = 0; i < ARRAY_SIZE(bridges); i++) {
		struct qsee_bridge *bridge = &bridges[i];

		if (!bridge->size || bridge->handle != handle)
			continue;
		if (bridge->ref_count > 1) {
			bridge->ref_count--;
			return 0;
		}
		ret = qcom_scm_shm_bridge_delete(handle);
		if (ret) {
			pr_err("qtee_shmbridge: delete failed handle=%llu ret=%d\n",
			       handle, ret);
			return ret < 0 ? ret : -EIO;
		}
		bridge->size = 0;
		bridge->ref_count = 0;
		return 0;
	}
	return -ENOENT;
}

int qtee_shmbridge_allocate_shm(size_t size, struct qtee_shm *shm)
{
	void *vaddr;
	phys_addr_t paddr;

	if (!shm || !size || size > SZ_4M)
		return -EINVAL;

	guard(mutex)(&bridge_lock);
	if (!qsee_pool)
		return -ENODEV;

	size = PAGE_ALIGN(size);
	vaddr = qcom_tzmem_alloc(qsee_pool, size, GFP_KERNEL);
	if (!vaddr)
		return -ENOMEM;

	paddr = qcom_tzmem_to_phys(vaddr);
	if (!paddr) {
		qcom_tzmem_free(vaddr);
		return -EIO;
	}
	memset(vaddr, 0, size);
	*shm = (struct qtee_shm) { paddr, vaddr, size };
	return 0;
}

void qtee_shmbridge_free_shm(struct qtee_shm *shm)
{
	if (!shm || !shm->vaddr)
		return;
	memzero_explicit(shm->vaddr, shm->size);
	qcom_tzmem_free(shm->vaddr);
	*shm = (struct qtee_shm) {};
}

void qtee_shmbridge_flush_shm_buf(const struct qtee_shm *shm)
{
	/* TZMEM allocations are coherent but still require write ordering. */
	if (shm && shm->vaddr)
		dma_wmb();
}
