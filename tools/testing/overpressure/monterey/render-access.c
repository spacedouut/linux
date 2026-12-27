// SPDX-License-Identifier: GPL-2.0-only
/* Isolated RAM tests only. See main() for the root and account probes. */
#include <drm/msm_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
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

static void ion_buffer(unsigned int flags)
{
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };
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
	a.flags = flags | (1U << 31);
	CHECK(ioctl(fd, ION_IOC_ALLOC, &a) == -1 && errno == EOPNOTSUPP);
	a.flags = flags;
	CHECK(!ioctl(fd, ION_IOC_ALLOC, &a));
	share.handle = a.handle;
	CHECK(!ioctl(fd, ION_IOC_SHARE, &share));
	CHECK(!ioctl(fd, ION_IOC_FREE, &a.handle));

	kgsl = open(nodes[1], O_RDWR | O_CLOEXEC);
	CHECK(kgsl >= 0);
	db.fd = share.fd;
	CHECK(!ioctl(kgsl, IOCTL_KGSL_GPUOBJ_IMPORT, &import));
	CHECK(!ioctl(share.fd, DMA_BUF_IOCTL_SYNC, &sync));
	check_page(share.fd, 0);
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
	CHECK(!ioctl(share.fd, DMA_BUF_IOCTL_SYNC, &sync));
	CHECK(!ioctl(fd, ION_IOC_SYNC, &share));
	close(fd);
	close(share.fd);
	info.id = import.id;
	CHECK(!ioctl(kgsl, IOCTL_KGSL_GPUOBJ_INFO, &info) && info.size == 4096 && info.gpuaddr);
	close(kgsl);
	printf("ION flags %#x share, KGSL import, mmap and sync OK\n", flags);
}

static void ion(void)
{
	ion_buffer(0);
	ion_buffer(ION_FLAG_CACHED);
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

/* Two independent KGSL files should get the same VA in different tables. */
struct client {
	int fd;
	uint32_t ctx, id, timestamp, expected;
	uint64_t addr;
	uint32_t *page;
	bool user_ts;
};

static void client_open(struct client *c, uint32_t guard)
{
	struct kgsl_drawctxt_create q = { .flags = KGSL_CONTEXT_PER_CONTEXT_TS };
	struct kgsl_gpuobj_alloc a = { .size = 4096 };
	struct kgsl_gpuobj_info info = {};

	if (c->user_ts)
		q.flags |= KGSL_CONTEXT_USER_GENERATED_TS;
	c->fd = open(nodes[1], O_RDWR | O_CLOEXEC);
	CHECK(c->fd >= 0);
	CHECK(!ioctl(c->fd, IOCTL_KGSL_DRAWCTXT_CREATE, &q) && q.drawctxt_id);
	c->ctx = q.drawctxt_id;
	CHECK(!ioctl(c->fd, IOCTL_KGSL_GPUOBJ_ALLOC, &a) && a.id);
	c->id = a.id;
	info.id = a.id;
	CHECK(!ioctl(c->fd, IOCTL_KGSL_GPUOBJ_INFO, &info));
	CHECK(info.size == 4096 && info.gpuaddr);
	c->addr = info.gpuaddr;
	c->page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd,
		       (off_t)c->id * 4096);
	CHECK(c->page != MAP_FAILED);
	for (unsigned int i = 0; i < 1024; i++)
		c->page[i] = guard ^ i;
	c->expected = guard ^ 512;
}

static void client_write(struct client *c, uint32_t value)
{
	struct kgsl_command_object ib = {
		.gpuaddr = c->addr, .size = 16, .flags = KGSL_CMDLIST_IB, .id = c->id,
	};
	struct kgsl_gpu_command cmd = {
		.cmdlist = (uintptr_t)&ib, .numcmds = 1, .cmdsize = sizeof(ib),
		.context_id = c->ctx, .flags = KGSL_CMDBATCH_CTX_SWITCH,
	};
	struct kgsl_timestamp_event event = {
		.type = KGSL_TIMESTAMP_EVENT_FENCE, .context_id = c->ctx,
		.timestamp = c->timestamp + 1,
	};
	struct kgsl_device_waittimestamp_ctxtid wait = {
		.context_id = c->ctx, .timestamp = event.timestamp, .timeout = 2000,
	};
	struct kgsl_cmdstream_readtimestamp_ctxtid read_ts = {
		.context_id = c->ctx, .type = KGSL_TIMESTAMP_RETIRED,
	};
	struct kgsl_cmd_syncpoint_timestamp ts = { .context_id = c->ctx };
	struct kgsl_command_syncpoint sync = {
		.type = KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP,
		.priv = (uintptr_t)&ts, .size = sizeof(ts),
	};
	struct sync_file_info info = {};
	struct pollfd pfd = { .fd = -1, .events = POLLIN };
	uint64_t target = c->addr + 2048;

	/* A5xx CP_MEM_WRITE of one word within our own page. */
	c->page[0] = 0x703d8003;
	c->page[1] = target;
	c->page[2] = target >> 32;
	c->page[3] = value;
	__sync_synchronize();
	if (!c->timestamp) {
		ib.size = 4100;
		CHECK(ioctl(c->fd, IOCTL_KGSL_GPU_COMMAND, &cmd) == -1 && errno == EINVAL);
		ib.size = 16;
	} else {
		cmd.synclist = (uintptr_t)&sync;
		cmd.syncsize = sizeof(sync);
		cmd.numsyncs = 1;
		/* The next timestamp cannot be a dependency of this job. */
		ts.timestamp = event.timestamp;
		CHECK(ioctl(c->fd, IOCTL_KGSL_GPU_COMMAND, &cmd) == -1 && errno == EINVAL);
		ts.timestamp = c->timestamp;
	}
	event.priv = &pfd.fd;
	event.len = sizeof(pfd.fd);
	if (c->user_ts) {
		cmd.timestamp = event.timestamp;
		CHECK(!ioctl(c->fd, IOCTL_KGSL_TIMESTAMP_EVENT, &event) && pfd.fd >= 0);
		CHECK(!poll(&pfd, 1, 0));
	} else {
		CHECK(ioctl(c->fd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wait) == -1 &&
		      errno == EINVAL);
		CHECK(ioctl(c->fd, IOCTL_KGSL_TIMESTAMP_EVENT, &event) == -1 &&
		      errno == EINVAL && pfd.fd == -1);
	}
	CHECK(!ioctl(c->fd, IOCTL_KGSL_GPU_COMMAND, &cmd));
	CHECK(cmd.timestamp == event.timestamp);
	if (!c->user_ts)
		CHECK(!ioctl(c->fd, IOCTL_KGSL_TIMESTAMP_EVENT, &event) && pfd.fd >= 0);
	CHECK(poll(&pfd, 1, 3000) == 1 && pfd.revents == POLLIN);
	CHECK(!ioctl(pfd.fd, SYNC_IOC_FILE_INFO, &info) && info.status == 1);
	CHECK(!close(pfd.fd));
	CHECK(!ioctl(c->fd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wait));
	CHECK(!ioctl(c->fd, IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID, &read_ts));
	CHECK(read_ts.timestamp == cmd.timestamp);
	__sync_synchronize();
	c->timestamp = cmd.timestamp;
	c->expected = value;
}

static void submit_pair(void)
{
	const uint32_t guards[] = { 0x13579bdf, 0x2468ace0 };
	struct client c[2] = { [1].user_ts = true };

	for (unsigned int i = 0; i < 2; i++)
		client_open(&c[i], guards[i]);
	CHECK(c[0].addr == c[1].addr);
	for (unsigned int n = 0; n < 8; n++) {
		if (n == 4)
			usleep(900000);
		client_write(&c[n % 2], 0x54000000 + n);
		for (unsigned int i = 0; i < 2; i++) {
			CHECK(c[i].page[512] == c[i].expected);
			for (unsigned int j = 4; j < 1024; j++)
				if (j != 512)
					CHECK(c[i].page[j] == (guards[i] ^ j));
		}
	}
	for (unsigned int i = 0; i < 2; i++) {
		struct kgsl_gpuobj_free release = { .id = c[i].id };
		struct kgsl_drawctxt_destroy destroy = { .drawctxt_id = c[i].ctx };

		CHECK(!munmap(c[i].page, 4096));
		CHECK(!ioctl(c[i].fd, IOCTL_KGSL_GPUOBJ_FREE, &release));
		CHECK(!ioctl(c[i].fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &destroy));
		CHECK(!close(c[i].fd));
	}
	puts("KGSL two private opens, 8 same-VA writes, fences and guards OK");
}

static bool submit;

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
	if (!submit) {
		cmd.context_id = q.drawctxt_id;
		CHECK(ioctl(fd, IOCTL_KGSL_GPU_COMMAND, &cmd) == -1 && errno == EPERM);
		CHECK(ioctl(fd, IOCTL_KGSL_TIMESTAMP_EVENT, &event) == -1 && errno == EPERM);
	}
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(ioctl(fd, IOCTL_KGSL_GPU_COMMAND, &cmd) == -1 && errno == EPERM);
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
	puts("KGSL properties, context, mmap OK, inherited fd denied");
	if (submit)
		submit_pair();
	else
		puts("KGSL submission and fence denied");
}

static void unrelated(void)
{
	for (size_t i = 0; i < 3; i++) {
		CHECK(open(nodes[i], O_RDONLY | O_CLOEXEC) == -1 && errno == EACCES);
		CHECK(open(nodes[i], O_RDWR | O_CLOEXEC) == -1 && errno == EACCES);
	}
	puts("Unrelated user denied on all three nodes");
}

static void check_unprivileged(void)
{
	struct __user_cap_header_struct h = { .version = _LINUX_CAPABILITY_VERSION_3 };
	struct __user_cap_data_struct caps[2] = {};

	CHECK(getuid() && geteuid());
	CHECK(!syscall(SYS_capget, &h, caps));
	for (size_t i = 0; i < 2; i++)
		CHECK(!caps[i].effective && !caps[i].permitted && !caps[i].inheritable);
	alarm(30);
}

static int run(uid_t uid, gid_t group, void (*test)(void))
{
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
	check_unprivileged();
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
	/* Installed account via setpriv. Check access and capabilities in place. */
	if (argc == 2 && !strcmp(argv[1], "--member-submit")) {
		CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
		check_unprivileged();
		submit = true;
		render();
		ion();
		kgsl();
		return 0;
	}

	/* Root harness takes RENDER_GID MEMBER_UID OTHER_UID [--submit]. */
	submit = argc == 5 && !strcmp(argv[4], "--submit");
	CHECK((argc == 4 || submit) && !geteuid());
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
