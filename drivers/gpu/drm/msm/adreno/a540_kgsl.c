// SPDX-License-Identifier: GPL-2.0-only
/* A540 KGSL 3.14 ABI, backed by the MSM render device. */
#ifdef CONFIG_PM_DEVFREQ
#include <linux/devfreq-governor.h>
#endif
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/file.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/dma-buf.h>
#include <linux/miscdevice.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/thermal.h>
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

/* One accounting object per original thread group, shared by all opens. */
struct kgsl_process {
	struct kobject kobj;
	struct list_head node;
	struct pid *pid;
	struct mm_struct *mm;
	atomic64_t next_size;
	u32 take_ms;
	/* Includes IBs still waiting on scheduler dependencies. */
	unsigned int outstanding;
	unsigned int opens;
	atomic64_t bytes;
	bool visible;
};

static DEFINE_MUTEX(kgsl_process_lock);
static LIST_HEAD(kgsl_processes);
static struct kobject *kgsl_proc_root;

static ssize_t kernel_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	struct kgsl_process *p = container_of(kobj, struct kgsl_process, kobj);

	return sysfs_emit(buf, "%llu\n", (u64)atomic64_read(&p->bytes));
}
static struct kobj_attribute kernel_attr = __ATTR_RO(kernel);

static void kgsl_process_release(struct kobject *kobj)
{
	struct kgsl_process *p = container_of(kobj, struct kgsl_process, kobj);

	mmdrop(p->mm);
	put_pid(p->pid);
	kfree(p);
}

static const struct kobj_type kgsl_process_type = {
	.sysfs_ops = &kobj_sysfs_ops,
	.release = kgsl_process_release,
};

static struct kgsl_process *kgsl_process_open(struct pid *pid)
{
	struct kgsl_process *p, *old;
	int ret;

	mutex_lock(&kgsl_process_lock);
	if (!kgsl_proc_root) {
		p = ERR_PTR(-ENODEV);
		goto out;
	}
	list_for_each_entry(p, &kgsl_processes, node) {
		if (p->visible && p->pid == pid && p->mm == current->mm) {
			p->opens++;
			goto out;
		}
	}
	/* A passed fd can outlive its owner and the numeric PID can be reused. */
	list_for_each_entry(old, &kgsl_processes, node) {
		if (old->visible && pid_nr(old->pid) == pid_nr(pid)) {
			kobject_del(&old->kobj);
			old->visible = false;
		}
	}
	p = kzalloc_obj(*p);
	if (!p) {
		p = ERR_PTR(-ENOMEM);
		goto out;
	}
	p->pid = get_pid(pid);
	p->mm = current->mm;
	mmgrab(p->mm);
	p->opens = 1;
	atomic64_set(&p->bytes, 0);
	kobject_init(&p->kobj, &kgsl_process_type);
	ret = kobject_add(&p->kobj, kgsl_proc_root, "%d", pid_nr(pid));
	if (ret)
		goto err_put;
	ret = sysfs_create_file(&p->kobj, &kernel_attr.attr);
	if (ret) {
		kobject_del(&p->kobj);
		goto err_put;
	}
	p->visible = true;
	list_add(&p->node, &kgsl_processes);
	goto out;
err_put:
	kobject_put(&p->kobj);
	p = ERR_PTR(ret);
out:
	mutex_unlock(&kgsl_process_lock);
	return p;
}

static void kgsl_process_close(struct kgsl_process *p)
{
	mutex_lock(&kgsl_process_lock);
	if (!--p->opens) {
		list_del(&p->node);
		if (p->visible)
			kobject_del(&p->kobj);
		kobject_put(&p->kobj);
	}
	mutex_unlock(&kgsl_process_lock);
}

struct a540_kgsl {
	struct a5xx_gpu *gpu;
	struct kgsl_process *process;
	struct pid *owner;
	struct mm_struct *mm;
	bool raw;
	struct drm_gem_object *store_bo;
	struct kgsl_devmemstore *store;
	u64 store_iova;
	atomic_t alwayson_users;
	struct xarray objects;
	struct mutex free_lock;
	struct list_head pending;
	struct work_struct free_work;
};

struct a540_object {
	struct kref ref;
	struct drm_gem_object *bo;
	struct drm_gpuvm *vm;
	struct kgsl_process *process;
	u64 addr, flags;
	bool pending_free;
};

static void object_release(struct kref *ref)
{
	struct a540_object *obj = container_of(ref, struct a540_object, ref);

	if (obj->process) {
		atomic64_sub(obj->bo->size, &obj->process->bytes);
		kobject_put(&obj->process->kobj);
	}
	msm_gem_kgsl_unpin_iova(obj->bo, obj->vm);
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

struct a540_release {
	struct list_head node;
	struct dma_fence_cb cb;
	struct dma_fence *fence;
	struct a540_kgsl *kgsl;
	s64 epoch;
	u32 id;
	bool ready;
};

static int object_free(struct msm_context *ctx, u32 id)
{
	struct a540_kgsl *kgsl = ctx->kgsl;
	struct a540_object *obj;

	guard(mutex)(&kgsl->free_lock);
	obj = xa_load(&kgsl->objects, id);
	if (!obj)
		return -EINVAL;
	if (obj->pending_free)
		return -EBUSY;
	object_put(xa_erase(&kgsl->objects, id));
	return 0;
}

static void release_ready(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct a540_release *r = container_of(cb, struct a540_release, cb);

	WRITE_ONCE(r->ready, true);
	schedule_work(&r->kgsl->free_work);
}

/* Never infer completion from cancellation or synthetic recovery progress. */
static int release_status(struct a540_release *r)
{
	int status = dma_fence_get_status(r->fence);

	if (atomic64_read(&r->kgsl->gpu->base.base.kgsl_epoch) != r->epoch)
		return -EIO;
	return status;
}

/* Removal takes the fence lock, joining a callback already in progress. */
static void release_pending(struct a540_kgsl *kgsl, bool drain)
{
	struct a540_release *r, *tmp;

	guard(mutex)(&kgsl->free_lock);
	list_for_each_entry_safe(r, tmp, &kgsl->pending, node) {
		if (!drain && !READ_ONCE(r->ready))
			continue;
		dma_fence_remove_callback(r->fence, &r->cb);
		list_del(&r->node);
		/* Leave canceled and failed IDs pinned for ordinary final close. */
		if (!drain && release_status(r) > 0)
			object_put(xa_erase(&kgsl->objects, r->id));
		dma_fence_put(r->fence);
		kfree(r);
	}
}

static void release_work(struct work_struct *work)
{
	struct a540_kgsl *kgsl = container_of(work, struct a540_kgsl, free_work);

	release_pending(kgsl, false);
}

void a540_kgsl_drain(struct msm_context *ctx)
{
	if (!ctx->kgsl)
		return;
	release_pending(ctx->kgsl, true);
	cancel_work_sync(&ctx->kgsl->free_work);
}

void a540_kgsl_put_objects(struct msm_gem_submit *submit)
{
	struct a540_object **refs = submit->kgsl_objects;

	if (!refs)
		return;
	while (*refs)
		object_put(*refs++);
	kvfree(submit->kgsl_objects);
	guard(mutex)(&submit->gpu->active_lock);
	submit->queue->ctx->kgsl->process->outstanding--;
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
	kgsl_process_close(kgsl->process);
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

	if (READ_ONCE(q->kgsl_lost))
		return;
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

	if (ctx->a540_ttbr0)
		to_msm_vm(ctx->vm)->mmu->kgsl_private = true;

	kgsl->store = msm_gem_kernel_new(dev, STORE_SIZE, MSM_BO_WC, ctx->vm,
					 &kgsl->store_bo, &kgsl->store_iova);
	if (IS_ERR(kgsl->store)) {
		ret = PTR_ERR(kgsl->store);
		kfree(kgsl);
		goto err;
	}
	kgsl->process = kgsl_process_open(task_tgid(current));
	if (IS_ERR(kgsl->process)) {
		ret = PTR_ERR(kgsl->process);
		msm_gem_kernel_put(kgsl->store_bo, ctx->vm);
		kfree(kgsl);
		goto err;
	}
	mutex_init(&kgsl->free_lock);
	INIT_LIST_HEAD(&kgsl->pending);
	INIT_WORK(&kgsl->free_work, release_work);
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

/* The control fd and the allocating fd share the process, never a TTBR0. */
struct upload_trim {
	u32 age_ms, take_ms;
	u64 freed;
};

#define LAZY_NEXT _IOW(KGSL_IOC_TYPE, 0x58, u64)
#define LAZY_TRIM _IOWR(KGSL_IOC_TYPE, 0x59, struct upload_trim)
#define RUN_PAGES 256
#define RUN_SIZE (RUN_PAGES * PAGE_SIZE)

struct upload_page {
	void *cpu;
	dma_addr_t dma;
};

struct upload_run {
	struct upload_page *pages;
	void *cpu;
	dma_addr_t dma;
	struct sg_table sg;
	size_t size;
	unsigned long touched, zapped;
};

struct a540_upload {
	struct mutex lock;
	atomic_t maps;
	struct device *dev;
	s64 epoch;
	struct upload_run zero;
	struct sg_table scratch;
	unsigned int count;
	bool broken;
	struct upload_run runs[];
};

static void run_free_pages(struct device *dev, struct upload_page *pages,
			   unsigned int count)
{
	while (count--) {
		struct upload_page *p = &pages[count];

		dma_free_wc(dev, PAGE_SIZE, p->cpu, p->dma);
	}
	kvfree(pages);
}

static void run_free(struct device *dev, struct upload_run *run)
{
	if (!run->size)
		return;
	sg_free_table(&run->sg);
	if (run->pages)
		run_free_pages(dev, run->pages, run->size >> PAGE_SHIFT);
	else
		dma_free_wc(dev, run->size, run->cpu, run->dma);
	msm_gem_kgsl_charge(-(s64)run->size);
	memset(run, 0, sizeof(*run));
}

/* Fragmentation must not force a cached linear alias. Keep every WC
 * allocation's original cookie until the private GPU mapping is gone.
 */
static int run_alloc_pages(struct device *dev, struct upload_run *run, size_t size)
{
	unsigned int n = size >> PAGE_SHIFT, i;
	struct upload_page *pages;
	struct scatterlist *sg;
	int ret;

	pages = kvcalloc(n, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;
	ret = sg_alloc_table(&run->sg, n, GFP_KERNEL);
	if (ret) {
		kvfree(pages);
		return ret;
	}
	for_each_sgtable_sg(&run->sg, sg, i) {
		struct upload_page *p = &pages[i];
		struct sg_table one;

		p->cpu = dma_alloc_wc(dev, PAGE_SIZE, &p->dma, GFP_KERNEL);
		if (!p->cpu) {
			ret = -ENOMEM;
			goto fail;
		}
		ret = dma_get_sgtable_attrs(dev, &one, p->cpu, p->dma,
					   PAGE_SIZE, DMA_ATTR_WRITE_COMBINE);
		if (ret) {
			dma_free_wc(dev, PAGE_SIZE, p->cpu, p->dma);
			goto fail;
		}
		sg_set_page(sg, sg_page(one.sgl), PAGE_SIZE, 0);
		sg_free_table(&one);
	}
	run->pages = pages;
	return 0;
fail:
	sg_free_table(&run->sg);
	run_free_pages(dev, pages, i);
	return ret;
}

static int run_alloc(struct device *dev, struct upload_run *run, size_t size)
{
	gfp_t gfp = GFP_KERNEL;
	int ret;

	if (size > PAGE_SIZE)
		gfp |= __GFP_NORETRY | __GFP_NOWARN;
	run->cpu = dma_alloc_wc(dev, size, &run->dma, gfp);
	if (run->cpu) {
		ret = dma_get_sgtable_attrs(dev, &run->sg, run->cpu, run->dma,
					   size, DMA_ATTR_WRITE_COMBINE);
		if (ret) {
			dma_free_wc(dev, size, run->cpu, run->dma);
			run->cpu = NULL;
			return ret;
		}
	} else {
		if (size == PAGE_SIZE)
			return -ENOMEM;
		ret = run_alloc_pages(dev, run, size);
		if (ret)
			return ret;
	}
	run->size = size;
	msm_gem_kgsl_charge(size);
	return 0;
}

/* GEM owns the backing, including when a short unmap transfers its pin. */
static void upload_destroy(struct msm_gem_object *bo)
{
	struct a540_upload *u = bo->upload;
	unsigned int i;

	for (i = 0; i < u->count; i++)
		run_free(u->dev, &u->runs[i]);
	sg_free_table(&u->scratch);
	run_free(u->dev, &u->zero);
	kvfree(u);
}

static int upload_prepare(struct drm_gem_object *bo)
{
	struct msm_drm_private *priv = bo->dev->dev_private;
	struct msm_gem_object *msm = to_msm_bo(bo);
	unsigned int i, count = DIV_ROUND_UP(bo->size, RUN_SIZE);
	struct a540_upload *u;
	struct scatterlist *sg;
	int ret;

	u = kvzalloc(struct_size(u, runs, count), GFP_KERNEL);
	if (!u)
		return -ENOMEM;
	mutex_init(&u->lock);
	u->epoch = atomic64_read(&priv->gpu->kgsl_epoch);
	u->count = count;
	u->dev = bo->dev->dev;
	ret = run_alloc(u->dev, &u->zero, PAGE_SIZE);
	if (ret)
		goto fail;
	ret = sg_alloc_table(&u->scratch, bo->size >> PAGE_SHIFT, GFP_KERNEL);
	if (ret) {
		run_free(u->dev, &u->zero);
		goto fail;
	}
	for_each_sgtable_sg(&u->scratch, sg, i)
		sg_set_page(sg, sg_page(u->zero.sg.sgl), PAGE_SIZE, 0);
	msm->upload = u;
	msm->upload_sgt = &u->scratch;
	msm->upload_destroy = upload_destroy;
	return 0;
fail:
	kvfree(u);
	return ret;
}

/* A failed replacement may leave either translation live. Keep both until
 * the normal full unmap or the private page table's final destruction.
 */
static int upload_replace(struct a540_object *obj, unsigned int index,
			  struct sg_table *sg, size_t size)
{
	struct msm_gem_vm *vm = to_msm_vm(obj->vm);
	struct msm_mmu *mmu = vm->mmu;
	struct a540_upload *u = to_msm_bo(obj->bo)->upload;
	u64 addr = obj->addr + index * RUN_SIZE;
	struct sg_table *old = sg == &u->scratch ? &u->runs[index].sg : &u->scratch;
	int prot = msm_gem_prot(obj->bo);
	int ret;

	guard(mutex)(&vm->mmu_lock);
	ret = mmu->funcs->unmap(mmu, addr, size);
	if (!ret) {
		ret = mmu->funcs->map(mmu, addr, sg, 0, size, prot);
		if (!ret)
			return 0;
		/* The private MMU reports incomplete rollback as EUCLEAN. */
		if (ret != -EUCLEAN && !mmu->funcs->map(mmu, addr, old, 0, size, prot))
			return ret;
	}
	u->broken = true;
	WRITE_ONCE(vm->unusable, true);
	return -EIO;
}

static bool upload_single(struct vm_area_struct *vma, struct a540_object *obj)
{
	struct a540_upload *u = to_msm_bo(obj->bo)->upload;

	return atomic_read(&u->maps) == 1 && !vma->vm_pgoff &&
		vma->vm_end - vma->vm_start == obj->bo->size;
}

/* Lazy BOs are private TTBR0 allocations without a share handle. Every IB
 * owner increments outstanding under active_lock before looking up objects,
 * including indirect references and blocked jobs. Other address spaces can
 * keep rendering. Never wait for dispatch while holding a fault lock.
 */
static bool upload_idle(struct msm_gpu *gpu, struct a540_object *obj)
{
	struct a540_upload *u = to_msm_bo(obj->bo)->upload;

	if (!mutex_trylock(&gpu->active_lock))
		return false;
	/* Neither an idle FIFO nor synthetic recovery proves consumption. */
	if (obj->process->outstanding ||
	    (u->epoch & 1) || u->epoch != atomic64_read(&gpu->kgsl_epoch)) {
		mutex_unlock(&gpu->active_lock);
		return false;
	}
	return true;
}

static int upload_populate(struct vm_area_struct *vma, struct a540_object *obj,
			   unsigned int index)
{
	struct msm_drm_private *priv = obj->bo->dev->dev_private;
	struct a540_upload *u = to_msm_bo(obj->bo)->upload;
	struct upload_run *dst = &u->runs[index];
	size_t size = min_t(size_t, RUN_SIZE, obj->bo->size - index * RUN_SIZE);
	unsigned long age = READ_ONCE(obj->process->take_ms);
	unsigned int k, pages = obj->bo->size >> PAGE_SHIFT;
	int ret;

	age = age ? msecs_to_jiffies(age) : HZ;
	if (obj->bo->size >= SZ_128M && upload_single(vma, obj) &&
	    upload_idle(priv->gpu, obj)) {
		for (k = 1; k < 8; k++) {
			unsigned int t = ((index * RUN_PAGES + pages -
					   pages / 8 * k) % pages) / RUN_PAGES;
			struct upload_run *src = &u->runs[t];

			if (!src->touched || src->size != size ||
			    !time_after(jiffies, src->touched + age))
				continue;
			ret = upload_replace(obj, t, &u->scratch, size);
			if (ret) {
				mutex_unlock(&priv->gpu->active_lock);
				return ret;
			}
			zap_special_vma_range(vma, vma->vm_start + t * RUN_SIZE, size);
			*dst = *src;
			memset(src, 0, sizeof(*src));
			break;
		}
		mutex_unlock(&priv->gpu->active_lock);
	}
	if (!dst->size) {
		ret = run_alloc(u->dev, dst, size);
		if (ret)
			return ret;
	}
	ret = upload_replace(obj, index, &dst->sg, size);
	if (ret && !u->broken)
		run_free(u->dev, dst);
	return ret;
}

static vm_fault_t upload_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct a540_object *obj = vma->vm_private_data;
	struct a540_upload *u = to_msm_bo(obj->bo)->upload;
	unsigned int index = vmf->pgoff / RUN_PAGES;
	struct sg_page_iter iter;
	struct upload_run *run;
	int ret;

	if (vmf->pgoff >= obj->bo->size >> PAGE_SHIFT)
		return VM_FAULT_SIGBUS;
	guard(mutex)(&u->lock);
	if (u->broken)
		return VM_FAULT_SIGBUS;
	run = &u->runs[index];
	if (!run->size) {
		ret = upload_populate(vma, obj, index);
		if (ret)
			return ret == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
	}
	run->touched = jiffies | 1;
	run->zapped = 0;
	for_each_sgtable_page(&run->sg, &iter, vmf->pgoff % RUN_PAGES)
		return vmf_insert_pfn(vma, vmf->address, page_to_pfn(sg_page_iter_page(&iter)));
	return VM_FAULT_SIGBUS;
}

static void upload_open(struct vm_area_struct *vma)
{
	struct a540_object *obj = vma->vm_private_data;

	kref_get(&obj->ref);
	atomic_inc(&to_msm_bo(obj->bo)->upload->maps);
}

static void upload_close(struct vm_area_struct *vma)
{
	struct a540_object *obj = vma->vm_private_data;

	atomic_dec(&to_msm_bo(obj->bo)->upload->maps);
	object_put(obj);
}

static const struct vm_operations_struct upload_ops = {
	.open = upload_open,
	.close = upload_close,
	.fault = upload_fault,
};

static int upload_map(struct vm_area_struct *vma, struct a540_object *obj)
{
	if (!(vma->vm_flags & VM_SHARED) || vma->vm_end - vma->vm_start > obj->bo->size)
		return -EINVAL;
	vma->vm_pgoff = 0;
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	vma->vm_private_data = obj;
	vma->vm_ops = &upload_ops;
	upload_open(vma);
	return 0;
}

static int upload_trim(struct kgsl_process *p, struct upload_trim *arg)
{
	struct mm_struct *mm = current->mm;
	VMA_ITERATOR(vmi, mm, 0);
	struct vm_area_struct *vma;
	unsigned long age = msecs_to_jiffies(clamp_t(u32, arg->age_ms, 500, 60000));

	if (arg->take_ms > 60000)
		return -EINVAL;
	WRITE_ONCE(p->take_ms, arg->take_ms);
	arg->freed = 0;
	mmap_read_lock(mm);
	for_each_vma(vmi, vma) {
		struct a540_object *obj = vma->vm_private_data;
		struct msm_drm_private *priv;
		struct a540_upload *u;
		unsigned int i;

		if (vma->vm_ops != &upload_ops || obj->process != p ||
		    obj->bo->size < SZ_128M || !upload_single(vma, obj))
			continue;
		priv = obj->bo->dev->dev_private;
		u = to_msm_bo(obj->bo)->upload;
		guard(mutex)(&u->lock);
		for (i = 0; !u->broken && i < u->count; i++) {
			struct upload_run *run = &u->runs[i];

			if (!run->touched || !time_after(jiffies, run->touched + age))
				continue;
			if (!run->zapped) {
				zap_special_vma_range(vma, vma->vm_start + i * RUN_SIZE,
						      run->size);
				run->zapped = jiffies | 1;
			} else if (time_after(jiffies, run->zapped + age) &&
				   upload_idle(priv->gpu, obj)) {
				if (!upload_replace(obj, i, &u->scratch, run->size)) {
					arg->freed += run->size;
					run_free(u->dev, run);
				}
				mutex_unlock(&priv->gpu->active_lock);
			}
		}
	}
	mmap_read_unlock(mm);
	return 0;
}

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
	case LAZY_NEXT:
	case LAZY_TRIM:
	case IOCTL_KGSL_GPU_COMMAND:
	case IOCTL_KGSL_TIMESTAMP_EVENT:
	case IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID:
	case IOCTL_KGSL_CMDSTREAM_FREEMEMONTIMESTAMP_CTXTID:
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
	else if (to_msm_bo(obj->bo)->upload)
		ret = upload_map(vma, obj);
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
	unsigned long flags;
	s64 resets;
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
		spin_lock_irqsave(&q->fence_lock, flags);
		resets = atomic64_read(&gpu->kgsl_resets);
		faults = READ_ONCE(q->faults);
		spin_unlock_irqrestore(&q->fence_lock, flags);
		if (faults != q->kgsl_faults)
			data.val = KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT;
		else if (resets != q->kgsl_seen_resets)
			data.val = KGSL_CTX_STAT_INNOCENT_CONTEXT_RESET_EXT;
		else
			data.val = KGSL_CTX_STAT_NO_ERROR;
		ret = copy_to_user(p->value, &data.val, len) ? -EFAULT : 0;
		if (!ret) {
			q->kgsl_seen_resets = resets;
			q->kgsl_faults = faults;
		}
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
		      u64 *flags, u32 *id, u64 *addr, bool native)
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
	ret = msm_gem_kgsl_pin_iova(bo, obj->vm, &obj->addr, 0,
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
	if (native) {
		obj->process = ctx->kgsl->process;
		kobject_get(&obj->process->kobj);
		atomic64_add(bo->size, &obj->process->bytes);
	}
	obj->flags = *flags;
	*addr = obj->addr;
	mutex_lock(&ctx->kgsl->free_lock);
	ret = xa_alloc(&ctx->kgsl->objects, id, obj, XA_LIMIT(1, INT_MAX), GFP_KERNEL);
	mutex_unlock(&ctx->kgsl->free_lock);
	if (ret)
		object_put(obj);
	return ret;
}

static int alloc_object(struct drm_device *dev, struct msm_context *ctx,
			struct kgsl_gpuobj_alloc *a, u64 *addr)
{
	struct drm_gem_object *bo;
	bool lazy;
	int ret;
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
	lazy = ctx->a540_ttbr0 &&
		atomic64_cmpxchg(&ctx->kgsl->process->next_size, a->size, 0) == a->size;
	bo = msm_gem_new(dev, a->size, flags);
	if (IS_ERR(bo))
		return PTR_ERR(bo);
	if (lazy) {
		ret = upload_prepare(bo);
		if (ret) {
			drm_gem_object_put(bo);
			return ret;
		}
	} else {
		to_msm_bo(bo)->kgsl_accounted = true;
	}
	return map_object(ctx, bo, &a->flags, &a->id, addr, true);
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
	return map_object(ctx, bo, &arg->flags, &arg->id, &addr, false);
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

union a540_free_event {
	struct kgsl_gpu_event_timestamp ts;
	struct kgsl_gpu_event_fence sync;
};

static int queue_release_locked(struct msm_context *ctx, u32 id, u32 type,
				const union a540_free_event *event, s64 epoch)
{
	struct a540_kgsl *kgsl = ctx->kgsl;
	struct a540_object *obj;
	struct a540_release *r;
	int ret;

	lockdep_assert_held(&kgsl->free_lock);
	if (atomic64_read(&kgsl->gpu->base.base.kgsl_epoch) != epoch)
		return -EIO;
	obj = xa_load(&kgsl->objects, id);
	if (!obj)
		return -EINVAL;
	if (obj->pending_free)
		return -EBUSY;
	r = kzalloc_obj(*r);
	if (!r)
		return -ENOMEM;
	r->kgsl = kgsl;
	r->epoch = epoch;
	r->id = id;
	if (type == KGSL_GPU_EVENT_TIMESTAMP)
		r->fence = event->ts.context_id ?
			timestamp_fence(ctx, event->ts.context_id, event->ts.timestamp) :
			ERR_PTR(-EINVAL);
	else
		r->fence = event->sync.fd < 0 ? NULL : sync_file_get_fence(event->sync.fd);
	if (IS_ERR_OR_NULL(r->fence)) {
		ret = r->fence ? PTR_ERR(r->fence) : -EINVAL;
		kfree(r);
		return ret;
	}
	ret = dma_fence_add_callback(r->fence, &r->cb, release_ready);
	if (!ret) {
		obj->pending_free = true;
		list_add_tail(&r->node, &kgsl->pending);
	} else {
		if (ret == -ENOENT) {
			ret = release_status(r);
			if (ret > 0) {
				object_put(xa_erase(&kgsl->objects, r->id));
				ret = 0;
			} else if (!ret) {
				ret = -EIO;
			}
		}
		dma_fence_put(r->fence);
		kfree(r);
	}
	return ret;
}

static int free_on_retirement(struct msm_context *ctx,
			      const struct kgsl_cmdstream_freememontimestamp_ctxtid *arg)
{
	struct a540_kgsl *kgsl = ctx->kgsl;
	s64 epoch = atomic64_read_acquire(&kgsl->gpu->base.base.kgsl_epoch);
	union a540_free_event event = {
		.ts.context_id = arg->context_id,
		.ts.timestamp = arg->timestamp,
	};
	struct a540_object *obj;
	unsigned long index;
	u32 id = 0;

	if (arg->type != KGSL_TIMESTAMP_RETIRED || !arg->gpuaddr)
		return -EINVAL;
	if (epoch & 1)
		return -EIO;

	guard(mutex)(&kgsl->free_lock);
	xa_for_each(&kgsl->objects, index, obj) {
		if (arg->gpuaddr - obj->addr >= obj->bo->size)
			continue;
		/* Repeated PRIME imports can share a VA across distinct IDs. */
		if (id || obj->pending_free)
			return -EINVAL;
		id = index;
	}
	if (!id)
		return -EINVAL;

	return queue_release_locked(ctx, id, KGSL_GPU_EVENT_TIMESTAMP, &event, epoch);
}

static int free_on_event(struct msm_context *ctx, struct kgsl_gpuobj_free *arg)
{
	union a540_free_event event = {};
	struct a540_kgsl *kgsl = ctx->kgsl;
	s64 epoch = atomic64_read_acquire(&kgsl->gpu->base.base.kgsl_epoch);
	struct a540_object *obj;
	size_t size;
	int ret;

	if (epoch & 1)
		return -EIO;
	if (!arg->id)
		return -EINVAL;
	if (arg->type == KGSL_GPU_EVENT_TIMESTAMP)
		size = sizeof(event.ts);
	else if (arg->type == KGSL_GPU_EVENT_FENCE)
		size = sizeof(event.sync);
	else
		return -EINVAL;

	/* Zero extension could turn a missing timestamp into immediate release. */
	if (arg->len < size)
		return -EINVAL;

	/* Pin the identity across a potentially faulting user copy. */
	obj = object_get(ctx, arg->id, 0);
	if (!obj)
		return -EINVAL;
	if (copy_from_user(&event, u64_to_user_ptr(arg->priv), size)) {
		object_put(obj);
		return -EFAULT;
	}

	mutex_lock(&kgsl->free_lock);
	ret = -EINVAL;
	if (xa_load(&kgsl->objects, arg->id) == obj)
		ret = queue_release_locked(ctx, arg->id, arg->type, &event, epoch);
	mutex_unlock(&kgsl->free_lock);
	object_put(obj);
	return ret;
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

/* IBs can reference allocations absent from the explicit object list.
 * Snapshot the namespace after all user copies, including pending frees.
 * The original references still cover IDs removed during those copies.
 */
static int retain_indirect(struct msm_gem_submit *submit, unsigned int listed)
{
	struct xarray *xa = &submit->queue->ctx->kgsl->objects;
	struct a540_object **refs, *obj;
	unsigned long i;
	size_t n = 0, used = listed;

	guard(mutex)(&submit->queue->ctx->kgsl->free_lock);
	xa_for_each(xa, i, obj)
		n++;
	refs = kvcalloc(n + listed + 1, sizeof(*refs), GFP_KERNEL);
	if (!refs)
		return -ENOMEM;
	memcpy(refs, submit->kgsl_objects, listed * sizeof(*refs));
	xa_for_each(xa, i, obj) {
		kref_get(&obj->ref);
		refs[used++] = obj;
	}
	kfree(submit->kgsl_objects);
	submit->kgsl_objects = refs;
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

	if (READ_ONCE(to_msm_vm(ctx->vm)->unusable))
		return -EIO;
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
		/* Paired with final submit destruction, including copy errors. */
		guard(mutex)(&q->gpu->active_lock);
		ctx->kgsl->process->outstanding++;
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

	if (numcmds) {
		ret = retain_indirect(submit, numcmds + numobjs);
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
	if (READ_ONCE(q->kgsl_lost)) {
		msm_submitqueue_put(q);
		return -EIO;
	}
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
		u64 next_size;
		struct upload_trim trim;
		struct kgsl_device_getproperty prop;
		struct kgsl_drawctxt_create create;
		struct kgsl_drawctxt_destroy destroy;
		struct kgsl_gpuobj_alloc alloc;
		struct kgsl_gpuobj_free free;
		struct kgsl_cmdstream_freememontimestamp_ctxtid retire;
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
	case LAZY_NEXT:
		if (!ctx->a540_ttbr0 || dev_is_dma_coherent(dev->dev))
			return -EOPNOTSUPP;
		if (u.next_size > U32_MAX)
			return -EINVAL;
		atomic64_set(&ctx->kgsl->process->next_size, PAGE_ALIGN(u.next_size));
		return 0;
	case LAZY_TRIM:
		if (!ctx->a540_ttbr0 || dev_is_dma_coherent(dev->dev))
			return -EOPNOTSUPP;
		ret = upload_trim(ctx->kgsl->process, &u.trim);
		break;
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
		if (u.free.flags & ~KGSL_GPUOBJ_FREE_ON_EVENT)
			return -EOPNOTSUPP;
		if (u.free.flags & KGSL_GPUOBJ_FREE_ON_EVENT) {
			if (!ctx->kgsl->raw && !a540_kgsl_render_allowed(ctx))
				return -EPERM;
			return free_on_event(ctx, &u.free);
		}
		return object_free(ctx, u.free.id);
	case IOCTL_KGSL_GPU_COMMAND:
		ret = submit_command(client, &u.command);
		break;
	case IOCTL_KGSL_TIMESTAMP_EVENT:
		return export_fence(ctx, &u.event);
	case IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID:
		return wait_timestamp(ctx, &u.wait);
	case IOCTL_KGSL_CMDSTREAM_FREEMEMONTIMESTAMP_CTXTID:
		return free_on_retirement(ctx, &u.retire);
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
	struct msm_gpu *gpu;
	struct miscdevice kgsl;
	struct miscdevice ion;
	struct class_compat *compat;
	struct device *stats_dev;
	struct kobject *proc_root;
	struct devfreq *df;
	struct dev_pm_qos_request min_freq;
	struct dev_pm_qos_request max_freq;
};

static ssize_t page_alloc_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return sysfs_emit(buf, "%llu\n", msm_gem_kgsl_page_alloc());
}
static DEVICE_ATTR_RO(page_alloc);

static struct a540_devices *kgsl_devices(struct device *dev)
{
	struct miscdevice *misc = dev_get_drvdata(dev);

	return container_of(misc, struct a540_devices, kgsl);
}

static ssize_t gpu_model_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	u32 chip_id = to_adreno_gpu(kgsl_devices(dev)->gpu)->chip_id;

	return sysfs_emit(buf, "Adreno%u%u%uv%u\n", (chip_id >> 24) & 0xff,
			  (chip_id >> 16) & 0xff, (chip_id >> 8) & 0xff,
			  (chip_id & 0xff) + 1);
}
static DEVICE_ATTR_RO(gpu_model);

/* Meta selects TSENS0 channel 12, the MSM8998 GPU-bottom zone. */
static ssize_t temp_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct of_phandle_args sensor;
	struct resource res;
	struct thermal_zone_device *tz;
	struct platform_device *pdev;
	struct device_node *zone;
	int temp, ret;

	zone = of_find_node_by_path("/thermal-zones/gpu-bottom-thermal");
	if (!zone)
		return 0;
	ret = of_parse_phandle_with_args(zone, "thermal-sensors",
					 "#thermal-sensor-cells", 0, &sensor);
	of_node_put(zone);
	if (ret)
		return 0;
	if (sensor.args_count != 1 || sensor.args[0] != 12 ||
	    !of_device_is_compatible(sensor.np, "qcom,msm8998-tsens") ||
	    of_address_to_resource(sensor.np, 0, &res) || res.start != 0x10ab000) {
		of_node_put(sensor.np);
		return 0;
	}
	pdev = of_find_device_by_node(sensor.np);
	of_node_put(sensor.np);
	if (!pdev)
		return 0;

	/* The TSENS device lock also serializes its devm zone teardown. */
	device_lock(&pdev->dev);
	tz = pdev->dev.driver ? thermal_zone_get_zone_by_name("gpu-bottom-thermal") :
		ERR_PTR(-ENODEV);
	ret = IS_ERR(tz) ? PTR_ERR(tz) : thermal_zone_get_temp(tz, &temp);
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	if (ret)
		return 0;
	return sysfs_emit(buf, "%d\n", temp / 100);
}
static DEVICE_ATTR_RO(temp);

static struct attribute *kgsl_attrs[] = {
	&dev_attr_gpu_model.attr,
	&dev_attr_temp.attr,
	NULL,
};
ATTRIBUTE_GROUPS(kgsl);

#ifdef CONFIG_PM_DEVFREQ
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

/* KGSL exposes these readouts in whole MHz at the device root. */
static ssize_t clock_mhz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct devfreq *df = kgsl_devices(dev)->df;
	unsigned long freq;
	int ret;

	guard(mutex)(&df->lock);
	ret = df->profile->get_cur_freq(df->dev.parent, &freq);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%lu\n", freq / HZ_PER_MHZ);
}
static DEVICE_ATTR_RO(clock_mhz);

static ssize_t max_clock_mhz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct devfreq *df = kgsl_devices(dev)->df;
	unsigned long min, max;

	guard(mutex)(&df->lock);
	devfreq_get_freq_range(df, &min, &max);
	return sysfs_emit(buf, "%lu\n", max / HZ_PER_MHZ);
}
static DEVICE_ATTR_RO(max_clock_mhz);

static ssize_t gpu_clock_stats_show(struct device *dev, struct device_attribute *attr,
				    char *buf)
{
	struct a540_devices *d = kgsl_devices(dev);
	struct msm_gpu_devfreq *df = &d->gpu->devfreq;
	unsigned long i, n = d->df->max_state;
	int len = 0;

	if (!n || n > ARRAY_SIZE(df->kgsl_busy))
		return -ERANGE;
	guard(mutex)(&df->lock);
	for (i = 0; i < n; i++) {
		unsigned long idx = d->df->freq_table[0] < d->df->freq_table[n - 1] ?
				    n - 1 - i : i;

		len += sysfs_emit_at(buf, len, "%llu ", df->kgsl_busy[idx]);
	}
	return len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(gpu_clock_stats);

static struct attribute *kgsl_clock_attrs[] = {
	&dev_attr_gpu_clock_stats.attr,
	&dev_attr_clock_mhz.attr,
	&dev_attr_max_clock_mhz.attr,
	NULL
};

static const struct attribute_group kgsl_clock_group = {
	.attrs = kgsl_clock_attrs,
};

static ssize_t governor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return devfreq_governor_read(kgsl_devices(dev)->df, buf, false);
}

static ssize_t governor_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return devfreq_governor_write(kgsl_devices(dev)->df, buf, count);
}
static DEVICE_ATTR_RW(governor);

static ssize_t available_governors_show(struct device *dev, struct device_attribute *attr,
					char *buf)
{
	return devfreq_governor_read(kgsl_devices(dev)->df, buf, true);
}
static DEVICE_ATTR_RO(available_governors);

static struct attribute *kgsl_freq_attrs[] = {
	&dev_attr_governor.attr,
	&dev_attr_available_governors.attr,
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
	ret = dev_pm_qos_add_request(df->dev.parent, &d->min_freq, DEV_PM_QOS_MIN_FREQUENCY,
				     PM_QOS_MIN_FREQUENCY_DEFAULT_VALUE);
	if (ret < 0)
		goto err_df;
	ret = dev_pm_qos_add_request(df->dev.parent, &d->max_freq, DEV_PM_QOS_MAX_FREQUENCY,
				     PM_QOS_MAX_FREQUENCY_DEFAULT_VALUE);
	if (ret < 0)
		goto err_min;
	ret = sysfs_create_group(&dev->kobj, &kgsl_freq_group);
	if (ret)
		goto err_max;
	ret = sysfs_create_group(&dev->kobj, &kgsl_clock_group);
	if (!ret)
		return 0;
	sysfs_remove_group(&dev->kobj, &kgsl_freq_group);
err_max:
	dev_pm_qos_remove_request(&d->max_freq);
err_min:
	dev_pm_qos_remove_request(&d->min_freq);
err_df:
	d->df = NULL;
	return ret;
}

static void kgsl_freq_unregister(struct a540_devices *d)
{
	struct device *dev = d->kgsl.this_device;

	if (!d->df)
		return;
	sysfs_remove_group(&dev->kobj, &kgsl_clock_group);
	sysfs_remove_group(&dev->kobj, &kgsl_freq_group);
	dev_pm_qos_remove_request(&d->min_freq);
	dev_pm_qos_remove_request(&d->max_freq);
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
	devices->gpu = gpu;
	devices->kgsl.groups = kgsl_groups;
	devices->kgsl.minor = MISC_DYNAMIC_MINOR;
	devices->kgsl.name = "kgsl-3d0";
	devices->kgsl.parent = priv->dev->render->kdev;
	devices->kgsl.fops = &a540_fops;
	ret = misc_register(&devices->kgsl);
	if (ret) {
		misc_deregister(&devices->ion);
		return ret;
	}
	devices->compat = class_compat_register("kgsl");
	if (!devices->compat) {
		ret = -ENOMEM;
		goto err_misc;
	}
	ret = class_compat_create_link(devices->compat, devices->kgsl.this_device);
	if (ret)
		goto err_class;
	devices->stats_dev = root_device_register("kgsl");
	if (IS_ERR(devices->stats_dev)) {
		ret = PTR_ERR(devices->stats_dev);
		goto err_link;
	}
	ret = device_create_file(devices->stats_dev, &dev_attr_page_alloc);
	if (ret)
		goto err_device;
	ret = class_compat_create_link(devices->compat, devices->stats_dev);
	if (ret)
		goto err_file;
	devices->proc_root = kobject_create_and_add("proc", &devices->stats_dev->kobj);
	if (!devices->proc_root) {
		ret = -ENOMEM;
		goto err_stats_link;
	}
	mutex_lock(&kgsl_process_lock);
	kgsl_proc_root = devices->proc_root;
	mutex_unlock(&kgsl_process_lock);
	ret = kgsl_freq_register(devices, gpu->devfreq.devfreq);
	if (ret)
		dev_warn(devices->kgsl.this_device, "KGSL devfreq unavailable: %d\n", ret);
	priv->kgsl = devices;
	return 0;
err_stats_link:
	class_compat_remove_link(devices->compat, devices->stats_dev);
err_file:
	device_remove_file(devices->stats_dev, &dev_attr_page_alloc);
err_device:
	root_device_unregister(devices->stats_dev);
err_link:
	class_compat_remove_link(devices->compat, devices->kgsl.this_device);
err_class:
	class_compat_unregister(devices->compat);
err_misc:
	misc_deregister(&devices->kgsl);
	misc_deregister(&devices->ion);
	return ret;
}

void a540_kgsl_unregister(struct msm_drm_private *priv)
{
	struct kgsl_process *p;

	if (priv->kgsl) {
		mutex_lock(&kgsl_process_lock);
		kgsl_proc_root = NULL;
		list_for_each_entry(p, &kgsl_processes, node) {
			if (p->visible) {
				kobject_del(&p->kobj);
				p->visible = false;
			}
		}
		kobject_del(priv->kgsl->proc_root);
		mutex_unlock(&kgsl_process_lock);
		kobject_put(priv->kgsl->proc_root);
		kgsl_freq_unregister(priv->kgsl);
		class_compat_remove_link(priv->kgsl->compat, priv->kgsl->stats_dev);
		device_remove_file(priv->kgsl->stats_dev, &dev_attr_page_alloc);
		root_device_unregister(priv->kgsl->stats_dev);
		class_compat_remove_link(priv->kgsl->compat, priv->kgsl->kgsl.this_device);
		class_compat_unregister(priv->kgsl->compat);
		misc_deregister(&priv->kgsl->kgsl);
		misc_deregister(&priv->kgsl->ion);
		priv->kgsl = NULL;
	}
}
