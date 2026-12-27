// SPDX-License-Identifier: GPL-2.0-only
/*
 * Quest 1 LP64 tracking IPC. The Android 10 clients use ashmem file
 * descriptors over Binder. Keep this opt-in until the complete HAL runs.
 */
#include <linux/file.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/* Meta 4.4 drivers/staging/android/uapi/ashmem.h, LP64 region operations. */
#define ASHMEM_NAME_LEN		256
#define ASHMEM_SET_NAME		_IOW(0x77, 1, char[ASHMEM_NAME_LEN])
#define ASHMEM_GET_NAME		_IOR(0x77, 2, char[ASHMEM_NAME_LEN])
#define ASHMEM_SET_SIZE		_IOW(0x77, 3, size_t)
#define ASHMEM_GET_SIZE		_IO(0x77, 4)
#define ASHMEM_SET_PROT_MASK	_IOW(0x77, 5, unsigned long)
#define ASHMEM_GET_PROT_MASK	_IO(0x77, 6)

struct monterey_region {
	struct mutex lock; /* Serializes setup, mmap and protection changes. */
	struct file *backing;
	unsigned long prot;
	size_t size;
	char name[ASHMEM_NAME_LEN];
};

static int monterey_ashmem_open(struct inode *inode, struct file *file)
{
	struct monterey_region *region;

	region = kzalloc_obj(*region, GFP_KERNEL_ACCOUNT);
	if (!region)
		return -ENOMEM;

	mutex_init(&region->lock);
	region->prot = PROT_READ | PROT_WRITE;
	file->private_data = region;
	return 0;
}

static int monterey_ashmem_release(struct inode *inode, struct file *file)
{
	struct monterey_region *region = file->private_data;

	if (region->backing)
		fput(region->backing);
	kfree(region);
	return 0;
}

static long monterey_ashmem_ioctl(struct file *file, unsigned int cmd,
				  unsigned long arg)
{
	struct monterey_region *region = file->private_data;
	void __user *ptr = (void __user *)arg;
	char name[ASHMEM_NAME_LEN];
	long ret;

	/* A user copy can fault with mmap_lock held by another caller. */
	if (cmd == ASHMEM_SET_NAME) {
		ret = strncpy_from_user(name, ptr, sizeof(name));
		if (ret < 0)
			return ret;
		name[sizeof(name) - 1] = '\0';
	} else if (cmd == ASHMEM_GET_NAME) {
		scoped_guard(mutex, &region->lock)
			strscpy(name, region->name[0] ? region->name : "dev/ashmem");
		return copy_to_user(ptr, name, strlen(name) + 1) ? -EFAULT : 0;
	}

	guard(mutex)(&region->lock);
	switch (cmd) {
	case ASHMEM_SET_NAME:
		if (region->backing)
			return -EINVAL;
		strscpy(region->name, name);
		return 0;
	case ASHMEM_SET_SIZE:
		if (region->backing || arg > INT_MAX)
			return -EINVAL;
		region->size = arg;
		return 0;
	case ASHMEM_GET_SIZE:
		return region->size;
	case ASHMEM_SET_PROT_MASK:
		if (arg & ~region->prot)
			return -EINVAL;
		region->prot = arg;
		return 0;
	case ASHMEM_GET_PROT_MASK:
		return region->prot;
	default:
		return -ENOTTY;
	}
}

static int monterey_ashmem_mmap_prepare(struct vm_area_desc *desc)
{
	struct monterey_region *region = desc->file->private_data;
	struct vm_area_desc backing;
	struct file *file;
	int ret;

	guard(mutex)(&region->lock);
	if (range_overflows(desc->pgoff, vma_desc_pages(desc),
			    PAGE_ALIGN(region->size) >> PAGE_SHIFT))
		return -EINVAL;
	if (vma_desc_test(desc, VMA_EXEC_BIT) ||
	    (!(region->prot & PROT_WRITE) && vma_desc_test(desc, VMA_WRITE_BIT)) ||
	    (!(region->prot & PROT_READ) && vma_desc_test(desc, VMA_READ_BIT)))
		return -EPERM;

	vma_desc_set_flags(desc, VMA_DONTEXPAND_BIT);
	vma_desc_clear_flags(desc, VMA_MAYEXEC_BIT);
	if (!(region->prot & PROT_WRITE))
		vma_desc_clear_flags(desc, VMA_MAYWRITE_BIT);
	if (!(region->prot & PROT_READ))
		vma_desc_clear_flags(desc, VMA_MAYREAD_BIT);

	if (!region->backing) {
		file = shmem_file_setup(region->name[0] ? region->name : "dev/ashmem",
					region->size, EMPTY_VMA_FLAGS);
		if (IS_ERR(file))
			return PTR_ERR(file);
		region->backing = file;
	}

	/* The VMA holds its own reference even after the last Binder fd closes. */
	backing = *desc;
	backing.file = region->backing;
	backing.vm_file = backing.file;
	ret = vfs_mmap_prepare(backing.file, &backing);
	if (ret)
		return ret;
	desc->vm_ops = backing.vm_ops;
	desc->vm_file = get_file(backing.file);
	return 0;
}

static const struct file_operations monterey_ashmem_fops = {
	.owner = THIS_MODULE,
	.open = monterey_ashmem_open,
	.release = monterey_ashmem_release,
	.unlocked_ioctl = monterey_ashmem_ioctl,
	.mmap_prepare = monterey_ashmem_mmap_prepare,
};

static struct miscdevice monterey_ashmem = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ashmem",
	.fops = &monterey_ashmem_fops,
};
module_misc_device(monterey_ashmem);

MODULE_DESCRIPTION("Quest 1 non-executable ashmem tracking regions");
MODULE_LICENSE("GPL");
