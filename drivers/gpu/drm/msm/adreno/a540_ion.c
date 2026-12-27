// SPDX-License-Identifier: GPL-2.0-only
/* Native 64-bit ION handle ABI used by the MSM8998 Vulkan driver. */
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/file.h>
#include <linux/miscdevice.h>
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

#define ION_SYSTEM_HEAP_ID 25
#define ION_FLAG_CACHED BIT(0)
#define ION_IOC_ALLOC	_IOWR('I', 0, struct ion_allocation_data)
#define ION_IOC_FREE	_IOWR('I', 1, int)
#define ION_IOC_MAP	_IOWR('I', 2, struct ion_fd_data)
#define ION_IOC_SHARE	_IOWR('I', 4, struct ion_fd_data)
#define ION_IOC_IMPORT	_IOWR('I', 5, struct ion_fd_data)
#define ION_IOC_SYNC	_IOWR('I', 7, struct ion_fd_data)

struct ion_client {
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
	xa_init_flags(&client->handles, XA_FLAGS_ALLOC1);
	client->dev = minor->dev;
	drm_dev_get(client->dev);
	file->private_data = client;
	return 0;
}

static int ion_release(struct inode *inode, struct file *file)
{
	struct ion_client *client = file->private_data;
	struct dma_buf *buf;
	unsigned long index;

	xa_for_each(&client->handles, index, buf)
		dma_buf_put(buf);
	xa_destroy(&client->handles);
	drm_dev_put(client->dev);
	kfree(client);
	return 0;
}

static struct dma_buf *ion_alloc(struct drm_device *dev, struct ion_allocation_data *a)
{
	struct drm_gem_object *bo;
	struct dma_buf *buf;

	if (!(a->heap_id_mask & BIT(ION_SYSTEM_HEAP_ID)) || (a->flags & ~ION_FLAG_CACHED))
		return ERR_PTR(-EOPNOTSUPP);
	if (!a->len || a->len > U32_MAX - (PAGE_SIZE - 1) || a->align > PAGE_SIZE)
		return ERR_PTR(-EINVAL);

	/* Gralloc needs cached mappings and DMA-BUF CPU access synchronization. */
	if (a->flags & ION_FLAG_CACHED)
		return dma_heap_system_alloc(PAGE_ALIGN(a->len));

	bo = msm_gem_new(dev, PAGE_ALIGN(a->len), MSM_BO_WC);
	if (IS_ERR(bo))
		return ERR_CAST(bo);
	buf = msm_gem_prime_export(bo, O_RDWR);
	if (IS_ERR(buf))
		msm_gem_vma_put(bo);
	drm_gem_object_put(bo);
	return buf;
}

static long ion_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ion_client *client = file->private_data;
	struct xarray *xa = &client->handles;
	void __user *ptr = (void __user *)arg;
	struct dma_buf *buf;
	struct ion_allocation_data a;
	struct ion_fd_data f;
	u32 handle;
	int ret;

	if (drm_dev_is_unplugged(client->dev))
		return -ENODEV;

	switch (cmd) {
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
		buf = xa_erase(xa, handle);
		if (!buf)
			return -EINVAL;
		dma_buf_put(buf);
		return 0;
	case ION_IOC_MAP:
	case ION_IOC_SHARE:
		if (copy_from_user(&f, ptr, sizeof(f)))
			return -EFAULT;
		xa_lock(xa);
		buf = xa_load(xa, f.handle);
		if (buf)
			get_dma_buf(buf);
		xa_unlock(xa);
		if (!buf)
			return -EINVAL;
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
	ret = xa_alloc(xa, &handle, buf, XA_LIMIT(1, INT_MAX), GFP_KERNEL);
	if (ret) {
		dma_buf_put(buf);
		return ret;
	}
	if (cmd == ION_IOC_ALLOC) {
		a.handle = handle;
		ret = copy_to_user(ptr, &a, sizeof(a));
	} else {
		f.handle = handle;
		ret = copy_to_user(ptr, &f, sizeof(f));
	}
	if (ret) {
		buf = xa_erase(xa, handle);
		if (buf)
			dma_buf_put(buf);
		return -EFAULT;
	}
	return 0;
}

const struct file_operations a540_ion_fops = {
	.owner = THIS_MODULE,
	.open = ion_open,
	.release = ion_release,
	.unlocked_ioctl = ion_ioctl,
	.llseek = noop_llseek,
};
