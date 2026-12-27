// SPDX-License-Identifier: GPL-2.0-only
/* Storage-disabled ARM64 initramfs only. Run as root after setting node DAC. */
#include <drm/msm_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#define __user
#include "msm_kgsl.h"
#include "ion.h"

#define CHECK(expr) do {							\
	if (!(expr)) {							\
		printf("FAIL line %d: %s errno=%d\n", __LINE__, #expr, errno); \
		exit(1);						\
	}								\
} while (0)

static const char * const nodes[] = { "/dev/dri/renderD128", "/dev/kgsl-3d0", "/dev/ion" };

static void check_page(int fd, off_t offset)
{
	uint32_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
			   fd, offset);

	CHECK(p != MAP_FAILED);
	p[0] = 0x12345678;
	p[1023] = 0xabcdef;
	CHECK(!munmap(p, 4096));
	p = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, offset);
	CHECK(p != MAP_FAILED);
	CHECK(p[0] == 0x12345678 && p[1023] == 0xabcdef);
	CHECK(!munmap(p, 4096));
}

static void render(void)
{
	struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = MSM_PARAM_GPU_ID };
	struct drm_msm_gem_new bo = { .size = 4096, .flags = MSM_BO_WC };
	struct drm_msm_gem_info info = { .info = MSM_INFO_GET_OFFSET };
	struct drm_msm_submitqueue q = { .prio = 1 };
	struct drm_msm_gem_submit submit = { .flags = MSM_PIPE_3D0 };
	int fd = open(nodes[0], O_RDWR | O_CLOEXEC);

	CHECK(fd >= 0);
	CHECK(!ioctl(fd, DRM_IOCTL_MSM_GET_PARAM, &p) && p.value == 540);
	CHECK(!ioctl(fd, DRM_IOCTL_MSM_GEM_NEW, &bo));
	info.handle = bo.handle;
	CHECK(!ioctl(fd, DRM_IOCTL_MSM_GEM_INFO, &info));
	check_page(fd, info.value);
	CHECK(!ioctl(fd, DRM_IOCTL_MSM_SUBMITQUEUE_NEW, &q));
	submit.queueid = q.id;
	CHECK(ioctl(fd, DRM_IOCTL_MSM_GEM_SUBMIT, &submit) == -1 && errno == EPERM);
	close(fd);
	puts("DRM A540 GEM mmap OK, raw submit denied");
}

static void ion(void)
{
	struct ion_allocation_data a = { .len = 4096, .align = 4096, .heap_id_mask = 1U << 25 };
	struct ion_fd_data share = {};
	struct kgsl_gpuobj_import_dma_buf db;
	struct kgsl_gpuobj_import import = {
		.priv = (uintptr_t)&db, .priv_len = sizeof(db),
		.type = KGSL_USER_MEM_TYPE_DMABUF,
	};
	struct kgsl_gpuobj_info info = {};
	int fd = open(nodes[2], O_RDONLY | O_CLOEXEC);
	int kgsl;

	CHECK(fd >= 0);
	CHECK(!ioctl(fd, ION_IOC_ALLOC, &a));
	share.handle = a.handle;
	CHECK(!ioctl(fd, ION_IOC_SHARE, &share));
	CHECK(!ioctl(fd, ION_IOC_FREE, &a.handle));
	close(fd);
	check_page(share.fd, 0);
	puts("ION system heap share and mmap OK");
	kgsl = open(nodes[1], O_RDWR | O_CLOEXEC);
	CHECK(kgsl >= 0);
	db.fd = share.fd;
	CHECK(!ioctl(kgsl, IOCTL_KGSL_GPUOBJ_IMPORT, &import));
	close(share.fd);
	info.id = import.id;
	CHECK(!ioctl(kgsl, IOCTL_KGSL_GPUOBJ_INFO, &info) && info.size == 4096 && info.gpuaddr);
	close(kgsl);
	puts("ION to KGSL dma-buf import OK");
}

/* Exercise the legacy mmap ABI without submitting work or changing clocks. */
static void check_store(int fd, uint32_t id)
{
	struct kgsl_shadowprop shadow = {};
	struct kgsl_device_getproperty prop = {
		KGSL_PROP_DEVICE_SHADOW, &shadow, sizeof(shadow)
	};
	struct kgsl_devmemstore *store;

	CHECK(!ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &prop));
	CHECK(shadow.gpuaddr && shadow.size == 32768 && id < shadow.size / sizeof(*store));
	CHECK(shadow.flags & KGSL_FLAGS_PER_CONTEXT_TIMESTAMPS);
	CHECK(mmap(NULL, shadow.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, shadow.gpuaddr) == MAP_FAILED && errno == EINVAL);
	CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED,
		   fd, shadow.gpuaddr) == MAP_FAILED && errno == EINVAL);
	store = mmap(NULL, shadow.size, PROT_READ, MAP_SHARED, fd, shadow.gpuaddr);
	CHECK(store != MAP_FAILED);
	CHECK(!store[id].soptimestamp && !store[id].eoptimestamp);
	CHECK(mprotect(store, shadow.size, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
	CHECK(!munmap(store, shadow.size));
	puts("KGSL read-only timestamp mapping OK");
}

#define GPU_FREQ "/sys/class/kgsl/kgsl-3d0/devfreq/"

static unsigned long read_hz(const char *path)
{
	unsigned long value;
	FILE *f = fopen(path, "r");

	CHECK(f && fscanf(f, "%lu", &value) == 1);
	CHECK(!fclose(f));
	return value;
}

static void check_clocks(void)
{
	unsigned long min = read_hz(GPU_FREQ "min_freq");
	unsigned long max = read_hz(GPU_FREQ "max_freq");
	FILE *f = fopen(GPU_FREQ "available_frequencies", "r");
	unsigned long hz, first = 0, last = 0;

	CHECK(f);
	while (fscanf(f, "%lu", &hz) == 1) {
		CHECK(hz > last);
		if (!first)
			first = hz;
		last = hz;
	}
	CHECK(feof(f) && !fclose(f));
	CHECK(first && first <= min && min <= max && max <= last);
	CHECK(access(GPU_FREQ "min_freq", W_OK) == -1 && errno == EACCES);
	CHECK(access(GPU_FREQ "max_freq", W_OK) == -1 && errno == EACCES);
	printf("KGSL devfreq %lu-%lu Hz, render group read-only\n", min, max);
}

static void kgsl(void)
{
	struct kgsl_devinfo dev = {};
	struct kgsl_device_getproperty prop = { KGSL_PROP_DEVICE_INFO, &dev, sizeof(dev) };
	struct kgsl_drawctxt_create q = { .flags = KGSL_CONTEXT_PER_CONTEXT_TS };
	struct kgsl_drawctxt_destroy destroy = {};
	struct kgsl_gpuobj_alloc a = { .size = 4096 };
	struct kgsl_gpuobj_free release = {};
	struct kgsl_gpu_command cmd = {};
	struct kgsl_timestamp_event event = {};
	int fd = open(nodes[1], O_RDWR | O_CLOEXEC);
	int status;
	pid_t child;

	CHECK(fd >= 0);
	CHECK(!ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &prop) && dev.mmu_enabled);
	CHECK(!ioctl(fd, IOCTL_KGSL_DRAWCTXT_CREATE, &q) && q.drawctxt_id);
	check_store(fd, q.drawctxt_id);
	check_clocks();
	CHECK(!ioctl(fd, IOCTL_KGSL_GPUOBJ_ALLOC, &a) && a.id);
	check_page(fd, (off_t)a.id * 4096);
	cmd.context_id = q.drawctxt_id;
	CHECK(ioctl(fd, IOCTL_KGSL_GPU_COMMAND, &cmd) == -1 && errno == EPERM);
	CHECK(ioctl(fd, IOCTL_KGSL_TIMESTAMP_EVENT, &event) == -1 && errno == EPERM);
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &prop) == -1 && errno == EPERM);
		CHECK(mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd,
			   (off_t)a.id * 4096) == MAP_FAILED && errno == EPERM);
		_exit(0);
	}
	CHECK(waitpid(child, &status, 0) == child && status == 0);
	release.id = a.id;
	CHECK(!ioctl(fd, IOCTL_KGSL_GPUOBJ_FREE, &release));
	destroy.drawctxt_id = q.drawctxt_id;
	CHECK(!ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &destroy));
	close(fd);
	puts("KGSL properties, context, mmap OK, raw submit, fence and inherited fd denied");
}

static void unrelated(void)
{
	for (size_t i = 0; i < 3; i++) {
		CHECK(open(nodes[i], O_RDONLY | O_CLOEXEC) == -1 && errno == EACCES);
		CHECK(open(nodes[i], O_RDWR | O_CLOEXEC) == -1 && errno == EACCES);
	}
	puts("Unrelated user denied on all three nodes");
}

static int run(uid_t uid, gid_t group, void (*test)(void))
{
	struct __user_cap_header_struct h = { .version = _LINUX_CAPABILITY_VERSION_3 };
	struct __user_cap_data_struct caps[2] = {};
	pid_t child = fork();
	int status;

	CHECK(child >= 0);
	if (child) {
		CHECK(waitpid(child, &status, 0) == child);
		if (status)
			printf("Child failed, wait status %d\n", status);
		return status != 0;
	}
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	CHECK(!setgroups(group ? 1 : 0, &group));
	CHECK(!setresgid(uid, uid, uid));
	CHECK(!setresuid(uid, uid, uid));
	CHECK(geteuid() == uid && getegid() == uid);
	CHECK(!syscall(SYS_capget, &h, caps));
	for (size_t i = 0; i < 2; i++)
		CHECK(!caps[i].effective && !caps[i].permitted && !caps[i].inheritable);
	test();
	_exit(0);
}

static unsigned int number(const char *s)
{
	char *end;
	unsigned long value = strtoul(s, &end, 10);

	CHECK(!*end && value && value < UINT32_MAX);
	return value;
}

int main(int argc, char **argv)
{
	struct stat st;
	uid_t member, other;
	gid_t group;
	int failed;

	setbuf(stdout, NULL);
	CHECK(argc == 4 && !geteuid());
	group = number(argv[1]);
	member = number(argv[2]);
	other = number(argv[3]);
	CHECK(member != other && member != group && other != group);
	for (size_t i = 0; i < 3; i++) {
		CHECK(!lstat(nodes[i], &st) && S_ISCHR(st.st_mode));
		CHECK(!st.st_uid && st.st_gid == group && (st.st_mode & 07777) == 0660);
	}
	failed = run(other, 0, unrelated);
	failed |= run(member, group, render);
	failed |= run(member, group, kgsl);
	failed |= run(member, group, ion);
	return failed;
}
