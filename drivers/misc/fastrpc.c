// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2011-2018, The Linux Foundation. All rights reserved.
// Copyright (c) 2018, Linaro Limited

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/idr.h>
#include <linux/iommu.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/of_address.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/limits.h>
#include <linux/platform_device.h>
#include <linux/sort.h>
#include <linux/of_platform.h>
#include <linux/rpmsg.h>
#include <linux/notifier.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <uapi/misc/fastrpc.h>
#include <linux/of_reserved_mem.h>
#include <linux/bits.h>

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
/* Add memory to static PD pool protection thru hypervisor */
#define ADSP_MMAP_REMOTE_HEAP_ADDR  8
/* Add memory to userPD pool, for user heap */
#define ADSP_MMAP_ADD_PAGES 0x1000
/* Add memory to userPD pool, for LLC heap */
#define ADSP_MMAP_ADD_PAGES_LLC 0x3000,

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
	int pgidx;
	u64 export_offset;
	u64 mstart;
	u64 mend;
	u64 offset;
};

struct fastrpc_buf {
	/* Legacy MMAP may pin an ordinary export instead of allocating pages. */
	struct fastrpc_map *import;
	u64 requested;
	dma_addr_t alloc_dma; /* DMA API handle before adding the DSP SID */
	struct dma_buf *dmabuf;
	struct device *dev;
	bool remote_dev_ref;
	void *virt;
	dma_addr_t dma_addr;
	u64 size;
	/* Lock for dma buf attachments */
	struct mutex lock;
	struct list_head attachments;
	/* mmap support */
	struct list_head node; /* list of user requested mmaps */
	uintptr_t raddr;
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
	bool handle;
	bool unmapping; /* protected by fl->lock */
	struct kref refcount;
};

struct fastrpc_invoke_ctx {
	int nscalars;
	int nbufs;
	int retval;
	struct pid *caller;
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
	/* Its thread's wait ended in -ERESTARTSYS; the call is still with the DSP. */
	bool interrupted;
	/* Protected by cctx->lock. */
	bool response_pending;
	bool response_done;
	bool cancelled;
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
	bool legacy_bank;
	pid_t legacy_owner;
	bool used;
	bool valid;
};

struct fastrpc_soc_data {
	u32 sid_pos;
	u32 dma_addr_bits_cdsp;
	u32 dma_addr_bits_default;
};

/* One MSM8998 LPASS transport. A new channel must not reuse an old
 * channel's banks while a file or a remote response still owns them.
 */
static DEFINE_SPINLOCK(legacy_gate_lock);
static bool legacy_channel_busy;
static struct fastrpc_channel_ctx *legacy_detached;
static bool legacy_stopping;
static bool legacy_powered_down;
static struct rpmsg_device *legacy_waiter;
static void fastrpc_legacy_restart(struct work_struct *work);
static DECLARE_WORK(legacy_restart_work, fastrpc_legacy_restart);

/* The bus destroys the GLINK endpoint on probe failure. Keep one
 * replacement bound but unpublished until the previous channel drains.
 */
static int fastrpc_legacy_reserve(struct rpmsg_device *rpdev)
{
	guard(spinlock_irqsave)(&legacy_gate_lock);
	if (legacy_waiter)
		return -EBUSY;
	if (legacy_channel_busy) {
		legacy_waiter = rpdev;
		return -EINPROGRESS;
	}
	legacy_channel_busy = true;
	return 0;
}

static void fastrpc_legacy_drained(bool uncertain)
{
	guard(spinlock_irqsave)(&legacy_gate_lock);
	if (uncertain)
		return;
	legacy_channel_busy = false;
	if (legacy_waiter)
		schedule_work(&legacy_restart_work);
}

struct fastrpc_channel_ctx {
	bool legacy_generation;
	bool legacy_uncertain;
	bool legacy_retired;
	struct list_head quarantine;
	bool native_traffic;
	int domain_id;
	int sesscount;
	int vmcount;
	struct qcom_scm_vmperm vmperms[FASTRPC_MAX_VMIDS];
	struct rpmsg_device *rpdev;
	/* Serializes sleeping sends with endpoint invalidation. */
	struct mutex transport_mutex;
	struct fastrpc_session_ctx session[FASTRPC_MAX_SESSIONS];
	spinlock_t lock;
	struct idr ctx_idr;
	struct list_head users;
	struct kref refcount;
	/* Flag if dsp attributes are cached */
	bool valid_attributes;
	u32 dsp_attributes[FASTRPC_MAX_DSP_ATTRIBUTES];
	struct fastrpc_device *legacy_fdevice;
	struct fastrpc_device *secure_fdevice;
	struct fastrpc_device *fdevice;
	struct fastrpc_buf *remote_heap;
	struct list_head invoke_interrupted_mmaps;
	bool secure;
	bool unsigned_support;
	u64 dma_mask;
	const struct fastrpc_soc_data *soc_data;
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
	struct list_head mmaps;
	bool legacy_pages_unordered;

	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_session_ctx *sctx;
	struct fastrpc_buf *init_mem;

	int client_id;
	int pd;
	bool is_secure_dev;
	/* The remote root process is keyed by numeric TGID. */
	struct pid *legacy_opener;
	struct mutex legacy_mutex;
	pid_t opener_tgid;
	bool legacy_info;
	bool legacy_attached;
	/* Lock for lists */
	spinlock_t lock;
	/* lock for allocations */
	struct mutex mutex;
	/* Reference count */
	struct kref refcount;
};

/*
 * Prepare the consolidated iova to send to DSP by prepending the SID
 * to smmu PA at the appropriate position
 */
static inline u64 fastrpc_sid_offset(struct fastrpc_channel_ctx *cctx,
				     struct fastrpc_session_ctx *sctx)
{
	return (u64)sctx->sid << cctx->soc_data->sid_pos;
}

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

/* Creation has stricter requirements than the fd-based release lookup. */
static int fastrpc_map_lookup_compatible(struct fastrpc_user *fl, int fd,
		struct dma_buf *buf, u64 len, u32 attr, bool handle,
		struct fastrpc_map **ppmap)
{
	struct fastrpc_map *map;
	int ret = -ENOENT;

	spin_lock(&fl->lock);
	list_for_each_entry(map, &fl->maps, node) {
		if (map->fd != fd || map->buf != buf)
			continue;
		/* DSP release identifies only the fd, not the mapping class. */
		if (map->unmapping || handle || map->handle ||
		    (fl->legacy_info ? len > map->size : map->len != len) ||
		    map->attr != attr) {
			ret = -EBUSY;
			break;
		}
		if (fastrpc_map_get(map)) {
			/* Meta unlinks the last reference under hlock before
			 * detaching DMA. Here a dying entry can remain visible
			 * through detach. It no longer owns an invocable range.
			 */
			if (fl->legacy_info && !handle) {
				pr_info_ratelimited("q1rpc retired map skipped\n");
				continue;
			}
			ret = -EBUSY;
			break;
		}
		*ppmap = map;
		ret = 0;
		break;
	}
	spin_unlock(&fl->lock);
	return ret;
}

static void fastrpc_buf_free(struct fastrpc_buf *buf)
{
	dma_free_coherent(buf->dev, buf->size, buf->virt,
			  buf->alloc_dma);
	if (buf->remote_dev_ref)
		put_device(buf->dev);
	kfree(buf);
}

static int __fastrpc_buf_alloc(struct device *dev,
			     u64 size, struct fastrpc_buf **obuf)
{
	struct fastrpc_buf *buf;

	buf = kzalloc_obj(*buf);
	if (!buf)
		return -ENOMEM;

	INIT_LIST_HEAD(&buf->attachments);
	INIT_LIST_HEAD(&buf->node);
	mutex_init(&buf->lock);

	buf->virt = NULL;
	buf->dma_addr = 0;
	buf->size = size;
	buf->dev = dev;
	buf->raddr = 0;

	buf->virt = dma_alloc_coherent(dev, buf->size, &buf->dma_addr,
				       GFP_KERNEL);
	if (!buf->virt) {
		mutex_destroy(&buf->lock);
		kfree(buf);
		return -ENOMEM;
	}

	buf->alloc_dma = buf->dma_addr;
	*obuf = buf;

	return 0;
}

static int fastrpc_buf_alloc(struct fastrpc_user *fl, struct device *dev,
			     u64 size, struct fastrpc_buf **obuf)
{
	int ret;
	struct fastrpc_buf *buf;

	ret = __fastrpc_buf_alloc(dev, size, obuf);
	if (ret)
		return ret;

	buf = *obuf;

	if (fl->sctx && fl->sctx->sid)
		buf->dma_addr += fastrpc_sid_offset(fl->cctx, fl->sctx);

	return 0;
}

static int fastrpc_remote_heap_alloc(struct fastrpc_user *fl, u64 size,
				     struct fastrpc_buf **obuf)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	struct device *rdev;
	int ret;

	/* Exclude endpoint removal while allocating against the rpmsg device. */
	mutex_lock(&cctx->transport_mutex);
	if (!cctx->rpdev) {
		ret = -EPIPE;
		goto out;
	}
	rdev = get_device(&cctx->rpdev->dev);
	ret = __fastrpc_buf_alloc(rdev, size, obuf);
	if (ret)
		put_device(rdev);
	else
		(*obuf)->remote_dev_ref = true;
out:
	mutex_unlock(&cctx->transport_mutex);
	return ret;
}

static void fastrpc_channel_ctx_free(struct kref *ref)
{
	struct fastrpc_buf *buf, *b;
	struct fastrpc_channel_ctx *cctx;

	cctx = container_of(ref, struct fastrpc_channel_ctx, refcount);

	/* No more interrupted waiters. Disconnect alone cannot retire DMA. */
	list_for_each_entry_safe(buf, b, &cctx->invoke_interrupted_mmaps, node)
		list_del(&buf->node);

	idr_destroy(&cctx->ctx_idr);
	if (cctx->legacy_generation)
		fastrpc_legacy_drained((cctx->legacy_uncertain && !cctx->legacy_retired) ||
				       cctx->native_traffic);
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

static void fastrpc_session_free(struct fastrpc_channel_ctx *cctx,
				 struct fastrpc_session_ctx *session)
{
	struct device *dev = NULL;
	unsigned long flags;

	spin_lock_irqsave(&cctx->lock, flags);
	session->legacy_owner = 0;
	session->used = false;
	if (!session->valid) {
		dev = session->dev;
		session->dev = NULL;
	}
	spin_unlock_irqrestore(&cctx->lock, flags);
	put_device(dev);
}

static void fastrpc_remote_free(struct fastrpc_buf *buf)
{
	if (buf->import) {
		fastrpc_map_put(buf->import);
		kfree(buf);
	} else {
		fastrpc_buf_free(buf);
	}
}

static void fastrpc_user_free(struct kref *ref)
{
	struct fastrpc_user *fl = container_of(ref, struct fastrpc_user, refcount);
	struct fastrpc_invoke_ctx *ctx, *n;
	struct fastrpc_map *map, *m;
	struct fastrpc_buf *buf, *b;

	if (fl->init_mem)
		fastrpc_buf_free(fl->init_mem);

	list_for_each_entry_safe(ctx, n, &fl->pending, node) {
		list_del(&ctx->node);
		fastrpc_context_put(ctx);
	}

	/* Retire remote references before the remaining process maps. */
	list_for_each_entry_safe(buf, b, &fl->mmaps, node) {
		list_del(&buf->node);
		fastrpc_remote_free(buf);
	}

	list_for_each_entry_safe(map, m, &fl->maps, node)
		fastrpc_map_put(map);

	/* Late responses pin the bank and client ID through DMA cleanup. */
	if (fl->sctx)
		fastrpc_session_free(fl->cctx, fl->sctx);
	put_pid(fl->legacy_opener);
	fastrpc_channel_ctx_put(fl->cctx);
	mutex_destroy(&fl->legacy_mutex);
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

static void fastrpc_release_args(struct fastrpc_invoke_ctx *ctx)
{
	if (ctx->caller) {
		kfree(ctx->args);
		put_pid(ctx->caller);
	}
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
	fastrpc_release_args(ctx);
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
	int i, next = 0;

	for (i = 0; i < ctx->nbufs; ++i) {
		ctx->olaps[i].start = ctx->args[i].ptr;
		ctx->olaps[i].end = ctx->olaps[i].start + ctx->args[i].length;
		ctx->olaps[i].raix = i;
		/* 4.4 packs pages for nonempty buffers in argument order. */
		if (!ctx->fl->legacy_info)
			ctx->olaps[i].pgidx = i;
		else if (ctx->args[i].length)
			ctx->olaps[i].pgidx = next++;
	}

	sort(ctx->olaps, ctx->nbufs, sizeof(*ctx->olaps), olaps_cmp, NULL);

	for (i = 0; i < ctx->nbufs; ++i) {
		/* A mapped argument consumes no inline bytes. Never use its
		 * end as the base for a later inline copy.
		 */
		if (ctx->fl->legacy_info && ctx->args[ctx->olaps[i].raix].fd != -1 &&
		    ctx->args[ctx->olaps[i].raix].fd != 0)
			continue;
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

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&ctx->node);
	ctx->fl = user;
	ctx->nscalars = REMOTE_SCALARS_LENGTH(sc);
	ctx->nbufs = REMOTE_SCALARS_INBUFS(sc) +
		     REMOTE_SCALARS_OUTBUFS(sc);

	if (ctx->nscalars) {
		ctx->maps = kzalloc_objs(*ctx->maps, ctx->nscalars);
		if (!ctx->maps) {
			kfree(ctx);
			return ERR_PTR(-ENOMEM);
		}
		ctx->olaps = kzalloc_objs(*ctx->olaps, ctx->nscalars);
		if (!ctx->olaps) {
			kfree(ctx->maps);
			kfree(ctx);
			return ERR_PTR(-ENOMEM);
		}
		/* User ioctl storage goes away even when the wait is interrupted. */
		ctx->args = kernel ? args : kmemdup(args, array_size(ctx->nscalars,
								   sizeof(*args)), GFP_KERNEL);
		if (!ctx->args) {
			kfree(ctx->olaps);
			kfree(ctx->maps);
			kfree(ctx);
			return ERR_PTR(-ENOMEM);
		}
		fastrpc_get_buff_overlaps(ctx);
	}

	/* Released in fastrpc_context_put() */
	fastrpc_channel_ctx_get(cctx);
	/* Take a reference to user, released in fastrpc_context_free() */
	fastrpc_user_get(user);

	ctx->sc = sc;
	ctx->retval = -1;
	if (!kernel)
		ctx->caller = get_task_pid(current, PIDTYPE_PID);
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
	fastrpc_release_args(ctx);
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

	a = kzalloc_obj(*a);
	if (!a)
		return -ENOMEM;

	ret = dma_get_sgtable(buffer->dev, &a->sgt, buffer->virt,
			      buffer->alloc_dma,
			      buffer->size);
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
				 buf->alloc_dma, size);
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

static dma_addr_t fastrpc_compute_dma_addr(struct fastrpc_user *fl, dma_addr_t sg_dma_addr)
{
	return sg_dma_addr + fastrpc_sid_offset(fl->cctx, fl->sctx);
}

/* Legacy ADSP has no protected bank or ownership transfer contract. */
static int fastrpc_legacy_admit(struct fastrpc_user *fl, struct dma_buf *buf,
				u64 len, u32 attr)
{
	struct iommu_domain *domain;

	if (!fl->is_secure_dev || !fl->cctx->secure ||
	    fl->cctx->domain_id != ADSP_DOMAIN_ID || !fl->sctx ||
	    !fl->sctx->dev || fl->cctx->soc_data->sid_pos != 32)
		return -EACCES;
	if (attr || !buf->ops->is_ordinary_allocation ||
	    !buf->ops->is_ordinary_allocation(buf))
		return -EOPNOTSUPP;
	if (!len || len > buf->size || !PAGE_ALIGNED(buf->size))
		return -EINVAL;
	domain = iommu_get_domain_for_dev(fl->sctx->dev);
	if (!domain || !iommu_is_dma_domain(domain))
		return -EACCES;
	return 0;
}

/* Return the page base relative to the export, not to the VMA. */
static int fastrpc_legacy_offset(struct vm_area_struct *vma, struct fastrpc_map *map,
				 u64 ptr, u64 len, u64 *page_offset)
{
	u64 offset;

	if (!vma || vma->vm_file != map->buf->file ||
	    ptr < vma->vm_start || ptr >= vma->vm_end ||
	    !len || len > vma->vm_end - ptr ||
	    vma->vm_pgoff >= map->size >> PAGE_SHIFT)
		return -EINVAL;

	offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	if (ptr - vma->vm_start >= map->size - offset)
		return -EINVAL;
	offset += ptr - vma->vm_start;
	if (len > map->size - offset)
		return -EINVAL;

	*page_offset = offset & PAGE_MASK;
	return 0;
}

/* The legacy wire format exposes one page range below the SID. */
static bool fastrpc_legacy_dma_range(struct sg_table *table, u64 size)
{
	struct scatterlist *sg;
	u64 start, used = 0;
	unsigned int i;

	if (!table->nents || !table->sgl)
		return false;
	start = sg_dma_address(table->sgl);
	if (!PAGE_ALIGNED(start) || start > U32_MAX || size > BIT_ULL(32) - start)
		return false;
	/* DMA can split a single contiguous IOVA at segment boundaries.
	 * 4.4 supplies one range to the DSP. Never bridge an IOVA hole.
	 */
	for_each_sgtable_dma_sg(table, sg, i) {
		if (!sg_dma_len(sg) || sg_dma_address(sg) != start + used ||
		    sg_dma_len(sg) > size - used)
			return false;
		used += sg_dma_len(sg);
	}
	return used == size;
}

static int fastrpc_map_attach_buf(struct fastrpc_user *fl, int fd,
				  struct dma_buf *buf, u64 len, u32 attr, bool handle,
				  struct fastrpc_map **ppmap)
{
	struct fastrpc_session_ctx *sess = fl->sctx;
	struct fastrpc_map *map = NULL;
	struct sg_table *table;
	struct scatterlist *sgl = NULL;
	int err = 0, sgl_index = 0;

	map = kzalloc_obj(*map);
	if (!map)
		return -ENOMEM;

	INIT_LIST_HEAD(&map->node);
	kref_init(&map->refcount);

	map->fl = fl;
	map->fd = fd;
	get_dma_buf(buf);
	map->buf = buf;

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

	if (fl->legacy_info && !fastrpc_legacy_dma_range(table, buf->size)) {
		pr_info_ratelimited("q1rpc noncontiguous entries=%u\n", table->nents);
		err = -EINVAL;
		goto unmap_err;
	}

	if (attr & FASTRPC_ATTR_SECUREMAP)
		map->dma_addr = sg_phys(map->table->sgl);
	else
		map->dma_addr = fastrpc_compute_dma_addr(fl, sg_dma_address(map->table->sgl));
	for_each_sg(map->table->sgl, sgl, map->table->nents,
		sgl_index)
		map->size += sg_dma_len(sgl);
	if (len > map->size) {
		dev_dbg(sess->dev, "Bad size passed len 0x%llx map size 0x%llx\n",
				len, map->size);
		err = -EINVAL;
		goto unmap_err;
	}
	map->va = sg_virt(map->table->sgl);
	map->len = len;

	if (attr & FASTRPC_ATTR_SECUREMAP) {
		/*
		 * If subsystem VMIDs are defined in DTSI, then do
		 * hyp_assign from HLOS to those VM(s)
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
			goto unmap_err;
		}
	}
	map->attr = attr;
	map->handle = handle;
	spin_lock(&fl->lock);
	list_add_tail(&map->node, &fl->maps);
	spin_unlock(&fl->lock);
	*ppmap = map;

	return 0;

unmap_err:
	dma_buf_unmap_attachment_unlocked(map->attach, map->table,
					  DMA_BIDIRECTIONAL);
	map->table = NULL;
map_err:
	dma_buf_detach(map->buf, map->attach);
attach_err:
	dma_buf_put(map->buf);
	fastrpc_map_put(map);

	return err;
}

static int fastrpc_map_create_mode(struct fastrpc_user *fl, int fd,
			      u64 len, u32 attr, bool handle,
				   struct fastrpc_map **ppmap)
{
	struct dma_buf *buf = dma_buf_get(fd);
	int err;

	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (fl->legacy_info) {
		err = fastrpc_legacy_admit(fl, buf, len, attr);
		if (err)
			pr_info_ratelimited("q1rpc admission err=%d ordinary=%u\n", err, !!buf->ops->is_ordinary_allocation);
		if (err)
			goto put_buf;
	}
	mutex_lock(&fl->mutex);
	err = fastrpc_map_lookup_compatible(fl, fd, buf, len, attr, handle, ppmap);
	if (err == -ENOENT)
		err = fastrpc_map_attach_buf(fl, fd, buf, len, attr, handle, ppmap);
	mutex_unlock(&fl->mutex);
put_buf:
	dma_buf_put(buf);
	return err;
}

static int fastrpc_map_attach(struct fastrpc_user *fl, int fd,
			      u64 len, u32 attr, struct fastrpc_map **ppmap)
{
	return fastrpc_map_create_mode(fl, fd, len, attr, true, ppmap);
}

static int fastrpc_map_create(struct fastrpc_user *fl, int fd,
			      u64 len, u32 attr, struct fastrpc_map **ppmap)
{
	return fastrpc_map_create_mode(fl, fd, len, attr, false, ppmap);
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

	/* adsprpc_shared.h has one argument per scalar, but only buffers
	 * have list and page entries. Keep the empty-call allocation valid.
	 */
	if (ctx->fl->legacy_info)
		return ctx->nscalars ?
			sizeof(union fastrpc_remote_arg) * ctx->nscalars +
			(sizeof(struct fastrpc_invoke_buf) +
			 sizeof(struct fastrpc_phy_page)) * ctx->nbufs : FASTRPC_ALIGN;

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
	bool legacy = ctx->fl->legacy_info;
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
		err = fastrpc_remote_heap_alloc(ctx->fl, pkt_size, &ctx->buf);
	if (err)
		return err;

	memset(ctx->buf->virt, 0, pkt_size);
	rpra = ctx->buf->virt;
	list = fastrpc_invoke_buf_start(rpra, ctx->nscalars);
	pages = fastrpc_phy_page_start(list, legacy ? ctx->nbufs : ctx->nscalars);
	args = (uintptr_t)ctx->buf->virt + metalen;
	rlen = pkt_size - metalen;
	ctx->rpra = rpra;

	for (oix = 0; oix < ctx->nbufs; ++oix) {
		struct fastrpc_phy_page *page;
		int mlen;

		i = ctx->olaps[oix].raix;
		len = ctx->args[i].length;

		rpra[i].buf.pv = 0;
		rpra[i].buf.len = len;
		list[i].num = len ? 1 : 0;
		list[i].pgidx = ctx->olaps[oix].pgidx;

		if (!len)
			continue;

		page = &pages[ctx->olaps[oix].pgidx];
		if (ctx->maps[i]) {
			struct vm_area_struct *vma = NULL;

			rpra[i].buf.pv = (u64) ctx->args[i].ptr;
			page->addr = ctx->maps[i]->dma_addr;

			mmap_read_lock(current->mm);
			vma = vma_lookup(current->mm, ctx->args[i].ptr);
			if (legacy) {
				u64 offset;

				err = fastrpc_legacy_offset(vma, ctx->maps[i],
							    ctx->args[i].ptr, len, &offset);
				if (err)
					pr_info_ratelimited("q1rpc file span result=%d\n", err);
				if (!err) {
					ctx->olaps[oix].export_offset = offset;
					page->addr += offset;
				}
			} else if (vma) {
				page->addr += (ctx->args[i].ptr & PAGE_MASK) -
					      vma->vm_start;
			}
			mmap_read_unlock(current->mm);
			if (err)
				goto bail;

			pg_start = (ctx->args[i].ptr & PAGE_MASK) >> PAGE_SHIFT;
			pg_end = ((ctx->args[i].ptr + len - 1) & PAGE_MASK) >>
				  PAGE_SHIFT;
			page->size = (pg_end - pg_start + 1) * PAGE_SIZE;

		} else {

			if (ctx->olaps[oix].offset == 0) {
				rlen -= ALIGN(args, FASTRPC_ALIGN) - args;
				args = ALIGN(args, FASTRPC_ALIGN);
			}

			mlen = ctx->olaps[oix].mend - ctx->olaps[oix].mstart;

			if (rlen < mlen) {
				err = -EINVAL;
				goto bail;
			}

			rpra[i].buf.pv = args - ctx->olaps[oix].offset;
			page->addr = ctx->buf->dma_addr -
					ctx->olaps[oix].offset +
					(pkt_size - rlen);
			page->addr = page->addr &	PAGE_MASK;

			pg_start = (rpra[i].buf.pv & PAGE_MASK) >> PAGE_SHIFT;
			pg_end = ((rpra[i].buf.pv + len - 1) & PAGE_MASK) >> PAGE_SHIFT;
			page->size = (pg_end - pg_start + 1) * PAGE_SIZE;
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

	if (legacy) {
		/* LP64 remote_arg is an opaque union here, never a DMA fd. */
		for (i = ctx->nbufs; i < ctx->nscalars; ++i) {
			rpra[i].buf.pv = ctx->args[i].ptr;
			rpra[i].buf.len = ctx->args[i].length;
		}
		return 0;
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
	for (i = inbufs; i < ctx->nbufs; ++i) {
		if (!ctx->maps[i]) {
			void *src = (void *)(uintptr_t)rpra[i].buf.pv;
			void *dst = (void *)(uintptr_t)ctx->args[i].ptr;
			u64 len = rpra[i].buf.len;
			u64 offset = (u64)(uintptr_t)src -
				     (u64)(uintptr_t)ctx->buf->virt;
			u64 payload = ALIGN(fastrpc_get_meta_size(ctx), FASTRPC_ALIGN);

			/* Never decode a partial remote address as an unmap target. */
			if (kernel && fl->legacy_info &&
			    ctx->sc == FASTRPC_SCALARS(FASTRPC_RMID_INIT_MMAP, 2, 1) &&
			    len != sizeof(struct fastrpc_mmap_rsp_msg))
				return -EPROTO;

			/* The DSP can modify descriptors in the shared message. */
			if (len && (len > ctx->args[i].length ||
				    offset < payload || offset > ctx->msg_sz ||
				    len > ctx->msg_sz - offset)) {
				ret = -EPROTO;
				goto cleanup_fdlist;
			}

			if (!len)
				continue;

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
	/* 4.4 has no DSP fd release list. Only context-owned buffer maps
	 * can be released, including after a close and reuse of the fd.
	 */
	if (fl->legacy_info)
		return ret;

	outbufs = REMOTE_SCALARS_OUTBUFS(ctx->sc);
	handles = REMOTE_SCALARS_INHANDLES(ctx->sc) + REMOTE_SCALARS_OUTHANDLES(ctx->sc);
	list = fastrpc_invoke_buf_start(rpra, ctx->nscalars);
	pages = fastrpc_phy_page_start(list, ctx->nscalars);
	fdlist = (uint64_t *)(pages + inbufs + outbufs + handles);

	/* Clean up fdlist which is updated by DSP */
	for (i = 0; i < FASTRPC_MAX_FDLIST; i++) {
		if (!fdlist[i])
			break;
		if (!fastrpc_map_lookup(fl, (int)fdlist[i], &mmap, false))
			fastrpc_map_put(mmap);
	}

	return ret;
}

/* Firmware echoes the upper context bits. Use a sequence in place of
 * 4.4's kernel pointer, retaining bits 4..11 for the cyclic IDR slot.
 */
static atomic64_t legacy_sequence = ATOMIC64_INIT(0);

static int fastrpc_invoke_send(struct fastrpc_session_ctx *sctx,
			       struct fastrpc_invoke_ctx *ctx,
			       u32 kernel, uint32_t handle)
{
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_user *fl = ctx->fl;
	struct fastrpc_msg *msg = &ctx->msg;
	int ret;
	unsigned long flags;

	cctx = fl->cctx;
	msg->client_id = fl->legacy_info ? fl->opener_tgid : fl->client_id;
	msg->tid = current->pid;

	if (kernel)
		msg->client_id = 0;

	msg->ctx = ctx->ctxid | fl->pd;
	if (fl->legacy_info)
		msg->ctx |= (u64)atomic64_inc_return(&legacy_sequence) << 12;
	msg->handle = handle;
	msg->sc = ctx->sc;
	msg->addr = ctx->buf ? ctx->buf->dma_addr : 0;
	msg->size = roundup(ctx->msg_sz, PAGE_SIZE);
	mutex_lock(&cctx->transport_mutex);
	if (!cctx->rpdev) {
		mutex_unlock(&cctx->transport_mutex);
		return -EPIPE;
	}

	spin_lock_irqsave(&cctx->lock, flags);
	if (fl->legacy_info && !fl->sctx->valid) {
		spin_unlock_irqrestore(&cctx->lock, flags);
		mutex_unlock(&cctx->transport_mutex);
		return -ENODEV;
	}
	fastrpc_context_get(ctx);
	ctx->response_pending = true;
	/* Native remote mappings have no legacy release proof. */
	if (cctx->legacy_generation && !fl->legacy_info)
		cctx->native_traffic = true;
	spin_unlock_irqrestore(&cctx->lock, flags);
	ret = rpmsg_send(cctx->rpdev->ept, (void *)msg, sizeof(*msg));
	if (fl->legacy_info)
		pr_info_ratelimited("q1rpc send kernel=%u sid=%d result=%d\n",
				    kernel, sctx->sid, ret);
	if (ret) {
		bool put;

		spin_lock_irqsave(&cctx->lock, flags);
		put = ctx->response_pending;
		ctx->response_pending = false;
		spin_unlock_irqrestore(&cctx->lock, flags);
		if (put)
			fastrpc_context_put(ctx);
	}
	mutex_unlock(&cctx->transport_mutex);

	return ret;

}

/* A retry may reuse both an fd number and a virtual address. Compare
 * against the pinned export and host metadata, never the DSP's page list.
 * The ioctl keeps the file open and the pending list owns this context.
 */
static int fastrpc_legacy_retry_maps(struct fastrpc_invoke_ctx *ctx)
{
	int oix;

	for (oix = 0; oix < ctx->nbufs; oix++) {
		struct fastrpc_buf_overlap *olap = &ctx->olaps[oix];
		int i = olap->raix;
		struct fastrpc_map *map = ctx->maps[i];
		struct fastrpc_invoke_args *arg = &ctx->args[i];
		struct vm_area_struct *vma;
		struct dma_buf *buf;
		u64 offset;
		int err;

		if (!map)
			continue;
		buf = dma_buf_get(arg->fd);
		if (IS_ERR(buf))
			return PTR_ERR(buf);
		err = buf == map->buf ? 0 : -EINVAL;
		dma_buf_put(buf);
		if (err)
			return err;

		mmap_read_lock(current->mm);
		vma = vma_lookup(current->mm, arg->ptr);
		err = fastrpc_legacy_offset(vma, map, arg->ptr, arg->length, &offset);
		mmap_read_unlock(current->mm);
		if (err || offset != olap->export_offset)
			return -EINVAL;
	}
	return 0;
}

/*
 * A signal or the freezer ends a thread's wait for its invocation with -ERESTARTSYS, and the
 * restarted system call repeats the same invocation. Its message is with the DSP already, and
 * the reply comes to the first context: the thread waits on that one again instead of sending
 * the call twice. Sent twice, the first reply is lost, which a reverse call to a DSP process's
 * FastRPC server (adsp_listener) never recovers from. The vendor driver resumes it the same way.
 * Native clients can abandon a wait by changing the handle or scalar.
 * Keep the legacy listener's wait until an exact retry or file close.
 */
static struct fastrpc_invoke_ctx *fastrpc_context_resume(struct fastrpc_user *fl,
							 u32 handle, u32 sc,
							 const struct fastrpc_invoke_args *args)
{
	struct fastrpc_invoke_ctx *ctx, *found = NULL, *stale = NULL;

	spin_lock(&fl->lock);
	list_for_each_entry(ctx, &fl->pending, node) {
		if (!ctx->interrupted || ctx->caller != task_pid(current))
			continue;
		if (ctx->msg.handle == handle && ctx->sc == sc) {
			/* Keep the original wait available for an unchanged retry. */
			if (ctx->nscalars &&
			    memcmp(ctx->args, args, array_size(ctx->nscalars, sizeof(*args)))) {
				found = ERR_PTR(-EINVAL);
				break;
			}
			ctx->interrupted = false;
			found = ctx;
		} else if (fl->legacy_info) {
			found = ERR_PTR(-EINVAL);
		} else {
			list_del(&ctx->node);
			stale = ctx;
		}
		break;
	}
	spin_unlock(&fl->lock);

	if (stale)
		fastrpc_context_put(stale);

	return found;
}

static int fastrpc_do_invoke(struct fastrpc_user *fl, u32 kernel, u32 handle, u32 sc,
			     struct fastrpc_invoke_args *args, bool *map_exposed)
{
	struct fastrpc_invoke_ctx *ctx = NULL;
	unsigned long flags;

	bool interrupted = false, timed_out = false;
	int err = 0;

	if (!fl->sctx)
		return -EINVAL;

	/* Close also enters here. Never start a release on a stale bank. */
	if (fl->legacy_info) {
		guard(spinlock_irqsave)(&fl->cctx->lock);
		if (!fl->cctx->rpdev || !fl->sctx->valid)
			return -EPIPE;
	}

	if (handle == FASTRPC_INIT_HANDLE && !kernel) {
		dev_warn_ratelimited(fl->sctx->dev, "user app trying to send a kernel RPC message (%d)\n",  handle);
		return -EPERM;
	}

	if (!kernel) {
		ctx = fastrpc_context_resume(fl, handle, sc, args);
		if (IS_ERR(ctx))
			return PTR_ERR(ctx);
		if (ctx && fl->legacy_info) {
			/* Revalidation may sleep. Restore the original wait on error. */
			err = fastrpc_legacy_retry_maps(ctx);
			if (err) {
				spin_lock(&fl->lock);
				ctx->interrupted = true;
				spin_unlock(&fl->lock);
				return err;
			}
		}
		if (ctx)
			goto wait;
	}

	ctx = fastrpc_context_alloc(fl, kernel, sc, args);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	err = fastrpc_get_args(kernel, ctx);
	if (err)
		goto bail;

	/* make sure that all CPU memory writes are seen by DSP */
	dma_wmb();
	/* Once transport starts, only an explicit DSP rejection proves
	 * MMAP or ADD_PAGES did not take effect.
	 */
	if (map_exposed)
		*map_exposed = true;
	err = fastrpc_invoke_send(fl->sctx, ctx, kernel, handle);
	if (err)
		goto bail;

wait:
	if (kernel) {
		if (!wait_for_completion_timeout(&ctx->work, 10 * HZ))
			err = -ETIMEDOUT;
		timed_out = err == -ETIMEDOUT;
		/* A later release ACK cannot order a still outstanding attach.
		 * Keep this generation closed to new claims even after late replies.
		 */
		if (timed_out && fl->legacy_info) {
			guard(spinlock_irqsave)(&fl->cctx->lock);
			fl->cctx->legacy_uncertain = true;
			if (handle == FASTRPC_INIT_HANDLE)
				fl->legacy_pages_unordered = true;
		}
	} else {
		err = wait_for_completion_interruptible(&ctx->work);
		interrupted = err == -ERESTARTSYS;
	}

	if (err)
		goto bail;

	/* Removal wakes the waiter without a remote response or output. */
	if (READ_ONCE(ctx->cancelled)) {
		err = -EPIPE;
		goto bail;
	}

	/* make sure that all memory writes by DSP are seen by CPU */
	dma_rmb();
	if (map_exposed && ctx->retval)
		*map_exposed = false;
	/* adsprpc skips output copies on a failed remote call. */
	if (!fl->legacy_info || !ctx->retval) {
		err = fastrpc_put_args(ctx, kernel);
		if (err)
			goto bail;
	}

	/* Check the response from remote dsp */
	err = ctx->retval;
	if (fl->legacy_info && fl->pd == USER_PD && (err || handle >= 32))
		pr_info_ratelimited("q1rpc user reply sc=%08x result=%d\n", sc, err);
	/* A completed RPC must never restart the ioctl. */
	if (err == -ERESTARTSYS || err == -ERESTARTNOINTR ||
	    err == -ERESTARTNOHAND || err == -ERESTART_RESTARTBLOCK)
		err = -EPROTO;
	if (err)
		goto bail;

bail:
	if (!interrupted && !timed_out) {
		/* We are done with this compute context */
		spin_lock(&fl->lock);
		list_del(&ctx->node);
		spin_unlock(&fl->lock);
		fastrpc_context_put(ctx);
	}

	if (interrupted) {
		/* Match remove's channel -> user order across concurrent files. */
		spin_lock_irqsave(&fl->cctx->lock, flags);
		spin_lock(&fl->lock);
		ctx->interrupted = true;
		/* Legacy pages belong to the process, independent of this wait. */
		if (!fl->legacy_info)
			list_splice_tail_init(&fl->mmaps, &fl->cctx->invoke_interrupted_mmaps);
		if (ctx->cancelled)
			err = -EPIPE;
		spin_unlock(&fl->lock);
		spin_unlock_irqrestore(&fl->cctx->lock, flags);
	}

	if (err && fl->legacy_info && fl->pd == USER_PD)
		pr_info_ratelimited("q1rpc user failed sc=%08x result=%d\n", sc, err);
	if (err)
		dev_dbg(fl->sctx->dev, "Error: Invoke Failed %d\n", err);

	return err;
}

static int fastrpc_internal_invoke(struct fastrpc_user *fl, u32 kernel,
				   u32 handle, u32 sc,
				   struct fastrpc_invoke_args *args)
{
	return fastrpc_do_invoke(fl, kernel, handle, sc, args, NULL);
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
			dev_err(fl->sctx->dev, "Error: Untrusted application trying to offload to signed PD\n");
			return true;
		}
	}

	return false;
}

static int fastrpc_init_create_static_process(struct fastrpc_user *fl,
					      char __user *argp)
{
	struct fastrpc_init_create_static init;
	struct fastrpc_invoke_args *args;
	struct fastrpc_phy_page pages[1];
	char *name;
	int err;
	bool scm_done = false;
	struct {
		int client_id;
		u32 namelen;
		u32 pageslen;
	} inbuf;
	u32 sc;

	args = kzalloc_objs(*args, FASTRPC_CREATE_STATIC_PROCESS_NARGS);
	if (!args)
		return -ENOMEM;

	if (copy_from_user(&init, argp, sizeof(init))) {
		err = -EFAULT;
		goto err;
	}

	if (init.namelen > INIT_FILE_NAMELEN_MAX) {
		err = -EINVAL;
		goto err;
	}

	name = memdup_user(u64_to_user_ptr(init.name), init.namelen);
	if (IS_ERR(name)) {
		err = PTR_ERR(name);
		goto err;
	}
	inbuf.client_id = fl->client_id;
	inbuf.namelen = init.namelen;
	inbuf.pageslen = 0;
	if (!fl->cctx->remote_heap) {
		err = fastrpc_remote_heap_alloc(fl, init.memlen,
						&fl->cctx->remote_heap);
		if (err)
			goto err_name;

		/* Map if we have any heap VMIDs associated with this ADSP Static Process. */
		if (fl->cctx->vmcount) {
			u64 src_perms = BIT(QCOM_SCM_VMID_HLOS);

			err = qcom_scm_assign_mem(fl->cctx->remote_heap->dma_addr,
							(u64)fl->cctx->remote_heap->size,
							&src_perms,
							fl->cctx->vmperms, fl->cctx->vmcount);
			if (err) {
				dev_err(fl->sctx->dev,
					"Failed to assign memory with dma_addr %pad size 0x%llx err %d\n",
					&fl->cctx->remote_heap->dma_addr,
					fl->cctx->remote_heap->size, err);
				goto err_map;
			}
			scm_done = true;
			inbuf.pageslen = 1;
		}
	}

	fl->pd = USER_PD;

	args[0].ptr = (u64)(uintptr_t)&inbuf;
	args[0].length = sizeof(inbuf);
	args[0].fd = -1;

	args[1].ptr = (u64)(uintptr_t)name;
	args[1].length = inbuf.namelen;
	args[1].fd = -1;

	pages[0].addr = fl->cctx->remote_heap->dma_addr;
	pages[0].size = fl->cctx->remote_heap->size;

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
	if (fl->cctx->vmcount && scm_done) {
		u64 src_perms = 0;
		struct qcom_scm_vmperm dst_perms;
		u32 i;

		for (i = 0; i < fl->cctx->vmcount; i++)
			src_perms |= BIT(fl->cctx->vmperms[i].vmid);

		dst_perms.vmid = QCOM_SCM_VMID_HLOS;
		dst_perms.perm = QCOM_SCM_PERM_RWX;
		err = qcom_scm_assign_mem(fl->cctx->remote_heap->dma_addr,
						(u64)fl->cctx->remote_heap->size,
						&src_perms, &dst_perms, 1);
		if (err)
			dev_err(fl->sctx->dev, "Failed to assign memory dma_addr %pad size 0x%llx err %d\n",
				&fl->cctx->remote_heap->dma_addr, fl->cctx->remote_heap->size, err);
	}
err_map:
	fastrpc_buf_free(fl->cctx->remote_heap);
	fl->cctx->remote_heap = NULL;
err_name:
	kfree(name);
err:
	kfree(args);

	return err;
}

static int fastrpc_create_process(struct fastrpc_user *fl,
				  struct fastrpc_init_create init)
{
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

	args = kzalloc_objs(*args, FASTRPC_CREATE_PROCESS_NARGS);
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

	inbuf.client_id = fl->legacy_info ? fl->opener_tgid : fl->client_id;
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

	memlen = ALIGN(max(fl->legacy_info ? 3 * SZ_1M : INIT_FILELEN_MAX,
			   (int)init.filelen * 4), SZ_1M);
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
		sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_CREATE_ATTR,
				     (fl->legacy_info ? 6 : 4), 0);

	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				      sc, args);
	if (err)
		goto err_invoke;

	kfree(args);

	return 0;

err_invoke:
	/* A late legacy reply still owns the donated allocation and file map.
	 * The pending context pins fl through its eventual completion.
	 */
	if (fl->legacy_info && err == -ETIMEDOUT)
		goto err;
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
	return fastrpc_create_process(fl, init);
}

static struct fastrpc_session_ctx *fastrpc_session_alloc(
					struct fastrpc_user *fl)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	struct fastrpc_session_ctx *session = NULL;
	int i;

	lockdep_assert_held(&cctx->lock);
	for (i = 0; i < FASTRPC_MAX_SESSIONS; i++) {
		if (!cctx->session[i].used && cctx->session[i].valid) {
			cctx->session[i].used = true;
			session = &cctx->session[i];
			/* any non-zero ID will work, session_idx + 1 is the simplest one */
			fl->client_id = i + 1;
			break;
		}
	}

	return session;
}

static int fastrpc_release_current_dsp_process(struct fastrpc_user *fl)
{
	struct fastrpc_invoke_args args[1];
	int client_id = 0;
	u32 sc;

	client_id = fl->legacy_info ? fl->opener_tgid : fl->client_id;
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
	unsigned long flags;
	bool quarantine = false;
	LIST_HEAD(pending);

	if (fl->sctx && (!fl->legacy_opener || fl->sctx->legacy_owner)) {
		int ret = fastrpc_release_current_dsp_process(fl);

		if (fl->legacy_info)
			pr_info_ratelimited("q1rpc release result=%d\n", ret);

		/* A timed-out map can execute after release. Without proof of
		 * retirement, keep the pages, bank and TGID until LPASS restarts.
		 */
		if (fl->legacy_info && (fl->init_mem || !list_empty(&fl->mmaps)) &&
		    (ret || fl->legacy_pages_unordered))
			quarantine = true;

		if (ret && fl->legacy_opener) {
			spin_lock_irqsave(&cctx->lock, flags);
			cctx->legacy_uncertain = true;
			spin_unlock_irqrestore(&cctx->lock, flags);
		}
	}

	spin_lock_irqsave(&cctx->lock, flags);
	list_del(&fl->user);
	if (quarantine && !cctx->legacy_retired) {
		fastrpc_user_get(fl);
		list_add_tail(&fl->user, &cctx->quarantine);
	}
	spin_unlock_irqrestore(&cctx->lock, flags);

	/*
	 * A call that a signal interrupted or that timed out stays on the pending list, and each
	 * context holds a reference on fl, so fastrpc_user_free(), which empties that list, would
	 * never run: a process that dies in an invocation would leave its whole state behind (maps,
	 * init memory, IOVA). No thread is in an ioctl of this file any more, so drop
	 * the list's references here. A reply still owed keeps its own reference
	 * until it arrives (fastrpc_rpmsg_callback), and fl stays until the last context is freed.
	 */
	spin_lock(&fl->lock);
	list_splice_init(&fl->pending, &pending);
	spin_unlock(&fl->lock);
	list_for_each_entry_safe(ctx, n, &pending, node) {
		list_del(&ctx->node);
		fastrpc_context_put(ctx);
	}

	file->private_data = NULL;
	/* Release the reference taken in fastrpc_device_open */
	fastrpc_user_put(fl);

	return 0;
}

static int fastrpc_open_file(struct file *filp, bool legacy)
{
	struct fastrpc_channel_ctx *cctx;
	struct fastrpc_device *fdevice;
	struct fastrpc_user *fl = NULL;
	unsigned long flags;
	int err;

	fdevice = miscdev_to_fdevice(filp->private_data);
	cctx = fdevice->cctx;

	fl = kzalloc_obj(*fl);
	if (!fl)
		return -ENOMEM;

	/* Released in fastrpc_user_free() after a successful open. */
	fastrpc_channel_ctx_get(cctx);

	filp->private_data = fl;
	spin_lock_init(&fl->lock);
	mutex_init(&fl->mutex);
	mutex_init(&fl->legacy_mutex);
	fl->opener_tgid = current->tgid;
	INIT_LIST_HEAD(&fl->pending);
	INIT_LIST_HEAD(&fl->maps);
	INIT_LIST_HEAD(&fl->mmaps);
	INIT_LIST_HEAD(&fl->user);
	fl->cctx = cctx;
	fl->is_secure_dev = fdevice->secure;

	kref_init(&fl->refcount);
	spin_lock_irqsave(&cctx->lock, flags);
	if (!cctx->rpdev) {
		err = -ENODEV;
		goto err_unlock;
	}
	/* The 4.4 file has no bank until the first successful GETINFO. */
	if (legacy) {
		if (!fl->is_secure_dev || !cctx->secure ||
		    cctx->domain_id != ADSP_DOMAIN_ID || cctx->soc_data->sid_pos != 32) {
			err = -EPERM;
			goto err_unlock;
		}
		fl->legacy_opener = get_pid(task_tgid(current));
	} else {
		fl->sctx = fastrpc_session_alloc(fl);
		if (!fl->sctx) {
			err = -EBUSY;
			goto err_unlock;
		}
	}
	list_add_tail(&fl->user, &cctx->users);
	spin_unlock_irqrestore(&cctx->lock, flags);

	return 0;

err_unlock:
	spin_unlock_irqrestore(&cctx->lock, flags);
	mutex_destroy(&fl->legacy_mutex);
	mutex_destroy(&fl->mutex);
	kfree(fl);
	fastrpc_channel_ctx_put(cctx);
	return err;
}

static int fastrpc_device_open(struct inode *inode, struct file *filp)
{
	return fastrpc_open_file(filp, false);
}

static int fastrpc_legacy_open(struct inode *inode, struct file *filp)
{
	return fastrpc_open_file(filp, true);
}

/* MSM8998 LPASS stream 2 belongs to protected allocations. Only the
 * coherent ordinary banks in msm8998.dtsi are candidates for this ABI.
 */
static bool fastrpc_legacy_bank(struct device *dev, u32 sid)
{
	struct iommu_fwspec *spec = dev_iommu_fwspec_get(dev);
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);

	return of_machine_is_compatible("qcom,msm8998") &&
	       of_property_read_bool(dev->of_node, "dma-coherent") &&
	       sid >= 5 && sid <= 11 && spec && spec->num_ids == 1 &&
	       spec->ids[0] == sid && domain && iommu_is_dma_domain(domain);
}

/* Keep the numeric wire identity reserved through the last response,
 * including when close has already unlinked the file from cctx->users.
 */
static int fastrpc_legacy_claim(struct fastrpc_user *fl)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	int i;

	lockdep_assert_held(&fl->legacy_mutex);
	guard(spinlock_irqsave)(&cctx->lock);
	if (!cctx->rpdev || !fl->sctx->valid || cctx->legacy_uncertain)
		return -EPIPE;
	for (i = 0; i < FASTRPC_MAX_SESSIONS; i++)
		if (cctx->session[i].legacy_owner == fl->opener_tgid)
			return -EBUSY;
	fl->sctx->legacy_owner = fl->opener_tgid;
	return 0;
}

static int fastrpc_legacy_select(struct fastrpc_user *fl, u32 domain_id)
{
	struct fastrpc_channel_ctx *cctx = fl->cctx;
	int i;

	lockdep_assert_held(&fl->legacy_mutex);
	guard(spinlock_irqsave)(&cctx->lock);
	if (!cctx->rpdev)
		return -EPIPE;
	if (fl->sctx)
		return fl->sctx->valid ? 0 : -ENODEV;
	if (domain_id != ADSP_DOMAIN_ID)
		return -EINVAL;
	for (i = 0; i < FASTRPC_MAX_SESSIONS; i++) {
		struct fastrpc_session_ctx *session = &cctx->session[i];

		if (!session->valid || session->used || !session->legacy_bank)
			continue;
		session->used = true;
		fl->sctx = session;
		fl->client_id = i + 1;
		fl->legacy_info = true;
		return 0;
	}
	return -EBUSY;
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

	bp.fd = dma_buf_fd(buf->dmabuf, O_ACCMODE);
	if (bp.fd < 0) {
		dma_buf_put(buf->dmabuf);
		return -EINVAL;
	}

	if (copy_to_user(argp, &bp, sizeof(bp))) {
		/*
		 * The usercopy failed, but we can't do much about it, as
		 * dma_buf_fd() already called fd_install() and made the
		 * file descriptor accessible for the current process. It
		 * might already be closed and dmabuf no longer valid when
		 * we reach this point. Therefore "leak" the fd and rely on
		 * the process exit path to do any required cleanup.
		 */
		return -EFAULT;
	}

	return 0;
}

static int fastrpc_init_attach(struct fastrpc_user *fl, int pd)
{
	struct fastrpc_invoke_args args[1];
	int client_id = fl->legacy_info ? fl->opener_tgid : fl->client_id;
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
		args = kzalloc_objs(*args, nscalars);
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

/*
 * LP64 adsprpc_shared.h INVOKE.  The legacy endpoint must call this only
 * after its own successful process initialization; it has a different ioctl
 * namespace from fastrpc_fops. Supports inline buffers and input handles.
 */
struct fastrpc_legacy_invoke {
	u32 handle;
	u32 sc;
	u64 args;
};

struct fastrpc_legacy_invoke_fd {
	struct fastrpc_legacy_invoke inv;
	u64 fds;
};

struct fastrpc_legacy_invoke_attrs {
	struct fastrpc_legacy_invoke_fd fd;
	u64 attrs;
};

/* Only ordinary DMA-coherent context banks pass fastrpc_legacy_bank().
 * The old COHERENT bit explicitly requests that same cache policy. It
 * is not a modern FastRPC map flag. Reject other bits and handle attrs.
 */
#define LEGACY_ATTR_COHERENT BIT(2)

static int fastrpc_legacy_check_attrs(u64 addr, u32 count, u32 nbufs)
{
	s32 __user *list = u64_to_user_ptr(addr);
	u64 end;
	u32 i;
	s32 value;

	if (!addr || !count)
		return 0;
	if (check_add_overflow(addr, count * (u64)sizeof(value), &end) ||
	    !access_ok(list, count * sizeof(value)))
		return -EFAULT;
	for (i = 0; i < count; i++) {
		if (get_user(value, list + i))
			return -EFAULT;
		if (value && (i >= nbufs || value != LEGACY_ATTR_COHERENT)) {
			pr_info_ratelimited("q1rpc attr=%x buffer=%d\n", value, i < nbufs);
			return -EOPNOTSUPP;
		}
	}
	return 0;
}

struct fastrpc_legacy_buf {
	u64 ptr;
	u64 length;
};

static int __maybe_unused
fastrpc_legacy_invoke(struct fastrpc_user *fl, char __user *argp,
		      size_t size)
{
	struct fastrpc_legacy_invoke_attrs req = {};
	struct fastrpc_legacy_invoke inv;
	struct fastrpc_invoke_args *args = NULL;
	struct fastrpc_legacy_buf buf;
	u64 total = 0, end;
	u32 count, i;
	int err;

	if (!fl->sctx || !fl->is_secure_dev ||
	    !fl->cctx->secure || fl->cctx->domain_id != ADSP_DOMAIN_ID)
		return -EPERM;
	/* The dispatcher matches complete commands, including size. */
	if (copy_from_user(&req, argp, size))
		return -EFAULT;
	inv = req.fd.inv;
	if (inv.handle == FASTRPC_INIT_HANDLE)
		return -EPERM;
	/* Downstream copies output handles from an unpopulated shadow. */
	if (REMOTE_SCALARS_OUTHANDLES(inv.sc))
		return -EOPNOTSUPP;
	count = REMOTE_SCALARS_LENGTH(inv.sc);
	err = fastrpc_legacy_check_attrs(req.attrs, count, REMOTE_SCALARS_INBUFS(inv.sc) +
					 REMOTE_SCALARS_OUTBUFS(inv.sc));
	if (err)
		return err;
	if (count) {
		if (req.fd.fds &&
		    (check_add_overflow(req.fd.fds, (u64)count * sizeof(s32), &end) ||
		     !access_ok(u64_to_user_ptr(req.fd.fds), count * sizeof(s32))))
			return -EFAULT;
		if (check_add_overflow(inv.args, (u64)count * sizeof(buf), &end) ||
		    !access_ok(u64_to_user_ptr(inv.args), count * sizeof(buf)))
			return -EFAULT;
		args = kcalloc(count, sizeof(*args), GFP_KERNEL);
		if (!args)
			return -ENOMEM;
	}
	for (i = 0; i < count; i++) {
		if (copy_from_user(&buf, u64_to_user_ptr(inv.args + i * sizeof(buf)),
				   sizeof(buf))) {
			err = -EFAULT;
			goto out;
		}
		args[i].fd = -1;
		if (req.fd.fds && get_user(args[i].fd,
					  (s32 __user *)u64_to_user_ptr(req.fd.fds) + i)) {
			err = -EFAULT;
			goto out;
		}
		/* Legacy handles are opaque, not DMA-BUF descriptors. */
		if (i >= REMOTE_SCALARS_INBUFS(inv.sc) +
			 REMOTE_SCALARS_OUTBUFS(inv.sc) &&
		    args[i].fd != 0 && args[i].fd != -1) {
			err = -EOPNOTSUPP;
			goto out;
		}
		args[i].ptr = buf.ptr;
		args[i].length = buf.length;
		if (i >= count - REMOTE_SCALARS_INHANDLES(inv.sc))
			continue;

		/* Leave room for metadata and alignment in the int-sized mlen. */
		if (buf.length > INT_MAX ||
		    check_add_overflow(total, buf.length, &total) ||
		    total > INT_MAX - 131072) {
			err = -E2BIG;
			goto out;
		}
		if (check_add_overflow(buf.ptr, buf.length, &end) ||
		    (buf.length && !access_ok(u64_to_user_ptr(buf.ptr), buf.length))) {
			err = -EFAULT;
			goto out;
		}
	}
	err = fastrpc_internal_invoke(fl, false, inv.handle, inv.sc, args);
	/* Like adsprpc's final restart-count check, catch removal after
	 * completion or while restoring an interrupted invocation.
	 */
	scoped_guard(spinlock_irqsave, &fl->cctx->lock) {
		if (!fl->cctx->rpdev || !fl->sctx->valid)
			err = -EPIPE;
	}
out:
	kfree(args);
	return err;
}

/* LP64 layout in the effective adsprpc_shared.h.  This namespace must never
 * be installed on the native endpoint: its command numbers collide.
 */
struct fastrpc_legacy_init {
 u32 flags;
 u64 file;
 u32 filelen;
 s32 filefd;
 u64 mem;
 u32 memlen;
 s32 memfd;
};

struct fastrpc_legacy_init_attrs {
	struct fastrpc_legacy_init init;
	s32 attrs;
	u32 siglen;
};

#define LEGACY_IOCTL_INIT_ATTRS _IOWR('R', 10, struct fastrpc_legacy_init_attrs)
#define LEGACY_IOCTL_INVOKE _IOWR('R', 1, struct fastrpc_legacy_invoke)
#define LEGACY_IOCTL_INVOKE_FD _IOWR('R', 4, struct fastrpc_legacy_invoke_fd)
#define LEGACY_IOCTL_INVOKE_ATTRS _IOWR('R', 7, struct fastrpc_legacy_invoke_attrs)
#define LEGACY_IOCTL_INIT _IOWR('R', 6, struct fastrpc_legacy_init)
#define LEGACY_IOCTL_GETINFO _IOWR('R', 8, u32)

struct fastrpc_legacy_control {
	u32 req;
	u32 value;
	u32 reserved;
};

#define LEGACY_IOCTL_SETMODE _IOWR('R', 5, u32)
#define LEGACY_IOCTL_CONTROL _IOWR('R', 12, struct fastrpc_legacy_control)
#define LEGACY_CONTROL_KALLOC 3
#define LEGACY_MODE_PARALLEL 0
#define LEGACY_MODE_SERIAL 1

static int fastrpc_legacy_control(void __user *argp)
{
	struct fastrpc_legacy_control control;

	if (copy_from_user(&control, argp, sizeof(control)))
		return -EFAULT;
	if (control.req != LEGACY_CONTROL_KALLOC)
		return -ENOTTY;

	/* Meta KALLOC advertises ADD_PAGES. Preserve union padding. */
	control.value = 1;
	return copy_to_user(argp, &control, sizeof(control)) ? -EFAULT : 0;
}

/* Meta adsprpc_shared.h uses identical LP64 layouts for both command pairs. */
#define LEGACY_IOCTL_MMAP	_IOWR('R', 2, struct fastrpc_req_mmap)
#define LEGACY_IOCTL_MUNMAP	_IOWR('R', 3, struct fastrpc_req_munmap)
#define LEGACY_IOCTL_MMAP_64	_IOWR('R', 14, struct fastrpc_req_mmap)
#define LEGACY_IOCTL_MUNMAP_64	_IOWR('R', 15, struct fastrpc_req_munmap)

static int fastrpc_legacy_drop_pages(struct fastrpc_user *fl, struct fastrpc_buf *buf)
{
	struct fastrpc_munmap_req_msg msg = {
		.client_id = fl->opener_tgid,
		.vaddr = buf->raddr,
		.size = buf->size,
	};
	struct fastrpc_invoke_args arg = {
		.ptr = (uintptr_t)&msg, .length = sizeof(msg), .fd = -1,
	};
	int err;

	lockdep_assert_held(&fl->legacy_mutex);
	/* Match adsprpc's removal under hlock. Keep a busy entry visible
	 * so a parallel INVOKE cannot reuse it during the remote call.
	 */
	if (buf->import) {
		guard(spinlock)(&fl->lock);
		if (kref_read(&buf->import->refcount) != 1)
			return -EBUSY;
		buf->import->unmapping = true;
	}
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE,
				      FASTRPC_SCALARS(FASTRPC_RMID_INIT_MUNMAP, 1, 0), &arg);
	if (!err) {
		list_del(&buf->node);
		fastrpc_remote_free(buf);
	} else if (buf->import && !fl->legacy_pages_unordered) {
		guard(spinlock)(&fl->lock);
		buf->import->unmapping = false;
	}
	return err;
}

static int fastrpc_legacy_unmap_pages(struct fastrpc_user *fl, void __user *argp)
{
	struct fastrpc_req_munmap req;
	struct fastrpc_buf *buf;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;
	list_for_each_entry(buf, &fl->mmaps, node) {
		if (!buf->raddr || buf->raddr != req.vaddrout || buf->requested != req.size)
			continue;
		return fastrpc_legacy_drop_pages(fl, buf);
	}
	return -EINVAL;
}

/* Meta adsprpc.c:743-828, 2406-2449. For explicit MMAP it is the
 * imported fd that supplies the DMA range. vaddrin is a DSP argument,
 * never a CPU pointer to dereference. INVOKE still checks its own VMAs.
 * Require the requested pages to cover exactly this ordinary export.
 */
static int fastrpc_legacy_import(struct fastrpc_user *fl, struct fastrpc_req_mmap *req,
				 struct fastrpc_buf **result)
{
	struct fastrpc_buf *buf, *other;
	struct fastrpc_map *map;
	int err;

	if (req->fd < 0 || !req->vaddrin || !PAGE_ALIGNED(req->vaddrin) ||
	    !access_ok(u64_to_user_ptr(req->vaddrin), req->size))
		return -EINVAL;

	err = fastrpc_map_create(fl, req->fd, req->size, 0, &map);
	if (err)
		return err;
	if (PAGE_ALIGN(req->size) != map->size) {
		err = -EINVAL;
		goto put;
	}
	list_for_each_entry(other, &fl->mmaps, node) {
		if (other->import && other->import->buf == map->buf) {
			err = -EBUSY;
			goto put;
		}
	}
	buf = kzalloc_obj(*buf);
	if (!buf) {
		err = -ENOMEM;
		goto put;
	}
	buf->import = map;
	buf->dma_addr = map->dma_addr;
	buf->size = map->size;
	*result = buf;
	return 0;
put:
	fastrpc_map_put(map);
	return err;
}

static int fastrpc_legacy_add_pages(struct fastrpc_user *fl, void __user *argp)
{
	struct fastrpc_phy_page page;
	struct fastrpc_mmap_req_msg msg = {
		.client_id = fl->opener_tgid,
		.flags = ADSP_MMAP_ADD_PAGES,
		.num = sizeof(page),
	};
	struct fastrpc_mmap_rsp_msg rsp = {};
	struct fastrpc_invoke_args args[] = {
		{ .ptr = (uintptr_t)&msg, .length = sizeof(msg), .fd = -1 },
		{ .ptr = (uintptr_t)&page, .length = sizeof(page), .fd = -1 },
		{ .ptr = (uintptr_t)&rsp, .length = sizeof(rsp), .fd = -1 },
	};
	struct fastrpc_req_mmap req;
	struct fastrpc_buf *buf, *other;
	bool exposed = false;
	int err;

	lockdep_assert_held(&fl->legacy_mutex);
	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;
	/* ADD_PAGES ignores fd. Only flags zero denotes an ordinary import. */
	if (req.flags && req.flags != ADSP_MMAP_ADD_PAGES) {
		pr_info_ratelimited("q1rpc unsupported map flags=%x fd=%d va=%d size=%llu\n",
				    req.flags, req.fd >= 0, !!req.vaddrin, req.size);
		return -EOPNOTSUPP;
	}
	if ((req.flags && req.vaddrin) || !req.size || req.size > U32_MAX)
		return -EINVAL;
	/* A failed map without an address is only reclaimable at release.
	 * Do not accumulate unreachable allocations on retries.
	 */
	if (!list_empty(&fl->mmaps) &&
	    !list_last_entry(&fl->mmaps, struct fastrpc_buf, node)->raddr)
		return -EPIPE;

	/* Exclude bank removal during allocation, never across the RPC. */
	scoped_guard(mutex, &fl->cctx->transport_mutex) {
		scoped_guard(spinlock_irqsave, &fl->cctx->lock) {
			if (!fl->cctx->rpdev || !fl->sctx->valid || fl->cctx->legacy_uncertain)
				return -EPIPE;
		}
		if (fl->cctx->soc_data->sid_pos != 32 || !fl->sctx->legacy_bank)
			return -EACCES;
		if (req.size > dma_max_mapping_size(fl->sctx->dev))
			return -E2BIG;
		if (req.flags)
			err = fastrpc_buf_alloc(fl, fl->sctx->dev, req.size, &buf);
		else
			err = fastrpc_legacy_import(fl, &req, &buf);
	}
	if (err)
		return err;
	if (!buf->import && (!PAGE_ALIGNED(buf->alloc_dma) || buf->alloc_dma > U32_MAX ||
			     req.size > BIT_ULL(32) - buf->alloc_dma)) {
		fastrpc_buf_free(buf);
		return -ERANGE;
	}
	buf->requested = req.size;
	msg.flags = req.flags;
	msg.vaddr = req.vaddrin;
	page.addr = buf->dma_addr;
	page.size = buf->size;
	/* Keep ownership even on a missing or malformed reply. Only a confirmed
	 * unmap or ordered process release can retire an exposed allocation.
	 */
	list_add_tail(&buf->node, &fl->mmaps);
	err = fastrpc_do_invoke(fl, true, FASTRPC_INIT_HANDLE,
				FASTRPC_SCALARS(FASTRPC_RMID_INIT_MMAP, 2, 1), args,
				&exposed);
	if (err) {
		if (!exposed) {
			list_del(&buf->node);
			fastrpc_remote_free(buf);
		}
		return err;
	}
	if (!rsp.vaddr)
		return -EPROTO;
	list_for_each_entry(other, &fl->mmaps, node) {
		if (other->raddr == rsp.vaddr) {
			/* Neither allocation can now be unambiguously retired. */
			other->raddr = 0;
			return -EPROTO;
		}
	}

	buf->raddr = rsp.vaddr;
	if (buf->import)
		pr_info_ratelimited("q1rpc imported size=%llu extent=%llu\n",
				    buf->requested, buf->size);
	req.vaddrout = rsp.vaddr;
	if (copy_to_user(argp, &req, sizeof(req))) {
		if (fastrpc_legacy_drop_pages(fl, buf))
			buf->raddr = 0;
		return -EFAULT;
	}
	return 0;
}

struct fastrpc_legacy_perf {
	u64 data;
	u32 numkeys;
	u32 padding;
	u64 keys;
};

#define LEGACY_IOCTL_GETPERF _IOWR('R', 9, struct fastrpc_legacy_perf)

static int fastrpc_legacy_getperf(void __user *argp)
{
	static const char keys[] = "count:flush:map:copy:glink:getargs:putargs:invalidate:invoke";
	/* As on 4.4 before SETMODE(PROFILE), all counters are inactive. */
	static const s64 counters[9];
	struct fastrpc_legacy_perf perf;

	if (copy_from_user(&perf, argp, sizeof(perf)))
		return -EFAULT;
	perf.numkeys = ARRAY_SIZE(counters);
	if (perf.keys && copy_to_user(u64_to_user_ptr(perf.keys), keys, sizeof(keys)))
		return -EFAULT;
	if (perf.data && copy_to_user(u64_to_user_ptr(perf.data), counters, sizeof(counters)))
		return -EFAULT;
	return copy_to_user(argp, &perf, sizeof(perf)) ? -EFAULT : 0;
}

/* Only the LP64 secure listener uses this dispatcher. */
static long fastrpc_legacy_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct fastrpc_user *fl = file->private_data;
	void __user *argp = (void __user *)arg;
	struct fastrpc_legacy_init_attrs req = {};
	u32 info;
	int err;

	if (task_tgid(current) != fl->legacy_opener || !fl->is_secure_dev ||
	    !fl->cctx->secure || fl->cctx->domain_id != ADSP_DOMAIN_ID)
		return -EPERM;
	mutex_lock(&fl->legacy_mutex);
	switch (cmd) {
	case LEGACY_IOCTL_SETMODE:
		/* In 4.4 the modes move inv_args() across the send. That
		 * operation skips every buffer on coherent banks without
		 * NON_COHERENT. Keep the DMA ordering barriers in both modes.
		 */
		err = (u32)arg == LEGACY_MODE_SERIAL ||
		      (u32)arg == LEGACY_MODE_PARALLEL ? 0 : -ENOTTY;
		break;
	case LEGACY_IOCTL_GETPERF:
		err = fastrpc_legacy_getperf(argp);
		break;
	case LEGACY_IOCTL_MMAP:
	case LEGACY_IOCTL_MMAP_64:
	case LEGACY_IOCTL_MUNMAP:
	case LEGACY_IOCTL_MUNMAP_64:
		if (!fl->legacy_attached)
			err = -EPERM;
		else if (fl->legacy_pages_unordered)
			err = -EPIPE;
		else if (cmd == LEGACY_IOCTL_MMAP || cmd == LEGACY_IOCTL_MMAP_64)
			err = fastrpc_legacy_add_pages(fl, argp);
		else
			err = fastrpc_legacy_unmap_pages(fl, argp);
		pr_info_ratelimited("q1rpc pages cmd=%x result=%d\n", cmd, err);
		break;
	case LEGACY_IOCTL_CONTROL:
		err = fastrpc_legacy_control(argp);
		break;
	case LEGACY_IOCTL_GETINFO:
		if (copy_from_user(&info, argp, sizeof(info))) {
			err = -EFAULT;
			break;
		}
		err = fastrpc_legacy_select(fl, info);
		if (err)
			break;
		/* A fault returning the result does not undo selection. */
		info = 1;
		if (copy_to_user(argp, &info, sizeof(info))) {
			err = -EFAULT;
			break;
		}
		err = 0;
		break;
	case LEGACY_IOCTL_INIT:
	case LEGACY_IOCTL_INIT_ATTRS:
		if (!fl->legacy_info) {
			err = -EPERM;
			break;
		}
		if (fl->legacy_attached) {
			err = -EALREADY;
			break;
		}
		if (copy_from_user(&req, argp, _IOC_SIZE(cmd))) {
			err = -EFAULT;
			break;
		}
		pr_info("q1rpc init flags=%u attrs=%d sig=%u filelen=%u filefd=%d mem=%d memlen=%u memfd=%d\n",
			req.init.flags, req.attrs, req.siglen, req.init.filelen, req.init.filefd,
			!!req.init.mem, req.init.memlen, req.init.memfd);
		if (req.init.flags == 1) {
			struct fastrpc_init_create init = {
				.filelen = req.init.filelen,
				.filefd = req.init.filefd,
				.file = req.init.file,
				.attrs = req.attrs,
				.siglen = req.siglen,
			};

			/* A kernel invoke must never inline a userspace pointer. */
			if (req.init.mem || init.filelen > INIT_FILELEN_MAX ||
			    (init.filelen && (init.filefd <= 0 ||
			     !access_ok(u64_to_user_ptr(init.file), init.filelen)))) {
				err = -EINVAL;
				break;
			}
			err = fastrpc_legacy_claim(fl);
			if (!err)
				err = fastrpc_create_process(fl, init);
			pr_info("q1rpc create result=%d\n", err);
			if (!err)
				fl->legacy_attached = true;
			break;
		}
		if (req.init.flags || req.attrs || req.siglen) {
			err = -EOPNOTSUPP;
			break;
		}
		/* A timeout leaves attach outcome unknown. Require close before retry. */
		err = fastrpc_legacy_claim(fl);
		if (err)
			break;
		err = fastrpc_init_attach(fl, ROOT_PD);
		pr_info_ratelimited("q1rpc attach result=%d\n", err);
		if (!err)
			fl->legacy_attached = true;
		break;
	case LEGACY_IOCTL_INVOKE:
	case LEGACY_IOCTL_INVOKE_FD:
	case LEGACY_IOCTL_INVOKE_ATTRS:
		/* Attachment is permanent for this file. A blocking listener must
		 * leave the dispatcher available for other calls on the same file.
		 */
		err = fl->legacy_attached ? 0 : -EPERM;
		mutex_unlock(&fl->legacy_mutex);
		if (err)
			return err;
		err = fastrpc_legacy_invoke(fl, argp, _IOC_SIZE(cmd));
		if (err && fl->pd == USER_PD)
			pr_info_ratelimited("q1rpc user ioctl=%x failed=%d\n", cmd, err);
		pr_info_ratelimited("q1rpc invoke result=%d\n", err);
		return err;
	default:
		err = -ENOTTY;
	}
	mutex_unlock(&fl->legacy_mutex);
	pr_info_ratelimited("q1rpc ioctl=%x result=%d\n", cmd, err);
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
		dev_info(fl->sctx->dev,
			 "Warning: DSP capabilities not supported\n");
		kfree(dsp_attributes);
		return -EOPNOTSUPP;
	} else if (err) {
		dev_err(fl->sctx->dev, "Error: dsp information is incorrect err: %d\n", err);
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
		dev_err(fl->sctx->dev, "Error: invalid attribute: %d, err: %d\n",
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
		dev_dbg(dev, "unmmap\tpt 0x%09lx OK\n", buf->raddr);
		fastrpc_buf_free(buf);
	} else {
		dev_err(dev, "unmmap\tpt 0x%09lx ERROR\n", buf->raddr);
	}

	return err;
}

/*
 * The vendor ABI's mmap also maps a buffer the client allocated: its DMA-BUF (fd) at the
 * client's address (vaddrin), with the client's flags, through the same remote mmap method.
 * PICO OS's libraries serve the DSP's own requests for memory (apps_mem) this way.
 */
static int fastrpc_req_mmap_fd(struct fastrpc_user *fl, struct fastrpc_req_mmap *req)
{
	struct fastrpc_invoke_args args[3] = { [0 ... 2] = { 0 } };
	struct fastrpc_mmap_req_msg req_msg;
	struct fastrpc_mmap_rsp_msg rsp_msg;
	struct fastrpc_phy_page pages;
	struct device *dev = fl->sctx->dev;
	struct fastrpc_map *map = NULL;
	int err;
	u32 sc;

	err = fastrpc_map_create(fl, req->fd, req->size, 0, &map);
	if (err) {
		dev_err(dev, "failed to map buffer, fd = %d\n", req->fd);
		return err;
	}

	req_msg.client_id = fl->client_id;
	req_msg.flags = req->flags;
	req_msg.vaddr = req->vaddrin;
	req_msg.num = sizeof(pages);

	args[0].ptr = (u64) (uintptr_t) &req_msg;
	args[0].length = sizeof(req_msg);

	pages.addr = map->dma_addr;
	pages.size = map->len;

	args[1].ptr = (u64) (uintptr_t) &pages;
	args[1].length = sizeof(pages);

	args[2].ptr = (u64) (uintptr_t) &rsp_msg;
	args[2].length = sizeof(rsp_msg);

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MMAP, 2, 1);
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc, &args[0]);
	if (err) {
		dev_err(dev, "mmap error, fd %d (len 0x%08llx)\n", req->fd, map->len);
		fastrpc_map_put(map);
		return err;
	}

	map->va = (void *) (uintptr_t) req->vaddrin;
	map->raddr = rsp_msg.vaddr;
	req->vaddrout = rsp_msg.vaddr;

	return 0;
}

/* Unmaps a client's buffer that fastrpc_req_mmap_fd() mapped; -ENOENT if there is none. */
static int fastrpc_req_munmap_fd(struct fastrpc_user *fl, struct fastrpc_req_munmap *req)
{
	struct fastrpc_invoke_args args[1] = { [0] = { 0 } };
	struct fastrpc_munmap_req_msg req_msg;
	struct fastrpc_map *map = NULL, *iter;
	int err;
	u32 sc;

	spin_lock(&fl->lock);
	list_for_each_entry(iter, &fl->maps, node) {
		if (iter->raddr == req->vaddrout && iter->len == req->size) {
			map = iter;
			break;
		}
	}
	spin_unlock(&fl->lock);

	if (!map)
		return -ENOENT;

	req_msg.client_id = fl->client_id;
	req_msg.size = map->len;
	req_msg.vaddr = map->raddr;

	args[0].ptr = (u64) (uintptr_t) &req_msg;
	args[0].length = sizeof(req_msg);

	sc = FASTRPC_SCALARS(FASTRPC_RMID_INIT_MUNMAP, 1, 0);
	err = fastrpc_internal_invoke(fl, true, FASTRPC_INIT_HANDLE, sc, &args[0]);
	if (err) {
		dev_err(fl->sctx->dev, "unmmap\tpt fd = %d, 0x%09llx error\n", map->fd, map->raddr);
		return err;
	}
	fastrpc_map_put(map);

	return 0;
}

static int fastrpc_req_munmap(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_buf *buf = NULL, *iter, *b;
	struct fastrpc_req_munmap req;
	struct device *dev = fl->sctx->dev;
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
		err = fastrpc_req_munmap_fd(fl, &req);
		if (err == -ENOENT)
			dev_err(dev, "mmap\t\tpt 0x%09llx [len 0x%08llx] not in list\n",
				req.vaddrout, req.size);
		return err == -ENOENT ? -EINVAL : err;
	}

	err = fastrpc_req_munmap_impl(fl, buf);
	if (err) {
		spin_lock(&fl->lock);
		list_add_tail(&buf->node, &fl->mmaps);
		spin_unlock(&fl->lock);
	}

	return err;
}

static int fastrpc_req_mmap(struct fastrpc_user *fl, char __user *argp)
{
	struct fastrpc_invoke_args args[3] = { [0 ... 2] = { 0 } };
	struct fastrpc_buf *buf = NULL;
	struct fastrpc_mmap_req_msg req_msg;
	struct fastrpc_mmap_rsp_msg rsp_msg;
	struct fastrpc_phy_page pages;
	struct fastrpc_req_mmap req;
	struct device *dev = fl->sctx->dev;
	int err;
	u32 sc;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if (req.flags != ADSP_MMAP_ADD_PAGES && req.flags != ADSP_MMAP_REMOTE_HEAP_ADDR) {
		if (req.fd < 0) {
			dev_err(dev, "flag not supported 0x%x\n", req.flags);
			return -EINVAL;
		}
		err = fastrpc_req_mmap_fd(fl, &req);
		if (err)
			return err;
		if (copy_to_user((void __user *)argp, &req, sizeof(req))) {
			struct fastrpc_req_munmap unmap = { .vaddrout = req.vaddrout, .size = req.size };

			fastrpc_req_munmap_fd(fl, &unmap);
			return -EFAULT;
		}
		return 0;
	}

	if (req.vaddrin) {
		dev_err(dev, "adding user allocated pages is not supported\n");
		return -EINVAL;
	}

	if (req.flags == ADSP_MMAP_REMOTE_HEAP_ADDR)
		err = fastrpc_remote_heap_alloc(fl, req.size, &buf);
	else
		err = fastrpc_buf_alloc(fl, dev, req.size, &buf);

	if (err) {
		dev_err(dev, "failed to allocate buffer\n");
		return err;
	}

	req_msg.client_id = fl->client_id;
	req_msg.flags = req.flags;
	req_msg.vaddr = req.vaddrin;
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

	/* let the client know the address to use */
	req.vaddrout = rsp_msg.vaddr;

	/* Add memory to static PD pool, protection thru hypervisor */
	if (req.flags == ADSP_MMAP_REMOTE_HEAP_ADDR && fl->cctx->vmcount) {
		u64 src_perms = BIT(QCOM_SCM_VMID_HLOS);

		err = qcom_scm_assign_mem(buf->dma_addr, (u64)buf->size,
			&src_perms, fl->cctx->vmperms, fl->cctx->vmcount);
		if (err) {
			dev_err(fl->sctx->dev,
				"Failed to assign memory dma_addr %pad size 0x%llx err %d",
				&buf->dma_addr, buf->size, err);
			goto err_assign;
		}
	}

	spin_lock(&fl->lock);
	list_add_tail(&buf->node, &fl->mmaps);
	spin_unlock(&fl->lock);

	if (copy_to_user((void __user *)argp, &req, sizeof(req))) {
		err = -EFAULT;
		goto err_assign;
	}

	dev_dbg(dev, "mmap\t\tpt 0x%09lx OK [len 0x%08llx]\n",
		buf->raddr, buf->size);

	return 0;

err_assign:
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

/* Its command numbers overlap native ioctls. Keep separate file operations. */
static const struct file_operations fastrpc_legacy_fops = {
	.owner = THIS_MODULE,
	.open = fastrpc_legacy_open,
	.release = fastrpc_device_release,
	.unlocked_ioctl = fastrpc_legacy_ioctl,
};

static const struct file_operations fastrpc_fops = {
	.open = fastrpc_device_open,
	.release = fastrpc_device_release,
	.unlocked_ioctl = fastrpc_device_ioctl,
	.compat_ioctl = fastrpc_device_ioctl,
};

static int fastrpc_cb_probe(struct platform_device *pdev)
{
	struct fastrpc_channel_ctx *cctx;
	struct device *dev = &pdev->dev;
	unsigned long flags;
	int i, sessions = 0, added = 0, rc;
	bool legacy_bank;
	u32 dma_bits, sid = 0;

	cctx = dev_get_drvdata(dev->parent);
	if (!cctx)
		return -EINVAL;

	of_property_read_u32(dev->of_node, "qcom,nsessions", &sessions);
	if (of_property_read_u32(dev->of_node, "reg", &sid))
		dev_info(dev, "FastRPC Session ID not specified in DT\n");

	dma_bits = cctx->soc_data->dma_addr_bits_default;
	if (cctx->domain_id == CDSP_DOMAIN_ID)
		dma_bits = cctx->soc_data->dma_addr_bits_cdsp;
	rc = dma_set_mask(dev, DMA_BIT_MASK(dma_bits));
	if (rc) {
		dev_err(dev, "%u-bit DMA enable failed\n", dma_bits);
		return rc;
	}

	legacy_bank = cctx->domain_id == ADSP_DOMAIN_ID && cctx->secure &&
		      !sessions && fastrpc_legacy_bank(dev, sid);
	if (cctx->legacy_generation)
		pr_info("q1rpc bank=%u eligible=%u\n", sid, legacy_bank);
	/* A removed but still used slot keeps its index and device reference. */
	spin_lock_irqsave(&cctx->lock, flags);
	if (cctx->legacy_generation) {
		for (i = 0; i < FASTRPC_MAX_SESSIONS; i++) {
			struct fastrpc_session_ctx *old = &cctx->session[i];

			if ((old->used || old->valid) && old->sid == sid) {
				spin_unlock_irqrestore(&cctx->lock, flags);
				return -EBUSY;
			}
		}
	}
	for (i = 0; i < FASTRPC_MAX_SESSIONS && added < max(sessions, 1); i++) {
		struct fastrpc_session_ctx *sess = &cctx->session[i];

		if (sess->valid || sess->used)
			continue;
		sess->dev = get_device(dev);
		sess->sid = sid;
		sess->legacy_bank = legacy_bank;
		sess->valid = true;
		cctx->sesscount++;
		added++;
	}
	spin_unlock_irqrestore(&cctx->lock, flags);
	if (!added) {
		dev_err(dev, "too many sessions\n");
		return -ENOSPC;
	}
	return 0;
}

static void fastrpc_notify_users(struct fastrpc_user *user);

static void fastrpc_cb_remove(struct platform_device *pdev)
{
	struct fastrpc_channel_ctx *cctx = dev_get_drvdata(pdev->dev.parent);
	struct device *release[FASTRPC_MAX_SESSIONS];
	unsigned long flags;
	int i, nrelease = 0;
	struct fastrpc_user *user;

	mutex_lock(&cctx->transport_mutex);

	spin_lock_irqsave(&cctx->lock, flags);
	for (i = 0; i < FASTRPC_MAX_SESSIONS; i++) {
		struct fastrpc_session_ctx *sess = &cctx->session[i];

		if (!sess->valid || sess->dev != &pdev->dev)
			continue;
		sess->valid = false;
		cctx->sesscount--;
		if (!sess->used) {
			release[nrelease++] = sess->dev;
			sess->dev = NULL;
		}
	}
	list_for_each_entry(user, &cctx->users, user)
		if (user->legacy_info && !user->sctx->valid)
			fastrpc_notify_users(user);
	spin_unlock_irqrestore(&cctx->lock, flags);
	mutex_unlock(&cctx->transport_mutex);
	for (i = 0; i < nrelease; i++)
		put_device(release[i]);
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

/* No bank is leased at open. GETINFO checks live context-bank state
 * again under the channel lock and selects the first free ordinary SID.
 */
static int fastrpc_register_listener(struct device *dev, struct fastrpc_channel_ctx *cctx)
{
	struct fastrpc_device *fdev;
	int ret;

	if (!IS_ENABLED(CONFIG_QCOM_FASTRPC_LEGACY_ADSP) ||
	    !of_machine_is_compatible("qcom,msm8998") ||
	    cctx->domain_id != ADSP_DOMAIN_ID || !cctx->secure ||
	    cctx->soc_data->sid_pos != 32)
		return 0;
	fdev = devm_kzalloc(dev, sizeof(*fdev), GFP_KERNEL);
	if (!fdev)
		return -ENOMEM;
	fdev->secure = true;
	fdev->cctx = cctx;
	fdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	fdev->miscdev.fops = &fastrpc_legacy_fops;
	fdev->miscdev.name = "adsprpc-smd-secure";
	fdev->miscdev.parent = dev;
	ret = misc_register(&fdev->miscdev);
	if (!ret)
		cctx->legacy_fdevice = fdev;
	return ret;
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

static const struct fastrpc_soc_data kaanapali_soc_data = {
	.sid_pos = 56,
	.dma_addr_bits_cdsp = 34,
	.dma_addr_bits_default = 32,
};

static const struct fastrpc_soc_data default_soc_data = {
	.sid_pos = 32,
	.dma_addr_bits_cdsp = 32,
	.dma_addr_bits_default = 32,
};

/* rpmsg core destroys its endpoint after ->remove(). Keep callback
 * drvdata alive until then, even on a failed populate or announce.
 */
static void fastrpc_endpoint_put(void *arg)
{
	struct device *dev = arg;
	struct fastrpc_channel_ctx *cctx = dev_get_drvdata(dev);

	dev_set_drvdata(dev, NULL);
	fastrpc_channel_ctx_put(cctx);
}

static int fastrpc_channel_probe(struct rpmsg_device *rpdev, bool resume)
{
	struct device *rdev = &rpdev->dev;
	struct fastrpc_channel_ctx *data;
	int i, err, domain_id = -1, vmcount;
	unsigned long flags;
	const char *domain;
	bool secure_dsp;
	unsigned int vmids[FASTRPC_MAX_VMIDS];
	const struct fastrpc_soc_data *soc_data;

	soc_data = device_get_match_data(rdev);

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

	if (!resume && of_reserved_mem_device_init_by_idx(rdev, rdev->of_node, 0))
		dev_info(rdev, "no reserved DMA memory for FASTRPC\n");

	vmcount = of_property_read_variable_u32_array(rdev->of_node,
				"qcom,vmids", &vmids[0], 0, FASTRPC_MAX_VMIDS);
	if (vmcount < 0)
		vmcount = 0;
	else if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	data = kzalloc_obj(*data);
	if (!data)
		return -ENOMEM;

	if (vmcount) {
		data->vmcount = vmcount;
		for (i = 0; i < data->vmcount; i++) {
			data->vmperms[i].vmid = vmids[i];
			data->vmperms[i].perm = QCOM_SCM_PERM_RWX;
		}
	}

	if (domain_id == SDSP_DOMAIN_ID) {
		struct resource res;
		u64 src_perms;

		err = of_reserved_mem_region_to_resource(rdev->of_node, 0, &res);
		if (!err) {
			src_perms = BIT(QCOM_SCM_VMID_HLOS);

			err = qcom_scm_assign_mem(res.start, resource_size(&res), &src_perms,
				    data->vmperms, data->vmcount);
			if (err) {
				kfree(data);
				return err;
			}
		}

	}

	secure_dsp = !(of_property_read_bool(rdev->of_node, "qcom,non-secure-domain"));
	data->secure = secure_dsp;
	data->soc_data = soc_data;

	kref_init(&data->refcount);

	INIT_LIST_HEAD(&data->users);
	INIT_LIST_HEAD(&data->quarantine);
	INIT_LIST_HEAD(&data->invoke_interrupted_mmaps);
	spin_lock_init(&data->lock);
	mutex_init(&data->transport_mutex);
	idr_init(&data->ctx_idr);
	data->domain_id = domain_id;

	if (IS_ENABLED(CONFIG_QCOM_FASTRPC_LEGACY_ADSP) &&
	    of_machine_is_compatible("qcom,msm8998") && domain_id == ADSP_DOMAIN_ID) {
		err = fastrpc_legacy_reserve(rpdev);
		if (err) {
			if (err == -EINPROGRESS)
				err = 0;
			goto err_free_data;
		}
		data->legacy_generation = true;
	}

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

	rdev->dma_mask = &data->dma_mask;
	dma_set_mask_and_coherent(rdev, DMA_BIT_MASK(32));
	err = devm_add_action(rdev, fastrpc_endpoint_put, rdev);
	if (err)
		goto err_deregister_fdev;
	fastrpc_channel_ctx_get(data);
	dev_set_drvdata(rdev, data);

	err = of_platform_populate(rdev->of_node, NULL, NULL, rdev);
	if (!err)
		err = fastrpc_register_listener(rdev, data);
	if (err) {
		of_platform_depopulate(rdev);
		goto err_deregister_fdev;
	}

	/* Admit opens only after all fallible probe steps have finished. */
	spin_lock_irqsave(&data->lock, flags);
	data->rpdev = rpdev;
	spin_unlock_irqrestore(&data->lock, flags);

	return 0;

err_deregister_fdev:
	if (data->fdevice)
		misc_deregister(&data->fdevice->miscdev);
	if (data->secure_fdevice)
		misc_deregister(&data->secure_fdevice->miscdev);

err_free_data:
	fastrpc_channel_ctx_put(data);
	return err;
}

static int fastrpc_rpmsg_probe(struct rpmsg_device *rpdev)
{
	return fastrpc_channel_probe(rpdev, false);
}

static void fastrpc_legacy_restart(struct work_struct *work)
{
	struct rpmsg_device *rpdev;
	int ret;

	{
		guard(spinlock_irqsave)(&legacy_gate_lock);
		rpdev = legacy_waiter;
		if (!rpdev || legacy_channel_busy)
			return;
		get_device(&rpdev->dev);
	}

	/* Serialize against probe completion, unbind and replacement. */
	device_lock(&rpdev->dev);
	{
		guard(spinlock_irqsave)(&legacy_gate_lock);
		if (legacy_waiter != rpdev || legacy_channel_busy)
			goto out;
		legacy_waiter = NULL;
	}
	ret = fastrpc_channel_probe(rpdev, true);
	if (ret)
		dev_err(&rpdev->dev, "ADSP restart failed: %d\n", ret);
out:
	device_unlock(&rpdev->dev);
	put_device(&rpdev->dev);
}

static void fastrpc_notify_users(struct fastrpc_user *user)
{
	struct fastrpc_invoke_ctx *ctx;

	spin_lock(&user->lock);
	list_for_each_entry(ctx, &user->pending, node) {
		if (!ctx->response_done) {
			WRITE_ONCE(ctx->cancelled, true);
			ctx->retval = -EPIPE;
			complete(&ctx->work);
		}
	}
	spin_unlock(&user->lock);
}

/* GLINK loss alone says nothing about DMA. On MSM8998 the LPASS SSR
 * subdevice stops before GLINK, unprepares after PAS stop and starts
 * only after authenticated reset and the Q6 ready interrupt.
 */
static struct fastrpc_channel_ctx *fastrpc_legacy_boundary(unsigned long event)
{
	struct fastrpc_channel_ctx *old = NULL;

	guard(spinlock_irqsave)(&legacy_gate_lock);
	switch (event) {
	case QCOM_SSR_BEFORE_SHUTDOWN:
		legacy_stopping = true;
		legacy_powered_down = false;
		break;
	case QCOM_SSR_AFTER_SHUTDOWN:
		if (legacy_stopping)
			legacy_powered_down = !!legacy_detached;
		legacy_stopping = false;
		break;
	case QCOM_SSR_BEFORE_POWERUP:
		legacy_stopping = false;
		break;
	case QCOM_SSR_AFTER_POWERUP:
		if (legacy_powered_down) {
			old = legacy_detached;
			legacy_detached = NULL;
		}
		legacy_powered_down = false;
		legacy_stopping = false;
		break;
	}
	return old;
}

static int fastrpc_legacy_ssr(struct notifier_block *nb, unsigned long event, void *data)
{
	struct fastrpc_channel_ctx *old = fastrpc_legacy_boundary(event);
	struct fastrpc_invoke_ctx *ctx;
	struct fastrpc_user *fl, *next;
	unsigned long flags;
	LIST_HEAD(retired);
	int id;

	if (!old)
		return NOTIFY_DONE;

	/* Removal serialized against the last send. Claim exactly the
	 * response references not already claimed by the RX callback.
	 * A concurrent close either joins retired or sees the fence.
	 */
	spin_lock_irqsave(&old->lock, flags);
	old->legacy_retired = true;
	list_splice_init(&old->quarantine, &retired);
	idr_for_each_entry(&old->ctx_idr, ctx, id) {
		if (!ctx->response_pending)
			continue;
		ctx->response_pending = false;
		schedule_work(&ctx->put_work);
	}
	spin_unlock_irqrestore(&old->lock, flags);

	list_for_each_entry_safe(fl, next, &retired, user) {
		list_del(&fl->user);
		fastrpc_user_put(fl);
	}
	/* Final context/file put opens the existing parked-probe gate. */
	fastrpc_channel_ctx_put(old);
	return NOTIFY_DONE;
}

static struct notifier_block legacy_ssr_nb = {
	.notifier_call = fastrpc_legacy_ssr,
};
static void *legacy_ssr_cookie;

static bool fastrpc_legacy_needs_fence(struct fastrpc_channel_ctx *cctx)
{
	struct fastrpc_invoke_ctx *ctx;
	int i;

	lockdep_assert_held(&cctx->lock);
	if (cctx->legacy_uncertain || !list_empty(&cctx->quarantine))
		return true;
	/* Discovery and GETINFO alone never created a remote process. */
	for (i = 0; i < FASTRPC_MAX_SESSIONS; i++)
		if (cctx->session[i].legacy_owner)
			return true;
	idr_for_each_entry(&cctx->ctx_idr, ctx, i)
		if (ctx->response_pending)
			return true;
	return false;
}

static void fastrpc_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct fastrpc_channel_ctx *cctx = dev_get_drvdata(&rpdev->dev);
	struct fastrpc_user *user;
	unsigned long flags;

	/* Parked or failed deferred probe: no published files to remove. */
	if (!cctx || !cctx->rpdev) {
		guard(spinlock_irqsave)(&legacy_gate_lock);
		if (legacy_waiter == rpdev)
			legacy_waiter = NULL;
		return;
	}

	/* Wait for a send in progress before invalidating its endpoint. */
	mutex_lock(&cctx->transport_mutex);
	spin_lock_irqsave(&cctx->lock, flags);
	cctx->rpdev = NULL;
	if (cctx->legacy_generation && !cctx->native_traffic &&
	    fastrpc_legacy_needs_fence(cctx)) {
		/* Only one generation can own the gate. No subsequent send
		 * can add native traffic after endpoint invalidation.
		 */
		guard(spinlock)(&legacy_gate_lock);
		fastrpc_channel_ctx_get(cctx);
		legacy_detached = cctx;
	}
	list_for_each_entry(user, &cctx->users, user)
		fastrpc_notify_users(user);
	spin_unlock_irqrestore(&cctx->lock, flags);
	mutex_unlock(&cctx->transport_mutex);

	if (cctx->legacy_fdevice)
		misc_deregister(&cctx->legacy_fdevice->miscdev);

	if (cctx->fdevice)
		misc_deregister(&cctx->fdevice->miscdev);

	if (cctx->secure_fdevice)
		misc_deregister(&cctx->secure_fdevice->miscdev);

	if (cctx->remote_heap)
		fastrpc_buf_free(cctx->remote_heap);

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
	if (!ctx || !ctx->response_pending ||
	    ((ctx->fl->legacy_info || cctx->legacy_fdevice) &&
	     (ctx->msg.ctx & ~1ULL) != (rsp->ctx & ~1ULL))) {
		spin_unlock_irqrestore(&cctx->lock, flags);
		return -ENOENT;
	}

	/* Claim the response reference exactly once, including after removal. */
	ctx->response_pending = false;
	ctx->response_done = true;
	if (ctx->fl->legacy_info)
		pr_info_ratelimited("q1rpc reply result=%d svc=%u sc=%08x\n",
				    rsp->retval, min_t(u32, ctx->msg.handle, 32), ctx->sc);
	if (!ctx->cancelled) {
		ctx->retval = rsp->retval;
		complete(&ctx->work);
	}
	/* The response reference keeps ctx alive until this worker runs. */
	schedule_work(&ctx->put_work);
	spin_unlock_irqrestore(&cctx->lock, flags);

	return 0;
}

static const struct of_device_id fastrpc_rpmsg_of_match[] = {
	{ .compatible = "qcom,kaanapali-fastrpc", .data = &kaanapali_soc_data },
	{ .compatible = "qcom,fastrpc", .data = &default_soc_data },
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

	if (IS_ENABLED(CONFIG_QCOM_FASTRPC_LEGACY_ADSP) &&
	    IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON) &&
	    of_machine_is_compatible("qcom,msm8998")) {
		legacy_ssr_cookie = qcom_register_ssr_notifier("lpass", &legacy_ssr_nb);
		if (IS_ERR(legacy_ssr_cookie)) {
			platform_driver_unregister(&fastrpc_cb_driver);
			return PTR_ERR(legacy_ssr_cookie);
		}
	}

	ret = register_rpmsg_driver(&fastrpc_driver);
	if (ret < 0) {
		pr_err("fastrpc: failed to register rpmsg driver\n");
		if (IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON) && legacy_ssr_cookie)
			qcom_unregister_ssr_notifier(legacy_ssr_cookie, &legacy_ssr_nb);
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
	if (IS_REACHABLE(CONFIG_QCOM_RPROC_COMMON) && legacy_ssr_cookie)
		qcom_unregister_ssr_notifier(legacy_ssr_cookie, &legacy_ssr_nb);
}
module_exit(fastrpc_exit);

MODULE_DESCRIPTION("Qualcomm FastRPC");
MODULE_LICENSE("GPL v2");
MODULE_IMPORT_NS("DMA_BUF");
