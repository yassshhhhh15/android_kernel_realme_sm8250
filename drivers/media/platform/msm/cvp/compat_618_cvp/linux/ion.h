#ifndef _CVP_COMPAT_618_ION_H_
#define _CVP_COMPAT_618_ION_H_

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/fs.h>

#define ION_SYSTEM_HEAP_ID	0
#define ION_ADSP_HEAP_ID	1
#define ION_SECURE_HEAP_ID	2
#define ION_HEAP(bit)		(1U << (bit))

#define ION_FLAG_CACHED		1
#define ION_FLAG_SECURE		(1U << 31)
#define ION_FLAG_CP_NON_PIXEL	(1U << 26)
#define ION_FLAG_CP_CAMERA	(1U << 25)
#define ION_FLAG_CP_PIXEL	(1U << 24)

static inline struct dma_buf *ion_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	struct dma_heap *heap = NULL;
	struct dma_buf *dbuf;

	if (!(flags & ION_FLAG_CACHED))
		heap = dma_heap_find("system-uncached");
	if (IS_ERR_OR_NULL(heap))
		heap = dma_heap_find("system");
	if (IS_ERR_OR_NULL(heap))
		return ERR_PTR(-ENODEV);

	dbuf = dma_heap_buffer_alloc(heap, len, O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	return dbuf;
}

#endif
