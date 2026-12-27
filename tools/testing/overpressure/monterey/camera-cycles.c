// SPDX-License-Identifier: GPL-2.0-only
/* Explicit, bounded Quest A test. Never read, hash or save image rows. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include "camera-meta.h"

#define CONTROL "/sys/class/misc/syncboss0/spi/control/"
#define DT "/sys/firmware/devicetree/base/"
#define TYPE V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
enum { CYCLES = 3, NBUFS = 4, WIDTH = 640, HEIGHT = 481, SIZE = WIDTH * HEIGHT };
static volatile sig_atomic_t interrupted;

struct queue {
	int fd;
	bool streaming;
	const uint8_t *maps[NBUFS];
};

struct session {
	int media, cmd, ctl, events;
	bool probed, initialized, started, closing;
	struct queue q[CAMERAS];
	struct media_entity_desc entities[64];
	unsigned int nent;
	struct media_link_desc changed[CAMERAS * 3];
	unsigned int nlinks;
	struct samples data;
};

static void cancel(int sig)
{
	interrupted = sig;
}

static uint64_t now_us(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		_exit(2);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int read_attr(const char *path, void *buf, int len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	int ret;

	if (fd < 0)
		return -1;
	ret = read(fd, buf, len);
	close(fd);
	return ret;
}

static int number(const char *path)
{
	char buf[32] = {}, *end;
	int len = read_attr(path, buf, sizeof(buf) - 1);
	long val;

	if (len < 1)
		return -1;
	val = strtol(buf, &end, 10);
	if (end == buf || strcmp(end, "\n") || val < 0 || val > 8000000)
		return -1;
	return val;
}

static int set_number(const char *path, int val)
{
	char buf[32];
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	int len = snprintf(buf, sizeof(buf), "%d\n", val);

	if (fd < 0)
		return -1;
	int ret = write(fd, buf, len);

	if (close(fd) || ret != len || number(path) != val)
		return -1;
	return 0;
}

static bool disabled(const char *path)
{
	char buf[16];

	return read_attr(path, buf, sizeof(buf)) == sizeof("disabled") &&
	       !memcmp(buf, "disabled", sizeof("disabled"));
}

static bool board_ok(void)
{
	static const uint8_t id[] = { 0, 0, 0, 8, 0, 0, 0, 12 };
	static const char compat[] = "oculus,monterey-pvt-b-sdc";
	uint8_t buf[64];

	return read_attr(DT "qcom,board-id", buf, sizeof(buf)) == sizeof(id) &&
	       !memcmp(buf, id, sizeof(id)) &&
	       read_attr(DT "compatible", buf, sizeof(buf)) >= (int)sizeof(compat) &&
	       !memcmp(buf, compat, sizeof(compat)) &&
	       disabled(DT "soc@0/ufshc@1da4000/status") &&
	       disabled(DT "soc@0/display-subsystem@c900000/status") &&
	       read_attr(DT "soc@0/pinctrl@3400000/panel-reset-hog/output-high",
			 buf, sizeof(buf)) == 0 &&
	       number(CONTROL "num_cameras") == CAMERAS &&
	       number(CONTROL "spi_max_clk_rate") == 8000000;
}

/* One miscfifo read returns a 3-byte driver prefix and one complete packet. */
static int packet(int fd, uint8_t buf[256])
{
	int n = read(fd, buf, 256);

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return 0;
	if (n < 6 || buf[0] != 1 || buf[1] != 3 || buf[2] || n != 6 + buf[5])
		return -1;
	return n;
}

static int transact(struct session *s, uint8_t type, const uint8_t *arg,
		    uint8_t len, uint8_t reply)
{
	struct pollfd p = { .fd = s->ctl, .events = POLLIN };
	int seq = reply ? number(CONTROL "next_avail_seq_num") : 0;
	uint8_t tx[24] = { type, seq, len }, rx[256];
	uint64_t until = now_us() + 500000;

	if ((interrupted && !s->closing) || (reply && (seq < 1 || seq > 254)) || len > 21)
		return -1;
	if (len)
		memcpy(tx + 3, arg, len);
	if (write(s->cmd, tx, 3 + len) != 3 + len)
		return -1;
	if (!reply)
		return 0;
	while (now_us() < until && (!interrupted || s->closing)) {
		int ret = poll(&p, 1, 20);

		if (!ret || (ret < 0 && errno == EINTR))
			continue;
		if (ret < 0 || p.revents != POLLIN)
			break;
		ret = packet(s->ctl, rx);
		if (ret < 0)
			break;
		if (!ret || rx[4] != seq)
			continue;
		if (rx[3] != reply)
			break;
		if (reply != 125 && rx[5] == 1)
			return rx[6];
		if (reply == 125 && rx[5] == 4 && !(rx[6] | rx[7] | rx[8] | rx[9]))
			return 0;
		break;
	}
	fprintf(stderr, "failed command=%u seq=%d\n", type, seq);
	return -1;
}

static int sensor(struct session *s, int c, uint16_t reg)
{
	uint8_t arg[] = { c, reg & 255, reg >> 8 };

	return transact(s, 51, arg, sizeof(arg), 72);
}

static int group(struct session *s, int op)
{
	const uint8_t count = CAMERAS;

	return transact(s, op, &count, 1, op == 44 || op == 46 ? 0 : 125);
}

static int configure(struct session *s)
{
	const uint8_t bits[] = { 140, 8 }, period[] = { 137, 0x35, 0x82, 0, 0 };

	s->probed = true; /* Even a lost mask reply must unwind the power vote. */
	if (transact(s, 40, NULL, 0, 70) != 15)
		return -1;
	for (int c = 0; c < CAMERAS; c++)
		if (sensor(s, c, 0x300a) != 0x77 || sensor(s, c, 0x300b) != 0x50)
			return -1;
	if (transact(s, 3, bits, sizeof(bits), 125) || group(s, 46))
		return -1;
	s->initialized = true;
	if (usleep(120000))
		return -1;
	for (int c = 0; c < CAMERAS; c++) {
		if (sensor(s, c, 0x3808) != 2 || sensor(s, c, 0x3809) != 128 ||
		    sensor(s, c, 0x380a) != 1 || sensor(s, c, 0x380b) != 224)
			return -1;
	}
	return transact(s, 3, period, sizeof(period), 125);
}

static int start(struct session *s)
{
	const uint8_t tag[] = { 141, 1 };
	uint8_t exposure[21] = {};

	for (int i = 0; i < CAMERAS; i++) {
		exposure[i * 2] = 0xa0; /* 4000 us, LE16 */
		exposure[i * 2 + 1] = 0x0f;
		exposure[8 + i * 2] = 32; /* gain in sixteenths */
		exposure[16 + i] = 1;
	}
	if (transact(s, 3, tag, sizeof(tag), 125))
		return -1;
	s->events = open("/dev/syncboss_stream0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (s->events < 0 || group(s, 44))
		return -1;
	s->started = true;
	return transact(s, 54, exposure, sizeof(exposure), 0);
}

static struct media_entity_desc *entity(struct session *s, const char *name)
{
	for (unsigned int i = 0; i < s->nent; i++)
		if (!strcmp(name, s->entities[i].name))
			return &s->entities[i];
	return NULL;
}

/* Match dev_t. Node numbers need not follow the physical sensor order. */
static int node(struct media_entity_desc *e, const char *kind)
{
	char path[64];
	struct stat st;

	if (!e || !e->dev.major)
		return -1;
	for (int i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "/dev/%s%d", kind, i);
		if (!stat(path, &st) && S_ISCHR(st.st_mode) &&
		    st.st_rdev == makedev(e->dev.major, e->dev.minor))
			return open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	}
	return -1;
}

static int route(struct session *s, struct media_entity_desc *from, int pad,
		 struct media_entity_desc *to, int sink, bool fixed)
{
	struct media_link_desc links[32] = {};
	struct media_links_enum query = { .links = links };

	if (!from || !to || from->links > 32)
		return -1;
	query.entity = from->id;
	if (ioctl(s->media, MEDIA_IOC_ENUM_LINKS, &query))
		return -1;
	for (int i = 0; i < from->links; i++) {
		struct media_link_desc *l = &links[i];

		if (l->source.entity != from->id || l->source.index != pad ||
		    l->sink.entity != to->id || l->sink.index != sink)
			continue;
		if (l->flags & MEDIA_LNK_FL_ENABLED)
			return 0;
		if (fixed || s->nlinks >= CAMERAS * 3)
			return -1;
		s->changed[s->nlinks] = *l;
		l->flags |= MEDIA_LNK_FL_ENABLED;
		if (ioctl(s->media, MEDIA_IOC_SETUP_LINK, l))
			return -1;
		s->nlinks++;
		return 0;
	}
	return -1;
}

static int format(struct media_entity_desc *e, int pad)
{
	struct v4l2_subdev_format f = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = pad,
		.format = { .width = WIDTH, .height = HEIGHT,
			    .code = MEDIA_BUS_FMT_Y8_1X8, .field = V4L2_FIELD_NONE },
	};
	int fd = node(e, "v4l-subdev");

	if (fd < 0)
		return -1;
	int ret = ioctl(fd, VIDIOC_SUBDEV_S_FMT, &f);

	close(fd);
	if (ret || f.format.code != MEDIA_BUS_FMT_Y8_1X8 ||
	    f.format.width != WIDTH || f.format.height != HEIGHT)
		return -1;
	return 0;
}

static int graph(struct session *s, struct media_entity_desc *video[CAMERAS])
{
	struct media_device_info info = {};
	uint32_t id = 0;

	if (ioctl(s->media, MEDIA_IOC_DEVICE_INFO, &info) ||
	    strcmp(info.model, "Qualcomm Camera Subsystem"))
		return -1;
	for (;;) {
		struct media_entity_desc e = { .id = id | MEDIA_ENT_ID_FLAG_NEXT };

		if (ioctl(s->media, MEDIA_IOC_ENUM_ENTITIES, &e)) {
			if (errno != EINVAL)
				return -1;
			break;
		}
		if (e.id <= id || s->nent >= 64)
			return -1;
		s->entities[s->nent++] = e;
		id = e.id;
	}
	for (int c = 0; c < CAMERAS; c++) {
		char names[6][32];
		struct media_entity_desc *path[6];
		int pad = c == 3 ? 2 : 0;

		snprintf(names[0], 32, "syncboss-camera%d", c);
		snprintf(names[1], 32, "msm_csiphy%d", c == 3 ? 2 : c);
		snprintf(names[2], 32, "msm_csid%d", c);
		snprintf(names[3], 32, "msm_ispif%d", c);
		snprintf(names[4], 32, "msm_vfe%d_rdi%d", c / 2, c % 2);
		snprintf(names[5], 32, "msm_vfe%d_video%d", c / 2, c % 2);
		for (int j = 0; j < 6; j++)
			path[j] = entity(s, names[j]);
		if (route(s, path[0], 0, path[1], pad, true) ||
		    route(s, path[1], pad + 1, path[2], 0, false) ||
		    route(s, path[2], 1, path[3], 0, false) ||
		    route(s, path[3], 1, path[4], 0, false) ||
		    route(s, path[4], 1, path[5], 0, true))
			return -1;
		for (int j = 1; j <= 4; j++)
			if (format(path[j], j == 1 ? pad : 0))
				return -1;
		video[c] = path[5];
	}
	return 0;
}

static int queue_buffer(int fd, unsigned int i)
{
	struct v4l2_plane plane = {};
	struct v4l2_buffer b = {
		.type = TYPE, .memory = V4L2_MEMORY_MMAP, .index = i,
		.length = 1, .m.planes = &plane,
	};

	return ioctl(fd, VIDIOC_QBUF, &b);
}

static int prepare(struct queue *q, struct media_entity_desc *e)
{
	struct v4l2_format f = {
		.type = TYPE,
		.fmt.pix_mp = { .width = WIDTH, .height = HEIGHT, .field = V4L2_FIELD_NONE,
				.pixelformat = V4L2_PIX_FMT_GREY, .num_planes = 1 },
	};
	struct v4l2_pix_format_mplane *fmt = &f.fmt.pix_mp;
	struct v4l2_requestbuffers req = {
		.type = TYPE, .memory = V4L2_MEMORY_MMAP, .count = NBUFS,
	};

	q->fd = node(e, "video");
	if (q->fd < 0 || ioctl(q->fd, VIDIOC_S_FMT, &f) ||
	    fmt->width != WIDTH || fmt->height != HEIGHT ||
	    fmt->pixelformat != V4L2_PIX_FMT_GREY || fmt->num_planes != 1 ||
	    fmt->plane_fmt[0].bytesperline != WIDTH || fmt->plane_fmt[0].sizeimage != SIZE)
		return -1;
	if (ioctl(q->fd, VIDIOC_REQBUFS, &req) || req.count != NBUFS)
		return -1;
	for (unsigned int i = 0; i < NBUFS; i++) {
		struct v4l2_plane plane = {};
		struct v4l2_buffer b = {
			.type = TYPE, .memory = V4L2_MEMORY_MMAP, .index = i,
			.length = 1, .m.planes = &plane,
		};

		if (ioctl(q->fd, VIDIOC_QUERYBUF, &b) || plane.length < SIZE)
			return -1;
		/* vb2 DMA-SG can map a prefix. The MMU rounds up to one page. */
		void *map = mmap(NULL, PREFIX, PROT_READ, MAP_SHARED, q->fd, plane.m.mem_offset);

		if (map == MAP_FAILED)
			return -1;
		q->maps[i] = map;
		if (queue_buffer(q->fd, i))
			return -1;
	}
	return 0;
}

static int dequeue(struct session *s, int c)
{
	struct v4l2_plane plane = {};
	struct v4l2_buffer b = {
		.type = TYPE, .memory = V4L2_MEMORY_MMAP, .length = 1, .m.planes = &plane,
	};
	struct queue *q = &s->q[c];
	unsigned int n = s->data.count[c];

	if (ioctl(q->fd, VIDIOC_DQBUF, &b))
		return errno == EAGAIN ? 0 : -1;
	if (b.index >= NBUFS || b.length != 1 || n >= FRAMES || b.sequence != n ||
	    (b.flags & V4L2_BUF_FLAG_ERROR) || plane.data_offset || plane.bytesused != SIZE ||
	    (b.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) != V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC ||
	    b.timestamp.tv_sec < 0 || b.timestamp.tv_usec < 0 || b.timestamp.tv_usec >= 1000000)
		return mismatch("bad V4L2 buffer", c, n);
	uint64_t ts = (uint64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec;

	if (!ts || ts > now_us())
		return mismatch("invalid timestamp", c, n);
	s->data.frames[c][n] = decode(q->maps[b.index], ts);
	s->data.count[c]++;
	return queue_buffer(q->fd, b.index);
}

static int event(struct session *s)
{
	uint8_t buf[256];
	int len = packet(s->events, buf);

	if (len <= 0)
		return len;
	if (buf[3] != 224)
		return 0;
	if (buf[4] || buf[5] != 14 || s->data.npulses >= SETS)
		return -1;
	const uint8_t *p = buf + 6;
	struct pulse *out = &s->data.pulses[s->data.npulses++];

	out->received = now_us();
	out->id = p[13] & 15;
	for (int i = 0; i < 8; i++)
		out->hub_us |= (uint64_t)p[1 + i] << (8 * i);
	for (int i = 0; i < 4; i++)
		out->counter |= (uint32_t)p[9 + i] << (8 * i);
	return 0;
}

static int collect(struct session *s)
{
	struct pollfd p[CAMERAS + 1] = {};
	uint64_t until = now_us() + 8000000;
	int pending = CAMERAS;

	for (int i = 0; i <= CAMERAS; i++) {
		p[i].fd = i == CAMERAS ? s->events : s->q[i].fd;
		p[i].events = POLLIN;
	}
	while (pending && !interrupted && now_us() < until) {
		if (poll(p, CAMERAS + 1, 500) <= 0)
			return -1;
		for (int i = 0; i <= CAMERAS; i++)
			if (p[i].revents & (POLLERR | POLLHUP | POLLNVAL))
				return -1;
		if ((p[CAMERAS].revents & POLLIN) && event(s))
			return -1;
		for (int c = 0; c < CAMERAS; c++) {
			if (!(p[c].revents & POLLIN))
				continue;
			if (dequeue(s, c))
				return -1;
			if (s->data.count[c] == FRAMES) {
				p[c].fd = -1;
				pending--;
			}
		}
	}
	if (pending)
		return -1;
	for (int c = 0; c < CAMERAS; c++)
		if (sensor(s, c, 0x0100) != 1)
			return mismatch("not running", c, FRAMES);
	return 0;
}

/* Check consumer counts. An inactive regulator may retain its nominal load. */
static int idle(bool clocks)
{
	static const struct {
		const char *pattern;
		int count;
	} gates[] = {
		{ "mclk%d_clk_src", CAMERAS },
		{ "camss_mclk%d_clk", CAMERAS },
		{ "camss_csiphy%d_clk", 3 },
		{ "camss_csi%dphytimer_clk", 3 },
	}, supplies[] = {
		{ "camera-power-%d-cam_vio", CAMERAS },
		{ "camera-power-%d-cam_vana", CAMERAS },
		{ "camera-power-%d-cam_vdig", CAMERAS },
	};
	typeof(gates[0]) *patterns = clocks ? gates : supplies;
	size_t groups = clocks ? sizeof(gates) / sizeof(*gates) :
				 sizeof(supplies) / sizeof(*supplies);
	FILE *f = fopen(clocks ? "/sys/kernel/debug/clk/clk_summary" :
			"/sys/kernel/debug/regulator/regulator_summary", "r");
	char line[512], name[80], wanted[80];
	unsigned int found = 0, expected = 0;

	if (!f)
		return -1;
	for (size_t j = 0; j < groups; j++)
		expected |= ((1U << patterns[j].count) - 1) << (j * CAMERAS);
	while (fgets(line, sizeof(line), f)) {
		int enabled, prepared;

		if (sscanf(line, "%79s", name) != 1)
			continue;
		for (size_t j = 0; j < groups; j++) {
			for (int c = 0; c < patterns[j].count; c++) {
				snprintf(wanted, sizeof(wanted), patterns[j].pattern, c);
				if (strcmp(name, wanted))
					continue;
				if (sscanf(line, "%*s %d", &enabled) != 1 || enabled ||
				    (clocks && (sscanf(line, "%*s %*d %d", &prepared) != 1 ||
						prepared))) {
					fclose(f);
					return -1;
				}
				found |= 1U << (j * CAMERAS + c);
			}
		}
	}
	fclose(f);
	return found == expected ? 0 : -1;
}

/* Check only records since this cycle began. Do not echo the kernel log. */
static int health(int fd)
{
	char line[8192];
	bool asleep = false, released = false;

	for (int i = 0; i < 2048; i++) {
		int n = read(fd, line, sizeof(line) - 1);

		if (n < 0 && errno == EAGAIN)
			return asleep && released ? 0 : -1;
		if (n <= 0)
			return -1;
		line[n] = 0;
		if (strstr(line, "SyncBoss is asleep"))
			asleep = true;
		if (strstr(line, "Turning off cameras"))
			released = true;
		if (strstr(line, "WARNING:") || strstr(line, "BUG:") ||
		    strstr(line, "Oops:") || strstr(line, "Unhandled context fault") ||
		    (strstr(line, "arm-smmu") && strstr(line, "fault")) ||
		    ((strstr(line, "qcom-camss") || strstr(line, "oculus_syncboss") ||
		      strstr(line, "VFE:")) && (atoi(line) & 7) <= 4))
			return -1;
	}
	return -1;
}

/* Always attempt every remaining release, including on a lost stop reply. */
static int finish(struct session *s, bool reverse)
{
	int err = 0, type = TYPE;

	s->closing = true;
	if (s->started) {
		err |= group(s, 45);
		err |= usleep(40000);
		for (int c = 0; c < CAMERAS; c++)
			if (sensor(s, c, 0x0100) != 0)
				err = -1;
	}
	for (int i = 0; i < CAMERAS; i++) {
		struct queue *q = &s->q[reverse ? CAMERAS - 1 - i : i];

		if (q->streaming)
			err |= ioctl(q->fd, VIDIOC_STREAMOFF, &type);
		for (int j = 0; j < NBUFS; j++)
			if (q->maps[j])
				err |= munmap((void *)q->maps[j], PREFIX);
		if (q->fd >= 0)
			err |= close(q->fd);
	}
	if (s->initialized)
		err |= group(s, 47);
	if (s->probed)
		err |= transact(s, 41, NULL, 0, 125);
	if (s->events >= 0)
		err |= close(s->events);
	if (s->cmd >= 0)
		err |= close(s->cmd);
	if (s->ctl >= 0)
		err |= close(s->ctl);
	while (s->nlinks)
		err |= ioctl(s->media, MEDIA_IOC_SETUP_LINK, &s->changed[--s->nlinks]);
	return err;
}

static int run_cycle(int media, int index)
{
	struct session s = { .media = media, .ctl = -1, .cmd = -1, .events = -1 };
	struct media_entity_desc *video[CAMERAS];
	int type = TYPE, ret = -1;
	const char *step = "preflight";
	int logfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	for (int c = 0; c < CAMERAS; c++)
		s.q[c].fd = -1;
	if (logfd < 0 || lseek(logfd, 0, SEEK_END) < 0 || idle(true) || idle(false))
		goto done;
	step = "media graph";
	if (graph(&s, video) || interrupted)
		goto done;
	step = "SyncBoss setup";
	s.ctl = open("/dev/syncboss_control0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (s.ctl < 0)
		goto done;
	s.cmd = open("/dev/syncboss0", O_WRONLY | O_CLOEXEC);
	if (s.cmd < 0 || configure(&s))
		goto done;
	step = "prepare buffers";
	for (int c = 0; c < CAMERAS; c++)
		if (interrupted || prepare(&s.q[c], video[c]))
			goto done;
	step = "stream on";
	for (int i = 0; i < CAMERAS; i++) {
		struct queue *q = &s.q[index & 1 ? CAMERAS - 1 - i : i];

		if (interrupted || ioctl(q->fd, VIDIOC_STREAMON, &type))
			goto done;
		q->streaming = true;
	}
	step = "group start";
	if (start(&s))
		goto done;
	step = "collection";
	ret = collect(&s);
done:
	if (ret)
		fprintf(stderr, "cycle=%d failed at %s\n", index + 1, step);
	if (finish(&s, index != 2)) {
		fprintf(stderr, "cycle=%d release failure\n", index + 1);
		ret = -1;
	}
	if (logfd >= 0) {
		if (health(logfd) | idle(true) | idle(false)) {
			fprintf(stderr, "cycle=%d check kernel and power state\n", index + 1);
			ret = -1;
		}
		close(logfd);
	}
	if (ret || interrupted)
		return -1;
	printf("cycle=%d released\n", index + 1);
	return validate(&s.data);
}

int main(int argc, char **argv)
{
	struct sigaction action = { .sa_handler = cancel };
	int media, length, period, ret = 1;

	if (argc != 2 || strcmp(argv[1], "--quest-a-headless-metadata-only")) {
		fprintf(stderr, "Requires supervised Quest A headless camera test\n");
		return 2;
	}
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
	    sigaction(SIGHUP, &action, NULL) || sigaction(SIGALRM, &action, NULL) ||
	    sigaction(SIGPIPE, &action, NULL) || !board_ok())
		return 2;
	media = open("/dev/media0", O_RDWR | O_CLOEXEC);
	if (media < 0)
		return 2;
	if (flock(media, LOCK_EX | LOCK_NB)) {
		close(media);
		return 2;
	}
	alarm(45);
	length = number(CONTROL "transaction_length");
	period = number(CONTROL "transaction_period_us");
	if (length < 0 || period < 0 || interrupted)
		goto out;
	if (set_number(CONTROL "transaction_length", 248) ||
	    set_number(CONTROL "transaction_period_us", 1000))
		goto restore;
	for (int i = 0; i < CYCLES; i++)
		if (interrupted || run_cycle(media, i))
			goto restore;
	ret = 0;
restore:
	if (set_number(CONTROL "transaction_period_us", period))
		ret = 1;
	if (set_number(CONTROL "transaction_length", length))
		ret = 1;
out:
	close(media);
	alarm(0);
	if (ret || interrupted)
		return 1;
	puts("three camera metadata cycles passed");
	return fflush(stdout) || ferror(stdout) || interrupted ? 1 : 0;
}
