// SPDX-License-Identifier: GPL-2.0-only
/* A540 KGSL 3.14 ABI, backed by the MSM render device. */
#ifdef CONFIG_PM_DEVFREQ
#include <linux/devfreq-governor.h>
#endif
#include <linux/file.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/dma-buf.h>
#include <linux/miscdevice.h>
#include <linux/sync_file.h>
#include <linux/unaligned.h>
#include <linux/units.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_prime.h>

#include "a540_kgsl.h"
#include "a5xx_gpu.h"
#include "msm_gem.h"
#include "msm_kgsl.h"

#define STORE_SIZE SZ_32K
#define A540_ALLOW_TID_MAXIMUM_PRIORITY _IOW(KGSL_IOC_TYPE, 0x57, s32)
#define A540_PRIORITY_HIGH 4
#define A540_PRIORITY_MED 8

struct a540_kgsl {
	struct a5xx_gpu *gpu;
	struct pid *owner;
	struct mm_struct *mm;
	bool raw;
	struct drm_gem_object *store_bo;
	struct kgsl_devmemstore *store;
	u64 store_iova;
	atomic_t alwayson_users;
	struct xarray objects;
};

struct a540_object {
	struct kref ref;
	struct drm_gem_object *bo;
	struct drm_gpuvm *vm;
	u64 addr, flags;
};

static void object_release(struct kref *ref)
{
	struct a540_object *obj = container_of(ref, struct a540_object, ref);

	msm_gem_unpin_iova(obj->bo, obj->vm);
	drm_gem_object_put(obj->bo);
	kfree(obj);
}

static void object_put(struct a540_object *obj)
{
	if (obj)
		kref_put(&obj->ref, object_release);
}

static struct a540_object *object_get(struct msm_context *ctx, u32 id, u64 addr)
{
	struct xarray *xa = &ctx->kgsl->objects;
	struct a540_object *obj = NULL;
	unsigned long i;

	xa_lock(xa);
	if (id) {
		obj = xa_load(xa, id);
	} else if (addr) {
		xa_for_each(xa, i, obj)
			if (addr - obj->addr < obj->bo->size)
				break;
	}
	if (obj)
		kref_get(&obj->ref);
	xa_unlock(xa);
	return obj;
}

static int object_free(struct msm_context *ctx, u32 id)
{
	struct a540_object *obj = xa_erase(&ctx->kgsl->objects, id);

	if (!obj)
		return -EINVAL;
	object_put(obj);
	return 0;
}

void a540_kgsl_put_objects(struct msm_gem_submit *submit)
{
	struct a540_object **refs = submit->kgsl_objects;

	if (!refs)
		return;
	while (*refs)
		object_put(*refs++);
	kfree(submit->kgsl_objects);
}

void a540_kgsl_close(struct msm_context *ctx)
{
	struct a540_kgsl *kgsl = ctx->kgsl;
	struct a540_object *obj;
	unsigned long i;

	if (!kgsl)
		return;
	xa_for_each(&kgsl->objects, i, obj)
		object_put(obj);
	xa_destroy(&kgsl->objects);
	msm_gem_kernel_put(kgsl->store_bo, ctx->vm);
	atomic_dec(&kgsl->gpu->kgsl_clients);
	put_pid(kgsl->owner);
	mmdrop(kgsl->mm);
	kfree(kgsl);
}

void a540_kgsl_reset(struct msm_context *ctx, u32 id)
{
	BUILD_BUG_ON(ARRAY_SIZE(((struct msm_gpu *)0)->id_map) * 64 >
		     STORE_SIZE / sizeof(struct kgsl_devmemstore));
	memset(&ctx->kgsl->store[id], 0, sizeof(struct kgsl_devmemstore));
}

/* Match adreno_ringbuffer.c. Keep the DRM ring seqno and IRQ separate. */
void a540_kgsl_timestamp(struct msm_gem_submit *submit, bool end)
{
	struct msm_gpu_submitqueue *q = submit->queue;
	struct msm_ringbuffer *ring = submit->ring;
	u64 addr = q->ctx->kgsl->store_iova;

	if (end) {
		addr += KGSL_MEMSTORE_OFFSET(q->id, eoptimestamp);
		OUT_PKT7(ring, CP_EVENT_WRITE, 4);
		OUT_RING(ring, CP_EVENT_WRITE_0_EVENT(CACHE_FLUSH_TS));
	} else {
		addr += KGSL_MEMSTORE_OFFSET(q->id, soptimestamp);
		OUT_PKT7(ring, CP_MEM_WRITE, 3);
	}
	OUT_RING(ring, lower_32_bits(addr));
	OUT_RING(ring, upper_32_bits(addr));
	OUT_RING(ring, submit->timestamp);
}

static int kgsl_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct drm_minor *minor = dev_get_drvdata(misc->parent);
	struct drm_device *dev = minor->dev;
	struct msm_drm_private *priv = dev->dev_private;
	struct drm_file *client;
	struct msm_context *ctx;
	struct a540_kgsl *kgsl;
	bool raw = capable(CAP_SYS_RAWIO);
	int ret;

	/* Only admit node-authorized, non-raw clients with private TTBR0. */
	if (!raw && !IS_ENABLED(CONFIG_DRM_MSM_A540_PRIVATE_VM))
		return -EPERM;
	if (drm_dev_is_unplugged(dev))
		return -ENODEV;

	drm_dev_get(dev);
	atomic_inc(&dev->open_count);
	file->f_mapping = dev->anon_inode->i_mapping;
	ret = drm_open_helper(file, dev->render);
	if (ret) {
		atomic_dec(&dev->open_count);
		drm_dev_put(dev);
		return ret;
	}

	client = file->private_data;
	ctx = client->driver_priv;
	ret = -ENODEV;
	if (!priv->gpu)
		goto err;
	if (IS_ENABLED(CONFIG_DRM_MSM_A540_PRIVATE_VM) || priv->gpu->adreno_smmu.cookie) {
		if (!ctx->a540_ttbr0 || !ctx->vm || ctx->vm == priv->gpu->vm ||
		    ctx->vm == priv->gpu->memptrs_vm || priv->gpu->nr_rings != 1)
			goto err;
	} else if (!msm_context_vm(dev, ctx)) {
		goto err;
	}

	kgsl = kzalloc_obj(*kgsl);
	if (!kgsl) {
		ret = -ENOMEM;
		goto err;
	}

	kgsl->store = msm_gem_kernel_new(dev, STORE_SIZE, MSM_BO_WC, ctx->vm,
					 &kgsl->store_bo, &kgsl->store_iova);
	if (IS_ERR(kgsl->store)) {
		ret = PTR_ERR(kgsl->store);
		kfree(kgsl);
		goto err;
	}
	xa_init_flags(&kgsl->objects, XA_FLAGS_ALLOC1);
	kgsl->raw = raw;
	kgsl->owner = get_pid(task_tgid(current));
	kgsl->mm = current->mm;
	mmgrab(kgsl->mm);
	kgsl->gpu = to_a5xx_gpu(to_adreno_gpu(priv->gpu));
	atomic_inc(&kgsl->gpu->kgsl_clients);
	ctx->kgsl = kgsl;
	return 0;
err:
	drm_release(inode, file);
	return ret;
}

/*
 * A passed descriptor must not convey raw submission authority. Keep the
 * open bound to the original thread group and address space across exec.
 * This check is independent of hardware address translation.
 */
static bool client_allowed(struct a540_kgsl *kgsl)
{
	return kgsl->owner == task_tgid(current) && kgsl->mm == current->mm &&
		(!kgsl->raw || capable(CAP_SYS_RAWIO));
}

/*
 * Only a KGSL open can reach this path. Native DRM, priority changes and
 * passed file descriptors retain their existing permission checks.
 */
bool a540_kgsl_render_allowed(struct msm_context *ctx)
{
	struct a540_kgsl *kgsl = ctx->kgsl;

	if (!IS_ENABLED(CONFIG_DRM_MSM_A540_KGSL_RENDER) ||
	    !kgsl || kgsl->raw || !client_allowed(kgsl))
		return false;

	return kgsl->gpu->probe_bo && ctx->vm != kgsl->gpu->probe_vm &&
		kgsl->gpu->base.base.init_client_vm && ctx->a540_ttbr0;
}

/* Keep new ioctls privileged until their effects have been reviewed. */
static bool nonraw_ioctl(struct msm_context *ctx, unsigned int cmd)
{
	switch (cmd) {
	case IOCTL_KGSL_DEVICE_GETPROPERTY:
	case IOCTL_KGSL_DRAWCTXT_CREATE:
	case IOCTL_KGSL_DRAWCTXT_DESTROY:
	case IOCTL_KGSL_GPUOBJ_ALLOC:
	case IOCTL_KGSL_GPUMEM_ALLOC_ID:
	case IOCTL_KGSL_GPUMEM_FREE_ID:
	case IOCTL_KGSL_GPUOBJ_IMPORT:
	case IOCTL_KGSL_GPUOBJ_INFO:
	case IOCTL_KGSL_GPUOBJ_FREE:
		return true;
	case IOCTL_KGSL_GPU_COMMAND:
	case IOCTL_KGSL_TIMESTAMP_EVENT:
	case IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID:
	case IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID:
	case IOCTL_KGSL_PERFCOUNTER_GET:
	case IOCTL_KGSL_PERFCOUNTER_PUT:
		return a540_kgsl_render_allowed(ctx);
	default:
		return false;
	}
}

static int kgsl_map(struct file *file, struct vm_area_struct *vma)
{
	struct drm_file *client = file->private_data;
	struct msm_context *ctx = client->driver_priv;
	struct a540_kgsl *kgsl = ctx->kgsl;
	struct a540_object *obj;
	u64 addr = (u64)vma->vm_pgoff << PAGE_SHIFT;
	int ret;

	if (!client_allowed(kgsl))
		return -EPERM;
	vm_flags_set(vma, VM_DONTCOPY);
	if (addr == kgsl->store_iova) {
		if (vma->vm_flags & VM_WRITE || vma->vm_end - vma->vm_start != STORE_SIZE)
			return -EINVAL;
		vm_flags_clear(vma, VM_MAYWRITE);
		return drm_gem_mmap_obj(kgsl->store_bo, STORE_SIZE, vma);
	}

	obj = object_get(ctx, vma->vm_pgoff <= U32_MAX ? vma->vm_pgoff : 0, 0);
	if (!obj) {
		obj = object_get(ctx, 0, addr);
		if (!obj || addr != obj->addr) {
			object_put(obj);
			return -EINVAL;
		}
	}
	if (drm_gem_is_imported(obj->bo))
		ret = -EINVAL;
	else
		ret = drm_gem_mmap_obj(obj->bo, obj->bo->size, vma);
	object_put(obj);
	return ret;
}

/* Meta's adreno_get_ucode_version() combines two words on patched firmware. */
static int ucode_version(const struct firmware *fw, u32 *version)
{
	if (!fw || fw->size < 8)
		return -EINVAL;
	*version = get_unaligned_le32(fw->data + 4);
	if ((*version & 0xf) == 0xa) {
		if (fw->size < 16)
			return -EINVAL;
		*version = (*version & ~0xfff) |
			((get_unaligned_le32(fw->data + 12) >> 12) & 0xfff);
	}
	return 0;
}

static int get_property(struct msm_gpu *gpu, struct msm_context *ctx,
			struct kgsl_device_getproperty *p)
{
	struct adreno_gpu *adreno = to_adreno_gpu(gpu);
	struct msm_gpu_submitqueue *q;
	union {
		struct kgsl_version version;
		struct kgsl_devinfo info;
		struct kgsl_shadowprop shadow;
		struct kgsl_ucode_version ucode;
		u32 val;
		u64 addr;
	} data = {};
	u32 len = sizeof(data.val), id, size = 0;
	int faults, ret;

	switch (p->type) {
	case KGSL_PROP_DEVICE_INFO:
		len = sizeof(data.info);
		data.info.device_id = 1;
		data.info.chip_id = adreno->chip_id;
		data.info.mmu_enabled = 1;
		data.info.gmem_sizebytes = adreno->info->gmem;
		break;
	case KGSL_PROP_DEVICE_SHADOW:
		len = sizeof(data.shadow);
		data.shadow.gpuaddr = ctx->kgsl->store_iova;
		data.shadow.size = STORE_SIZE;
		data.shadow.flags = KGSL_FLAGS_INITIALIZED | KGSL_FLAGS_PER_CONTEXT_TIMESTAMPS;
		break;
	case KGSL_PROP_UCODE_VERSION:
		len = sizeof(data.ucode);
		if (ucode_version(adreno->fw[ADRENO_FW_PM4], &data.ucode.pm4) ||
		    ucode_version(adreno->fw[ADRENO_FW_PFP], &data.ucode.pfp))
			return -EINVAL;
		break;
	case KGSL_PROP_VERSION:
		len = sizeof(data.version);
		data.version = (struct kgsl_version){
			KGSL_VERSION_MAJOR, KGSL_VERSION_MINOR, 3, 1
		};
		break;
	case KGSL_PROP_GPU_RESET_STAT:
		if (p->sizebytes != len)
			return -EINVAL;
		if (copy_from_user(&id, p->value, sizeof(id)))
			return -EFAULT;
		q = msm_submitqueue_get(ctx, id);
		if (!q)
			return -EINVAL;
		mutex_lock(&q->lock);
		/* A fault during copy_to_user() belongs to the next query. */
		faults = READ_ONCE(q->faults);
		data.val = faults != q->kgsl_faults ?
			KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT : KGSL_CTX_STAT_NO_ERROR;
		ret = copy_to_user(p->value, &data.val, len) ? -EFAULT : 0;
		if (!ret)
			q->kgsl_faults = faults;
		mutex_unlock(&q->lock);
		msm_submitqueue_put(q);
		return ret;
	case KGSL_PROP_UCHE_GMEM_VADDR:
		len = sizeof(data.addr);
		ret = adreno_get_param(gpu, ctx, MSM_PARAM_GMEM_BASE, &data.addr, &size);
		if (ret)
			return ret;
		break;
	case KGSL_PROP_HIGHEST_BANK_BIT:
		if (!adreno->ubwc_config || p->sizebytes < len)
			return -EINVAL;
		data.val = adreno->ubwc_config->highest_bank_bit;
		break;
	case KGSL_PROP_DEVICE_BITNESS:
		data.val = 48;
		break;
	case KGSL_PROP_MMU_ENABLE:
	case KGSL_PROP_INTERRUPT_WAITS:
		data.val = 1;
		break;
	case KGSL_PROP_SECURE_CTXT_SUPPORT:
		break;
	case KGSL_PROP_SECURE_BUFFER_ALIGNMENT:
		data.val = PAGE_SIZE;
		break;
	case KGSL_PROP_DEVICE_QDSS_STM:
		len = sizeof(struct kgsl_qdss_stm_prop);
		break;
	case KGSL_PROP_DEVICE_QTIMER:
		len = sizeof(struct kgsl_qtimer_prop);
		break;
	default:
		return -EINVAL;
	}
	if (p->sizebytes < len || (p->sizebytes != len &&
	    p->type != KGSL_PROP_MMU_ENABLE && p->type != KGSL_PROP_HIGHEST_BANK_BIT))
		return -EINVAL;
	return copy_to_user(p->value, &data, len) ? -EFAULT : 0;
}

/* An ID owns one pin. INFO is a query, and queued IBs hold additional refs. */
static int map_object(struct msm_context *ctx, struct drm_gem_object *bo,
		      u64 *flags, u32 *id, u64 *addr)
{
	struct a540_object *obj;
	u32 align = BIT(FIELD_GET(KGSL_MEMALIGN_MASK, *flags));
	int ret;

	obj = kzalloc_obj(*obj);
	if (!obj) {
		drm_gem_object_put(bo);
		return -ENOMEM;
	}
	kref_init(&obj->ref);
	obj->bo = bo;
	obj->vm = ctx->vm;
	ret = msm_gem_get_and_pin_iova_aligned(bo, obj->vm, &obj->addr, 0,
			*flags & KGSL_MEMFLAGS_FORCE_32BIT ? BIT_ULL(32) : U64_MAX,
			align);
	if (ret) {
		drm_gem_object_put(bo);
		kfree(obj);
		return ret;
	}
	/* A repeated PRIME import can reuse an existing, less aligned VA. */
	if (!IS_ALIGNED(obj->addr, align)) {
		*flags &= ~(u64)KGSL_MEMALIGN_MASK;
		*flags |= FIELD_PREP(KGSL_MEMALIGN_MASK, __ffs64(obj->addr));
	}
	obj->flags = *flags;
	*addr = obj->addr;
	ret = xa_alloc(&ctx->kgsl->objects, id, obj, XA_LIMIT(1, INT_MAX), GFP_KERNEL);
	if (ret)
		object_put(obj);
	return ret;
}

static int alloc_object(struct drm_device *dev, struct msm_context *ctx,
			struct kgsl_gpuobj_alloc *a, u64 *addr)
{
	struct drm_gem_object *bo;
	u32 flags = MSM_BO_WC;
	u32 align;

	if (!a->size || a->size > U32_MAX - (PAGE_SIZE - 1))
		return -EINVAL;
	if (a->flags & ~(KGSL_MEMTYPE_MASK | KGSL_MEMALIGN_MASK | KGSL_MEMFLAGS_GPUREADONLY |
			 KGSL_MEMFLAGS_FORCE_32BIT | KGSL_CACHEMODE_MASK |
			 KGSL_MEMFLAGS_USE_CPU_MAP | KGSL_MEMFLAGS_IOCOHERENT))
		return -EOPNOTSUPP;

	/* Report the actual WC mapping and separate GPU VA back to libgsl. */
	align = clamp_t(u32, FIELD_GET(KGSL_MEMALIGN_MASK, a->flags), PAGE_SHIFT, 20);
	a->flags &= ~(u64)(KGSL_MEMALIGN_MASK | KGSL_CACHEMODE_MASK |
			   KGSL_MEMFLAGS_USE_CPU_MAP | KGSL_MEMFLAGS_IOCOHERENT);
	a->flags |= FIELD_PREP(KGSL_MEMALIGN_MASK, align);
	if (a->flags & KGSL_MEMFLAGS_GPUREADONLY)
		flags |= MSM_BO_GPU_READONLY;
	a->size = PAGE_ALIGN(a->size);
	a->mmapsize = a->size;
	bo = msm_gem_new(dev, a->size, flags);
	if (IS_ERR(bo))
		return PTR_ERR(bo);
	return map_object(ctx, bo, &a->flags, &a->id, addr);
}

static int import_object(struct drm_device *dev, struct msm_context *ctx,
			 struct kgsl_gpuobj_import *arg)
{
	struct kgsl_gpuobj_import_dma_buf desc;
	struct drm_gem_object *bo;
	struct dma_buf *buf;
	u64 addr;
	u32 align;

	if (arg->type != KGSL_USER_MEM_TYPE_DMABUF || arg->priv_len != sizeof(desc) ||
	    arg->flags & ~(u64)(KGSL_MEMTYPE_MASK | KGSL_MEMALIGN_MASK | KGSL_CACHEMODE_MASK))
		return -EINVAL;
	if (copy_from_user(&desc, u64_to_user_ptr(arg->priv), sizeof(desc)))
		return -EFAULT;
	buf = dma_buf_get(desc.fd);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	bo = msm_gem_prime_import(dev, buf);
	dma_buf_put(buf);
	if (IS_ERR(bo))
		return PTR_ERR(bo);

	/* Match kgsl_ioctl_gpuobj_import() without changing a shared BO. */
	align = min_t(u32, FIELD_GET(KGSL_MEMALIGN_MASK, arg->flags), 20);
	if (bo->size >= SZ_1M)
		align = ilog2(SZ_1M);
	else if (bo->size >= SZ_64K)
		align = ilog2(SZ_64K);
	arg->flags &= ~(u64)KGSL_MEMALIGN_MASK;
	arg->flags |= FIELD_PREP(KGSL_MEMALIGN_MASK, align);
	return map_object(ctx, bo, &arg->flags, &arg->id, &addr);
}

/* Meta's grant survives the short-lived control fd used by the compositor. */
static int set_max_priority_tid(struct a5xx_gpu *gpu, s32 tid)
{
	struct pid *old, *pid = NULL;

	if (!capable(CAP_SYS_NICE))
		return -EPERM;
	if (tid > 0) {
		pid = find_get_pid(tid);
		if (!pid)
			return -ESRCH;
	}

	spin_lock(&gpu->base.base.id_lock);
	old = gpu->max_priority_tid;
	gpu->max_priority_tid = pid;
	spin_unlock(&gpu->base.base.id_lock);
	put_pid(old);
	return 0;
}

static int create_context(struct drm_device *dev, struct msm_context *ctx,
			  struct kgsl_drawctxt_create *arg)
{
	struct a5xx_gpu *gpu = ctx->kgsl->gpu;
	u32 prio = FIELD_GET(KGSL_CONTEXT_PRIORITY_MASK, arg->flags);

	if (arg->flags & (KGSL_CONTEXT_SECURE | KGSL_CONTEXT_SPARSE | KGSL_CONTEXT_LPAC))
		return -EOPNOTSUPP;
	if (!prio)
		prio = A540_PRIORITY_MED;
	spin_lock(&gpu->base.base.id_lock);
	if (prio == A540_PRIORITY_HIGH && gpu->max_priority_tid == task_pid(current))
		prio = 0;
	spin_unlock(&gpu->base.base.id_lock);

	arg->flags &= ~KGSL_CONTEXT_PRIORITY_MASK;
	arg->flags |= FIELD_PREP(KGSL_CONTEXT_PRIORITY_MASK, prio);
	return msm_submitqueue_create_kgsl(dev, ctx, prio, arg->flags, &arg->drawctxt_id);
}

static const char *fence_name(struct dma_fence *fence)
{
	return "kgsl-3d0";
}

static const struct dma_fence_ops timestamp_ops = {
	.get_driver_name = fence_name,
	.get_timeline_name = fence_name,
};

/* Only contexts supplying their own timestamps can register future events. */
static bool valid_event_timestamp(struct msm_gpu_submitqueue *q, u32 ts)
{
	return (q->kgsl_flags & KGSL_CONTEXT_USER_GENERATED_TS) ||
	       !fence_after(ts, READ_ONCE(q->timestamp));
}

static struct dma_fence *timestamp_fence(struct msm_context *ctx, u32 id, u32 ts)
{
	struct msm_gpu_submitqueue *q;
	struct kgsl_fence *f;
	unsigned long flags;

	q = msm_submitqueue_get(ctx, id);
	if (!q)
		return ERR_PTR(-EINVAL);
	if (!valid_event_timestamp(q, ts)) {
		msm_submitqueue_put(q);
		return ERR_PTR(-EINVAL);
	}
	f = kzalloc_obj(*f);
	if (!f) {
		msm_submitqueue_put(q);
		return ERR_PTR(-ENOMEM);
	}
	spin_lock_init(&f->lock);
	f->timestamp = ts;
	dma_fence_init(&f->base, &timestamp_ops, &f->lock, dma_fence_context_alloc(1), ts);
	spin_lock_irqsave(&q->fence_lock, flags);
	if (q->kgsl_lost) {
		dma_fence_set_error(&f->base, -EIO);
		dma_fence_signal(&f->base);
	} else if (fence_after(ts, q->timestamp_retired)) {
		dma_fence_get(&f->base);
		list_add_tail(&f->node, &q->fences);
	} else {
		dma_fence_signal(&f->base);
	}
	spin_unlock_irqrestore(&q->fence_lock, flags);
	msm_submitqueue_put(q);
	return &f->base;
}

static int export_fence(struct msm_context *ctx, struct kgsl_timestamp_event *event)
{
	struct dma_fence *fence;
	struct sync_file *sync;
	int fd;

	if (event->type != KGSL_TIMESTAMP_EVENT_FENCE || event->len != sizeof(fd))
		return -EINVAL;
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;
	fence = timestamp_fence(ctx, event->context_id, event->timestamp);
	if (IS_ERR(fence)) {
		put_unused_fd(fd);
		return PTR_ERR(fence);
	}
	sync = sync_file_create(fence);
	dma_fence_put(fence);
	if (!sync || copy_to_user(event->priv, &fd, sizeof(fd))) {
		if (sync)
			fput(sync->file);
		put_unused_fd(fd);
		return sync ? -EFAULT : -ENOMEM;
	}
	fd_install(fd, sync->file);
	return 0;
}

static int add_sync(struct msm_gem_submit *submit, struct kgsl_command_syncpoint *s)
{
	struct kgsl_cmd_syncpoint_timestamp ts;
	struct dma_fence *fence;
	int fd;

	switch (s->type) {
	case KGSL_CMD_SYNCPOINT_TYPE_FENCE:
		if (s->size != sizeof(fd))
			return -EINVAL;
		if (copy_from_user(&fd, u64_to_user_ptr(s->priv), sizeof(fd)))
			return -EFAULT;
		fence = sync_file_get_fence(fd);
		if (!fence)
			return -EINVAL;
		break;
	case KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP:
		if (s->size != sizeof(ts))
			return -EINVAL;
		if (copy_from_user(&ts, u64_to_user_ptr(s->priv), sizeof(ts)))
			return -EFAULT;
		/* A queue cannot retire work behind its own pending job. */
		if (ts.context_id == submit->queue->id &&
		    fence_after(ts.timestamp, READ_ONCE(submit->queue->timestamp)))
			return -EINVAL;
		fence = timestamp_fence(submit->queue->ctx, ts.context_id, ts.timestamp);
		if (IS_ERR(fence))
			return PTR_ERR(fence);
		break;
	default:
		return -EINVAL;
	}
	return drm_sched_job_add_dependency(&submit->base, fence);
}

static int add_object(struct msm_gem_submit *submit, struct kgsl_command_object *cmd,
		      unsigned int i, bool ib)
{
	struct a540_object *obj;
	u64 offset;
	u32 valid = ib ? KGSL_CMDLIST_IB | KGSL_CMDLIST_CTXTSWITCH_PREAMBLE |
			 KGSL_CMDLIST_IB_PREAMBLE : KGSL_OBJLIST_MEMOBJ;

	if (!cmd->flags || cmd->flags & ~valid)
		return -EINVAL;
	obj = object_get(submit->queue->ctx, cmd->id, cmd->gpuaddr);
	if (!obj)
		return -EINVAL;
	submit->kgsl_objects[i] = obj;
	offset = cmd->gpuaddr ? cmd->gpuaddr - obj->addr : cmd->offset;
	if (offset >= obj->bo->size || cmd->size > obj->bo->size - offset)
		return -EINVAL;
	if (!ib)
		return 0;
	if (!cmd->size || ((cmd->size | offset) & 3) || cmd->size / 4 > 0xfffff)
		return -EINVAL;
	/*
	 * KGSL_GPU_COMMAND supplies a complete IB list. In the 4.4 path
	 * kgsl_drawobj_add_memobject() copies the flags but clears the
	 * private MEMOBJ_PREAMBLE bit used by adreno_ringbuffer.c to
	 * suppress IBs. Emit every entry, including forced preambles.
	 */
	submit->cmd[i].type = MSM_SUBMIT_CMD_BUF;
	submit->cmd[i].iova = obj->addr + offset;
	submit->cmd[i].size = cmd->size / 4;
	submit->nr_cmds++;
	return 0;
}

static int submit_command(struct drm_file *client, struct kgsl_gpu_command *cmd)
{
	struct msm_context *ctx = client->driver_priv;
	struct kgsl_command_syncpoint __user *syncs = u64_to_user_ptr(cmd->synclist);
	struct kgsl_command_object __user *ibs = u64_to_user_ptr(cmd->cmdlist);
	struct kgsl_command_object __user *objs = u64_to_user_ptr(cmd->objlist);
	struct msm_gpu_submitqueue *q;
	struct msm_gem_submit *submit;
	u32 numcmds = cmd->numcmds, numobjs = cmd->numobjs, numsyncs = cmd->numsyncs;
	unsigned int i;
	int ret;

	if (numcmds > 1024 || numobjs > 4096 || numsyncs > 32)
		return -EINVAL;
	/*
	 * Accept only known 3.14 batch semantics. As in kgsl_ioctl_gpu_command(),
	 * profiling without a profile object is ignored. add_object() rejects
	 * profile objects until GPU tick capture is supported. This validates
	 * the envelope only. Like downstream, the opt-in private render path
	 * relies on the CP for IB privileges and the SMMU for address checks.
	 */
	if (cmd->flags & ~(u64)(KGSL_CMDBATCH_MEMLIST | KGSL_CMDBATCH_MARKER |
				KGSL_CMDBATCH_SUBMIT_IB_LIST | KGSL_CMDBATCH_CTX_SWITCH |
				KGSL_CMDBATCH_PROFILING | KGSL_CMDBATCH_PROFILING_KTIME |
				KGSL_CMDBATCH_END_OF_FRAME | KGSL_CMDBATCH_SYNC))
		return -EOPNOTSUPP;
	/* KGSL gives an explicit marker precedence over a sync request. */
	if (cmd->flags & KGSL_CMDBATCH_MARKER) {
		numcmds = 0;
		numsyncs = 0;
	} else if (cmd->flags & KGSL_CMDBATCH_SYNC) {
		if (!numsyncs)
			return -EINVAL;
		numcmds = 0;
	}
	if (!numcmds)
		numobjs = 0;
	if ((numcmds && cmd->cmdsize != sizeof(*ibs)) ||
	    (numobjs && cmd->objsize != sizeof(*objs)) ||
	    (numsyncs && cmd->syncsize != sizeof(*syncs)))
		return -EINVAL;

	q = msm_submitqueue_get(ctx, cmd->context_id);
	if (!q)
		return -EINVAL;
	if (READ_ONCE(q->kgsl_lost)) {
		msm_submitqueue_put(q);
		return -EIO;
	}
	submit = submit_create(client->minor->dev, q->gpu, q, 0, numcmds, client->client_id);
	if (IS_ERR(submit)) {
		msm_submitqueue_put(q);
		return PTR_ERR(submit);
	}
	if (numcmds) {
		submit->kgsl_objects = kcalloc(numcmds + numobjs + 1,
					       sizeof(*submit->kgsl_objects), GFP_KERNEL);
		if (!submit->kgsl_objects) {
			ret = -ENOMEM;
			goto out;
		}
	}
	for (i = 0; i < numcmds + numobjs; i++) {
		struct kgsl_command_object obj;
		bool ib = i < numcmds;

		if (copy_from_user(&obj, ib ? &ibs[i] : &objs[i - numcmds], sizeof(obj))) {
			ret = -EFAULT;
			goto out;
		}
		ret = add_object(submit, &obj, i, ib);
		if (ret)
			goto out;
	}
	for (i = 0; i < numsyncs; i++) {
		struct kgsl_command_syncpoint sync;

		if (copy_from_user(&sync, &syncs[i], sizeof(sync))) {
			ret = -EFAULT;
			goto out;
		}
		ret = add_sync(submit, &sync);
		if (ret)
			goto out;
	}

	/*
	 * A standalone wait orders later jobs but has no KGSL timestamp.
	 * Keep this distinct from a marker, including at timestamp wrap.
	 */
	submit->kgsl_sync_only = !numcmds && numsyncs;
	mutex_lock(&q->lock);
	if (submit->kgsl_sync_only) {
		cmd->timestamp = 0;
	} else if (q->kgsl_flags & KGSL_CONTEXT_USER_GENERATED_TS) {
		if (!fence_after(cmd->timestamp, q->timestamp)) {
			mutex_unlock(&q->lock);
			ret = -ERANGE;
			goto out;
		}
	} else {
		cmd->timestamp = q->timestamp + 1;
	}

	drm_sched_job_arm(&submit->base);
	submit->user_fence = dma_fence_get(&submit->base.s_fence->finished);
	submit->timestamp = cmd->timestamp;
	if (!submit->kgsl_sync_only)
		WRITE_ONCE(q->timestamp, cmd->timestamp);
	msm_gem_submit_get(submit);
	drm_sched_entity_push_job(&submit->base);
	mutex_unlock(&q->lock);
	ret = 0;
out:
	msm_gem_submit_put(submit);
	return ret;
}

static int read_timestamp(struct msm_context *ctx, struct kgsl_cmdstream_readtimestamp_ctxtid *r)
{
	struct msm_gpu_submitqueue *q = msm_submitqueue_get(ctx, r->context_id);
	struct kgsl_devmemstore *store;
	int ret = 0;

	if (!q)
		return -EINVAL;
	store = &ctx->kgsl->store[q->id];
	switch (r->type) {
	case KGSL_TIMESTAMP_CONSUMED:
		r->timestamp = READ_ONCE(store->soptimestamp);
		break;
	case KGSL_TIMESTAMP_RETIRED:
		r->timestamp = READ_ONCE(store->eoptimestamp);
		break;
	case KGSL_TIMESTAMP_QUEUED:
		r->timestamp = READ_ONCE(q->timestamp);
		break;
	default:
		ret = -EINVAL;
	}
	msm_submitqueue_put(q);
	return ret;
}

static int wait_timestamp(struct msm_context *ctx, struct kgsl_device_waittimestamp_ctxtid *w)
{
	struct msm_gpu_submitqueue *q = msm_submitqueue_get(ctx, w->context_id);
	long ret;

	if (!q)
		return -EINVAL;
	if (!valid_event_timestamp(q, w->timestamp)) {
		msm_submitqueue_put(q);
		return -EINVAL;
	}
	ret = wait_event_interruptible_timeout(q->waitqueue,
			READ_ONCE(q->kgsl_detached) || READ_ONCE(q->kgsl_lost) ||
			!fence_before(READ_ONCE(q->timestamp_retired), w->timestamp),
			w->timeout ? msecs_to_jiffies(w->timeout) : MAX_SCHEDULE_TIMEOUT);
	if (READ_ONCE(q->kgsl_detached))
		ret = -ENOENT;
	else if (READ_ONCE(q->kgsl_lost))
		ret = -EIO;
	msm_submitqueue_put(q);
	return ret > 0 ? 0 : ret ?: -ETIMEDOUT;
}

static long a540_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct drm_file *client = file->private_data;
	struct msm_context *ctx = client->driver_priv;
	struct drm_device *dev = client->minor->dev;
	struct msm_drm_private *priv = dev->dev_private;
	void __user *ptr = (void __user *)arg;
	struct a540_object *obj;
	union {
		s32 tid;
		struct kgsl_device_getproperty prop;
		struct kgsl_drawctxt_create create;
		struct kgsl_drawctxt_destroy destroy;
		struct kgsl_gpuobj_alloc alloc;
		struct kgsl_gpuobj_free free;
		struct kgsl_gpuobj_import import;
		struct kgsl_gpuobj_info info;
		struct kgsl_gpumem_alloc_id legacy;
		struct kgsl_gpumem_free_id legacy_free;
		struct kgsl_timestamp_event event;
		struct kgsl_gpu_command command;
		struct kgsl_device_waittimestamp_ctxtid wait;
		struct kgsl_cmdstream_readtimestamp_ctxtid read;
		struct kgsl_perfcounter_get get;
		struct kgsl_perfcounter_put put;
	} u = {};
	u32 new_id = 0;
	u64 addr;
	int ret;

	if (!client_allowed(ctx->kgsl) || (!ctx->kgsl->raw && !nonraw_ioctl(ctx, cmd)))
		return -EPERM;
	if (drm_dev_is_unplugged(dev))
		return -ENODEV;
	if (_IOC_TYPE(cmd) != KGSL_IOC_TYPE || _IOC_SIZE(cmd) > sizeof(u))
		return -ENOTTY;
	if (copy_from_user(&u, ptr, _IOC_SIZE(cmd)))
		return -EFAULT;

	/* Use the complete command word. Meta and newer KGSL reuse numbers. */
	switch (cmd) {
	case A540_ALLOW_TID_MAXIMUM_PRIORITY:
		return set_max_priority_tid(ctx->kgsl->gpu, u.tid);
	case IOCTL_KGSL_DEVICE_GETPROPERTY:
		return get_property(priv->gpu, ctx, &u.prop);
	case IOCTL_KGSL_PERFCOUNTER_GET:
		/*
		 * Vulkan timestamp queries use the same fixed counter as
		 * a5xx_get_timestamp(). No selector or power change is needed.
		 * Account for the lease on this file only after copyout.
		 */
		if (u.get.groupid != KGSL_PERFCOUNTER_GROUP_ALWAYSON)
			return -EPERM;
		if (u.get.countable)
			return -EINVAL;
		u.get.offset = REG_A5XX_RBBM_ALWAYSON_COUNTER_LO;
		u.get.offset_hi = REG_A5XX_RBBM_ALWAYSON_COUNTER_HI;
		if (copy_to_user(ptr, &u.get, sizeof(u.get)))
			return -EFAULT;
		return atomic_add_unless(&ctx->kgsl->alwayson_users, 1, INT_MAX) ? 0 : -EOVERFLOW;
	case IOCTL_KGSL_PERFCOUNTER_PUT:
		if (u.put.groupid != KGSL_PERFCOUNTER_GROUP_ALWAYSON)
			return -EPERM;
		if (u.put.countable)
			return -EINVAL;
		return atomic_dec_if_positive(&ctx->kgsl->alwayson_users) < 0 ? -EINVAL : 0;
	case IOCTL_KGSL_DRAWCTXT_CREATE:
		ret = create_context(dev, ctx, &u.create);
		break;
	case IOCTL_KGSL_DRAWCTXT_DESTROY:
		return msm_submitqueue_remove(ctx, u.destroy.drawctxt_id);
	case IOCTL_KGSL_GPUOBJ_ALLOC:
		ret = alloc_object(dev, ctx, &u.alloc, &addr);
		new_id = u.alloc.id;
		break;
	case IOCTL_KGSL_GPUMEM_ALLOC_ID: {
		struct kgsl_gpuobj_alloc a = { .flags = u.legacy.flags, .size = u.legacy.size };

		ret = alloc_object(dev, ctx, &a, &addr);
		if (ret)
			return ret;
		new_id = a.id;
		u.legacy.id = a.id;
		u.legacy.flags = a.flags;
		u.legacy.size = a.size;
		u.legacy.mmapsize = a.mmapsize;
		u.legacy.gpuaddr = addr;
		break;
	}
	case IOCTL_KGSL_GPUMEM_FREE_ID:
		return object_free(ctx, u.legacy_free.id);
	case IOCTL_KGSL_GPUOBJ_IMPORT:
		ret = import_object(dev, ctx, &u.import);
		new_id = u.import.id;
		break;
	case IOCTL_KGSL_GPUOBJ_INFO:
		obj = object_get(ctx, u.info.id, 0);
		if (!obj)
			return -EINVAL;
		u.info.gpuaddr = obj->addr;
		u.info.flags = obj->flags;
		u.info.size = obj->bo->size;
		u.info.va_len = obj->bo->size;
		u.info.va_addr = 0;
		object_put(obj);
		ret = 0;
		break;
	case IOCTL_KGSL_GPUOBJ_FREE:
		if (u.free.flags)
			return -EOPNOTSUPP;
		return object_free(ctx, u.free.id);
	case IOCTL_KGSL_GPU_COMMAND:
		ret = submit_command(client, &u.command);
		break;
	case IOCTL_KGSL_TIMESTAMP_EVENT:
		return export_fence(ctx, &u.event);
	case IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID:
		return wait_timestamp(ctx, &u.wait);
	case IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID:
		ret = read_timestamp(ctx, &u.read);
		break;
	default:
		return -ENOTTY;
	}
	if (ret)
		return ret;
	if (copy_to_user(ptr, &u, _IOC_SIZE(cmd))) {
		if (new_id)
			object_free(ctx, new_id);
		if (cmd == IOCTL_KGSL_DRAWCTXT_CREATE)
			msm_submitqueue_remove(ctx, u.create.drawctxt_id);
		return -EFAULT;
	}
	return 0;
}

static const struct file_operations a540_fops = {
	.owner = THIS_MODULE,
	.open = kgsl_open,
	.release = drm_release,
	.unlocked_ioctl = a540_ioctl,
	.mmap = kgsl_map,
	.llseek = noop_llseek,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

struct a540_devices {
	struct miscdevice kgsl;
	struct miscdevice ion;
	struct class_compat *compat;
	struct devfreq *df;
	struct dev_pm_qos_request min_freq;
	struct dev_pm_qos_request max_freq;
};

#ifdef CONFIG_PM_DEVFREQ
static struct a540_devices *kgsl_devices(struct device *dev)
{
	struct miscdevice *misc = dev_get_drvdata(dev);

	return container_of(misc, struct a540_devices, kgsl);
}

static ssize_t available_frequencies_show(struct device *dev,
					  struct device_attribute *attr, char *buf)
{
	struct devfreq *df = kgsl_devices(dev)->df;
	unsigned int i;
	int len = 0;

	guard(mutex)(&df->lock);
	for (i = 0; i < df->max_state; i++)
		len += sysfs_emit_at(buf, len, "%s%lu", i ? " " : "", df->freq_table[i]);
	return len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(available_frequencies);

static ssize_t cur_freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct devfreq *df = kgsl_devices(dev)->df;
	unsigned long freq;
	int ret;

	guard(mutex)(&df->lock);
	ret = df->profile->get_cur_freq(df->dev.parent, &freq);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%lu\n", freq);
}
static DEVICE_ATTR_RO(cur_freq);

/*
 * KGSL clients round-trip whole MHz. The A540 PLL can report e.g.
 * 515000097 Hz for 515 MHz. Voting for 515000 kHz as an upper bound
 * would select 414 MHz. Only translate a nominal MHz value within the
 * same kHz as an enabled OPP. Keep native devfreq and cooling votes
 * independent of the legacy controls.
 */
static int kgsl_freq_vote(struct devfreq *df, unsigned long hz, bool maximum)
{
	struct dev_pm_opp *opp;
	unsigned long rate = hz;

	if (!hz)
		return maximum ? PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE :
				 PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE;

	opp = dev_pm_opp_find_freq_ceil(df->dev.parent, &rate);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	dev_pm_opp_put(opp);
	if (rate != hz && (hz % HZ_PER_MHZ || rate - hz >= HZ_PER_KHZ))
		return -EINVAL;

	return maximum ? DIV_ROUND_UP(rate, HZ_PER_KHZ) : rate / HZ_PER_KHZ;
}

static ssize_t limit_show(struct device *dev, bool maximum, char *buf)
{
	struct devfreq *df = kgsl_devices(dev)->df;
	unsigned long min, max;

	guard(mutex)(&df->lock);
	devfreq_get_freq_range(df, &min, &max);
	return sysfs_emit(buf, "%lu\n", maximum ? max : min);
}

static ssize_t limit_store(struct device *dev, bool maximum, const char *buf, size_t count)
{
	struct a540_devices *d = kgsl_devices(dev);
	unsigned long hz;
	int ret;

	ret = kstrtoul(buf, 10, &hz);
	if (ret)
		return ret;
	ret = kgsl_freq_vote(d->df, hz, maximum);
	if (ret < 0)
		return ret;

	/* PM QoS can synchronously re-enter devfreq and take df->lock. */
	ret = dev_pm_qos_update_request(maximum ? &d->max_freq : &d->min_freq, ret);
	if (ret < 0)
		return ret;
	return count;
}

static ssize_t min_freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return limit_show(dev, false, buf);
}

static ssize_t min_freq_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return limit_store(dev, false, buf, count);
}
static DEVICE_ATTR_RW(min_freq);

static ssize_t max_freq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return limit_show(dev, true, buf);
}

static ssize_t max_freq_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return limit_store(dev, true, buf, count);
}
static DEVICE_ATTR_RW(max_freq);

static struct attribute *kgsl_freq_attrs[] = {
	&dev_attr_available_frequencies.attr,
	&dev_attr_cur_freq.attr,
	&dev_attr_min_freq.attr,
	&dev_attr_max_freq.attr,
	NULL
};

static const struct attribute_group kgsl_freq_group = {
	.name = "devfreq",
	.attrs = kgsl_freq_attrs,
};

static int kgsl_freq_register(struct a540_devices *d, struct devfreq *df)
{
	struct device *dev = d->kgsl.this_device;
	int ret;

	if (!df)
		return 0;

	d->df = df;
	d->compat = class_compat_register("kgsl");
	if (!d->compat)
		return -ENOMEM;

	ret = dev_pm_qos_add_request(df->dev.parent, &d->min_freq, DEV_PM_QOS_MIN_FREQUENCY,
				     PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE);
	if (ret < 0)
		goto err_class;
	ret = dev_pm_qos_add_request(df->dev.parent, &d->max_freq, DEV_PM_QOS_MAX_FREQUENCY,
				     PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE);
	if (ret < 0)
		goto err_min;
	ret = sysfs_create_group(&dev->kobj, &kgsl_freq_group);
	if (ret)
		goto err_max;
	ret = class_compat_create_link(d->compat, dev);
	if (!ret)
		return 0;

	sysfs_remove_group(&dev->kobj, &kgsl_freq_group);
err_max:
	dev_pm_qos_remove_request(&d->max_freq);
err_min:
	dev_pm_qos_remove_request(&d->min_freq);
err_class:
	class_compat_unregister(d->compat);
	d->compat = NULL;
	return ret;
}

static void kgsl_freq_unregister(struct a540_devices *d)
{
	struct device *dev = d->kgsl.this_device;

	if (!d->compat)
		return;
	class_compat_remove_link(d->compat, dev);
	sysfs_remove_group(&dev->kobj, &kgsl_freq_group);
	dev_pm_qos_remove_request(&d->min_freq);
	dev_pm_qos_remove_request(&d->max_freq);
	class_compat_unregister(d->compat);
}
#else
static int kgsl_freq_register(struct a540_devices *d, struct devfreq *df)
{
	return 0;
}

static void kgsl_freq_unregister(struct a540_devices *d) {}
#endif

int a540_kgsl_register(struct msm_drm_private *priv)
{
	struct a540_devices *devices;
	struct msm_gpu *gpu;
	int ret;

	if (!priv->gpu_pdev || !priv->dev->render)
		return 0;
	gpu = dev_to_gpu(&priv->gpu_pdev->dev);
	if (!gpu || !adreno_is_a540(to_adreno_gpu(gpu)))
		return 0;

	devices = devm_kzalloc(priv->dev->dev, sizeof(*devices), GFP_KERNEL);
	if (!devices)
		return -ENOMEM;
	devices->ion.minor = MISC_DYNAMIC_MINOR;
	devices->ion.name = "ion";
	devices->ion.parent = priv->dev->render->kdev;
	devices->ion.fops = &a540_ion_fops;
	ret = misc_register(&devices->ion);
	if (ret)
		return ret;
	devices->kgsl.minor = MISC_DYNAMIC_MINOR;
	devices->kgsl.name = "kgsl-3d0";
	devices->kgsl.parent = priv->dev->render->kdev;
	devices->kgsl.fops = &a540_fops;
	ret = misc_register(&devices->kgsl);
	if (ret) {
		misc_deregister(&devices->ion);
		return ret;
	}
	ret = kgsl_freq_register(devices, gpu->devfreq.devfreq);
	if (ret)
		dev_warn(devices->kgsl.this_device, "KGSL devfreq unavailable: %d\n", ret);
	priv->kgsl = devices;
	return 0;
}

void a540_kgsl_unregister(struct msm_drm_private *priv)
{
	if (priv->kgsl) {
		kgsl_freq_unregister(priv->kgsl);
		misc_deregister(&priv->kgsl->kgsl);
		misc_deregister(&priv->kgsl->ion);
		priv->kgsl = NULL;
	}
}
