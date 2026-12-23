// SPDX-License-Identifier: GPL-2.0-only
/* Capture one monochrome still on an otherwise idle Monterey media graph. */
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "../../../../include/uapi/linux/monterey-camera.h"

#define WIDTH 640
#define HEIGHT 481
#define IMAGE_ROWS (HEIGHT - 1)
#define BUFS 4
#define TYPE V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE

static int media;
static int video = -1;
static struct media_link_desc links[3];
static int enabled;

static void fail(const char *what)
{
	perror(what);
	exit(EXIT_FAILURE);
}

static void check(int fd, unsigned long op, void *arg, const char *what)
{
	if (ioctl(fd, op, arg) < 0)
		fail(what);
}

static struct media_entity_desc entity(const char *format, int index)
{
	struct media_entity_desc e = { 0 };
	char name[64];

	snprintf(name, sizeof(name), format, index);
	do {
		e.id |= MEDIA_ENT_ID_FLAG_NEXT;
		check(media, MEDIA_IOC_ENUM_ENTITIES, &e, name);
	} while (strcmp(name, e.name));
	return e;
}

static int node(struct media_entity_desc e, const char *prefix)
{
	struct stat st;
	char path[80];
	int i, fd;

	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "/dev/%s%d", prefix, i);
		if (!stat(path, &st) && S_ISCHR(st.st_mode) &&
		    st.st_rdev == makedev(e.dev.major, e.dev.minor)) {
			printf("Opening %s\n", e.name);
			fd = open(path, O_RDWR | O_NONBLOCK);
			if (fd < 0)
				fail(path);
			return fd;
		}
	}
	fprintf(stderr, "Missing device for %s\n", e.name);
	exit(EXIT_FAILURE);
}

static void disconnect(void)
{
	/* Release the streaming queue before removing its links on errors. */
	if (video >= 0)
		close(video);
	while (enabled) {
		struct media_link_desc *link = &links[--enabled];

		link->flags = 0;
		if (ioctl(media, MEDIA_IOC_SETUP_LINK, link))
			perror("Disconnect");
	}
}

static void connect_nodes(struct media_entity_desc from, int pad,
			  struct media_entity_desc to)
{
	struct media_link_desc *link = &links[enabled];

	link->source.entity = from.id;
	link->source.index = pad;
	link->sink.entity = to.id;
	link->flags = MEDIA_LNK_FL_ENABLED;
	check(media, MEDIA_IOC_SETUP_LINK, link, from.name);
	enabled++;
}

static void set_format(struct media_entity_desc e, int pad)
{
	int fd = node(e, "v4l-subdev");
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = pad,
		.format = { .width = WIDTH, .height = HEIGHT,
			    .code = MEDIA_BUS_FMT_Y8_1X8, .field = V4L2_FIELD_NONE },
	};

	check(fd, VIDIOC_SUBDEV_S_FMT, &fmt, "Set input format");
	for (int i = 0; i <= 1; i++) {
		fmt.pad = pad + i;
		check(fd, VIDIOC_SUBDEV_G_FMT, &fmt, "Get pad format");
		if (fmt.format.code != MEDIA_BUS_FMT_Y8_1X8 ||
		    fmt.format.width != WIDTH || fmt.format.height != HEIGHT) {
			fprintf(stderr, "%s pad %u returned %ux%u code %#x\n",
				e.name, fmt.pad, fmt.format.width, fmt.format.height,
				fmt.format.code);
			exit(EXIT_FAILURE);
		}
	}
	close(fd);
}

static void save(const char *path, const unsigned char *data, unsigned int stride)
{
	FILE *out = fopen(path, "wx");

	if (!out)
		fail(path);
	fprintf(out, "P5\n%d %d\n255\n", WIDTH, IMAGE_ROWS);
	for (int y = 1; y < HEIGHT; y++)
		if (fwrite(data + y * stride, 1, WIDTH, out) != WIDTH)
			fail("Write image");
	if (fclose(out))
		fail("Close image");
}

static int grab(int fd, unsigned int stride, const char *path)
{
	struct v4l2_requestbuffers req = { .type = TYPE, .memory = V4L2_MEMORY_MMAP,
					   .count = BUFS };
	struct v4l2_plane plane = { 0 };
	struct v4l2_buffer buf = { .type = TYPE, .memory = V4L2_MEMORY_MMAP,
				   .m.planes = &plane, .length = 1 };
	struct pollfd wait = { .fd = fd, .events = POLLIN };
	enum v4l2_buf_type type = TYPE;
	void *map[BUFS];
	unsigned int size[BUFS];
	unsigned char *best = calloc(HEIGHT, stride);
	unsigned int score = 0, sequence = 0;
	int i, result = 1, valid = 0;

	if (!best)
		fail("Allocate image");

	check(fd, VIDIOC_REQBUFS, &req, "Request buffers");
	if (req.count < 3 || req.count > BUFS) {
		free(best);
		return 1;
	}
	for (buf.index = 0; buf.index < req.count; buf.index++) {
		check(fd, VIDIOC_QUERYBUF, &buf, "Query buffer");
		size[buf.index] = plane.length;
		map[buf.index] = mmap(NULL, plane.length, PROT_READ | PROT_WRITE,
				      MAP_SHARED, fd, plane.m.mem_offset);
		if (map[buf.index] == MAP_FAILED)
			fail("Map buffer");
		check(fd, VIDIOC_QBUF, &buf, "Queue buffer");
	}
	puts("Starting capture");
	check(fd, VIDIOC_STREAMON, &type, "Start");
	for (i = 0; i < 14; i++) {
		if (poll(&wait, 1, 1500) <= 0 || !(wait.revents & POLLIN)) {
			fprintf(stderr, "No frame at %d, events %#x\n", i, wait.revents);
			break;
		}
		if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
			perror("Dequeue");
			break;
		}
		if (buf.index >= req.count || plane.bytesused > size[buf.index])
			break;
		if (i >= 6 && !(buf.flags & V4L2_BUF_FLAG_ERROR) &&
		    plane.bytesused >= stride * HEIGHT) {
			const unsigned char *pixels = map[buf.index];
			unsigned int light = 0;

			/* The hub alternates short and long exposure frames. */
			for (unsigned int y = 1; y < HEIGHT; y += 8)
				for (unsigned int x = 0; x < WIDTH; x += 8)
					light += pixels[y * stride + x];
			printf("Frame %u mean %u\n", buf.sequence, light / 4800);
			if (!valid || light > score) {
				valid = 1;
				memcpy(best, pixels, stride * HEIGHT);
				score = light;
				sequence = buf.sequence;
			}
		}
		check(fd, VIDIOC_QBUF, &buf, "Recycle");
	}
	check(fd, VIDIOC_STREAMOFF, &type, "Stop");
	if (valid && i == 14) {
		save(path, best, stride);
		printf("Saved frame %u\n", sequence);
		result = 0;
	}
	free(best);
	for (unsigned int i = 0; i < req.count; i++)
		munmap(map[i], size[i]);
	return result;
}

int main(int argc, char **argv)
{
	struct media_entity_desc phy, csid, ispif, vfe;
	struct v4l2_format fmt = { .type = TYPE };
	struct v4l2_pix_format_mplane *pix = &fmt.fmt.pix_mp;
	struct v4l2_control group = { .id = V4L2_CID_MONTEREY_GROUP_START };
	int array, n, ret = 0;

	setbuf(stdout, NULL);
	umask(077);
	if ((argc != 2 && argc != 3) || strlen(argv[1]) != 1 ||
	    argv[1][0] < '0' || argv[1][0] > '3') {
		fprintf(stderr, "Usage: still 0|1|2|3 [new-file.pgm]\n");
		return 2;
	}
	n = argv[1][0] - '0';
	media = open("/dev/media0", O_RDWR);
	if (media < 0)
		fail("/dev/media0");
	atexit(disconnect);
	entity("monterey-ov7251-%d", n);
	phy = entity("msm_csiphy%d", n == 3 ? 2 : n);
	csid = entity("msm_csid%d", n);
	ispif = entity("msm_ispif%d", n);
	vfe = entity("msm_vfe0_rdi%d", 0);
	connect_nodes(phy, n == 3 ? 3 : 1, csid);
	connect_nodes(csid, 1, ispif);
	connect_nodes(ispif, 1, vfe);
	set_format(phy, n == 3 ? 2 : 0);
	set_format(csid, 0);
	set_format(ispif, 0);
	set_format(vfe, 0);
	video = node(entity("msm_vfe0_video%d", 0), "video");
	pix->width = WIDTH;
	pix->height = HEIGHT;
	pix->pixelformat = V4L2_PIX_FMT_GREY;
	pix->field = V4L2_FIELD_NONE;
	check(video, VIDIOC_S_FMT, &fmt, "Set video format");
	printf("Camera %d: %ux%u, stride %u, buffer %u\n", n, pix->width, pix->height,
	       pix->plane_fmt[0].bytesperline, pix->plane_fmt[0].sizeimage);
	if (pix->pixelformat != V4L2_PIX_FMT_GREY || pix->width != WIDTH ||
	    pix->height != HEIGHT || pix->num_planes != 1 ||
	    pix->plane_fmt[0].bytesperline < WIDTH || pix->plane_fmt[0].bytesperline > 8192)
		ret = 1;
	else if (argc == 3) {
		array = node(entity("monterey-ov7251-%d", 0), "v4l-subdev");
		check(array, VIDIOC_S_CTRL, &group, "Select single receiver");
		close(array);
		ret = grab(video, pix->plane_fmt[0].bytesperline, argv[2]);
	}
	return ret;
}
