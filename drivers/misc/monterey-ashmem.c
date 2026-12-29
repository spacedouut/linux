// SPDX-License-Identifier: GPL-2.0-only
/* Quest 1 tracking IPC. Android passes ashmem descriptors over Binder. */
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/falloc.h>
#include <linux/file.h>
#include <linux/shrinker.h>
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

struct ashmem_pin {
	u32 offset, len;
};

#define ASHMEM_PIN		_IOW(0x77, 7, struct ashmem_pin)
#define ASHMEM_UNPIN		_IOW(0x77, 8, struct ashmem_pin)
#define ASHMEM_GET_PIN_STATUS	_IO(0x77, 9)
#define ASHMEM_PURGE_ALL_CACHES	_IO(0x77, 10)

/* The private, unlinked shmem inode must not provide an unchecked route
 * back to the region through proc map_files. VMAs pin the backing file and
 * thus its operations until the last mapping disappears. An O_PATH reference
 * can retain the inode longer, so the module must not be unloadable.
 */
static DEFINE_MUTEX(backing_ops_lock);
static struct file_operations backing_ops;
static int (*shmem_prepare)(struct vm_area_desc *desc);

static int backing_open(struct inode *inode, struct file *file)
{
	return -EPERM;
}

static int backing_mmap_prepare(struct vm_area_desc *desc)
{
	return -EPERM;
}

static unsigned long backing_get_unmapped_area(struct file *file,
		unsigned long addr, unsigned long len, unsigned long pgoff,
		unsigned long flags)
{
	return -EPERM;
}

static void protect_backing(struct file *file)
{
	guard(mutex)(&backing_ops_lock);
	if (!shmem_prepare) {
		backing_ops = *file->f_op;
		shmem_prepare = backing_ops.mmap_prepare;
		backing_ops.owner = THIS_MODULE;
		backing_ops.open = backing_open;
		backing_ops.mmap_prepare = backing_mmap_prepare;
		backing_ops.get_unmapped_area = backing_get_unmapped_area;
	}
	/* This inode is newly allocated and not yet visible to another task. */
	file_inode(file)->i_fop = &backing_ops;
	fops_put(file->f_op);
	file->f_op = fops_get(&backing_ops);
}

struct monterey_region {
	struct mutex lock; /* Serializes setup, mmap and protection changes. */
	struct list_head ranges;
	struct file *backing;
	unsigned long prot;
	size_t size;
	char name[ASHMEM_NAME_LEN];
};

/* Half-open page intervals. Only unpurged ranges participate in reclaim. */
struct ashmem_range {
	struct list_head node, lru;
	struct file *file;
	unsigned long first, end;
	bool purged;
};

static DEFINE_MUTEX(range_lock);
static LIST_HEAD(reclaimable);
static atomic_long_t reclaim_pages = ATOMIC_LONG_INIT(0);

static void range_remove(struct ashmem_range *r)
{
	list_del(&r->node);
	if (!r->purged) {
		list_del(&r->lru);
		atomic_long_sub(r->end - r->first, &reclaim_pages);
	}
	kfree(r);
}

static void range_add(struct monterey_region *region, struct ashmem_range *r,
		      unsigned long first, unsigned long end, bool purged)
{
	r->first = first;
	r->end = end;
	r->file = region->backing;
	r->purged = purged;
	list_add(&r->node, &region->ranges);
	if (!purged) {
		list_add_tail(&r->lru, &reclaimable);
		atomic_long_add(end - first, &reclaim_pages);
	}
}

static long ashmem_pin_op(struct monterey_region *region, unsigned int cmd,
			  void __user *ptr)
{
	struct ashmem_range *r, *next, *spare = NULL;
	unsigned long first, end, size;
	struct ashmem_pin pin;
	bool purged = false;

	if (copy_from_user(&pin, ptr, sizeof(pin)))
		return -EFAULT;
	scoped_guard(mutex, &region->lock) {
		if (!region->backing)
			return -EINVAL;
		size = PAGE_ALIGN(region->size);
	}
	if (!PAGE_ALIGNED(pin.offset | pin.len) || pin.offset >= size ||
	    pin.len > size - pin.offset)
		return -EINVAL;
	first = pin.offset >> PAGE_SHIFT;
	end = (pin.len ? pin.offset + pin.len : size) >> PAGE_SHIFT;

	guard(mutex)(&range_lock);
	if (cmd == ASHMEM_UNPIN) {
		spare = kmalloc_obj(*spare, GFP_KERNEL_ACCOUNT);
		if (!spare)
			return -ENOMEM;
	}
	list_for_each_entry_safe(r, next, &region->ranges, node) {
		unsigned long left, right;

		if (first >= r->end || end <= r->first)
			continue;
		if (cmd == ASHMEM_GET_PIN_STATUS)
			return 0;
		purged |= r->purged;
		if (cmd == ASHMEM_UNPIN) {
			first = min(first, r->first);
			end = max(end, r->end);
			range_remove(r);
			continue;
		}

		left = max(first, r->first);
		right = min(end, r->end);
		if (left == r->first && right == r->end) {
			range_remove(r);
			continue;
		}
		if (left > r->first && right < r->end) {
			/* A split implies no other interval overlaps this pin. */
			spare = kmalloc_obj(*spare, GFP_KERNEL_ACCOUNT);
			if (!spare)
				return -ENOMEM;
			range_add(region, spare, right, r->end, r->purged);
			right = r->end;
		}
		if (!r->purged)
			atomic_long_sub(right - left, &reclaim_pages);
		if (left == r->first)
			r->first = right;
		else
			r->end = left;
	}
	if (cmd == ASHMEM_UNPIN) {
		range_add(region, spare, first, end, purged);
		return 0;
	}
	return cmd == ASHMEM_GET_PIN_STATUS || purged;
}

static unsigned long ashmem_count(struct shrinker *s, struct shrink_control *sc)
{
	return atomic_long_read(&reclaim_pages) ?: SHRINK_EMPTY;
}

static unsigned long ashmem_purge(unsigned long limit)
{
	struct ashmem_range *r, *next;
	unsigned long freed = 0;

	lockdep_assert_held(&range_lock);
	list_for_each_entry_safe(r, next, &reclaimable, lru) {
		unsigned long pages = r->end - r->first;

		if (freed >= limit)
			break;
		if (r->file->f_op->fallocate(r->file,
				FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				r->first << PAGE_SHIFT, pages << PAGE_SHIFT))
			continue;
		r->purged = true;
		list_del(&r->lru);
		atomic_long_sub(pages, &reclaim_pages);
		freed += pages;
	}
	return freed;
}

static unsigned long ashmem_scan(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long freed;

	if (!(sc->gfp_mask & __GFP_FS) || !mutex_trylock(&range_lock))
		return SHRINK_STOP;
	freed = ashmem_purge(sc->nr_to_scan);
	mutex_unlock(&range_lock);
	return freed;
}

static int monterey_ashmem_open(struct inode *inode, struct file *file)
{
	struct monterey_region *region;

	region = kzalloc_obj(*region, GFP_KERNEL_ACCOUNT);
	if (!region)
		return -ENOMEM;

	INIT_LIST_HEAD(&region->ranges);
	mutex_init(&region->lock);
	region->prot = PROT_READ | PROT_WRITE;
	file->private_data = region;
	return 0;
}

static int monterey_ashmem_release(struct inode *inode, struct file *file)
{
	struct monterey_region *region = file->private_data;
	struct ashmem_range *r, *next;

	scoped_guard(mutex, &range_lock) {
		list_for_each_entry_safe(r, next, &region->ranges, node)
			range_remove(r);
	}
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

	if (cmd == ASHMEM_PIN || cmd == ASHMEM_UNPIN || cmd == ASHMEM_GET_PIN_STATUS)
		return ashmem_pin_op(region, cmd, ptr);
	if (cmd == ASHMEM_PURGE_ALL_CACHES) {
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		guard(mutex)(&range_lock);
		return ashmem_purge(ULONG_MAX);
	}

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
		protect_backing(file);
		region->backing = file;
	}

	/* The VMA holds its own reference even after the last Binder fd closes. */
	backing = *desc;
	backing.file = region->backing;
	backing.vm_file = backing.file;
	ret = shmem_prepare(&backing);
	if (ret)
		return ret;
	desc->vm_ops = backing.vm_ops;
	desc->vm_file = get_file(backing.file);
	return 0;
}

#ifdef CONFIG_COMPAT
static long monterey_ashmem_compat_ioctl(struct file *file, unsigned int cmd,
					 unsigned long arg)
{
	/* Only these two scalar requests encode the caller's word size. */
	switch (cmd) {
	case _IOW(0x77, 3, compat_size_t):
		cmd = ASHMEM_SET_SIZE;
		break;
	case _IOW(0x77, 5, compat_ulong_t):
		cmd = ASHMEM_SET_PROT_MASK;
		break;
	}
	return monterey_ashmem_ioctl(file, cmd, arg);
}
#endif

static const struct file_operations monterey_ashmem_fops = {
	.owner = THIS_MODULE,
	.open = monterey_ashmem_open,
	.release = monterey_ashmem_release,
	.unlocked_ioctl = monterey_ashmem_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = monterey_ashmem_compat_ioctl,
#endif
	.mmap_prepare = monterey_ashmem_mmap_prepare,
};

static struct miscdevice monterey_ashmem = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ashmem",
	.fops = &monterey_ashmem_fops,
};
/* An O_PATH fd can retain a backing inode after its last open file closes.
 * Its i_fop points into this module, so ordinary module removal is unsafe.
 * Deliberately omit an exit function; reboot to remove this experimental code.
 */
static int __init monterey_ashmem_init(void)
{
	struct shrinker *s = shrinker_alloc(SHRINKER_NONSLAB, "monterey-ashmem");
	int ret;

	if (!s)
		return -ENOMEM;
	s->count_objects = ashmem_count;
	s->scan_objects = ashmem_scan;
	ret = misc_register(&monterey_ashmem);
	if (ret) {
		shrinker_free(s);
		return ret;
	}
	shrinker_register(s);
	return 0;
}
module_init(monterey_ashmem_init);

MODULE_DESCRIPTION("Quest 1 non-executable ashmem tracking regions");
MODULE_LICENSE("GPL");
