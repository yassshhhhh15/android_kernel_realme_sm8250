// SPDX-License-Identifier: GPL-2.0
/*
 * ION Memory Allocator CMA heap exporter
 *
 * Copyright (C) Linaro 2012
 * Author: <benjamin.gaignard@linaro.org> for ST-Ericsson.
 */

#include <linux/device.h>
#include <linux/ion.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/cma.h>
#include <linux/scatterlist.h>
#include <linux/highmem.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/genalloc.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/iosys-map.h>
#include <linux/of.h>
#include <linux/of_address.h>

struct ion_cma_heap {
	struct ion_heap heap;
	struct cma *cma;
} cma_heaps[3];

#define to_cma_heap(x) container_of(x, struct ion_cma_heap, heap)

/* ION CMA heap operations functions */
static int ion_cma_allocate(struct ion_heap *heap, struct ion_buffer *buffer,
			    unsigned long len,
			    unsigned long flags)
{
	struct ion_cma_heap *cma_heap = to_cma_heap(heap);
	struct sg_table *table;
	struct page *pages;
	unsigned long size = PAGE_ALIGN(len);
	unsigned long nr_pages = size >> PAGE_SHIFT;
	unsigned long align = get_order(size);
	int ret;

	if (flags & ~ION_FLAG_CACHED)
		return -EINVAL;

	if (align > CONFIG_CMA_ALIGNMENT)
		align = CONFIG_CMA_ALIGNMENT;

	pages = cma_alloc(cma_heap->cma, nr_pages, align, false);
	if (!pages)
		return -ENOMEM;

	if (PageHighMem(pages)) {
		unsigned long nr_clear_pages = nr_pages;
		struct page *page = pages;

		while (nr_clear_pages > 0) {
			void *vaddr = kmap_atomic(page);

			memset(vaddr, 0, PAGE_SIZE);
			kunmap_atomic(vaddr);
			page++;
			nr_clear_pages--;
		}
	} else {
		memset(page_address(pages), 0, size);
	}

	table = kmalloc(sizeof(*table), GFP_KERNEL);
	if (!table)
		goto err;

	ret = sg_alloc_table(table, 1, GFP_KERNEL);
	if (ret)
		goto free_mem;

	sg_set_page(table->sgl, pages, size, 0);

	buffer->priv_virt = pages;
	buffer->sg_table = table;

	ion_buffer_prep_noncached(buffer);

	return 0;

free_mem:
	kfree(table);
err:
	cma_release(cma_heap->cma, pages, nr_pages);
	return -ENOMEM;
}

static void ion_cma_free(struct ion_buffer *buffer)
{
	struct ion_cma_heap *cma_heap = to_cma_heap(buffer->heap);
	struct page *pages = buffer->priv_virt;
	unsigned long nr_pages = PAGE_ALIGN(buffer->size) >> PAGE_SHIFT;

	/* release memory */
	cma_release(cma_heap->cma, pages, nr_pages);
	/* release sg table */
	sg_free_table(buffer->sg_table);
	kfree(buffer->sg_table);
}

static struct ion_heap_ops ion_cma_ops = {
	.allocate = ion_cma_allocate,
	.free = ion_cma_free,
};

static int __ion_add_cma_heap(struct cma *cma, void *data)
{
	static const struct {
		const char *pool_name;
		const char *heap_name;
		unsigned int heap_id;
	} heaps[] = {
		{ "qseecom_region", "qsecom", BIT(27) },
		{ "user_contig_region", "user_contig", BIT(26) },
		{ "qseecom_ta_region", "qsecom_ta", BIT(19) },
	};
	int *cma_nr = data;
	struct ion_cma_heap *cma_heap;
	const char *pool_name = cma_get_name(cma);
	unsigned int i;
	int ret;

	if (!pool_name)
		return 0;
	for (i = 0; i < ARRAY_SIZE(heaps); i++)
		if (!strcmp(pool_name, heaps[i].pool_name))
			break;
	if (i == ARRAY_SIZE(heaps))
		return 0;
	if (*cma_nr >= ARRAY_SIZE(cma_heaps))
		return -EINVAL;

	cma_heap = &cma_heaps[*cma_nr];
	cma_heap->heap.ops = &ion_cma_ops;
	cma_heap->heap.type = ION_HEAP_TYPE_DMA;
	cma_heap->heap.name = heaps[i].heap_name;
	cma_heap->heap.id = heaps[i].heap_id;
	cma_heap->cma = cma;

	ret = ion_device_add_heap(&cma_heap->heap);
	if (ret)
		return ret;

	++*cma_nr;
	return 0;
}


#define ION_FLAG_CP_CDSP	BIT(29)
#define ION_FLAG_SECURE		BIT(31)

struct ion_secure_cdsp_heap {
	struct ion_heap heap;
	struct gen_pool *pool;
	struct mutex assign_lock;
	phys_addr_t base;
	size_t size;
	bool assigned;
} secure_cdsp_heap;

static int ion_sc_zero_region(phys_addr_t base, size_t size)
{
	static const size_t chunk = SZ_4M;
	size_t off;

	for (off = 0; off < size; off += chunk) {
		size_t len = min(chunk, size - off);
		void *va = memremap(base + off, len, MEMREMAP_WC);

		if (!va)
			return -ENOMEM;
		memset(va, 0, len);
		memunmap(va);
	}
	return 0;
}

static int ion_sc_ensure_assigned(struct ion_secure_cdsp_heap *sc)
{
	struct qcom_scm_vmperm dst = {
		.vmid = QCOM_SCM_VMID_CP_CDSP,
		.perm = QCOM_SCM_PERM_RWX,
	};
	u64 src = BIT_ULL(QCOM_SCM_VMID_HLOS);
	int ret;

	if (smp_load_acquire(&sc->assigned))
		return 0;

	mutex_lock(&sc->assign_lock);
	if (sc->assigned) {
		mutex_unlock(&sc->assign_lock);
		return 0;
	}
	if (!qcom_scm_is_available()) {
		mutex_unlock(&sc->assign_lock);
		return -EPROBE_DEFER;
	}

	ret = ion_sc_zero_region(sc->base, sc->size);
	if (ret) {
		pr_err("ion_cma_heap: failed to zero secure_cdsp [%pa +%#zx]: %d\n",
		       &sc->base, sc->size, ret);
		mutex_unlock(&sc->assign_lock);
		return ret;
	}

	ret = qcom_scm_assign_mem(sc->base, sc->size, &src, &dst, 1);
	if (ret) {
		pr_err("ion_cma_heap: failed to assign secure_cdsp [%pa +%#zx] to VMID_CP_CDSP(0x%x): %d\n",
		       &sc->base, sc->size, QCOM_SCM_VMID_CP_CDSP, ret);
		mutex_unlock(&sc->assign_lock);
		return ret;
	}

	smp_store_release(&sc->assigned, true);
	pr_info("ion_cma_heap: assigned secure_cdsp [%pa +%#zx] to VMID_CP_CDSP(0x%x) RWX\n",
		&sc->base, sc->size, QCOM_SCM_VMID_CP_CDSP);
	mutex_unlock(&sc->assign_lock);
	return 0;
}

static int ion_sc_attach(struct dma_buf *dmabuf, struct dma_buf_attachment *att)
{
	struct ion_buffer *buf = dmabuf->priv;
	phys_addr_t paddr = (phys_addr_t)(uintptr_t)buf->priv_virt;
	struct sg_table *table = kzalloc(sizeof(*table), GFP_KERNEL);
	int ret;

	if (!table)
		return -ENOMEM;
	ret = sg_alloc_table(table, 1, GFP_KERNEL);
	if (ret) {
		kfree(table);
		return ret;
	}
	sg_set_page(table->sgl, phys_to_page(paddr), buf->size, 0);
	sg_dma_address(table->sgl) = paddr;
	sg_dma_len(table->sgl) = buf->size;
	att->priv = table;
	return 0;
}

static void ion_sc_detach(struct dma_buf *dmabuf, struct dma_buf_attachment *att)
{
	struct sg_table *table = att->priv;

	if (!table)
		return;
	sg_free_table(table);
	kfree(table);
	att->priv = NULL;
}

static struct sg_table *ion_sc_map(struct dma_buf_attachment *att, enum dma_data_direction dir)
{
	return att->priv;
}

static void ion_sc_unmap(struct dma_buf_attachment *att, struct sg_table *t, enum dma_data_direction dir) {}
static int ion_sc_cpu_noop(struct dma_buf *dmabuf, enum dma_data_direction dir) { return 0; }
static int ion_sc_mmap_deny(struct dma_buf *dmabuf, struct vm_area_struct *vma) { return -EPERM; }
static int ion_sc_vmap_deny(struct dma_buf *dmabuf, struct iosys_map *map) { return -EPERM; }

static int ion_sc_allocate(struct ion_heap *heap, struct ion_buffer *buf,
			   unsigned long len, unsigned long flags)
{
	struct ion_secure_cdsp_heap *sc = container_of(heap, struct ion_secure_cdsp_heap, heap);
	unsigned long size = PAGE_ALIGN(len);
	unsigned long addr;
	struct sg_table *table;
	int ret;

	if (flags & ~(ION_FLAG_SECURE | ION_FLAG_CP_CDSP))
		return -EINVAL;
	if (!sc->pool || !size || size > sc->size)
		return -ENOMEM;
	ret = ion_sc_ensure_assigned(sc);
	if (ret)
		return ret;
	addr = gen_pool_alloc(sc->pool, size);
	if (!addr)
		return -ENOMEM;
	table = kmalloc(sizeof(*table), GFP_KERNEL);
	if (!table) {
		gen_pool_free(sc->pool, addr, size);
		return -ENOMEM;
	}
	ret = sg_alloc_table(table, 1, GFP_KERNEL);
	if (ret) {
		kfree(table);
		gen_pool_free(sc->pool, addr, size);
		return ret;
	}
	sg_set_page(table->sgl, phys_to_page(addr), size, 0);
	sg_dma_address(table->sgl) = addr;
	sg_dma_len(table->sgl) = size;
	buf->priv_virt = (void *)(uintptr_t)addr;
	buf->sg_table = table;
	return 0;
}

static void ion_sc_free(struct ion_buffer *buf)
{
	struct ion_secure_cdsp_heap *sc = container_of(buf->heap, struct ion_secure_cdsp_heap, heap);

	if (sc->pool && buf->priv_virt)
		gen_pool_free(sc->pool, (unsigned long)(uintptr_t)buf->priv_virt, PAGE_ALIGN(buf->size));
	if (buf->sg_table) {
		sg_free_table(buf->sg_table);
		kfree(buf->sg_table);
	}
}

static struct ion_heap_ops ion_sc_ops = {
	.allocate = ion_sc_allocate,
	.free = ion_sc_free,
};

static void __init ion_add_secure_cdsp_heap(void)
{
	struct device_node *qsee_np, *rmem_np;
	struct resource res;
	int ret;

	qsee_np = of_find_compatible_node(NULL, NULL, "qcom,qseecom");
	if (!qsee_np)
		return;
	rmem_np = of_parse_phandle(qsee_np, "cdsp_secure_mem", 0);
	of_node_put(qsee_np);
	if (!rmem_np)
		return;
	ret = of_address_to_resource(rmem_np, 0, &res);
	of_node_put(rmem_np);
	if (ret || !resource_size(&res))
		return;
	secure_cdsp_heap.pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!secure_cdsp_heap.pool)
		return;
	ret = gen_pool_add(secure_cdsp_heap.pool, res.start, resource_size(&res), -1);
	if (ret) {
		gen_pool_destroy(secure_cdsp_heap.pool);
		secure_cdsp_heap.pool = NULL;
		return;
	}
	mutex_init(&secure_cdsp_heap.assign_lock);
	secure_cdsp_heap.base = res.start;
	secure_cdsp_heap.size = resource_size(&res);
	secure_cdsp_heap.assigned = false;
	secure_cdsp_heap.heap.ops = &ion_sc_ops;
	secure_cdsp_heap.heap.type = ION_HEAP_TYPE_CUSTOM;
	secure_cdsp_heap.heap.name = "secure_cdsp";
	secure_cdsp_heap.heap.id = BIT(14);
	secure_cdsp_heap.heap.buf_ops.attach = ion_sc_attach;
	secure_cdsp_heap.heap.buf_ops.detach = ion_sc_detach;
	secure_cdsp_heap.heap.buf_ops.map_dma_buf = ion_sc_map;
	secure_cdsp_heap.heap.buf_ops.unmap_dma_buf = ion_sc_unmap;
	secure_cdsp_heap.heap.buf_ops.begin_cpu_access = ion_sc_cpu_noop;
	secure_cdsp_heap.heap.buf_ops.end_cpu_access = ion_sc_cpu_noop;
	secure_cdsp_heap.heap.buf_ops.mmap = ion_sc_mmap_deny;
	secure_cdsp_heap.heap.buf_ops.vmap = ion_sc_vmap_deny;
	ret = ion_device_add_heap(&secure_cdsp_heap.heap);
	if (ret) {
		pr_err("ion_cma_heap: failed to add secure_cdsp heap id=14: %d\n", ret);
		gen_pool_destroy(secure_cdsp_heap.pool);
		secure_cdsp_heap.pool = NULL;
		return;
	}
	pr_info("ion_cma_heap: registered secure_cdsp heap id=14 [%pa..%pa] (%zu MiB)\n",
		&res.start, &res.end, (size_t)(resource_size(&res) >> 20));
	if (qcom_scm_is_available())
		ion_sc_ensure_assigned(&secure_cdsp_heap);
}

static int __init ion_cma_heap_init(void)
{
	int ret;
	int nr = 0;

	if (!of_machine_is_compatible("qcom,sm8250"))
		return -ENODEV;

	ret = cma_for_each_area(__ion_add_cma_heap, &nr);
	if (!ret && nr != ARRAY_SIZE(cma_heaps))
		ret = -ENODEV;
	if (ret) {
		while (nr > 0) {
			struct ion_cma_heap *heap = &cma_heaps[--nr];

			ion_device_remove_heap(&heap->heap);
			heap->cma = NULL;
		}
		return ret;
	}

	ion_add_secure_cdsp_heap();
	return 0;
}

static void __exit ion_cma_heap_exit(void)
{
	int nr;

	if (secure_cdsp_heap.pool) {
		ion_device_remove_heap(&secure_cdsp_heap.heap);
		if (secure_cdsp_heap.assigned) {
			struct qcom_scm_vmperm dst = {
				.vmid = QCOM_SCM_VMID_HLOS,
				.perm = QCOM_SCM_PERM_RWX,
			};
			u64 src = BIT_ULL(QCOM_SCM_VMID_CP_CDSP);

			qcom_scm_assign_mem(secure_cdsp_heap.base,
					    secure_cdsp_heap.size,
					    &src, &dst, 1);
			secure_cdsp_heap.assigned = false;
		}
		gen_pool_destroy(secure_cdsp_heap.pool);
		secure_cdsp_heap.pool = NULL;
	}

	for (nr = 0; nr < ARRAY_SIZE(cma_heaps) && cma_heaps[nr].cma; nr++)
		ion_device_remove_heap(&cma_heaps[nr].heap);
}

module_init(ion_cma_heap_init);
module_exit(ion_cma_heap_exit);
MODULE_LICENSE("GPL v2");
