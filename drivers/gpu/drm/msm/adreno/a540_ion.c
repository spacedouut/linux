// SPDX-License-Identifier: GPL-2.0-only
/* Native 64-bit ION handle ABI used by the MSM8998 Vulkan driver. */
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/file.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/overflow.h>
#include <linux/mutex.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>

#include "msm_drv.h"
#include "msm_gem.h"
#include "a540_kgsl.h"

/* Qualcomm 4.4 include/uapi/linux/{ion,msm_ion}.h */
struct ion_allocation_data {
	u64 len, align;
	u32 heap_id_mask, flags;
	int handle;
};

struct ion_fd_data {
	int handle, fd;
};

struct ion_flush_data {
	s32 handle, fd;
	__aligned_u64 vaddr;
	u32 offset, length;
};

struct ion_custom_data {
	u32 cmd;
	__aligned_u64 arg;
};

static_assert(sizeof(struct ion_flush_data) == 24);
static_assert(sizeof(struct ion_custom_data) == 16);

#define ION_IOC_CUSTOM	_IOWR('I', 6, struct ion_custom_data)
#define ION_IOC_CLEAN_CACHES		_IOWR('M', 0, struct ion_flush_data)
#define ION_IOC_INV_CACHES		_IOWR('M', 1, struct ion_flush_data)
#define ION_IOC_CLEAN_INV_CACHES	_IOWR('M', 2, struct ion_flush_data)
#define ION_SYSTEM_HEAP_ID 25
#define ION_FLAG_CACHED BIT(0)
#define ION_FLAG_CACHED_NEEDS_SYNC BIT(1)
#define ION_IOC_ALLOC	_IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_FREE	_IOWR('I', 1, int)
#define ION_IOC_MAP	_IOWR('I', 2, struct ion_fd_data)
#define ION_IOC_SHARE	_IOWR('I', 4, struct ion_fd_data)
#define ION_IOC_IMPORT	_IOWR('I', 5, struct ion_fd_data)
#define ION_IOC_SYNC	_IOWR('I', 7, struct ion_fd_data)

struct ion_handle {
	struct dma_buf *buf;
	unsigned int refs;
};

struct ion_client {
	struct mutex lock;
	struct drm_device *dev;
	struct xarray handles;
};

static int ion_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct drm_minor *minor = dev_get_drvdata(misc->parent);
	struct ion_client *client;

	client = kzalloc_obj(*client);
	if (!client)
		return -ENOMEM;
	mutex_init(&client->lock);
	xa_init_flags(&client->handles, XA_FLAGS_ALLOC1);
	client->dev = minor->dev;
	drm_dev_get(client->dev);
	file->private_data = client;
	return 0;
}

static int ion_release(struct inode *inode, struct file *file)
{
	struct ion_client *client = file->private_data;
	struct ion_handle *entry;
	unsigned long index;

	xa_for_each(&client->handles, index, entry) {
		dma_buf_put(entry->buf);
		kfree(entry);
	}
	xa_destroy(&client->handles);
	drm_dev_put(client->dev);
	kfree(client);
	return 0;
}

static struct dma_buf *ion_alloc(struct drm_device *dev, struct ion_allocation_data *a)
{
	struct drm_gem_object *bo;
	struct dma_buf *buf;

	/* Meta ion_alloc() sets NEEDS_SYNC even when the caller omits it. */
	if (!(a->heap_id_mask & BIT(ION_SYSTEM_HEAP_ID)) ||
	    (a->flags & ~(ION_FLAG_CACHED | ION_FLAG_CACHED_NEEDS_SYNC)))
		return ERR_PTR(-EOPNOTSUPP);
	if (!a->len || a->len > U32_MAX - (PAGE_SIZE - 1) || a->align > PAGE_SIZE)
		return ERR_PTR(-EINVAL);

	/* Gralloc needs cached mappings and DMA-BUF CPU access synchronization. */
	if (a->flags & ION_FLAG_CACHED)
		return dma_heap_system_alloc(PAGE_ALIGN(a->len));

	bo = msm_gem_new(dev, PAGE_ALIGN(a->len), MSM_BO_WC);
	if (IS_ERR(bo))
		return ERR_CAST(bo);
	to_msm_bo(bo)->ion_wc_allocated = true;
	buf = msm_gem_prime_export(bo, O_RDWR);
	if (IS_ERR(buf))
		msm_gem_vma_put(bo);
	drm_gem_object_put(bo);
	return buf;
}

/* msm_ion_custom_ioctl accepts either a client handle or an imported fd.
 * The exporter owns cache maintenance on 7.2. Validate the requested span
 * but sync the full object, without dereferencing a user cache address.
 */
static int ion_cache(struct ion_client *client, unsigned int cmd, void __user *ptr)
{
	struct ion_flush_data data;
	struct ion_handle *entry;
	struct dma_buf *buf;
	unsigned long start, end;
	int ret;

	if (cmd != ION_IOC_CLEAN_CACHES && cmd != ION_IOC_INV_CACHES &&
	    cmd != ION_IOC_CLEAN_INV_CACHES)
		return -ENOTTY;
	if (copy_from_user(&data, ptr, sizeof(data)))
		return -EFAULT;
	if (check_add_overflow((unsigned long)data.vaddr, data.offset, &start) ||
	    check_add_overflow(start, data.length, &end))
		return -EINVAL;
	if (start) {
		struct vm_area_struct *vma;

		mmap_read_lock(current->mm);
		vma = vma_lookup(current->mm, start);
		ret = vma && vma->vm_start < end && end <= vma->vm_end ? 0 : -EINVAL;
		mmap_read_unlock(current->mm);
		if (ret)
			return ret;
	}
	if (data.handle > 0) {
		entry = xa_load(&client->handles, data.handle);
		if (!entry)
			return -EINVAL;
		buf = entry->buf;
		get_dma_buf(buf);
	} else {
		buf = dma_buf_get(data.fd);
		if (IS_ERR(buf))
			return -EINVAL;
	}
	ret = -EINVAL;
	if ((u64)data.offset + data.length <= buf->size) {
		if (cmd == ION_IOC_CLEAN_CACHES)
			ret = dma_buf_end_cpu_access(buf, DMA_TO_DEVICE);
		else if (cmd == ION_IOC_INV_CACHES)
			ret = dma_buf_begin_cpu_access(buf, DMA_FROM_DEVICE);
		else {
			ret = dma_buf_end_cpu_access(buf, DMA_BIDIRECTIONAL);
			if (!ret)
				ret = dma_buf_begin_cpu_access(buf, DMA_BIDIRECTIONAL);
		}
	}
	dma_buf_put(buf);
	return ret;
}

static long ion_ioctl_locked(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ion_client *client = file->private_data;
	struct xarray *xa = &client->handles;
	void __user *ptr = (void __user *)arg;
	struct dma_buf *buf;
	struct ion_allocation_data a;
	struct ion_fd_data f;
	struct ion_handle *entry;
	unsigned long index;
	u32 handle;
	int ret;

	if (drm_dev_is_unplugged(client->dev))
		return -ENODEV;

	switch (cmd) {
	case ION_IOC_CUSTOM: {
		struct ion_custom_data custom;

		if (copy_from_user(&custom, ptr, sizeof(custom)))
			return -EFAULT;
		return ion_cache(client, custom.cmd, u64_to_user_ptr(custom.arg));
	}
	case ION_IOC_CLEAN_CACHES:
	case ION_IOC_INV_CACHES:
	case ION_IOC_CLEAN_INV_CACHES:
		return ion_cache(client, cmd, ptr);
	case ION_IOC_ALLOC:
		if (copy_from_user(&a, ptr, sizeof(a)))
			return -EFAULT;
		buf = ion_alloc(client->dev, &a);
		break;
	case ION_IOC_IMPORT:
		if (copy_from_user(&f, ptr, sizeof(f)))
			return -EFAULT;
		buf = dma_buf_get(f.fd);
		break;
	case ION_IOC_FREE:
		if (copy_from_user(&handle, ptr, sizeof(handle)))
			return -EFAULT;
		entry = xa_load(xa, handle);
		if (!entry)
			return -EINVAL;
		if (!--entry->refs) {
			xa_erase(xa, handle);
			dma_buf_put(entry->buf);
			kfree(entry);
		}
		return 0;
	case ION_IOC_MAP:
	case ION_IOC_SHARE:
		if (copy_from_user(&f, ptr, sizeof(f)))
			return -EFAULT;
		entry = xa_load(xa, f.handle);
		if (!entry)
			return -EINVAL;
		buf = entry->buf;
		get_dma_buf(buf);
		f.fd = get_unused_fd_flags(O_CLOEXEC);
		if (f.fd < 0) {
			dma_buf_put(buf);
			return f.fd;
		}
		if (copy_to_user(ptr, &f, sizeof(f))) {
			put_unused_fd(f.fd);
			dma_buf_put(buf);
			return -EFAULT;
		}
		fd_install(f.fd, buf->file);
		return 0;
	case ION_IOC_SYNC:
		if (copy_from_user(&f, ptr, sizeof(f)))
			return -EFAULT;
		buf = dma_buf_get(f.fd);
		if (IS_ERR(buf))
			return PTR_ERR(buf);
		ret = dma_buf_end_cpu_access(buf, DMA_BIDIRECTIONAL);
		dma_buf_put(buf);
		return ret;
	default:
		return -ENOTTY;
	}

	if (IS_ERR(buf))
		return PTR_ERR(buf);
	/* Legacy ION returns the same handle on repeated imports. */
	if (cmd == ION_IOC_IMPORT) {
		xa_for_each(xa, index, entry) {
			if (entry->buf != buf)
				continue;
			if (entry->refs == UINT_MAX) {
				dma_buf_put(buf);
				return -EOVERFLOW;
			}
			entry->refs++;
			dma_buf_put(buf);
			handle = index;
			goto copy_handle;
		}
	}
	entry = kmalloc_obj(*entry);
	if (!entry) {
		dma_buf_put(buf);
		return -ENOMEM;
	}
	entry->buf = buf;
	entry->refs = 1;
	ret = xa_alloc(xa, &handle, entry, XA_LIMIT(1, INT_MAX), GFP_KERNEL);
	if (ret) {
		dma_buf_put(buf);
		kfree(entry);
		return ret;
	}
copy_handle:
	if (cmd == ION_IOC_ALLOC) {
		a.handle = handle;
		ret = copy_to_user(ptr, &a, sizeof(a));
	} else {
		f.handle = handle;
		ret = copy_to_user(ptr, &f, sizeof(f));
	}
	if (ret) {
		if (!--entry->refs) {
			xa_erase(xa, handle);
			dma_buf_put(entry->buf);
			kfree(entry);
		}
		return -EFAULT;
	}
	return 0;
}

static long ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ion_client *client = file->private_data;
	long ret;

	mutex_lock(&client->lock);
	ret = ion_ioctl_locked(file, cmd, arg);
	mutex_unlock(&client->lock);
	return ret;
}

const struct file_operations a540_ion_fops = {
	.owner = THIS_MODULE,
	.open = ion_open,
	.release = ion_release,
	.unlocked_ioctl = ion_ioctl,
	.llseek = noop_llseek,
};
