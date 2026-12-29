// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2018, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/idr.h>
#include <linux/ion.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/sort.h>
#include <linux/of_platform.h>
#include <linux/esoc_client.h>
#include <linux/rpmsg.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <uapi/misc/fastrpc.h>
#include <linux/of_reserved_mem.h>
#include <linux/qcom_pcie_rc.h>

#define ADSP_DOMAIN_ID (0)
#define MDSP_DOMAIN_ID (1)
#define SDSP_DOMAIN_ID (2)
#define CDSP_DOMAIN_ID (3)
#define GDSP_DOMAIN_ID (4)
#define FASTRPC_MAX_SESSIONS	14
#define FASTRPC_MAX_VMIDS	16
#define FASTRPC_ALIGN		128
#define FASTRPC_MAX_FDLIST	16
#define FASTRPC_MAX_CRCLIST	64
#define FASTRPC_PHYS(p)	((p) & 0xffffffff)
#define FASTRPC_CTX_MAX (256)
#define FASTRPC_INIT_HANDLE	1
#define FASTRPC_DSP_UTILITIES_HANDLE	2
#define FASTRPC_CTXID_MASK (0xFF0)
#define INIT_FILELEN_MAX (2 * 1024 * 1024)
#define INIT_FILE_NAMELEN_MAX (128)
#define FASTRPC_DEVICE_NAME	"fastrpc"

/* Add memory to static PD pool, protection thru XPU */
#define ADSP_MMAP_HEAP_ADDR  4
/* MAP static DMA buffer on DSP User PD */
#define ADSP_MMAP_DMA_BUFFER  6
/* Add memory to static PD pool, protection thru hypervisor */
#define ADSP_MMAP_REMOTE_HEAP_ADDR  8
/* Add memory to userPD pool, for user heap */
#define ADSP_MMAP_ADD_PAGES 0x1000
/* Add memory to userPD pool, for LLC heap */
#define ADSP_MMAP_ADD_PAGES_LLC 0x3000

#define DSP_UNSUPPORTED_API (0x80000414)
/* MAX NUMBER of DSP ATTRIBUTES SUPPORTED */
#define FASTRPC_MAX_DSP_ATTRIBUTES (256)
#define FASTRPC_MAX_DSP_ATTRIBUTES_LEN (sizeof(u32) * FASTRPC_MAX_DSP_ATTRIBUTES)

/* Retrives number of input buffers from the scalars parameter */
#define REMOTE_SCALARS_INBUFS(sc)	(((sc) >> 16) & 0x0ff)

/* Retrives number of output buffers from the scalars parameter */
#define REMOTE_SCALARS_OUTBUFS(sc)	(((sc) >> 8) & 0x0ff)

/* Retrives number of input handles from the scalars parameter */
#define REMOTE_SCALARS_INHANDLES(sc)	(((sc) >> 4) & 0x0f)

/* Retrives number of output handles from the scalars parameter */
#define REMOTE_SCALARS_OUTHANDLES(sc)	((sc) & 0x0f)

#define REMOTE_SCALARS_LENGTH(sc)	(REMOTE_SCALARS_INBUFS(sc) +   \
					 REMOTE_SCALARS_OUTBUFS(sc) +  \
					 REMOTE_SCALARS_INHANDLES(sc)+ \
					 REMOTE_SCALARS_OUTHANDLES(sc))
#define FASTRPC_BUILD_SCALARS(attr, method, in, out, oin, oout)  \
				(((attr & 0x07) << 29) |		\
				((method & 0x1f) << 24) |	\
				((in & 0xff) << 16) |		\
				((out & 0xff) <<  8) |		\
				((oin & 0x0f) <<  4) |		\
				(oout & 0x0f))

#define FASTRPC_SCALARS(method, in, out) \
		FASTRPC_BUILD_SCALARS(0, method, in, out, 0, 0)

#define FASTRPC_CREATE_PROCESS_NARGS	6
#define FASTRPC_CREATE_STATIC_PROCESS_NARGS	3
/* Remote Method id table */
#define FASTRPC_RMID_INIT_ATTACH	0
#define FASTRPC_RMID_INIT_RELEASE	1
#define FASTRPC_RMID_INIT_MMAP		4
#define FASTRPC_RMID_INIT_MUNMAP	5
#define FASTRPC_RMID_INIT_CREATE	6
#define FASTRPC_RMID_INIT_CREATE_ATTR	7
#define FASTRPC_RMID_INIT_CREATE_STATIC	8
#define FASTRPC_RMID_INIT_MEM_MAP      10
#define FASTRPC_RMID_INIT_MEM_UNMAP    11

/* Protection Domain(PD) ids */
#define ROOT_PD		(0)
#define USER_PD		(1)
#define SENSORS_PD	(2)

#define miscdev_to_fdevice(d) container_of(d, struct fastrpc_device, miscdev)

struct fastrpc_phy_page {
	dma_addr_t addr;	/* dma address */
	u64 size;		/* size of contiguous region */
};

struct fastrpc_invoke_buf {
	u32 num;		/* number of contiguous regions */
	u32 pgidx;		/* index to start of contiguous region */
};

struct fastrpc_remote_dmahandle {
	s32 fd;		/* dma handle fd */
	u32 offset;	/* dma handle offset */
	u32 len;	/* dma handle length */
};

struct fastrpc_remote_buf {
	u64 pv;		/* buffer pointer */
	u64 len;	/* length of buffer */
};

union fastrpc_remote_arg {
	struct fastrpc_remote_buf buf;
	struct fastrpc_remote_dmahandle dma;
};

struct fastrpc_mmap_rsp_msg {
	u64 vaddr;
};

struct fastrpc_mmap_req_msg {
	s32 client_id;
	u32 flags;
	u64 vaddr;
	s32 num;
};

struct fastrpc_mem_map_req_msg {
	s32 client_id;
	s32 fd;
	s32 offset;
	u32 flags;
	u64 vaddrin;
	s32 num;
	s32 data_len;
};

struct fastrpc_munmap_req_msg {
	s32 client_id;
	u64 vaddr;
	u64 size;
};

struct fastrpc_mem_unmap_req_msg {
	s32 client_id;
	s32 fd;
	u64 vaddrin;
	u64 len;
};

struct fastrpc_msg {
	int client_id;		/* process client id */
	int tid;		/* thread id */
	u64 ctx;		/* invoke caller context */
	u32 handle;	/* handle to invoke */
	u32 sc;		/* scalars structure describing the data */
	dma_addr_t addr;	/* dma address */
	u64 size;		/* size of contiguous region */
};

struct fastrpc_invoke_rsp {
	u64 ctx;		/* invoke caller context */
	int retval;		/* invoke return value */
};

struct fastrpc_buf_overlap {
	u64 start;
	u64 end;
	int raix;
	u64 mstart;
	u64 mend;
	u64 offset;
};

struct fastrpc_buf {
	struct fastrpc_user *fl;
	struct dma_buf *dmabuf;
	struct device *dev;
	void *virt;
	dma_addr_t dma_addr;
	u64 size;
	/* Lock for dma buf attachments */
	struct mutex lock;
	struct list_head attachments;
	/* mmap support */
	struct list_head node; /* list of user requested mmaps */
	uintptr_t raddr;
	u32 flags;
	unsigned long dma_attrs;
};

struct fastrpc_dma_buf_attachment {
	struct device *dev;
	struct sg_table sgt;
	struct list_head node;
};

struct fastrpc_map {
	struct list_head node;
	struct fastrpc_user *fl;
	int fd;
	struct dma_buf *buf;
	struct sg_table *table;
	struct dma_buf_attachment *attach;
	dma_addr_t dma_addr;
	u64 size;
	void *va;
	u64 len;
	u64 raddr;
	u32 attr;
	struct kref refcount;
};

struct fastrpc_invoke_ctx {
	int nscalars;
	int nbufs;
	int retval;
	int pid;
	int client_id;
	u32 sc;
	u32 *crc;
	u64 ctxid;
	u64 msg_sz;
	struct kref refcount;
	struct list_head node; /* list of ctxs */
	struct completion work;
	struct work_struct put_work;
	struct fastrpc_msg msg;
	struct fastrpc_user *fl;
	union fastrpc_remote_arg *rpra;
	struct fastrpc_map **maps;
	struct fastrpc_buf *buf;
	struct fastrpc_invoke_args *args;
	struct fastrpc_buf_overlap *olaps;
	struct fastrpc_channel_ctx *cctx;
};

struct fastrpc_session_ctx {
	struct device *dev;
	int sid;
	bool used;
	bool valid;
};

struct fastrpc_channel_ctx {
	int domain_id;
	int sesscount;
	int vmcount;
	struct qcom_scm_vmperm vmperms[FASTRPC_MAX_VMIDS];
	struct rpmsg_device *rpdev;
	struct fastrpc_session_ctx session[FASTRPC_MAX_SESSIONS];
	spinlock_t lock;
	struct idr ctx_idr;
	struct list_head users;
	struct kref refcount;
	/* Flag if dsp attributes are cached */
	bool valid_attributes;
	/* Flag if audio PD init mem was allocated */
	bool audio_init_mem;
	/* Audio PD reserved remote heap region */
	phys_addr_t remote_heap_addr;
	u64 remote_heap_size;
	struct fastrpc_buf *remote_heap;
	struct list_head rh_mmaps;
	u32 dsp_attributes[FASTRPC_MAX_DSP_ATTRIBUTES];
	struct fastrpc_device *secure_fdevice;
	struct fastrpc_device *fdevice;
	struct fastrpc_device *legacy_fdevice[2];
	struct list_head invoke_interrupted_mmaps;
	bool secure;
	bool unsigned_support;
	u64 dma_mask;
};

struct fastrpc_device {
	struct fastrpc_channel_ctx *cctx;
	struct miscdevice miscdev;
	bool secure;
};

struct fastrpc_user {
	struct list_head user;
	struct list_head maps;
	struct list_head pending;
	struct list_head interrupted;
	struct list_head mmaps;

	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_session_ctx *sctx;
	struct fastrpc_buf *init_mem;

	int client_id;
	int pd;
	bool is_secure_dev;
	/* Lock for lists */
	spinlock_t lock;
	/* lock for allocations */
	struct mutex mutex;
	/* Reference count */
	struct kref refcount;
};

static void fastrpc_free_map(struct kref *ref)
{
	struct fastrpc_map *map;

	map = container_of(ref, struct fastrpc_map, refcount);

	if (map->table) {
		if (map->attr & FASTRPC_ATTR_SECUREMAP) {
			struct qcom_scm_vmperm perm;
			int vmid = map->fl->cctx->vmperms[0].vmid;
			u64 src_perms = BIT(QCOM_SCM_VMID_HLOS) | BIT(vmid);
			int err = 0;

			perm.vmid = QCOM_SCM_VMID_HLOS;
			perm.perm = QCOM_SCM_PERM_RWX;
			err = qcom_scm_assign_mem(map->dma_addr, map->len,
				&src_perms, &perm, 1);
			if (err) {
				dev_err(map->fl->sctx->dev,
					"Failed to assign memory dma_addr %pad size 0x%llx err %d\n",
					&map->dma_addr, map->len, err);
				return;
			}
		}
		dma_buf_unmap_attachment_unlocked(map->attach, map->table,
						  DMA_BIDIRECTIONAL);
		dma_buf_detach(map->buf, map->attach);
		dma_buf_put(map->buf);
	}

	if (map->fl) {
		spin_lock(&map->fl->lock);
		list_del(&map->node);
		spin_unlock(&map->fl->lock);
		map->fl = NULL;
	}

	kfree(map);
}

static void fastrpc_map_put(struct fastrpc_map *map)
{
	if (map)
		kref_put(&map->refcount, fastrpc_free_map);
}

static int fastrpc_map_get(struct fastrpc_map *map)
{
	if (!map)
		return -ENOENT;

	return kref_get_unless_zero(&map->refcount) ? 0 : -ENOENT;
}


static int fastrpc_map_lookup(struct fastrpc_user *fl, int fd,
			    struct fastrpc_map **ppmap, bool take_ref)
{
	struct fastrpc_map *map = NULL;
	struct dma_buf *buf;
	int ret = -ENOENT;

	buf = dma_buf_get(fd);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	spin_lock(&fl->lock);
	list_for_each_entry(map, &fl->maps, node) {
		if (map->fd != fd || map->buf != buf)
			continue;

		if (take_ref) {
			ret = fastrpc_map_get(map);
			if (ret)
				break;
		}

		*ppmap = map;
		ret = 0;
		break;
	}
	spin_unlock(&fl->lock);

	dma_buf_put(buf);

	return ret;
}

static void fastrpc_buf_free(struct fastrpc_buf *buf)
{
	dma_free_attrs(buf->dev, buf->size, buf->virt,
		       FASTRPC_PHYS(buf->dma_addr), buf->dma_attrs);
	kfree(buf);
}

static int __fastrpc_buf_alloc_attrs(struct fastrpc_user *fl,
				     struct device *dev, u64 size,
				     unsigned long dma_attrs,
				     struct fastrpc_buf **obuf)
{
	struct fastrpc_buf *buf;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	INIT_LIST_HEAD(&buf->attachments);
	INIT_LIST_HEAD(&buf->node);
	mutex_init(&buf->lock);

	buf->fl = fl;
	buf->virt = NULL;
	buf->dma_addr = 0;
	buf->size = size;
	buf->dev = dev;
	buf->raddr = 0;
	buf->dma_attrs = dma_attrs;

	buf->virt = dma_alloc_attrs(dev, buf->size, &buf->dma_addr,
				    GFP_KERNEL, dma_attrs);
	if (!buf->virt) {
		mutex_destroy(&buf->lock);
		kfree(buf);
		return -ENOMEM;
	}

	*obuf = buf;

	return 0;
}

static int __fastrpc_buf_alloc(struct fastrpc_user *fl, struct device *dev,
			     u64 size, struct fastrpc_buf **obuf)
{
	return __fastrpc_buf_alloc_attrs(fl, dev, size, 0, obuf);
}

static int fastrpc_buf_alloc(struct fastrpc_user *fl, struct device *dev,
			     u64 size, struct fastrpc_buf **obuf)
{
	int ret;
	struct fastrpc_buf *buf;

	ret = __fastrpc_buf_alloc(fl, dev, size, obuf);
	if (ret)
		return ret;

	buf = *obuf;

	if (fl->sctx && fl->sctx->sid)
		buf->dma_addr += ((u64)fl->sctx->sid << 32);

	return 0;
}

static int fastrpc_remote_heap_alloc(struct fastrpc_user *fl, struct device *dev,
				     u64 size, struct fastrpc_buf **obuf)
{
	struct device *rdev = &fl->cctx->rpdev->dev;

	return  __fastrpc_buf_alloc(fl, rdev, size, obuf);
}

static int fastrpc_rh_mmap_buf_alloc(struct fastrpc_user *fl, u64 size,
				     struct fastrpc_buf **obuf)
{
	struct rpmsg_device *rpdev = READ_ONCE(fl->cctx->rpdev);

	if (!rpdev)
		return -EPIPE;

	return __fastrpc_buf_alloc_attrs(fl, &rpdev->dev, size,
					 DMA_ATTR_NO_KERNEL_MAPPING, obuf);
}

static int fastrpc_rh_assign_to_dsp(struct fastrpc_channel_ctx *cctx,
				    phys_addr_t addr, u64 size)
{
	u64 src_perms = BIT(QCOM_SCM_VMID_HLOS);

	if (!cctx->vmcount)
		return -EINVAL;

	return qcom_scm_assign_mem(addr, size, &src_perms,
				   cctx->vmperms, cctx->vmcount);
}

static int fastrpc_rh_unassign_to_hlos(struct fastrpc_channel_ctx *cctx,
				       phys_addr_t addr, u64 size)
{
	struct qcom_scm_vmperm dst_perms = {
		.vmid = QCOM_SCM_VMID_HLOS,
		.perm = QCOM_SCM_PERM_RWX,
	};
	u64 src_perms = 0;
	int i;

	if (!cctx->vmcount)
		return 0;

	for (i = 0; i < cctx->vmcount; i++)
		src_perms |= BIT(cctx->vmperms[i].vmid);

	return qcom_scm_assign_mem(addr, size, &src_perms, &dst_perms, 1);
}

static void fastrpc_channel_ctx_free(struct kref *ref)
{
	struct fastrpc_channel_ctx *cctx;

	cctx = container_of(ref, struct fastrpc_channel_ctx, refcount);

	idr_destroy(&cctx->ctx_idr);
	kfree(cctx);
}

static void fastrpc_channel_ctx_get(struct fastrpc_channel_ctx *cctx)
{
	kref_get(&cctx->refcount);
}

static void fastrpc_channel_ctx_put(struct fastrpc_channel_ctx *cctx)
{
	kref_put(&cctx->refcount, fastrpc_channel_ctx_free);
}

static void fastrpc_context_put(struct fastrpc_invoke_ctx *ctx);

static void fastrpc_user_free(struct kref *ref)
{
	struct fastrpc_user *fl = container_of(ref, struct fastrpc_user, refcount);
	struct fastrpc_invoke_ctx *ctx, *n;
	struct fastrpc_map *map, *m;
	struct fastrpc_buf *buf, *b;

	if (fl->init_mem)
		fastrpc_buf_free(fl->init_mem);

	list_for_each_entry_safe(ctx, n, &fl->pending, node) {
		list_del_init(&ctx->node);
		fastrpc_context_put(ctx);
	}

	list_for_each_entry_safe(ctx, n, &fl->interrupted, node) {
		list_del_init(&ctx->node);
		fastrpc_context_put(ctx);
	}

	list_for_each_entry_safe(map, m, &fl->maps, node)
		fastrpc_map_put(map);

	list_for_each_entry_safe(buf, b, &fl->mmaps, node) {
		list_del(&buf->node);
		fastrpc_buf_free(buf);
	}

	fastrpc_channel_ctx_put(fl->cctx);
	mutex_destroy(&fl->mutex);
	kfree(fl);
}

static void fastrpc_user_get(struct fastrpc_user *fl)
{
	kref_get(&fl->refcount);
}

static void fastrpc_user_put(struct fastrpc_user *fl)
{
	kref_put(&fl->refcount, fastrpc_user_free);
}

static void fastrpc_context_free(struct kref *ref)
{
	struct fastrpc_invoke_ctx *ctx;
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_user *fl;
	unsigned long flags;
	int i;

	ctx = container_of(ref, struct fastrpc_invoke_ctx, refcount);
	cctx = ctx->cctx;
	fl = ctx->fl;

	for (i = 0; i < ctx->nbufs; i++)
		fastrpc_map_put(ctx->maps[i]);

	if (ctx->buf)
		fastrpc_buf_free(ctx->buf);

	spin_lock_irqsave(&cctx->lock, flags);
	idr_remove(&cctx->ctx_idr, ctx->ctxid >> 4);
	spin_unlock_irqrestore(&cctx->lock, flags);

	kfree(ctx->maps);
	kfree(ctx->olaps);
	kfree(ctx);

	/* Release the reference taken in fastrpc_context_alloc() */
	fastrpc_user_put(fl);
	fastrpc_channel_ctx_put(cctx);
}

static void fastrpc_context_get(struct fastrpc_invoke_ctx *ctx)
{
	kref_get(&ctx->refcount);
}

static void fastrpc_context_put(struct fastrpc_invoke_ctx *ctx)
{
	kref_put(&ctx->refcount, fastrpc_context_free);
}

static void fastrpc_context_put_wq(struct work_struct *work)
{
	struct fastrpc_invoke_ctx *ctx =
			container_of(work, struct fastrpc_invoke_ctx, put_work);

	fastrpc_context_put(ctx);
}

#define CMP(aa, bb) ((aa) == (bb) ? 0 : (aa) < (bb) ? -1 : 1)
static int olaps_cmp(const void *a, const void *b)
{
	struct fastrpc_buf_overlap *pa = (struct fastrpc_buf_overlap *)a;
	struct fastrpc_buf_overlap *pb = (struct fastrpc_buf_overlap *)b;
	/* sort with lowest starting buffer first */
	int st = CMP(pa->start, pb->start);
	/* sort with highest ending buffer first */
	int ed = CMP(pb->end, pa->end);

	return st == 0 ? ed : st;
}

static void fastrpc_get_buff_overlaps(struct fastrpc_invoke_ctx *ctx)
{
	u64 max_end = 0;
	int i;

	for (i = 0; i < ctx->nbufs; ++i) {
		ctx->olaps[i].start = ctx->args[i].ptr;
		ctx->olaps[i].end = ctx->olaps[i].start + ctx->args[i].length;
		ctx->olaps[i].raix = i;
	}

	sort(ctx->olaps, ctx->nbufs, sizeof(*ctx->olaps), olaps_cmp, NULL);

	for (i = 0; i < ctx->nbufs; ++i) {
		/* Falling inside previous range */
		if (ctx->olaps[i].start < max_end) {
			ctx->olaps[i].mstart = max_end;
			ctx->olaps[i].mend = ctx->olaps[i].end;
			ctx->olaps[i].offset = max_end - ctx->olaps[i].start;

			if (ctx->olaps[i].end > max_end) {
				max_end = ctx->olaps[i].end;
			} else {
				ctx->olaps[i].mend = 0;
				ctx->olaps[i].mstart = 0;
			}

		} else  {
			ctx->olaps[i].mend = ctx->olaps[i].end;
			ctx->olaps[i].mstart = ctx->olaps[i].start;
			ctx->olaps[i].offset = 0;
			max_end = ctx->olaps[i].end;
		}
	}
}

static struct fastrpc_invoke_ctx *fastrpc_context_alloc(
			struct fastrpc_user *user, u32 kernel, u32 sc,
			struct fastrpc_invoke_args *args)
{
	struct fastrpc_channel_ctx *cctx = user->cctx;
	struct fastrpc_invoke_ctx *ctx = NULL;
	unsigned long flags;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&ctx->node);
	ctx->fl = user;
	ctx->nscalars = REMOTE_SCALARS_LENGTH(sc);
	ctx->nbufs = REMOTE_SCALARS_INBUFS(sc) +
		     REMOTE_SCALARS_OUTBUFS(sc);

	if (ctx->nscalars) {
		ctx->maps = kcalloc(ctx->nscalars,
				    sizeof(*ctx->maps), GFP_KERNEL);
		if (!ctx->maps) {
			kfree(ctx);
			return ERR_PTR(-ENOMEM);
		}
		ctx->olaps = kcalloc(ctx->nscalars,
				    sizeof(*ctx->olaps), GFP_KERNEL);
		if (!ctx->olaps) {
			kfree(ctx->maps);
			kfree(ctx);
			return ERR_PTR(-ENOMEM);
		}
		ctx->args = args;
		fastrpc_get_buff_overlaps(ctx);
	}

	/* Released in fastrpc_context_put() */
	fastrpc_channel_ctx_get(cctx);
	/* Take a reference to user, released in fastrpc_context_free() */
	fastrpc_user_get(user);

	ctx->sc = sc;
	ctx->retval = -1;
	ctx->pid = current->pid;
	ctx->client_id = user->client_id;
	ctx->cctx = cctx;
	init_completion(&ctx->work);
	INIT_WORK(&ctx->put_work, fastrpc_context_put_wq);

	spin_lock(&user->lock);
	list_add_tail(&ctx->node, &user->pending);
	spin_unlock(&user->lock);

	spin_lock_irqsave(&cctx->lock, flags);
	ret = idr_alloc_cyclic(&cctx->ctx_idr, ctx, 1,
			       FASTRPC_CTX_MAX, GFP_ATOMIC);
	if (ret < 0) {
		spin_unlock_irqrestore(&cctx->lock, flags);
		goto err_idr;
	}
	ctx->ctxid = ret << 4;
	spin_unlock_irqrestore(&cctx->lock, flags);

	kref_init(&ctx->refcount);

	return ctx;
err_idr:
	spin_lock(&user->lock);
	list_del(&ctx->node);
	spin_unlock(&user->lock);
	fastrpc_user_put(user);
	fastrpc_channel_ctx_put(cctx);
	kfree(ctx->maps);
	kfree(ctx->olaps);
	kfree(ctx);

	return ERR_PTR(ret);
}

static struct sg_table *
fastrpc_map_dma_buf(struct dma_buf_attachment *attachment,
		    enum dma_data_direction dir)
{
	struct fastrpc_dma_buf_attachment *a = attachment->priv;
	struct sg_table *table;
	int ret;

	table = &a->sgt;

	ret = dma_map_sgtable(attachment->dev, table, dir, 0);
	if (ret)
		table = ERR_PTR(ret);
	return table;
}

static void fastrpc_unmap_dma_buf(struct dma_buf_attachment *attach,
				  struct sg_table *table,
				  enum dma_data_direction dir)
{
	dma_unmap_sgtable(attach->dev, table, dir, 0);
}

static void fastrpc_release(struct dma_buf *dmabuf)
{
	struct fastrpc_buf *buffer = dmabuf->priv;

	fastrpc_buf_free(buffer);
}

static int fastrpc_dma_buf_attach(struct dma_buf *dmabuf,
				  struct dma_buf_attachment *attachment)
{
	struct fastrpc_dma_buf_attachment *a;
	struct fastrpc_buf *buffer = dmabuf->priv;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = dma_get_sgtable(buffer->dev, &a->sgt, buffer->virt,
			      FASTRPC_PHYS(buffer->dma_addr), buffer->size);
	if (ret < 0) {
		dev_err(buffer->dev, "failed to get scatterlist from DMA API\n");
		kfree(a);
		return -EINVAL;
	}

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->node);
	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->node, &buffer->attachments);
	mutex_unlock(&buffer->lock);

	return 0;
}

static void fastrpc_dma_buf_detatch(struct dma_buf *dmabuf,
				    struct dma_buf_attachment *attachment)
{
	struct fastrpc_dma_buf_attachment *a = attachment->priv;
	struct fastrpc_buf *buffer = dmabuf->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->node);
	mutex_unlock(&buffer->lock);
	sg_free_table(&a->sgt);
	kfree(a);
}

static int fastrpc_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct fastrpc_buf *buf = dmabuf->priv;

	iosys_map_set_vaddr(map, buf->virt);

	return 0;
}

static int fastrpc_mmap(struct dma_buf *dmabuf,
			struct vm_area_struct *vma)
{
	struct fastrpc_buf *buf = dmabuf->priv;
	size_t size = vma->vm_end - vma->vm_start;

	dma_resv_assert_held(dmabuf->resv);

	return dma_mmap_coherent(buf->dev, vma, buf->virt,
				 FASTRPC_PHYS(buf->dma_addr), size);
}

static const struct dma_buf_ops fastrpc_dma_buf_ops = {
	.attach = fastrpc_dma_buf_attach,
	.detach = fastrpc_dma_buf_detatch,
	.map_dma_buf = fastrpc_map_dma_buf,
	.unmap_dma_buf = fastrpc_unmap_dma_buf,
	.mmap = fastrpc_mmap,
	.vmap = fastrpc_vmap,
	.release = fastrpc_release,
};

static int fastrpc_map_attach(struct fastrpc_user *fl, int fd,
			      u64 len, u32 attr, struct fastrpc_map **ppmap)
{
	struct fastrpc_session_ctx *sess = fl->sctx;
	struct fastrpc_map *map = NULL;
	struct sg_table *table;
	struct scatterlist *sgl = NULL;
	bool pre_assigned_secure = false;
	int err = 0, sgl_index = 0;

	map = kzalloc(sizeof(*map), GFP_KERNEL);
	if (!map)
		return -ENOMEM;

	INIT_LIST_HEAD(&map->node);
	kref_init(&map->refcount);

	map->fl = fl;
	map->fd = fd;
	map->buf = dma_buf_get(fd);
	if (IS_ERR(map->buf)) {
		err = PTR_ERR(map->buf);
		goto get_err;
	}

	pre_assigned_secure = ion_qseecom_secure_buffer(map->buf);

	map->attach = dma_buf_attach(map->buf, sess->dev);
	if (IS_ERR(map->attach)) {
		dev_err(sess->dev, "Failed to attach dmabuf\n");
		err = PTR_ERR(map->attach);
		goto attach_err;
	}

	table = dma_buf_map_attachment_unlocked(map->attach, DMA_BIDIRECTIONAL);
	if (IS_ERR(table)) {
		err = PTR_ERR(table);
		goto map_err;
	}
	map->table = table;

	if ((attr & FASTRPC_ATTR_SECUREMAP) || pre_assigned_secure) {
		map->dma_addr = sg_phys(map->table->sgl);
	} else {
		map->dma_addr = sg_dma_address(map->table->sgl);
		map->dma_addr += ((u64)fl->sctx->sid << 32);
	}
	for_each_sg(map->table->sgl, sgl, map->table->nents,
		sgl_index)
		map->size += sg_dma_len(sgl);
	if (len > map->size) {
		dev_dbg(sess->dev, "Bad size passed len 0x%llx map size 0x%llx\n",
				len, map->size);
		err = -EINVAL;
		goto get_err;
	}
	map->va = pre_assigned_secure ? NULL : sg_virt(map->table->sgl);
	map->len = len;

	if ((attr & FASTRPC_ATTR_SECUREMAP) && !pre_assigned_secure) {
		/*
		 * If subsystem VMIDs are defined in DTSI, then do
		 * hyp_assign from HLOS to those VM(s). Record map->attr only
		 * after hyp_assign succeeds so error teardown does not attempt
		 * to reassign back to HLOS and leak the dma-buf.
		 */
		u64 src_perms = BIT(QCOM_SCM_VMID_HLOS);
		struct qcom_scm_vmperm dst_perms[2] = {0};

		dst_perms[0].vmid = QCOM_SCM_VMID_HLOS;
		dst_perms[0].perm = QCOM_SCM_PERM_RW;
		dst_perms[1].vmid = fl->cctx->vmperms[0].vmid;
		dst_perms[1].perm = QCOM_SCM_PERM_RWX;
		err = qcom_scm_assign_mem(map->dma_addr, (u64)map->len, &src_perms, dst_perms, 2);
		if (err) {
			dev_err(sess->dev,
				"Failed to assign memory with dma_addr %pad size 0x%llx err %d\n",
				&map->dma_addr, map->len, err);
			goto get_err;
		}
		map->attr = attr;
	} else {
		map->attr = attr & ~FASTRPC_ATTR_SECUREMAP;
	}
	spin_lock(&fl->lock);
	list_add_tail(&map->node, &fl->maps);
	spin_unlock(&fl->lock);
	*ppmap = map;

	return 0;

map_err:
	dma_buf_detach(map->buf, map->attach);
attach_err:
	dma_buf_put(map->buf);
get_err:
	fastrpc_map_put(map);

	return err;
}

static int fastrpc_map_create(struct fastrpc_user *fl, int fd,
			      u64 len, u32 attr, struct fastrpc_map **ppmap)
{
	if (!fastrpc_map_lookup(fl, fd, ppmap, true))
		return 0;

	return fastrpc_map_attach(fl, fd, len, attr, ppmap);
}

/*
 * Fastrpc payload buffer with metadata looks like:
 *
 * >>>>>>  START of METADATA <<<<<<<<<
 * +---------------------------------+
 * |           Arguments             |
 * | type:(union fastrpc_remote_arg)|
 * |             (0 - N)             |
 * +---------------------------------+
 * |         Invoke Buffer list      |
 * | type:(struct fastrpc_invoke_buf)|
 * |           (0 - N)               |
 * +---------------------------------+
 * |         Page info list          |
 * | type:(struct fastrpc_phy_page)  |
 * |             (0 - N)             |
 * +---------------------------------+
 * |         Optional info           |
 * |(can be specific to SoC/Firmware)|
 * +---------------------------------+
 * >>>>>>>>  END of METADATA <<<<<<<<<
 * +---------------------------------+
 * |         Inline ARGS             |
 * |            (0-N)                |
 * +---------------------------------+
 */

static int fastrpc_get_meta_size(struct fastrpc_invoke_ctx *ctx)
{
	int size = 0;

	size = (sizeof(struct fastrpc_remote_buf) +
		sizeof(struct fastrpc_invoke_buf) +
		sizeof(struct fastrpc_phy_page)) * ctx->nscalars +
		sizeof(u64) * FASTRPC_MAX_FDLIST +
		sizeof(u32) * FASTRPC_MAX_CRCLIST;

	return size;
}

static u64 fastrpc_get_payload_size(struct fastrpc_invoke_ctx *ctx, int metalen)
{
	u64 size = 0;
	int oix;

	size = ALIGN(metalen, FASTRPC_ALIGN);
	for (oix = 0; oix < ctx->nbufs; oix++) {
		int i = ctx->olaps[oix].raix;

		if (ctx->args[i].fd == 0 || ctx->args[i].fd == -1) {

			if (ctx->olaps[oix].offset == 0)
				size = ALIGN(size, FASTRPC_ALIGN);

			size += (ctx->olaps[oix].mend - ctx->olaps[oix].mstart);
		}
	}

	return size;
}

static int fastrpc_create_maps(struct fastrpc_invoke_ctx *ctx)
{
	struct device *dev = ctx->fl->sctx->dev;
	int i, err;

	for (i = 0; i < ctx->nscalars; ++i) {

		if (ctx->args[i].fd == 0 || ctx->args[i].fd == -1 ||
		    ctx->args[i].length == 0)
			continue;

		if (i < ctx->nbufs)
			err = fastrpc_map_create(ctx->fl, ctx->args[i].fd,
				 ctx->args[i].length, ctx->args[i].attr, &ctx->maps[i]);
		else
			err = fastrpc_map_attach(ctx->fl, ctx->args[i].fd,
				 ctx->args[i].length, ctx->args[i].attr, &ctx->maps[i]);
		if (err) {
			dev_err(dev, "Error Creating map %d\n", err);
			return -EINVAL;
		}

	}
	return 0;
}

static struct fastrpc_invoke_buf *fastrpc_invoke_buf_start(union fastrpc_remote_arg *pra, int len)
{
	return (struct fastrpc_invoke_buf *)(&pra[len]);
}

static struct fastrpc_phy_page *fastrpc_phy_page_start(struct fastrpc_invoke_buf *buf, int len)
{
	return (struct fastrpc_phy_page *)(&buf[len]);
}

static int fastrpc_get_args(u32 kernel, struct fastrpc_invoke_ctx *ctx)
{
	struct device *dev = ctx->fl->sctx->dev;
	union fastrpc_remote_arg *rpra;
	struct fastrpc_invoke_buf *list;
	struct fastrpc_phy_page *pages;
	int inbufs, i, oix, err = 0;
	u64 len, rlen, pkt_size;
	u64 pg_start, pg_end;
	uintptr_t args;
	int metalen;

	inbufs = REMOTE_SCALARS_INBUFS(ctx->sc);
	metalen = fastrpc_get_meta_size(ctx);
	pkt_size = fastrpc_get_payload_size(ctx, metalen);

	err = fastrpc_create_maps(ctx);
	if (err)
		return err;

	ctx->msg_sz = pkt_size;

	if (ctx->fl->sctx->sid)
		err = fastrpc_buf_alloc(ctx->fl, dev, pkt_size, &ctx->buf);
	else
		err = fastrpc_remote_heap_alloc(ctx->fl, dev, pkt_size, &ctx->buf);
	if (err)
		return err;

	memset(ctx->buf->virt, 0, pkt_size);
	rpra = ctx->buf->virt;
	list = fastrpc_invoke_buf_start(rpra, ctx->nscalars);
	pages = fastrpc_phy_page_start(list, ctx->nscalars);
	args = (uintptr_t)ctx->buf->virt + metalen;
	rlen = pkt_size - metalen;
	ctx->rpra = rpra;

	for (oix = 0; oix < ctx->nbufs; ++oix) {
		int mlen;

		i = ctx->olaps[oix].raix;
		len = ctx->args[i].length;

		rpra[i].buf.pv = 0;
		rpra[i].buf.len = len;
		list[i].num = len ? 1 : 0;
		list[i].pgidx = i;

		if (!len)
			continue;

		if (ctx->maps[i]) {
			struct vm_area_struct *vma = NULL;

			rpra[i].buf.pv = (u64) ctx->args[i].ptr;
			pages[i].addr = ctx->maps[i]->dma_addr;

			mmap_read_lock(current->mm);
			vma = vma_lookup(current->mm, ctx->args[i].ptr);
			if (vma)
				pages[i].addr += (ctx->args[i].ptr & PAGE_MASK) -
						 vma->vm_start;
			mmap_read_unlock(current->mm);

			pg_start = (ctx->args[i].ptr & PAGE_MASK) >> PAGE_SHIFT;
			pg_end = ((ctx->args[i].ptr + len - 1) & PAGE_MASK) >>
				  PAGE_SHIFT;
			pages[i].size = (pg_end - pg_start + 1) * PAGE_SIZE;

		} else {

			if (ctx->olaps[oix].offset == 0) {
				rlen -= ALIGN(args, FASTRPC_ALIGN) - args;
				args = ALIGN(args, FASTRPC_ALIGN);
			}

			mlen = ctx->olaps[oix].mend - ctx->olaps[oix].mstart;

			if (rlen < mlen)
				goto bail;

			rpra[i].buf.pv = args - ctx->olaps[oix].offset;
			pages[i].addr = ctx->buf->dma_addr -
					ctx->olaps[oix].offset +
					(pkt_size - rlen);
			pages[i].addr = pages[i].addr &	PAGE_MASK;

			pg_start = (rpra[i].buf.pv & PAGE_MASK) >> PAGE_SHIFT;
			pg_end = ((rpra[i].buf.pv + len - 1) & PAGE_MASK) >> PAGE_SHIFT;
			pages[i].size = (pg_end - pg_start + 1) * PAGE_SIZE;
			args = args + mlen;
			rlen -= mlen;
		}

		if (i < inbufs && !ctx->maps[i]) {
			void *dst = (void *)(uintptr_t)rpra[i].buf.pv;
			void *src = (void *)(uintptr_t)ctx->args[i].ptr;

			if (!kernel) {
				if (copy_from_user(dst, (void __user *)src,
						   len)) {
					err = -EFAULT;
					goto bail;
				}
			} else {
				memcpy(dst, src, len);
			}
		}
	}

	for (i = ctx->nbufs; i < ctx->nscalars; ++i) {
		list[i].num = ctx->args[i].length ? 1 : 0;
		list[i].pgidx = i;
		if (ctx->maps[i]) {
			pages[i].addr = ctx->maps[i]->dma_addr;
			pages[i].size = ctx->maps[i]->size;
		}
		rpra[i].dma.fd = ctx->args[i].fd;
		rpra[i].dma.len = ctx->args[i].length;
		rpra[i].dma.offset = (u64) ctx->args[i].ptr;
	}

bail:
	if (err)
		dev_err(dev, "Error: get invoke args failed:%d\n", err);

	return err;
}

static int fastrpc_put_args(struct fastrpc_invoke_ctx *ctx,
			    u32 kernel)
{
	union fastrpc_remote_arg *rpra = ctx->rpra;
	struct fastrpc_user *fl = ctx->fl;
	struct fastrpc_map *mmap = NULL;
	struct fastrpc_invoke_buf *list;
	struct fastrpc_phy_page *pages;
	u64 *fdlist;
	int i, inbufs, outbufs, handles;
	int ret = 0;

	inbufs = REMOTE_SCALARS_INBUFS(ctx->sc);
	outbufs = REMOTE_SCALARS_OUTBUFS(ctx->sc);
	handles = REMOTE_SCALARS_INHANDLES(ctx->sc) + REMOTE_SCALARS_OUTHANDLES(ctx->sc);
	list = fastrpc_invoke_buf_start(rpra, ctx->nscalars);
	pages = fastrpc_phy_page_start(list, ctx->nscalars);
	fdlist = (uint64_t *)(pages + inbufs + outbufs + handles);

	for (i = inbufs; i < ctx->nbufs; ++i) {
		if (!ctx->maps[i]) {
			void *src = (void *)(uintptr_t)rpra[i].buf.pv;
			void *dst = (void *)(uintptr_t)ctx->args[i].ptr;
			u64 len = rpra[i].buf.len;

			if (!kernel) {
				if (copy_to_user((void __user *)dst, src, len)) {
					ret = -EFAULT;
					goto cleanup_fdlist;
				}
			} else {
				memcpy(dst, src, len);
			}
		}
	}

cleanup_fdlist:
	/* Clean up fdlist which is updated by DSP */
	for (i = 0; i < FASTRPC_MAX_FDLIST; i++) {
		if (!fdlist[i])
			break;
		if (!fastrpc_map_lookup(fl, (int)fdlist[i], &mmap, false))
			fastrpc_map_put(mmap);
	}

	return ret;
}

static int fastrpc_invoke_send(struct fastrpc_session_ctx *sctx,
			       struct fastrpc_invoke_ctx *ctx,
			       u32 kernel, uint32_t handle)
{
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_user *fl = ctx->fl;
	struct fastrpc_msg *msg = &ctx->msg;
	int ret;

	cctx = fl->cctx;
	msg->client_id = fl->client_id;
	msg->tid = current->pid;

	if (kernel)
		msg->client_id = 0;

	msg->ctx = ctx->ctxid | fl->pd;
	msg->handle = handle;
	msg->sc = ctx->sc;
	msg->addr = ctx->buf ? ctx->buf->dma_addr : 0;
	msg->size = roundup(ctx->msg_sz, PAGE_SIZE);
	fastrpc_context_get(ctx);

	ret = rpmsg_send(cctx->rpdev->ept, (void *)msg, sizeof(*msg));

	if (ret)
		fastrpc_context_put(ctx);

	return ret;

}

static struct fastrpc_invoke_ctx *
fastrpc_context_restore_interrupted(struct fastrpc_user *fl, u32 handle,
				    u32 sc, struct fastrpc_invoke_args *args)
{
	struct fastrpc_invoke_ctx *ctx, *n, *found = NULL;
	LIST_HEAD(reap);

	spin_lock(&fl->lock);
	list_for_each_entry_safe(ctx, n, &fl->interrupted, node) {
		if (ctx->pid != current->pid)
			continue;
		if (ctx->msg.handle == handle && ctx->sc == sc) {
			list_move_tail(&ctx->node, &fl->pending);
			ctx->args = args;
			found = ctx;
			break;
		}
		if (completion_done(&ctx->work))
			list_move_tail(&ctx->node, &reap);
	}
	spin_unlock(&fl->lock);

	list_for_each_entry_safe(ctx, n, &reap, node) {
		list_del_init(&ctx->node);
		fastrpc_context_put(ctx);
	}

	return found;
}

static int fastrpc_internal_invoke(struct fastrpc_user *fl,  u32 kernel,
				   u32 handle, u32 sc,
				   struct fastrpc_invoke_args *args)
{
	struct fastrpc_invoke_ctx *ctx = NULL;
	int err = 0;

	if (!fl->sctx)
		return -EINVAL;

	if (!fl->cctx->rpdev)
		return -EPIPE;

	if (handle == FASTRPC_INIT_HANDLE && !kernel) {
		dev_warn_ratelimited(fl->sctx->dev, "user app trying to send a kernel RPC message (%d)\n",  handle);
		return -EPERM;
	}

	if (!kernel) {
		ctx = fastrpc_context_restore_interrupted(fl, handle, sc, args);
		if (ctx)
			goto wait_for_resp;
	}

	ctx = fastrpc_context_alloc(fl, kernel, sc, args);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	err = fastrpc_get_args(kernel, ctx);
	if (err)
		goto bail;

	/* make sure that all CPU memory writes are seen by DSP */
	dma_wmb();
	/* Send invoke buffer to remote dsp */
	err = fastrpc_invoke_send(fl->sctx, ctx, kernel, handle);
	if (err)
		goto bail;

wait_for_resp:
	if (kernel) {
		if (!wait_for_completion_timeout(&ctx->work, 10 * HZ))
			err = -ETIMEDOUT;
	} else {
		err = wait_for_completion_interruptible(&ctx->work);
	}

	if (err)
		goto bail;

	/* make sure that all memory writes by DSP are seen by CPU */
	dma_rmb();
	/* populate all the output buffers with results */
	err = fastrpc_put_args(ctx, kernel);
	if (err)
		goto bail;

	/* Check the response from remote dsp */
	err = ctx->retval;
	if (err)
		goto bail;

bail:
	if (err == -ERESTARTSYS) {
		/*
		 * Save the in-flight context across freezer / signal restart
		 * so the restarted ioctl waits on the original DSP invocation
		 * instead of resending a duplicate RPC (which triggers DSP
		 * watchdog crashes on s2idle freeze/thaw).
		 */
		spin_lock(&fl->lock);
		ctx->args = NULL;
		list_move_tail(&ctx->node, &fl->interrupted);
		spin_unlock(&fl->lock);
	} else if (err != -ETIMEDOUT) {
		/* We are done with this compute context */
		spin_lock(&fl->lock);
		list_del_init(&ctx->node);
		spin_unlock(&fl->lock);
		fastrpc_context_put(ctx);
	}

	if (err)
		dev_dbg(fl->sctx->dev, "Error: Invoke Failed %d\n", err);

	return err;
}

static bool is_session_rejected(struct fastrpc_user *fl, bool unsigned_pd_request)
{
	/* Check if the device node is non-secure and channel is secure*/
	if (!fl->is_secure_dev && fl->cctx->secure) {
		/*
		 * Allow untrusted applications to offload only to Unsigned PD when
		 * channel is configured as secure and block untrusted apps on channel
		 * that does not support unsigned PD offload
		 */
		if (!fl->cctx->unsigned_support || !unsigned_pd_request) {
			dev_err(&fl->cctx->rpdev->dev, "Error: Untrusted application trying to offload to signed PD\n");
			return true;
		}
	}

	return false;
}

static int fastrpc_init_create_static_process_k(struct fastrpc_user *fl,
						const struct fastrpc_init_create_static *init_p)
{
	struct fastrpc_init_create_static init = *init_p;
	struct fastrpc_invoke_args *args;
	struct fastrpc_phy_page pages[1];
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	char *name;
	int err;
	struct {
		int client_id;
		u32 namelen;
		u32 pageslen;
	} inbuf;
	u32 sc;
	unsigned long flags;
	bool sent_heap = false;
	bool heap_assigned = false;

	args = kcalloc(FASTRPC_CREATE_STATIC_PROCESS_NARGS, sizeof(*args), GFP_KERNEL);
	if (!args)
		return -ENOMEM;

	if (init.namelen > INIT_FILE_NAMELEN_MAX) {
		err = -EINVAL;
		goto err;
	}

	name = memdup_user(u64_to_user_ptr(init.name), init.namelen);
	if (IS_ERR(name)) {
		err = PTR_ERR(name);
		goto err;
	}

	/*
	 * Never pass HLOS memory (inbuf.pageslen = 1) to ADSP unless VMIDs
	 * (e.g. QCOM_SCM_VMID_LPASS / QCOM_SCM_VMID_ADSP_HEAP) are configured
	 * and qcom_scm_assign_mem() has transferred ownership; otherwise ADSP
	 * access triggers a TZ/XPU violation and immediate hardware reset.
	 */
	if (cctx->vmcount) {
		if (cctx->remote_heap_addr && cctx->remote_heap_size) {
			heap_assigned = true;
		} else if (init.memlen && !cctx->remote_heap) {
			u64 alloc_size = PAGE_ALIGN(init.memlen);

			err = fastrpc_rh_mmap_buf_alloc(fl, alloc_size,
							&cctx->remote_heap);
			if (err) {
				kfree(name);
				goto err;
			}
			err = fastrpc_rh_assign_to_dsp(cctx,
						       cctx->remote_heap->dma_addr,
						       cctx->remote_heap->size);
			if (err) {
				fastrpc_buf_free(cctx->remote_heap);
				cctx->remote_heap = NULL;
				kfree(name);
				goto err;
			}
			cctx->remote_heap_addr = cctx->remote_heap->dma_addr;
			cctx->remote_heap_size = cctx->remote_heap->size;
			heap_assigned = true;
		}
	}

	inbuf.client_id = fl->client_id;
	inbuf.namelen = init.namelen;
	inbuf.pageslen = 0;

	fl->pd = USER_PD;

	args[0].ptr = (u64)(uintptr_t)&inbuf;
	args[0].length = sizeof(inbuf);
	args[0].fd = -1;

	args[1].ptr = (u64)(uintptr_t)name;
	args[1].length = inbuf.namelen;
	args[1].fd = -1;

	/*
	 * Audio PD is a static PD and retains the remote heap
	 * information across daemon restarts. Therefore only
	 * the first attach should provide heap information to
	 * DSP. Subsequent attaches reuse the previously
	 * initialized memory pool. Only set pageslen = 1 when
	 * remote heap ownership was explicitly transferred via SCM.
	 */
	spin_lock_irqsave(&cctx->lock, flags);
	if (!cctx->audio_init_mem && heap_assigned &&
	    cctx->remote_heap_addr && cctx->remote_heap_size) {
		pages[0].addr = cctx->remote_heap_addr;
		pages[0].size = cctx->remote_heap_size;
		cctx->audio_init_mem = true;
		inbuf.pageslen = 1;
		sent_heap = true;
	} else {
		pages[0].addr = 0;
		pages[0].size = 0;
	}
	spin_unlock_irqrestore(&cctx->lock, flags);

	args[2].ptr = (u64)(uintptr_t) pages;
	args[2].length = sizeof(*pages);
	args[2].fd = -1;

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_CREATE_STATIC, 3, 0);

	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				      sc, args);
	if (err)
		goto err_invoke;

	kfree(args);
	kfree(name);

	return 0;
err_invoke:
	if (sent_heap) {
		spin_lock_irqsave(&cctx->lock, flags);
		cctx->audio_init_mem = false;
		spin_unlock_irqrestore(&cctx->lock, flags);
	}
	kfree(name);
err:
	kfree(args);

	return err;
}

static int fastrpc_init_create_static_process(struct fastrpc_user *fl,
					      char __user *argp)
{
	struct fastrpc_init_create_static init;

	if (copy_from_user(&init, argp, sizeof(init)))
		return -EFAULT;

	return fastrpc_init_create_static_process_k(fl, &init);
}

static int fastrpc_init_create_process_k(struct fastrpc_user *fl,
					 const struct fastrpc_init_create *init_p)
{
	struct fastrpc_init_create init = *init_p;
	struct fastrpc_invoke_args *args;
	struct fastrpc_phy_page pages[1];
	struct fastrpc_map *map = NULL;
	struct fastrpc_buf *imem = NULL;
	int memlen;
	int err;
	struct {
		int client_id;
		u32 namelen;
		u32 filelen;
		u32 pageslen;
		u32 attrs;
		u32 siglen;
	} inbuf;
	u32 sc;
	bool unsigned_module = false;

	args = kcalloc(FASTRPC_CREATE_PROCESS_NARGS, sizeof(*args), GFP_KERNEL);
	if (!args)
		return -ENOMEM;

	if (init.attrs & FASTRPC_MODE_UNSIGNED_MODULE)
		unsigned_module = true;

	if (is_session_rejected(fl, unsigned_module)) {
		err = -ECONNREFUSED;
		goto err;
	}

	if (init.filelen > INIT_FILELEN_MAX) {
		err = -EINVAL;
		goto err;
	}

	inbuf.client_id = fl->client_id;
	inbuf.namelen = strlen(current->comm) + 1;
	inbuf.filelen = init.filelen;
	inbuf.pageslen = 1;
	inbuf.attrs = init.attrs;
	inbuf.siglen = init.siglen;
	fl->pd = USER_PD;

	if (init.filelen && init.filefd) {
		err = fastrpc_map_create(fl, init.filefd, init.filelen, 0, &map);
		if (err)
			goto err;
	}

	/*
	 * Match QTI 5.15 adsprpc User PD minimum donated memory: when an app
	 * lacks read access to /vendor/dsp/cdsp/fastrpc_shell_3 (init.filelen=0),
	 * 2 MiB is insufficient for the CDSP shell + SNPE skeleton and causes
	 * the newly created User PD to exit immediately (FASTRPC_ENOSUCH / 0x27).
	 */
	memlen = ALIGN(max(unsigned_module ? (5 * 1024 * 1024) : (4 * 1024 * 1024),
			   (int)init.filelen * 4),
		       1024 * 1024);
	err = fastrpc_buf_alloc(fl, fl->sctx->dev, memlen,
				&imem);
	if (err)
		goto err_alloc;

	fl->init_mem = imem;
	args[0].ptr = (u64)(uintptr_t)&inbuf;
	args[0].length = sizeof(inbuf);
	args[0].fd = -1;

	args[1].ptr = (u64)(uintptr_t)current->comm;
	args[1].length = inbuf.namelen;
	args[1].fd = -1;

	args[2].ptr = (u64) init.file;
	args[2].length = inbuf.filelen;
	args[2].fd = init.filefd;

	pages[0].addr = imem->dma_addr;
	pages[0].size = imem->size;

	args[3].ptr = (u64)(uintptr_t) pages;
	args[3].length = 1 * sizeof(*pages);
	args[3].fd = -1;

	args[4].ptr = (u64)(uintptr_t)&inbuf.attrs;
	args[4].length = sizeof(inbuf.attrs);
	args[4].fd = -1;

	args[5].ptr = (u64)(uintptr_t) &inbuf.siglen;
	args[5].length = sizeof(inbuf.siglen);
	args[5].fd = -1;

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_CREATE, 4, 0);
	if (init.attrs)
		sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_CREATE_ATTR, 4, 0);

	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				      sc, args);
	if (err)
		goto err_invoke;

	kfree(args);

	return 0;

err_invoke:
	fl->init_mem = NULL;
	fastrpc_buf_free(imem);
err_alloc:
	fastrpc_map_put(map);
err:
	kfree(args);

	return err;
}

static int fastrpc_init_create_process(struct fastrpc_user *fl,
					char __user *argp)
{
	struct fastrpc_init_create init;

	if (copy_from_user(&init, argp, sizeof(init)))
		return -EFAULT;

	return fastrpc_init_create_process_k(fl, &init);
}

static struct fastrpc_session_ctx *fastrpc_session_alloc(
					struct fastrpc_user *fl)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	struct fastrpc_session_ctx *session = NULL;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&cctx->lock, flags);
	for (i = 0; i < cctx->sesscount; i++) {
		if (!cctx->session[i].used && cctx->session[i].valid) {
			cctx->session[i].used = true;
			session = &cctx->session[i];
			/* any non-zero ID will work, session_idx + 1 is the simplest one */
			fl->client_id = i + 1;
			break;
		}
	}
	spin_unlock_irqrestore(&cctx->lock, flags);

	return session;
}

static void fastrpc_session_free(struct fastrpc_channel_ctx *cctx,
				 struct fastrpc_session_ctx *session)
{
	unsigned long flags;

	spin_lock_irqsave(&cctx->lock, flags);
	session->used = false;
	spin_unlock_irqrestore(&cctx->lock, flags);
}

static int fastrpc_release_current_dsp_process(struct fastrpc_user *fl)
{
	struct fastrpc_invoke_args args[1];
	int client_id = 0;
	u32 sc;

	client_id = fl->client_id;
	args[0].ptr = (u64)(uintptr_t) &client_id;
	args[0].length = sizeof(client_id);
	args[0].fd = -1;
	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_RELEASE, 1, 0);

	return fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				       sc, &args[0]);
}

static int fastrpc_device_release(struct inode *inode, struct file *file)
{
	struct fastrpc_user *fl = (struct fastrpc_user *)file->private_data;
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	struct fastrpc_invoke_ctx *ctx, *n;
	LIST_HEAD(reap);
	unsigned long flags;

	fastrpc_release_current_dsp_process(fl);

	spin_lock(&fl->lock);
	list_splice_init(&fl->interrupted, &reap);
	spin_unlock(&fl->lock);

	list_for_each_entry_safe(ctx, n, &reap, node) {
		list_del_init(&ctx->node);
		fastrpc_context_put(ctx);
	}

	spin_lock_irqsave(&cctx->lock, flags);
	list_del(&fl->user);
	spin_unlock_irqrestore(&cctx->lock, flags);

	fastrpc_session_free(cctx, fl->sctx);
	file->private_data = NULL;
	/* Release the reference taken in fastrpc_device_open */
	fastrpc_user_put(fl);

	return 0;
}

static int fastrpc_device_open(struct inode *inode, struct file *filp)
{
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_device *fdevice;
	struct fastrpc_user *fl = NULL;
	unsigned long flags;

	fdevice = miscdev_to_fdevice(filp->private_data);
	cctx = fdevice->cctx;

	fl = kzalloc(sizeof(*fl), GFP_KERNEL);
	if (!fl)
		return -ENOMEM;

	/* Released in fastrpc_device_release() */
	fastrpc_channel_ctx_get(cctx);

	filp->private_data = fl;
	spin_lock_init(&fl->lock);
	mutex_init(&fl->mutex);
	INIT_LIST_HEAD(&fl->pending);
	INIT_LIST_HEAD(&fl->interrupted);
	INIT_LIST_HEAD(&fl->maps);
	INIT_LIST_HEAD(&fl->mmaps);
	INIT_LIST_HEAD(&fl->user);
	fl->cctx = cctx;
	fl->is_secure_dev = fdevice->secure;

	fl->sctx = fastrpc_session_alloc(fl);
	if (!fl->sctx) {
		dev_err(&cctx->rpdev->dev, "No session available\n");
		mutex_destroy(&fl->mutex);
		kfree(fl);
		fastrpc_channel_ctx_put(cctx);
		return -EBUSY;
	}

	spin_lock_irqsave(&cctx->lock, flags);
	list_add_tail(&fl->user, &cctx->users);
	spin_unlock_irqrestore(&cctx->lock, flags);
	kref_init(&fl->refcount);

	return 0;
}

static int fastrpc_dmabuf_alloc(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_alloc_dma_buf bp;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct fastrpc_buf *buf = NULL;
	int err;

	if (copy_from_user(&bp, argp, sizeof(bp)))
		return -EFAULT;

	err = fastrpc_buf_alloc(fl, fl->sctx->dev, bp.size, &buf);
	if (err)
		return err;
	exp_info.ops = &fastrpc_dma_buf_ops;
	exp_info.size = bp.size;
	exp_info.flags = O_RDWR;
	exp_info.priv = buf;
	buf->dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(buf->dmabuf)) {
		err = PTR_ERR(buf->dmabuf);
		fastrpc_buf_free(buf);
		return err;
	}

	bp.fd = get_unused_fd_flags(O_ACCMODE);
	if (bp.fd < 0) {
		dma_buf_put(buf->dmabuf);
		return bp.fd;
	}

	if (copy_to_user(argp, &bp, sizeof(bp))) {
		put_unused_fd(bp.fd);
		dma_buf_put(buf->dmabuf);
		return -EFAULT;
	}

	dma_buf_fd_install(buf->dmabuf, bp.fd);

	return 0;
}

static int fastrpc_init_attach(struct fastrpc_user *fl, int pd)
{
	struct fastrpc_invoke_args args[1];
	int client_id = fl->client_id;
	u32 sc;

	args[0].ptr = (u64)(uintptr_t) &client_id;
	args[0].length = sizeof(client_id);
	args[0].fd = -1;
	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_ATTACH, 1, 0);
	fl->pd = pd;

	return fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				       sc, &args[0]);
}

static int fastrpc_invoke(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_invoke_args *args = NULL;
	struct fastrpc_invoke inv;
	u32 nscalars;
	int err;

	if (copy_from_user(&inv, argp, sizeof(inv)))
		return -EFAULT;

	/* nscalars is truncated here to max supported value */
	nscalars = REMOTE_SCALARS_LENGTH(inv.sc);
	if (nscalars) {
		args = kcalloc(nscalars, sizeof(*args), GFP_KERNEL);
		if (!args)
			return -ENOMEM;

		if (copy_from_user(args, (void __user *)(uintptr_t)inv.args,
				   nscalars * sizeof(*args))) {
			kfree(args);
			return -EFAULT;
		}
	}

	err = fastrpc_internal_invoke(fl, false, inv.handle, inv.sc, args);
	kfree(args);

	return err;
}

static int fastrpc_get_info_from_dsp(struct fastrpc_user *fl, uint32_t *dsp_attr_buf,
				     uint32_t dsp_attr_buf_len)
{
	struct fastrpc_invoke_args args[2] = { 0 };

	/*
	 * Capability filled in userspace. This carries the information
	 * about the remoteproc support which is fetched from the remoteproc
	 * sysfs node by userspace.
	 */
	dsp_attr_buf[0] = 0;
	dsp_attr_buf_len -= 1;

	args[0].ptr = (u64)(uintptr_t)&dsp_attr_buf_len;
	args[0].length = sizeof(dsp_attr_buf_len);
	args[0].fd = -1;
	args[1].ptr = (u64)(uintptr_t)&dsp_attr_buf[1];
	args[1].length = dsp_attr_buf_len * sizeof(u32);
	args[1].fd = -1;

	return fastrpc_internal_invoke(fl, true, FASTRPC_DSP_UTILITIES_HANDLE,
				       FASTRPC_SCALARS(0, 1, 1), args);
}

static int fastrpc_get_info_from_kernel(struct fastrpc_ioctl_capability *cap,
					struct fastrpc_user *fl)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	uint32_t attribute_id = cap->attribute_id;
	uint32_t *dsp_attributes;
	unsigned long flags;
	int err;

	spin_lock_irqsave(&cctx->lock, flags);
	/* check if we already have queried dsp for attributes */
	if (cctx->valid_attributes) {
		spin_unlock_irqrestore(&cctx->lock, flags);
		goto done;
	}
	spin_unlock_irqrestore(&cctx->lock, flags);

	dsp_attributes = kzalloc(FASTRPC_MAX_DSP_ATTRIBUTES_LEN, GFP_KERNEL);
	if (!dsp_attributes)
		return -ENOMEM;

	err = fastrpc_get_info_from_dsp(fl, dsp_attributes, FASTRPC_MAX_DSP_ATTRIBUTES);
	if (err == DSP_UNSUPPORTED_API) {
		dev_info(&cctx->rpdev->dev,
			 "Warning: DSP capabilities not supported\n");
		kfree(dsp_attributes);
		return -EOPNOTSUPP;
	} else if (err) {
		dev_err(&cctx->rpdev->dev, "Error: dsp information is incorrect err: %d\n", err);
		kfree(dsp_attributes);
		return err;
	}

	spin_lock_irqsave(&cctx->lock, flags);
	memcpy(cctx->dsp_attributes, dsp_attributes, FASTRPC_MAX_DSP_ATTRIBUTES_LEN);
	cctx->valid_attributes = true;
	spin_unlock_irqrestore(&cctx->lock, flags);
	kfree(dsp_attributes);
done:
	cap->capability = cctx->dsp_attributes[attribute_id];
	return 0;
}

static int fastrpc_get_dsp_info(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_ioctl_capability cap = {0};
	int err = 0;

	if (copy_from_user(&cap, argp, sizeof(cap)))
		return  -EFAULT;

	cap.capability = 0;

	if (cap.attribute_id >= FASTRPC_MAX_DSP_ATTRIBUTES) {
		dev_err(&fl->cctx->rpdev->dev, "Error: invalid attribute: %d, err: %d\n",
			cap.attribute_id, err);
		return -EOVERFLOW;
	}

	err = fastrpc_get_info_from_kernel(&cap, fl);
	if (err)
		return err;

	if (copy_to_user(argp, &cap, sizeof(cap)))
		return -EFAULT;

	return 0;
}

static int fastrpc_req_munmap_impl(struct fastrpc_user *fl, struct fastrpc_buf *buf)
{
	struct fastrpc_invoke_args args[1] = { [0] = { 0 } };
	struct fastrpc_munmap_req_msg req_msg;
	struct device *dev = fl->sctx->dev;
	int err;
	u32 sc;

	req_msg.client_id = fl->client_id;
	req_msg.size = buf->size;
	req_msg.vaddr = buf->raddr;

	args[0].ptr = (u64) (uintptr_t) &req_msg;
	args[0].length = sizeof(req_msg);

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MUNMAP, 1, 0);
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc,
				      &args[0]);
	if (!err) {
		if (buf->flags == ADSP_MMAP_REMOTE_HEAP_ADDR &&
		    fl->cctx->vmcount) {
			int scm_err = fastrpc_rh_unassign_to_hlos(fl->cctx,
								  buf->dma_addr,
								  buf->size);
			if (scm_err) {
				dev_err(dev,
					"rh hyp unassign failed (%d) for phys %pad size 0x%llx\n",
					scm_err, &buf->dma_addr, buf->size);
				return scm_err;
			}
		}
		dev_dbg(dev, "unmmap\tpt 0x%09lx OK\n", buf->raddr);
		fastrpc_buf_free(buf);
	} else {
		dev_err(dev, "unmmap\tpt 0x%09lx ERROR\n", buf->raddr);
	}

	return err;
}

static int fastrpc_req_munmap(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	struct fastrpc_buf *buf = NULL, *iter, *b;
	struct fastrpc_req_munmap req;
	struct device *dev = fl->sctx->dev;
	unsigned long irq_flags;
	bool is_rh = false;
	int err;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	spin_lock(&fl->lock);
	list_for_each_entry_safe(iter, b, &fl->mmaps, node) {
		if ((iter->raddr == req.vaddrout) && (iter->size == req.size)) {
			list_del(&iter->node);
			buf = iter;
			break;
		}
	}
	spin_unlock(&fl->lock);

	if (!buf) {
		u64 aligned_size = PAGE_ALIGN(req.size);

		spin_lock_irqsave(&cctx->lock, irq_flags);
		list_for_each_entry_safe(iter, b, &cctx->rh_mmaps, node) {
			if (iter->raddr == req.vaddrout &&
			    (iter->size == req.size ||
			     iter->size == aligned_size)) {
				list_del(&iter->node);
				buf = iter;
				is_rh = true;
				break;
			}
		}
		spin_unlock_irqrestore(&cctx->lock, irq_flags);
	}

	if (!buf) {
		dev_err(dev, "mmap\t\tpt 0x%09llx [len 0x%08llx] not in list\n",
			req.vaddrout, req.size);
		return -EINVAL;
	}

	err = fastrpc_req_munmap_impl(fl, buf);
	if (err) {
		if (is_rh) {
			spin_lock_irqsave(&cctx->lock, irq_flags);
			list_add_tail(&buf->node, &cctx->rh_mmaps);
			spin_unlock_irqrestore(&cctx->lock, irq_flags);
		} else {
			spin_lock(&fl->lock);
			list_add_tail(&buf->node, &fl->mmaps);
			spin_unlock(&fl->lock);
		}
	}

	return err;
}

static int fastrpc_req_mmap(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	struct fastrpc_invoke_args args[3] = { [0 ... 2] = { 0 } };
	struct fastrpc_buf *buf = NULL;
	struct fastrpc_mmap_req_msg req_msg;
	struct fastrpc_mmap_rsp_msg rsp_msg;
	struct fastrpc_phy_page pages;
	struct fastrpc_req_mmap req;
	struct device *dev = fl->sctx->dev;
	unsigned long irq_flags;
	bool is_rh;
	int err;
	u32 sc;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	is_rh = (req.flags == ADSP_MMAP_REMOTE_HEAP_ADDR);
	if (req.flags != ADSP_MMAP_ADD_PAGES && !is_rh) {
		dev_err(dev, "flag not supported 0x%x\n", req.flags);

		return -EINVAL;
	}

	if (req.vaddrin) {
		dev_err(dev, "adding user allocated pages is not supported\n");
		return -EINVAL;
	}

	if (is_rh) {
		u64 alloc_size = PAGE_ALIGN(req.size);

		if (!cctx->vmcount || !req.size || alloc_size > SZ_64M) {
			dev_err(dev,
				"invalid remote heap mmap (vmcount=%d size=0x%llx)\n",
				cctx->vmcount, req.size);
			return -EINVAL;
		}
		err = fastrpc_rh_mmap_buf_alloc(fl, alloc_size, &buf);
	} else {
		err = fastrpc_buf_alloc(fl, dev, req.size, &buf);
	}

	if (err) {
		dev_err(dev, "failed to allocate buffer\n");
		return err;
	}
	buf->flags = req.flags;

	req_msg.client_id = fl->client_id;
	req_msg.flags = req.flags;
	req_msg.vaddr = is_rh ? 0 : req.vaddrin;
	req_msg.num = sizeof(pages);

	args[0].ptr = (u64) (uintptr_t) &req_msg;
	args[0].length = sizeof(req_msg);

	pages.addr = buf->dma_addr;
	pages.size = buf->size;

	args[1].ptr = (u64) (uintptr_t) &pages;
	args[1].length = sizeof(pages);

	args[2].ptr = (u64) (uintptr_t) &rsp_msg;
	args[2].length = sizeof(rsp_msg);

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MMAP, 2, 1);
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc,
				      &args[0]);
	if (err) {
		dev_err(dev, "mmap error (len 0x%08llx)\n", buf->size);
		fastrpc_buf_free(buf);
		return err;
	}

	/* update the buffer to be able to deallocate the memory on the DSP */
	buf->raddr = (uintptr_t) rsp_msg.vaddr;

	if (is_rh) {
		err = fastrpc_rh_assign_to_dsp(cctx, buf->dma_addr, buf->size);
		if (err) {
			dev_err(dev,
				"rh hyp assign failed (%d) for phys %pad size 0x%llx\n",
				err, &buf->dma_addr, buf->size);
			buf->flags = 0; /* not assigned yet */
			fastrpc_req_munmap_impl(fl, buf);
			return err;
		}
	}

	/* let the client know the address to use */
	req.vaddrout = rsp_msg.vaddr;

	if (is_rh) {
		spin_lock_irqsave(&cctx->lock, irq_flags);
		list_add_tail(&buf->node, &cctx->rh_mmaps);
		spin_unlock_irqrestore(&cctx->lock, irq_flags);
	} else {
		spin_lock(&fl->lock);
		list_add_tail(&buf->node, &fl->mmaps);
		spin_unlock(&fl->lock);
	}

	if (copy_to_user((void __user *)argp, &req, sizeof(req))) {
		err = -EFAULT;
		goto err_assign;
	}

	dev_dbg(dev, "mmap\t\tpt 0x%09lx OK [len 0x%08llx]\n",
		buf->raddr, buf->size);

	return 0;

err_assign:
	if (is_rh) {
		spin_lock_irqsave(&cctx->lock, irq_flags);
		list_del(&buf->node);
		spin_unlock_irqrestore(&cctx->lock, irq_flags);
	} else {
		spin_lock(&fl->lock);
		list_del(&buf->node);
		spin_unlock(&fl->lock);
	}
	fastrpc_req_munmap_impl(fl, buf);

	return err;
}

static int fastrpc_req_mem_unmap_impl(struct fastrpc_user *fl, struct fastrpc_mem_unmap *req)
{
	struct fastrpc_invoke_args args[1] = { [0] = { 0 } };
	struct fastrpc_map *map = NULL, *iter, *m;
	struct fastrpc_mem_unmap_req_msg req_msg = { 0 };
	int err = 0;
	u32 sc;
	struct device *dev = fl->sctx->dev;

	spin_lock(&fl->lock);
	list_for_each_entry_safe(iter, m, &fl->maps, node) {
		if ((req->fd < 0 || iter->fd == req->fd) && (iter->raddr == req->vaddr)) {
			map = iter;
			break;
		}
	}

	spin_unlock(&fl->lock);

	if (!map) {
		dev_err(dev, "map not in list\n");
		return -EINVAL;
	}

	req_msg.client_id = fl->client_id;
	req_msg.len = map->len;
	req_msg.vaddrin = map->raddr;
	req_msg.fd = map->fd;

	args[0].ptr = (u64) (uintptr_t) &req_msg;
	args[0].length = sizeof(req_msg);

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MEM_UNMAP, 1, 0);
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc,
				      &args[0]);
	if (err) {
		dev_err(dev, "unmmap\tpt fd = %d, 0x%09llx error\n",  map->fd, map->raddr);
		return err;
	}
	fastrpc_map_put(map);

	return 0;
}

static int fastrpc_req_mem_unmap(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_mem_unmap req;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	return fastrpc_req_mem_unmap_impl(fl, &req);
}

static int fastrpc_req_mem_map(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_invoke_args args[4] = { [0 ... 3] = { 0 } };
	struct fastrpc_mem_map_req_msg req_msg = { 0 };
	struct fastrpc_mmap_rsp_msg rsp_msg = { 0 };
	struct fastrpc_mem_unmap req_unmap = { 0 };
	struct fastrpc_phy_page pages = { 0 };
	struct fastrpc_mem_map req;
	struct device *dev = fl->sctx->dev;
	struct fastrpc_map *map = NULL;
	int err;
	u32 sc;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	/* create SMMU mapping */
	err = fastrpc_map_create(fl, req.fd, req.length, 0, &map);
	if (err) {
		dev_err(dev, "failed to map buffer, fd = %d\n", req.fd);
		return err;
	}

	req_msg.client_id = fl->client_id;
	req_msg.fd = req.fd;
	req_msg.offset = req.offset;
	req_msg.vaddrin = req.vaddrin;
	map->va = (void *) (uintptr_t) req.vaddrin;
	req_msg.flags = req.flags;
	req_msg.num = sizeof(pages);
	req_msg.data_len = 0;

	args[0].ptr = (u64) (uintptr_t) &req_msg;
	args[0].length = sizeof(req_msg);

	pages.addr = map->dma_addr;
	pages.size = map->len;

	args[1].ptr = (u64) (uintptr_t) &pages;
	args[1].length = sizeof(pages);

	args[2].ptr = (u64) (uintptr_t) &pages;
	args[2].length = 0;

	args[3].ptr = (u64) (uintptr_t) &rsp_msg;
	args[3].length = sizeof(rsp_msg);

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MEM_MAP, 3, 1);
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc, &args[0]);
	if (err) {
		dev_err(dev, "mem mmap error, fd %d, vaddr %llx, size %lld\n",
			req.fd, req.vaddrin, map->len);
		goto err_invoke;
	}

	/* update the buffer to be able to deallocate the memory on the DSP */
	map->raddr = rsp_msg.vaddr;

	/* let the client know the address to use */
	req.vaddrout = rsp_msg.vaddr;

	if (copy_to_user((void __user *)argp, &req, sizeof(req))) {
		/* unmap the memory and release the buffer */
		req_unmap.vaddr = (uintptr_t) rsp_msg.vaddr;
		req_unmap.length = map->len;
		fastrpc_req_mem_unmap_impl(fl, &req_unmap);
		return -EFAULT;
	}

	return 0;

err_invoke:
	fastrpc_map_put(map);

	return err;
}

static long fastrpc_device_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct fastrpc_user *fl = (struct fastrpc_user *)file->private_data;
	char __user *argp = (char __user *)arg;
	int err;

	switch (cmd) {
	case FASTRPC_IOCTL_INVOKE:
		err = fastrpc_invoke(fl, argp);
		break;
	case FASTRPC_IOCTL_INIT_ATTACH:
		err = fastrpc_init_attach(fl, ROOT_PD);
		break;
	case FASTRPC_IOCTL_INIT_ATTACH_SNS:
		err = fastrpc_init_attach(fl, SENSORS_PD);
		break;
	case FASTRPC_IOCTL_INIT_CREATE_STATIC:
		err = fastrpc_init_create_static_process(fl, argp);
		break;
	case FASTRPC_IOCTL_INIT_CREATE:
		err = fastrpc_init_create_process(fl, argp);
		break;
	case FASTRPC_IOCTL_ALLOC_DMA_BUFF:
		err = fastrpc_dmabuf_alloc(fl, argp);
		break;
	case FASTRPC_IOCTL_MMAP:
		err = fastrpc_req_mmap(fl, argp);
		break;
	case FASTRPC_IOCTL_MUNMAP:
		err = fastrpc_req_munmap(fl, argp);
		break;
	case FASTRPC_IOCTL_MEM_MAP:
		err = fastrpc_req_mem_map(fl, argp);
		break;
	case FASTRPC_IOCTL_MEM_UNMAP:
		err = fastrpc_req_mem_unmap(fl, argp);
		break;
	case FASTRPC_IOCTL_GET_DSP_INFO:
		err = fastrpc_get_dsp_info(fl, argp);
		break;
	default:
		err = -ENOTTY;
		break;
	}

	return err;
}

static const struct file_operations fastrpc_fops = {
	.open = fastrpc_device_open,
	.release = fastrpc_device_release,
	.unlocked_ioctl = fastrpc_device_ioctl,
	.compat_ioctl = fastrpc_device_ioctl,
};

/* =========================================================================
 * SM8250 QTI downstream adsprpc-smd / sdsprpc-smd / cdsprpc-smd compat ABI
 * ========================================================================= */
#define SM8250_FASTRPC_MAX_DOMAINS 8
static DEFINE_MUTEX(sm8250_cctx_lock);
static struct fastrpc_channel_ctx *sm8250_fastrpc_cctx[SM8250_FASTRPC_MAX_DOMAINS];
static bool sm8250_sdsp_route = true;
module_param(sm8250_sdsp_route, bool, 0644);
MODULE_PARM_DESC(sm8250_sdsp_route, "Route legacy GETINFO requests for domain 2 to SDSP");

struct qti_remote_buf {
	u64 pv;
	u64 len;
};

struct qti_fastrpc_ioctl_invoke {
	u32 handle;
	u32 sc;
	u64 pra;
};

struct qti_fastrpc_ioctl_invoke_fd {
	struct qti_fastrpc_ioctl_invoke inv;
	u64 fds;
};

struct qti_fastrpc_ioctl_invoke_attrs {
	struct qti_fastrpc_ioctl_invoke inv;
	u64 fds;
	u64 attrs;
};

struct qti_fastrpc_ioctl_invoke_crc {
	struct qti_fastrpc_ioctl_invoke inv;
	u64 fds;
	u64 attrs;
	u64 crc;
};

struct qti_fastrpc_ioctl_invoke_perf {
	struct qti_fastrpc_ioctl_invoke inv;
	u64 fds;
	u64 attrs;
	u64 crc;
	u64 perf_kernel;
	u64 perf_dsp;
};

struct qti_fastrpc_ioctl_init {
	u32 flags;
	u64 file;
	u32 filelen;
	s32 filefd;
	u64 mem;
	u32 memlen;
	s32 memfd;
};

struct qti_fastrpc_ioctl_init_attrs {
	struct qti_fastrpc_ioctl_init init;
	s32 attrs;
	u32 siglen;
};

struct qti_fastrpc_ioctl_control {
	u32 req;
	union {
		struct { u32 enable; u32 latency; } lp;
		struct { u32 kalloc_support; } kalloc;
		struct { u32 enable; } wp;
		struct { u32 timeout; } pm;
	};
};

struct qti_fastrpc_ioctl_capability {
	u32 domain;
	u32 attribute_ID;
	u32 capability;
};

struct qti_fastrpc_mem_map_inner {
	s32 fd;
	s32 offset;
	u32 flags;
	s32 attrs;
	u64 vaddrin;
	u64 length;
	u64 vaddrout;
};

struct qti_fastrpc_ioctl_mem_map {
	s32 version;
	union {
		struct qti_fastrpc_mem_map_inner m;
		s32 reserved[14];
	};
};

struct qti_fastrpc_mem_unmap_inner {
	s32 fd;
	u64 vaddr;
	u64 length;
};

struct qti_fastrpc_ioctl_mem_unmap {
	s32 version;
	union {
		struct qti_fastrpc_mem_unmap_inner um;
		s32 reserved[10];
	};
};

struct qti_fastrpc_ioctl_invoke2 {
	u32 req;
	u64 invparam;
	u32 size;
	s32 err;
};

#define QTI_FASTRPC_INVOKE2_ASYNC		1
#define QTI_FASTRPC_INVOKE2_ASYNC_RESPONSE	2
#define QTI_FASTRPC_INVOKE2_KERNEL_OPTIMIZATIONS	3

#define QTI_FASTRPC_IOCTL_INVOKE	_IOWR('R', 1, struct qti_fastrpc_ioctl_invoke)
#define QTI_FASTRPC_IOCTL_MMAP		_IOWR('R', 2, struct fastrpc_req_mmap)
#define QTI_FASTRPC_IOCTL_MUNMAP	_IOWR('R', 3, struct fastrpc_req_munmap)
#define QTI_FASTRPC_IOCTL_INVOKE_FD	_IOWR('R', 4, struct qti_fastrpc_ioctl_invoke_fd)
#define QTI_FASTRPC_IOCTL_SETMODE	_IOWR('R', 5, u32)
#define QTI_FASTRPC_IOCTL_INIT		_IOWR('R', 6, struct qti_fastrpc_ioctl_init)
#define QTI_FASTRPC_IOCTL_INVOKE_ATTRS	_IOWR('R', 7, struct qti_fastrpc_ioctl_invoke_attrs)
#define QTI_FASTRPC_IOCTL_GETINFO	_IOWR('R', 8, u32)
#define QTI_FASTRPC_IOCTL_INIT_ATTRS	_IOWR('R', 10, struct qti_fastrpc_ioctl_init_attrs)
#define QTI_FASTRPC_IOCTL_INVOKE_CRC	_IOWR('R', 11, struct qti_fastrpc_ioctl_invoke_crc)
#define QTI_FASTRPC_IOCTL_CONTROL	_IOWR('R', 12, struct qti_fastrpc_ioctl_control)
#define QTI_FASTRPC_IOCTL_MMAP_64	_IOWR('R', 14, struct fastrpc_req_mmap)
#define QTI_FASTRPC_IOCTL_MUNMAP_64	_IOWR('R', 15, struct fastrpc_req_munmap)
#define QTI_FASTRPC_IOCTL_GET_DSP_INFO	_IOWR('R', 17, struct qti_fastrpc_ioctl_capability)
#define QTI_FASTRPC_IOCTL_INVOKE2	_IOWR('R', 18, struct qti_fastrpc_ioctl_invoke2)
#define QTI_FASTRPC_IOCTL_MEM_MAP	_IOWR('R', 19, struct qti_fastrpc_ioctl_mem_map)
#define QTI_FASTRPC_IOCTL_MEM_UNMAP	_IOWR('R', 20, struct qti_fastrpc_ioctl_mem_unmap)
#define QTI_FASTRPC_IOCTL_INVOKE_PERF	_IOWR('R', 21, struct qti_fastrpc_ioctl_invoke_perf)

#define QTI_INIT_ATTACH			0
#define QTI_INIT_CREATE			1
#define QTI_INIT_CREATE_STATIC		2
#define QTI_INIT_ATTACH_SENSORS		3

static int qti_fastrpc_do_invoke(struct fastrpc_user *fl,
				 const struct qti_fastrpc_ioctl_invoke *inv,
				 u64 fds_ptr, u64 attrs_ptr)
{
	struct fastrpc_invoke_args *args = NULL;
	struct qti_remote_buf *rbufs = NULL;
	s32 *fds = NULL;
	u32 *attrs = NULL;
	u32 nscalars = REMOTE_SCALARS_LENGTH(inv->sc);
	u32 i;
	int err = 0;

	if (nscalars > 0) {
		args = kcalloc(nscalars, sizeof(*args), GFP_KERNEL);
		rbufs = kcalloc(nscalars, sizeof(*rbufs), GFP_KERNEL);
		if (!args || !rbufs) {
			err = -ENOMEM;
			goto out;
		}
		if (copy_from_user(rbufs, u64_to_user_ptr(inv->pra),
				   nscalars * sizeof(*rbufs))) {
			err = -EFAULT;
			goto out;
		}
		if (fds_ptr) {
			fds = kcalloc(nscalars, sizeof(*fds), GFP_KERNEL);
			if (!fds) {
				err = -ENOMEM;
				goto out;
			}
			if (copy_from_user(fds, u64_to_user_ptr(fds_ptr),
					   nscalars * sizeof(*fds))) {
				err = -EFAULT;
				goto out;
			}
		}
		if (attrs_ptr) {
			attrs = kcalloc(nscalars, sizeof(*attrs), GFP_KERNEL);
			if (!attrs) {
				err = -ENOMEM;
				goto out;
			}
			if (copy_from_user(attrs, u64_to_user_ptr(attrs_ptr),
					   nscalars * sizeof(*attrs))) {
				err = -EFAULT;
				goto out;
			}
		}
		for (i = 0; i < nscalars; i++) {
			args[i].ptr = rbufs[i].pv;
			args[i].length = rbufs[i].len;
			args[i].fd = fds ? fds[i] : -1;
			args[i].attr = attrs ? attrs[i] : 0;
		}
	}

	err = fastrpc_internal_invoke(fl, false, inv->handle, inv->sc, args);

out:
	kfree(attrs);
	kfree(fds);
	kfree(rbufs);
	kfree(args);
	return err;
}

static int qti_fastrpc_do_init(struct fastrpc_user *fl,
			       const struct qti_fastrpc_ioctl_init *init,
			       s32 attrs, u32 siglen)
{
	switch (init->flags) {
	case QTI_INIT_ATTACH:
		return fastrpc_init_attach(fl, ROOT_PD);
	case QTI_INIT_ATTACH_SENSORS:
		return fastrpc_init_attach(fl, SENSORS_PD);
	case QTI_INIT_CREATE_STATIC: {
		struct fastrpc_init_create_static s = {
			.namelen = init->filelen,
			.memlen = init->memlen,
			.name = init->file,
		};
		return fastrpc_init_create_static_process_k(fl, &s);
	}
	case QTI_INIT_CREATE: {
		struct fastrpc_init_create c = {
			.filelen = init->filelen,
			.filefd = init->filefd,
			.attrs = (u32)attrs,
			.siglen = siglen,
			.file = init->file,
		};
		return fastrpc_init_create_process_k(fl, &c);
	}
	default:
		return -EINVAL;
	}
}

static long adsprpc_compat_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct fastrpc_user *fl = (struct fastrpc_user *)file->private_data;
	char __user *argp = (char __user *)arg;
	int err = 0;

	switch (cmd) {
	case QTI_FASTRPC_IOCTL_INVOKE: {
		struct qti_fastrpc_ioctl_invoke inv;
		if (copy_from_user(&inv, argp, sizeof(inv)))
			return -EFAULT;
		return qti_fastrpc_do_invoke(fl, &inv, 0, 0);
	}
	case QTI_FASTRPC_IOCTL_INVOKE_FD: {
		struct qti_fastrpc_ioctl_invoke_fd inv;
		if (copy_from_user(&inv, argp, sizeof(inv)))
			return -EFAULT;
		return qti_fastrpc_do_invoke(fl, &inv.inv, inv.fds, 0);
	}
	case QTI_FASTRPC_IOCTL_INVOKE_ATTRS: {
		struct qti_fastrpc_ioctl_invoke_attrs inv;
		if (copy_from_user(&inv, argp, sizeof(inv)))
			return -EFAULT;
		return qti_fastrpc_do_invoke(fl, &inv.inv, inv.fds, inv.attrs);
	}
	case QTI_FASTRPC_IOCTL_INVOKE_CRC: {
		struct qti_fastrpc_ioctl_invoke_crc inv;
		if (copy_from_user(&inv, argp, sizeof(inv)))
			return -EFAULT;
		return qti_fastrpc_do_invoke(fl, &inv.inv, inv.fds, inv.attrs);
	}
	case QTI_FASTRPC_IOCTL_INVOKE_PERF: {
		struct qti_fastrpc_ioctl_invoke_perf inv;
		if (copy_from_user(&inv, argp, sizeof(inv)))
			return -EFAULT;
		return qti_fastrpc_do_invoke(fl, &inv.inv, inv.fds, inv.attrs);
	}
	case QTI_FASTRPC_IOCTL_INIT: {
		struct qti_fastrpc_ioctl_init init;
		if (copy_from_user(&init, argp, sizeof(init)))
			return -EFAULT;
		return qti_fastrpc_do_init(fl, &init, 0, 0);
	}
	case QTI_FASTRPC_IOCTL_INIT_ATTRS: {
		struct qti_fastrpc_ioctl_init_attrs ia;
		if (copy_from_user(&ia, argp, sizeof(ia)))
			return -EFAULT;
		return qti_fastrpc_do_init(fl, &ia.init, ia.attrs, ia.siglen);
	}
	case QTI_FASTRPC_IOCTL_GETINFO: {
		struct fastrpc_channel_ctx *new_cctx = NULL;
		u32 req_cid = 0, smmu = 1;

		if (copy_from_user(&req_cid, argp, sizeof(req_cid)))
			return -EFAULT;

		guard(mutex)(&fl->mutex);
		if (req_cid < SM8250_FASTRPC_MAX_DOMAINS &&
		    (req_cid != SDSP_DOMAIN_ID || READ_ONCE(sm8250_sdsp_route))) {
			guard(mutex)(&sm8250_cctx_lock);
			new_cctx = sm8250_fastrpc_cctx[req_cid];
			if (!new_cctx && req_cid == SDSP_DOMAIN_ID)
				return -ENODEV;
			if (new_cctx && new_cctx != fl->cctx)
				fastrpc_channel_ctx_get(new_cctx);
		}

		if (new_cctx && new_cctx != fl->cctx) {
			struct fastrpc_channel_ctx *old_cctx = fl->cctx;
			struct fastrpc_session_ctx *new_sctx;
			unsigned long flags;

			fl->cctx = new_cctx;
			new_sctx = fastrpc_session_alloc(fl);
			if (!new_sctx) {
				fl->cctx = old_cctx;
				fastrpc_channel_ctx_put(new_cctx);
				return -EBUSY;
			}
			spin_lock_irqsave(&old_cctx->lock, flags);
			list_del_init(&fl->user);
			spin_unlock_irqrestore(&old_cctx->lock, flags);
			fastrpc_session_free(old_cctx, fl->sctx);
			fastrpc_channel_ctx_put(old_cctx);
			fl->sctx = new_sctx;
			spin_lock_irqsave(&new_cctx->lock, flags);
			list_add_tail(&fl->user, &new_cctx->users);
			spin_unlock_irqrestore(&new_cctx->lock, flags);
		}
		pr_debug("adsprpc_compat: GETINFO comm=%s req_cid=%u -> domain=%d\n",
			 current->comm, req_cid, fl->cctx->domain_id);
		if (copy_to_user(argp, &smmu, sizeof(smmu)))
			return -EFAULT;
		return 0;
	}
	case QTI_FASTRPC_IOCTL_SETMODE:
		return 0;
	case QTI_FASTRPC_IOCTL_CONTROL: {
		struct qti_fastrpc_ioctl_control ctrl;
		if (copy_from_user(&ctrl, argp, sizeof(ctrl)))
			return -EFAULT;
		if (ctrl.req == 3) { /* FASTRPC_CONTROL_KALLOC */
			ctrl.kalloc.kalloc_support = 1;
			if (copy_to_user(argp, &ctrl, sizeof(ctrl)))
				return -EFAULT;
		}
		return 0;
	}
	case QTI_FASTRPC_IOCTL_GET_DSP_INFO: {
		struct qti_fastrpc_ioctl_capability qcap;
		struct fastrpc_ioctl_capability cap = { 0 };
		if (copy_from_user(&qcap, argp, sizeof(qcap)))
			return -EFAULT;
		cap.attribute_id = qcap.attribute_ID;
		if (cap.attribute_id >= FASTRPC_MAX_DSP_ATTRIBUTES) {
			qcap.capability = 0;
			if (copy_to_user(argp, &qcap, sizeof(qcap)))
				return -EFAULT;
			return 0;
		}
		err = fastrpc_get_info_from_kernel(&cap, fl);
		if (err)
			return err;
		qcap.capability = cap.capability;
		if (copy_to_user(argp, &qcap, sizeof(qcap)))
			return -EFAULT;
		return 0;
	}
	case QTI_FASTRPC_IOCTL_MMAP:
	case QTI_FASTRPC_IOCTL_MMAP_64:
		return fastrpc_req_mmap(fl, argp);
	case QTI_FASTRPC_IOCTL_MUNMAP:
	case QTI_FASTRPC_IOCTL_MUNMAP_64:
		return fastrpc_req_munmap(fl, argp);
	case QTI_FASTRPC_IOCTL_MEM_MAP: {
		struct qti_fastrpc_ioctl_mem_map qm;
		struct fastrpc_invoke_args args[4] = { [0 ... 3] = { 0 } };
		struct fastrpc_mem_map_req_msg req_msg = { 0 };
		struct fastrpc_mmap_rsp_msg rsp_msg = { 0 };
		struct fastrpc_phy_page pages = { 0 };
		struct fastrpc_map *map = NULL;
		u32 sc;

		if (copy_from_user(&qm, argp, sizeof(qm)))
			return -EFAULT;
		err = fastrpc_map_create(fl, qm.m.fd, qm.m.length, 0, &map);
		if (err)
			return err;
		req_msg.client_id = fl->client_id;
		req_msg.fd = qm.m.fd;
		req_msg.offset = qm.m.offset;
		req_msg.vaddrin = qm.m.vaddrin;
		map->va = (void *)(uintptr_t)qm.m.vaddrin;
		req_msg.flags = qm.m.flags;
		req_msg.num = sizeof(pages);
		req_msg.data_len = 0;

		args[0].ptr = (u64)(uintptr_t)&req_msg;
		args[0].length = sizeof(req_msg);
		args[0].fd = -1;

		pages.addr = map->dma_addr;
		pages.size = map->len;
		args[1].ptr = (u64)(uintptr_t)&pages;
		args[1].length = sizeof(pages);
		args[1].fd = -1;

		args[2].ptr = (u64)(uintptr_t)&pages;
		args[2].length = 0;
		args[2].fd = -1;

		args[3].ptr = (u64)(uintptr_t)&rsp_msg;
		args[3].length = sizeof(rsp_msg);
		args[3].fd = -1;

		sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MEM_MAP, 3, 1);
		err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc, args);
		if (err) {
			fastrpc_map_put(map);
			return err;
		}
		map->raddr = rsp_msg.vaddr;
		qm.m.vaddrout = rsp_msg.vaddr;
		if (copy_to_user(argp, &qm, sizeof(qm))) {
			struct fastrpc_mem_unmap um = {
				.fd = qm.m.fd,
				.vaddr = rsp_msg.vaddr,
				.length = map->len,
			};
			fastrpc_req_mem_unmap_impl(fl, &um);
			return -EFAULT;
		}
		return 0;
	}
	case QTI_FASTRPC_IOCTL_MEM_UNMAP: {
		struct qti_fastrpc_ioctl_mem_unmap qum;
		struct fastrpc_mem_unmap um = { 0 };
		if (copy_from_user(&qum, argp, sizeof(qum)))
			return -EFAULT;
		um.fd = qum.um.fd;
		um.vaddr = qum.um.vaddr;
		um.length = qum.um.length;
		return fastrpc_req_mem_unmap_impl(fl, &um);
	}
	case QTI_FASTRPC_IOCTL_INVOKE2: {
		struct qti_fastrpc_ioctl_invoke2 inv2;
		if (copy_from_user(&inv2, argp, sizeof(inv2)))
			return -EFAULT;
		if (inv2.req == QTI_FASTRPC_INVOKE2_ASYNC ||
		    inv2.req == QTI_FASTRPC_INVOKE2_ASYNC_RESPONSE ||
		    inv2.req == QTI_FASTRPC_INVOKE2_KERNEL_OPTIMIZATIONS)
			return -EPROTONOSUPPORT;
		pr_info_ratelimited("adsprpc_compat: unsupported INVOKE2 req=%u size=%u domain=%d comm=%s\n",
				    inv2.req, inv2.size,
				    fl->cctx->domain_id, current->comm);
		return -ENOTTY;
	}
	default:
		pr_info_ratelimited("adsprpc_compat: unhandled ioctl cmd=%#x (nr=%u size=%u) domain=%d comm=%s\n",
				    cmd, _IOC_NR(cmd), _IOC_SIZE(cmd),
				    fl->cctx->domain_id, current->comm);
		return -ENOTTY;
	}
}

static const struct file_operations adsprpc_compat_fops = {
	.open = fastrpc_device_open,
	.release = fastrpc_device_release,
	.unlocked_ioctl = adsprpc_compat_ioctl,
	.compat_ioctl = adsprpc_compat_ioctl,
};

static void fastrpc_register_legacy_dev(struct device *dev,
					struct fastrpc_channel_ctx *cctx,
					int slot, const char *name,
					bool is_secured)
{
	struct fastrpc_device *fdev;
	int err;

	if (slot < 0 || slot >= ARRAY_SIZE(cctx->legacy_fdevice))
		return;

	fdev = devm_kzalloc(dev, sizeof(*fdev), GFP_KERNEL);
	if (!fdev)
		return;
	fdev->secure = is_secured;
	fdev->cctx = cctx;
	fdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	fdev->miscdev.fops = &adsprpc_compat_fops;
	fdev->miscdev.name = name;
	fdev->miscdev.mode = 0666;
	err = misc_register(&fdev->miscdev);
	if (err) {
		dev_warn(dev, "legacy %s register failed: %d\n", name, err);
		return;
	}
	cctx->legacy_fdevice[slot] = fdev;
	dev_info(dev, "registered legacy /dev/%s (domain=%d)\n",
		 name, cctx->domain_id);
}

static void fastrpc_unregister_legacy_devs(struct fastrpc_channel_ctx *cctx)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(cctx->legacy_fdevice); i++) {
		if (cctx->legacy_fdevice[i]) {
			misc_deregister(&cctx->legacy_fdevice[i]->miscdev);
			cctx->legacy_fdevice[i] = NULL;
		}
	}
}

/* =========================================================================
 * SM8250 /sys/bus/msm_subsys + /sys/kernel/boot_slpi compat for sscrpcd
 * ========================================================================= */
struct sm8250_subsys_dev {
	struct device dev;
	const char *subsys_name;
};

static const struct bus_type sm8250_msm_subsys_bus = {
	.name = "msm_subsys",
};

static bool sm8250_msm_subsys_bus_ready;
static atomic_t sm8250_msm_subsys_next_idx = ATOMIC_INIT(0);

static int sm8250_msm_subsys_ensure_bus(void)
{
	int ret;

	if (READ_ONCE(sm8250_msm_subsys_bus_ready))
		return 0;

	ret = bus_register(&sm8250_msm_subsys_bus);
	if (ret)
		return ret;

	WRITE_ONCE(sm8250_msm_subsys_bus_ready, true);
	return 0;
}

const struct bus_type *sm8250_get_msm_subsys_bus(void)
{
	if (sm8250_msm_subsys_ensure_bus())
		return NULL;
	return &sm8250_msm_subsys_bus;
}
EXPORT_SYMBOL_GPL(sm8250_get_msm_subsys_bus);

int sm8250_msm_subsys_alloc_id(void)
{
	return atomic_fetch_inc(&sm8250_msm_subsys_next_idx);
}
EXPORT_SYMBOL_GPL(sm8250_msm_subsys_alloc_id);

static ssize_t sm8250_subsys_name_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct sm8250_subsys_dev *sdev = container_of(dev, struct sm8250_subsys_dev, dev);

	return sysfs_emit(buf, "%s\n", sdev->subsys_name);
}

static ssize_t sm8250_subsys_state_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "ONLINE\n");
}

static DEVICE_ATTR(name, 0444, sm8250_subsys_name_show, NULL);
static DEVICE_ATTR(state, 0444, sm8250_subsys_state_show, NULL);

static struct attribute *sm8250_subsys_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sm8250_subsys);

static void sm8250_subsys_release(struct device *dev)
{
	kfree(container_of(dev, struct sm8250_subsys_dev, dev));
}

static DEFINE_MUTEX(sm8250_slpi_boot_lock);

static struct rproc *sm8250_get_slpi(void)
{
	struct device_node *node;
	struct rproc *slpi;

	node = of_find_compatible_node(NULL, NULL, "qcom,sm8250-slpi-pas");
	if (!node)
		return NULL;
	slpi = rproc_get_by_phandle(node->phandle);
	of_node_put(node);
	return slpi;
}

static ssize_t sm8250_boot_slpi_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	struct rproc *slpi = sm8250_get_slpi();
	bool running;

	if (!slpi)
		return -ENODEV;
	running = READ_ONCE(slpi->state) == RPROC_RUNNING;
	rproc_put(slpi);
	return sysfs_emit(buf, "%u\n", running);
}

static ssize_t sm8250_boot_slpi_store(struct kobject *kobj,
				      struct kobj_attribute *attr,
				      const char *buf, size_t count)
{
	struct rproc *slpi;
	int ret = 0;

	if (!sysfs_streq(buf, "1"))
		return -EINVAL;

	guard(mutex)(&sm8250_slpi_boot_lock);
	slpi = sm8250_get_slpi();
	if (!slpi)
		return -ENODEV;
	if (READ_ONCE(slpi->state) == RPROC_OFFLINE) {
		ret = rproc_boot(slpi);
		pr_info("sm8250_slpi: Android boot request returned %d\n", ret);
	}
	rproc_put(slpi);
	if (ret)
		return ret;
	return count;
}

static struct kobj_attribute sm8250_boot_slpi_attr =
	__ATTR(boot, 0664, sm8250_boot_slpi_show, sm8250_boot_slpi_store);

static const struct file_operations sm8250_subsys_misc_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
};

static struct miscdevice sm8250_subsys_miscdevs[] = {
	{ .minor = MISC_DYNAMIC_MINOR, .name = "subsys_adsp",  .fops = &sm8250_subsys_misc_fops, .mode = 0644 },
#if !IS_ENABLED(CONFIG_QCOM_ESOC)
	{ .minor = MISC_DYNAMIC_MINOR, .name = "subsys_modem", .fops = &sm8250_subsys_misc_fops, .mode = 0644 },
#endif
	{ .minor = MISC_DYNAMIC_MINOR, .name = "subsys_slpi",  .fops = &sm8250_subsys_misc_fops, .mode = 0644 },
	{ .minor = MISC_DYNAMIC_MINOR, .name = "subsys_cdsp",  .fops = &sm8250_subsys_misc_fops, .mode = 0644 },
};

static int __init sm8250_msm_subsys_init(void)
{
	static const struct {
		const char *name;
		const char *compat;
	} subsys_entries[] = {
		{ "adsp", "qcom,sm8250-adsp-pas" },
#if !IS_ENABLED(CONFIG_QCOM_ESOC)
		{ "modem", NULL },
#endif
		{ "slpi", "qcom,sm8250-slpi-pas" },
		{ "cdsp", "qcom,sm8250-cdsp-pas" },
	};
	struct kobject *boot_slpi_kobj;
	int i, ret;

	if (!of_machine_is_compatible("qcom,sm8250"))
		return 0;

	ret = sm8250_msm_subsys_ensure_bus();
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(subsys_entries); i++) {
		struct sm8250_subsys_dev *sdev = kzalloc(sizeof(*sdev), GFP_KERNEL);
		struct platform_device *parent_pdev = NULL;
		struct device_node *np = NULL;
		int id;

		if (!sdev)
			continue;
		if (subsys_entries[i].compat) {
			np = of_find_compatible_node(NULL, NULL,
						     subsys_entries[i].compat);
			if (np) {
				parent_pdev = of_find_device_by_node(np);
				of_node_put(np);
			}
		}
		id = sm8250_msm_subsys_alloc_id();
		sdev->subsys_name = subsys_entries[i].name;
		sdev->dev.bus = &sm8250_msm_subsys_bus;
		sdev->dev.groups = sm8250_subsys_groups;
		sdev->dev.release = sm8250_subsys_release;
		if (parent_pdev)
			sdev->dev.parent = &parent_pdev->dev;
		dev_set_name(&sdev->dev, "subsys%d", id);
		if (device_register(&sdev->dev))
			put_device(&sdev->dev);
		if (parent_pdev)
			put_device(&parent_pdev->dev);
	}

	for (i = 0; i < ARRAY_SIZE(sm8250_subsys_miscdevs); i++) {
		if (misc_register(&sm8250_subsys_miscdevs[i]))
			pr_warn("sm8250_msm_subsys: failed to register /dev/%s\n",
				sm8250_subsys_miscdevs[i].name);
	}

	boot_slpi_kobj = kobject_create_and_add("boot_slpi", kernel_kobj);
	if (boot_slpi_kobj && sysfs_create_file(boot_slpi_kobj, &sm8250_boot_slpi_attr.attr))
		pr_warn("sm8250_msm_subsys: failed to create boot_slpi/boot\n");

	pr_info("sm8250_msm_subsys: registered /sys/bus/msm_subsys (%zu DSP entries)\n",
		ARRAY_SIZE(subsys_entries));
	return 0;
}
late_initcall(sm8250_msm_subsys_init);

static int fastrpc_cb_probe(struct platform_device *pdev)
{
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_session_ctx *sess;
	struct device *dev = &pdev->dev;
	int i, sessions = 0;
	unsigned long flags;
	int rc;

	cctx = dev_get_drvdata(dev->parent);
	if (!cctx)
		return -EINVAL;

	of_property_read_u32(dev->of_node, "qcom,nsessions", &sessions);

	spin_lock_irqsave(&cctx->lock, flags);
	if (cctx->sesscount >= FASTRPC_MAX_SESSIONS) {
		dev_err(&pdev->dev, "too many sessions\n");
		spin_unlock_irqrestore(&cctx->lock, flags);
		return -ENOSPC;
	}
	sess = &cctx->session[cctx->sesscount++];
	sess->used = false;
	sess->valid = true;
	sess->dev = dev;
	dev_set_drvdata(dev, sess);

	if (of_property_read_u32(dev->of_node, "reg", &sess->sid))
		dev_info(dev, "FastRPC Session ID not specified in DT\n");

	if (sessions > 0) {
		struct fastrpc_session_ctx *dup_sess;

		for (i = 1; i < sessions; i++) {
			if (cctx->sesscount >= FASTRPC_MAX_SESSIONS)
				break;
			dup_sess = &cctx->session[cctx->sesscount++];
			memcpy(dup_sess, sess, sizeof(*dup_sess));
		}
	}
	spin_unlock_irqrestore(&cctx->lock, flags);
	rc = dma_set_mask(dev, DMA_BIT_MASK(32));
	if (rc) {
		dev_err(dev, "32-bit DMA enable failed\n");
		return rc;
	}

	return 0;
}

static void fastrpc_cb_remove(struct platform_device *pdev)
{
	struct fastrpc_channel_ctx *cctx = dev_get_drvdata(pdev->dev.parent);
	struct fastrpc_session_ctx *sess = dev_get_drvdata(&pdev->dev);
	unsigned long flags;
	int i;

	spin_lock_irqsave(&cctx->lock, flags);
	for (i = 0; i < FASTRPC_MAX_SESSIONS; i++) {
		if (cctx->session[i].sid == sess->sid) {
			cctx->session[i].valid = false;
			cctx->sesscount--;
		}
	}
	spin_unlock_irqrestore(&cctx->lock, flags);
}

static const struct of_device_id fastrpc_match_table[] = {
	{ .compatible = "qcom,fastrpc-compute-cb", },
	{}
};

static struct platform_driver fastrpc_cb_driver = {
	.probe = fastrpc_cb_probe,
	.remove = fastrpc_cb_remove,
	.driver = {
		.name = "qcom,fastrpc-cb",
		.of_match_table = fastrpc_match_table,
		.suppress_bind_attrs = true,
	},
};

static int fastrpc_device_register(struct device *dev, struct fastrpc_channel_ctx *cctx,
				   bool is_secured, const char *domain)
{
	struct fastrpc_device *fdev;
	int err;

	fdev = devm_kzalloc(dev, sizeof(*fdev), GFP_KERNEL);
	if (!fdev)
		return -ENOMEM;

	fdev->secure = is_secured;
	fdev->cctx = cctx;
	fdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	fdev->miscdev.fops = &fastrpc_fops;
	fdev->miscdev.name = devm_kasprintf(dev, GFP_KERNEL, "fastrpc-%s%s",
					    domain, is_secured ? "-secure" : "");
	if (!fdev->miscdev.name)
		return -ENOMEM;

	err = misc_register(&fdev->miscdev);
	if (!err) {
		if (is_secured)
			cctx->secure_fdevice = fdev;
		else
			cctx->fdevice = fdev;
	}

	return err;
}

static int fastrpc_get_domain_id(const char *domain)
{
	if (!strncmp(domain, "adsp", 4))
		return ADSP_DOMAIN_ID;
	else if (!strncmp(domain, "cdsp", 4))
		return CDSP_DOMAIN_ID;
	else if (!strncmp(domain, "mdsp", 4))
		return MDSP_DOMAIN_ID;
	else if (!strncmp(domain, "sdsp", 4))
		return SDSP_DOMAIN_ID;
	else if (!strncmp(domain, "gdsp", 4))
		return GDSP_DOMAIN_ID;

	return -EINVAL;
}

static int fastrpc_init_reserved_mem(struct fastrpc_channel_ctx *cctx,
				     struct device *rdev, u32 domain_id)
{
	struct device_node *rmem_np;
	struct resource res;
	u64 src_perms;
	int err;

	/* Only SDSP and ADSP domains use a reserved remote heap region */
	if (domain_id != SDSP_DOMAIN_ID && domain_id != ADSP_DOMAIN_ID)
		return 0;

	rmem_np = of_parse_phandle(rdev->of_node, "memory-region", 0);
	if (!rmem_np)
		return 0;

	/*
	 * Never hand a reusable CMA pool's raw physical range directly to the
	 * DSP; only dedicated no-map regions may be cached as static remote heap.
	 */
	if (of_property_read_bool(rmem_np, "reusable") ||
	    !of_property_read_bool(rmem_np, "no-map")) {
		of_node_put(rmem_np);
		dev_info(rdev, "skipping non-dedicated memory-region for static remote heap\n");
		return 0;
	}
	of_node_put(rmem_np);

	err = of_reserved_mem_region_to_resource(rdev->of_node, 0, &res);
	if (err) {
		/*
		 * The reserved-memory region is optional at probe time. For
		 * the Audio PD (ADSP) domain its absence is validated later in
		 * fastrpc_init_create_static_process(), so keep probing here.
		 */
		return 0;
	}

	/*
	 * Audio PD (ADSP) is a static PD: cache the region so its lifetime
	 * is tied to the rpmsg channel instead of being controlled by
	 * userspace.
	 */
	if (domain_id == ADSP_DOMAIN_ID) {
		cctx->remote_heap_addr = res.start;
		cctx->remote_heap_size = resource_size(&res);
	}

	if (!cctx->vmcount)
		return 0;

	src_perms = BIT(QCOM_SCM_VMID_HLOS);
	return qcom_scm_assign_mem(res.start, resource_size(&res), &src_perms,
				  cctx->vmperms, cctx->vmcount);
}

/*
 * Lightweight synchronous ADSP wake/re-sleep nudge for SM8250 s2idle.
 * Sends a single FASTRPC_RMID_INIT_RELEASE RPC with a bounded 200 ms timeout
 * and releases all local session/context references cleanly.
 */
int qcom_fastrpc_adsp_nudge(void)
{
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_user *fl;
	struct fastrpc_invoke_ctx *ctx;
	struct fastrpc_invoke_args args[1];
	unsigned long flags;
	int client_id, err = 0;
	u32 sc;

	mutex_lock(&sm8250_cctx_lock);
	cctx = sm8250_fastrpc_cctx[ADSP_DOMAIN_ID];
	if (cctx)
		fastrpc_channel_ctx_get(cctx);
	mutex_unlock(&sm8250_cctx_lock);

	if (!cctx)
		return -ENODEV;
	if (!READ_ONCE(cctx->rpdev)) {
		fastrpc_channel_ctx_put(cctx);
		return -EPIPE;
	}

	fl = kzalloc(sizeof(*fl), GFP_KERNEL);
	if (!fl) {
		fastrpc_channel_ctx_put(cctx);
		return -ENOMEM;
	}

	spin_lock_init(&fl->lock);
	mutex_init(&fl->mutex);
	INIT_LIST_HEAD(&fl->pending);
	INIT_LIST_HEAD(&fl->interrupted);
	INIT_LIST_HEAD(&fl->maps);
	INIT_LIST_HEAD(&fl->mmaps);
	INIT_LIST_HEAD(&fl->user);
	fl->cctx = cctx;
	fl->is_secure_dev = false;

	fl->sctx = fastrpc_session_alloc(fl);
	if (!fl->sctx) {
		mutex_destroy(&fl->mutex);
		kfree(fl);
		fastrpc_channel_ctx_put(cctx);
		return -EBUSY;
	}

	spin_lock_irqsave(&cctx->lock, flags);
	list_add_tail(&fl->user, &cctx->users);
	spin_unlock_irqrestore(&cctx->lock, flags);
	kref_init(&fl->refcount);

	client_id = fl->client_id;
	memset(args, 0, sizeof(args));
	args[0].ptr = (u64)(uintptr_t)&client_id;
	args[0].length = sizeof(client_id);
	args[0].fd = -1;
	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_RELEASE, 1, 0);

	ctx = fastrpc_context_alloc(fl, true, sc, args);
	if (IS_ERR(ctx)) {
		err = PTR_ERR(ctx);
		goto out_user;
	}

	err = fastrpc_get_args(true, ctx);
	if (err)
		goto out_ctx;

	dma_wmb();
	err = fastrpc_invoke_send(fl->sctx, ctx, true, FASTRPC_INIT_HANDLE);
	if (err)
		goto out_ctx;

	if (!wait_for_completion_timeout(&ctx->work, msecs_to_jiffies(200))) {
		spin_lock(&fl->lock);
		ctx->args = NULL;
		spin_unlock(&fl->lock);
		err = -ETIMEDOUT;
		goto out_user;
	}

	dma_rmb();
	err = fastrpc_put_args(ctx, true);

out_ctx:
	spin_lock(&fl->lock);
	list_del_init(&ctx->node);
	spin_unlock(&fl->lock);
	fastrpc_context_put(ctx);

out_user:
	spin_lock_irqsave(&cctx->lock, flags);
	list_del(&fl->user);
	spin_unlock_irqrestore(&cctx->lock, flags);
	fastrpc_session_free(cctx, fl->sctx);
	fastrpc_user_put(fl);
	return err;
}
EXPORT_SYMBOL_GPL(qcom_fastrpc_adsp_nudge);

static int fastrpc_rpmsg_probe(struct rpmsg_device *rpdev)
{
	struct device *rdev = &rpdev->dev;
	struct fastrpc_channel_ctx *data;
	int i, err, domain_id = -1, vmcount;
	const char *domain;
	bool secure_dsp;
	unsigned int vmids[FASTRPC_MAX_VMIDS];

	err = of_property_read_string(rdev->of_node, "label", &domain);
	if (err) {
		dev_info(rdev, "FastRPC Domain not specified in DT\n");
		return err;
	}

	domain_id = fastrpc_get_domain_id(domain);

	if (domain_id < 0) {
		dev_info(rdev, "FastRPC Domain %s not supported\n", domain);
		return -EINVAL;
	}

	if (of_reserved_mem_device_init_by_idx(rdev, rdev->of_node, 0))
		dev_info(rdev, "no reserved DMA memory for FASTRPC\n");

	vmcount = of_property_read_variable_u32_array(rdev->of_node,
				"qcom,vmids", &vmids[0], 0, FASTRPC_MAX_VMIDS);
	if (vmcount < 0)
		vmcount = 0;
	else if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	if (vmcount) {
		data->vmcount = vmcount;
		for (i = 0; i < data->vmcount; i++) {
			data->vmperms[i].vmid = vmids[i];
			data->vmperms[i].perm = QCOM_SCM_PERM_RWX;
		}
	}

	err = fastrpc_init_reserved_mem(data, rdev, domain_id);
	if (err)
		goto err_free_data;

	secure_dsp = !(of_property_read_bool(rdev->of_node, "qcom,non-secure-domain"));
	data->secure = secure_dsp;

	switch (domain_id) {
	case ADSP_DOMAIN_ID:
	case MDSP_DOMAIN_ID:
	case SDSP_DOMAIN_ID:
		/* Unsigned PD offloading is only supported on CDSP and GDSP */
		data->unsigned_support = false;
		err = fastrpc_device_register(rdev, data, secure_dsp, domain);
		if (err)
			goto err_free_data;
		break;
	case CDSP_DOMAIN_ID:
	case GDSP_DOMAIN_ID:
		data->unsigned_support = true;
		/* Create both device nodes so that we can allow both Signed and Unsigned PD */
		err = fastrpc_device_register(rdev, data, true, domain);
		if (err)
			goto err_free_data;

		err = fastrpc_device_register(rdev, data, false, domain);
		if (err)
			goto err_deregister_fdev;
		break;
	default:
		err = -EINVAL;
		goto err_free_data;
	}

	kref_init(&data->refcount);

	rdev->dma_mask = &data->dma_mask;
	dma_set_mask_and_coherent(rdev, DMA_BIT_MASK(32));
	INIT_LIST_HEAD(&data->users);
	INIT_LIST_HEAD(&data->invoke_interrupted_mmaps);
	INIT_LIST_HEAD(&data->rh_mmaps);
	spin_lock_init(&data->lock);
	idr_init(&data->ctx_idr);
	data->domain_id = domain_id;
	data->rpdev = rpdev;
	dev_set_drvdata(&rpdev->dev, data);

	err = of_platform_populate(rdev->of_node, NULL, NULL, rdev);
	if (err)
		goto err_deregister_fdev;

	if (of_machine_is_compatible("qcom,sm8250")) {
		if (domain_id >= 0 && domain_id < SM8250_FASTRPC_MAX_DOMAINS) {
			guard(mutex)(&sm8250_cctx_lock);
			sm8250_fastrpc_cctx[domain_id] = data;
		}
		if (!strcmp(domain, "adsp")) {
			fastrpc_register_legacy_dev(rdev, data, 0, "adsprpc-smd", false);
			fastrpc_register_legacy_dev(rdev, data, 1, "adsprpc-smd-secure", true);
		} else if (!strcmp(domain, "sdsp")) {
			fastrpc_register_legacy_dev(rdev, data, 0, "sdsprpc-smd", false);
			fastrpc_register_legacy_dev(rdev, data, 1, "sdsprpc-smd-secure", true);
		} else if (!strcmp(domain, "cdsp")) {
			fastrpc_register_legacy_dev(rdev, data, 0, "cdsprpc-smd", false);
		}
	}

	return 0;

err_deregister_fdev:
	fastrpc_unregister_legacy_devs(data);
	if (data->fdevice)
		misc_deregister(&data->fdevice->miscdev);
	if (data->secure_fdevice)
		misc_deregister(&data->secure_fdevice->miscdev);

err_free_data:
	kfree(data);
	return err;
}

static void fastrpc_notify_users(struct fastrpc_user *user)
{
	struct fastrpc_invoke_ctx *ctx;

	spin_lock(&user->lock);
	list_for_each_entry(ctx, &user->pending, node) {
		ctx->retval = -EPIPE;
		complete(&ctx->work);
	}
	list_for_each_entry(ctx, &user->interrupted, node) {
		ctx->retval = -EPIPE;
		complete(&ctx->work);
	}
	spin_unlock(&user->lock);
}

static void fastrpc_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct fastrpc_channel_ctx *cctx = dev_get_drvdata(&rpdev->dev);
	struct fastrpc_buf *buf, *b;
	struct fastrpc_user *user;
	unsigned long flags;

	if (cctx->domain_id >= 0 && cctx->domain_id < SM8250_FASTRPC_MAX_DOMAINS) {
		guard(mutex)(&sm8250_cctx_lock);
		if (sm8250_fastrpc_cctx[cctx->domain_id] == cctx)
			sm8250_fastrpc_cctx[cctx->domain_id] = NULL;
	}

	/* No invocations past this point */
	spin_lock_irqsave(&cctx->lock, flags);
	cctx->rpdev = NULL;
	list_for_each_entry(user, &cctx->users, user)
		fastrpc_notify_users(user);
	spin_unlock_irqrestore(&cctx->lock, flags);

	fastrpc_unregister_legacy_devs(cctx);

	if (cctx->fdevice)
		misc_deregister(&cctx->fdevice->miscdev);

	if (cctx->secure_fdevice)
		misc_deregister(&cctx->secure_fdevice->miscdev);

	list_for_each_entry_safe(buf, b, &cctx->invoke_interrupted_mmaps, node)
		list_del(&buf->node);

	list_for_each_entry_safe(buf, b, &cctx->rh_mmaps, node) {
		int err;

		list_del(&buf->node);
		err = fastrpc_rh_unassign_to_hlos(cctx, buf->dma_addr, buf->size);
		if (err) {
			dev_err(&rpdev->dev,
				"Failed to assign rh mmap back to HLOS: addr %pad size %#llx err %d\n",
				&buf->dma_addr, buf->size, err);
			continue;
		}
		fastrpc_buf_free(buf);
	}

	if (cctx->remote_heap_size && cctx->vmcount) {
		u64 src_perms = 0;
		int err, i;
		struct qcom_scm_vmperm dst_perms;

		for (i = 0; i < cctx->vmcount; i++)
			src_perms |= BIT(cctx->vmperms[i].vmid);

		dst_perms.vmid = QCOM_SCM_VMID_HLOS;
		dst_perms.perm = QCOM_SCM_PERM_RWX;

		err = qcom_scm_assign_mem(cctx->remote_heap_addr,
					  cctx->remote_heap_size, &src_perms,
					  &dst_perms, 1);
		if (err)
			dev_err(&rpdev->dev,
				"Failed to assign memory back to HLOS: addr %pa size %#llx err %d\n",
				&cctx->remote_heap_addr, cctx->remote_heap_size, err);
	}

	if (cctx->remote_heap) {
		fastrpc_buf_free(cctx->remote_heap);
		cctx->remote_heap = NULL;
	}

	of_platform_depopulate(&rpdev->dev);

	fastrpc_channel_ctx_put(cctx);
}

static int fastrpc_rpmsg_callback(struct rpmsg_device *rpdev, void *data,
				  int len, void *priv, u32 addr)
{
	struct fastrpc_channel_ctx *cctx = dev_get_drvdata(&rpdev->dev);
	struct fastrpc_invoke_rsp *rsp = data;
	struct fastrpc_invoke_ctx *ctx;
	unsigned long flags;
	unsigned long ctxid;

	if (len < sizeof(*rsp))
		return -EINVAL;

	if (!cctx)
		return -ENODEV;

	ctxid = ((rsp->ctx & FASTRPC_CTXID_MASK) >> 4);

	spin_lock_irqsave(&cctx->lock, flags);
	ctx = idr_find(&cctx->ctx_idr, ctxid);
	spin_unlock_irqrestore(&cctx->lock, flags);

	if (!ctx) {
		dev_err(&rpdev->dev, "No context ID matches response\n");
		return -ENOENT;
	}

	ctx->retval = rsp->retval;
	complete(&ctx->work);

	/*
	 * The DMA buffer associated with the context cannot be freed in
	 * interrupt context so schedule it through a worker thread to
	 * avoid a kernel BUG.
	 */
	schedule_work(&ctx->put_work);

	return 0;
}

static const struct of_device_id fastrpc_rpmsg_of_match[] = {
	{ .compatible = "qcom,fastrpc" },
	{ },
};
MODULE_DEVICE_TABLE(of, fastrpc_rpmsg_of_match);

static struct rpmsg_driver fastrpc_driver = {
	.probe = fastrpc_rpmsg_probe,
	.remove = fastrpc_rpmsg_remove,
	.callback = fastrpc_rpmsg_callback,
	.drv = {
		.name = "qcom,fastrpc",
		.of_match_table = fastrpc_rpmsg_of_match,
	},
};

static int fastrpc_init(void)
{
	int ret;

	ret = platform_driver_register(&fastrpc_cb_driver);
	if (ret < 0) {
		pr_err("fastrpc: failed to register cb driver\n");
		return ret;
	}

	ret = register_rpmsg_driver(&fastrpc_driver);
	if (ret < 0) {
		pr_err("fastrpc: failed to register rpmsg driver\n");
		platform_driver_unregister(&fastrpc_cb_driver);
		return ret;
	}

	return 0;
}
module_init(fastrpc_init);

static void fastrpc_exit(void)
{
	platform_driver_unregister(&fastrpc_cb_driver);
	unregister_rpmsg_driver(&fastrpc_driver);
}
module_exit(fastrpc_exit);

MODULE_DESCRIPTION("Qualcomm FastRPC");
MODULE_LICENSE("GPL v2");
MODULE_IMPORT_NS("DMA_BUF");
