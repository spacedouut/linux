// SPDX-License-Identifier: GPL-2.0-only
/* Concurrent, no-image V4L2 streaming check for the four Monterey cameras. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/media.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "../../../../include/uapi/linux/monterey-camera.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define CAMERAS 4
#define WIDTH 640
#define HEIGHT 481 /* Hub metadata header followed by 480 image rows. */
#define IMAGE_ROWS (HEIGHT - 1)
#define BUFS 4
#define MAX_RUN_SECONDS 60
#define MAX_TIMESTAMPS (MAX_RUN_SECONDS * 64 + BUFS)
#define MAX_SPREAD_NS UINT64_C(8000000)
#define FRAME_COUNTER 89
#define TYPE V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE

struct metadata {
	uint16_t exposure;
	uint8_t gain;
	uint8_t id;
	uint8_t tag;
};

struct camera {
	unsigned int sensor;
	unsigned int phy_id;
	unsigned int phy_format_pad;
	unsigned int phy_source_pad;
	unsigned int vfe_id;
	unsigned int rdi_id;
	struct media_entity_desc sensor_node;
	struct media_entity_desc phy;
	struct media_entity_desc csid;
	struct media_entity_desc ispif;
	struct media_entity_desc vfe;
	struct media_entity_desc video;
	int fd;
	bool streaming;
	unsigned int stride;
	unsigned int sizeimage;
	unsigned int buffer_count;
	void *map[BUFS];
	size_t map_size[BUFS];
	uint64_t *timestamps;
	uint8_t counters[MAX_TIMESTAMPS];
	struct metadata meta[MAX_TIMESTAMPS];
	unsigned int counter_jumps;
	size_t timestamp_count;
	bool timestamp_overflow;
	uint64_t dequeued;
	uint64_t valid_frames;
	uint64_t error_frames;
	uint64_t short_frames;
	uint64_t sequence_gaps;
	uint64_t duplicate_sequences;
	uint32_t first_sequence;
	uint32_t last_sequence;
	bool have_sequence;
	unsigned int monotonic_timestamps;
	unsigned int timestamp_flags_other;
	uint64_t first_timestamp;
	uint64_t last_timestamp;
	bool have_timestamp;
	size_t min_payload;
	size_t max_payload;
	uint64_t total_payload;
	uint64_t first_hash;
	uint64_t last_hash;
	uint64_t previous_hash;
	uint64_t changed_hashes;
	uint64_t first_header_hash;
	uint64_t last_header_hash;
	uint64_t pixel_sum;
	uint64_t pixel_count;
	unsigned int min_pixel;
	unsigned int max_pixel;
};

static int media_fd = -1;
static int array_fd = -1;
static struct media_link_desc links[CAMERAS * 3];
static unsigned int link_count;
static struct camera cameras[CAMERAS];
static volatile sig_atomic_t stop_requested;

static int set_group_start(int enable)
{
	struct v4l2_control ctrl = {
		.id = V4L2_CID_MONTEREY_GROUP_START,
		.value = enable,
	};

	if (ioctl(array_fd, VIDIOC_S_CTRL, &ctrl)) {
		perror("Set synchronized array start");
		return -1;
	}
	return 0;
}

static void on_signal(int sig)
{
	(void)sig;
	stop_requested = 1;
}

static int ioctl_checked(int fd, unsigned long request, void *arg,
			 const char *what)
{
	if (ioctl(fd, request, arg) < 0) {
		fprintf(stderr, "quad-stream: %s: %s\n", what, strerror(errno));
		return -1;
	}
	return 0;
}

static int find_entity(const char *name, struct media_entity_desc *entity)
{
	struct media_entity_desc e = { 0 };

	for (;;) {
		e.id |= MEDIA_ENT_ID_FLAG_NEXT;
		if (ioctl(media_fd, MEDIA_IOC_ENUM_ENTITIES, &e) < 0) {
			fprintf(stderr, "quad-stream: cannot find media entity '%s': %s\n",
				name, strerror(errno));
			return -1;
		}
		if (!strcmp(name, e.name)) {
			*entity = e;
			return 0;
		}
	}
}

static int open_entity_node(const struct media_entity_desc *entity,
			    const char *prefix)
{
	struct stat st;
	char path[80];
	unsigned int i;

	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "/dev/%s%u", prefix, i);
		if (stat(path, &st) || !S_ISCHR(st.st_mode) ||
		    st.st_rdev != makedev(entity->dev.major, entity->dev.minor))
			continue;
		return open(path, O_RDWR | O_NONBLOCK);
	}

	fprintf(stderr, "quad-stream: no /dev/%sN node for %s\n",
		prefix, entity->name);
	errno = ENODEV;
	return -1;
}

static int connect_nodes(const struct media_entity_desc *from,
			 unsigned int source_pad,
			 const struct media_entity_desc *to,
			 unsigned int sink_pad)
{
	struct media_link_desc *link;

	if (link_count >= sizeof(links) / sizeof(links[0])) {
		fprintf(stderr, "quad-stream: internal link table overflow\n");
		return -1;
	}
	link = &links[link_count];
	memset(link, 0, sizeof(*link));
	link->source.entity = from->id;
	link->source.index = source_pad;
	link->sink.entity = to->id;
	link->sink.index = sink_pad;
	link->flags = MEDIA_LNK_FL_ENABLED;
	if (ioctl_checked(media_fd, MEDIA_IOC_SETUP_LINK, link, from->name))
		return -1;
	link_count++;
	return 0;
}

static int set_subdev_format(const struct media_entity_desc *entity,
			     unsigned int first_pad)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = first_pad,
		.format = {
			.width = WIDTH,
			.height = HEIGHT,
			.code = MEDIA_BUS_FMT_Y8_1X8,
			.field = V4L2_FIELD_NONE,
		},
	};
	unsigned int pad;
	int fd = open_entity_node(entity, "v4l-subdev");
	int ret = -1;

	if (fd < 0) {
		fprintf(stderr, "quad-stream: open %s: %s\n",
			entity->name, strerror(errno));
		return -1;
	}
	if (ioctl_checked(fd, VIDIOC_SUBDEV_S_FMT, &fmt, "set subdev format"))
		goto out;
	for (pad = first_pad; pad <= first_pad + 1; pad++) {
		fmt.pad = pad;
		if (ioctl_checked(fd, VIDIOC_SUBDEV_G_FMT, &fmt,
				  "get subdev format"))
			goto out;
		if (fmt.format.code != MEDIA_BUS_FMT_Y8_1X8 ||
		    fmt.format.width != WIDTH || fmt.format.height != HEIGHT) {
			fprintf(stderr,
				"quad-stream: %s pad %u returned %ux%u code %#x\n",
				entity->name, pad, fmt.format.width, fmt.format.height,
				fmt.format.code);
			goto out;
		}
	}
	ret = 0;
out:
	close(fd);
	return ret;
}

static int configure_camera(struct camera *cam)
{
	char name[64];
	struct v4l2_format fmt = { .type = TYPE };
	struct v4l2_pix_format_mplane *pix = &fmt.fmt.pix_mp;

	snprintf(name, sizeof(name), "monterey-ov7251-%u", cam->sensor);
	if (find_entity(name, &cam->sensor_node))
		return -1;
	snprintf(name, sizeof(name), "msm_csiphy%u", cam->phy_id);
	if (find_entity(name, &cam->phy))
		return -1;
	snprintf(name, sizeof(name), "msm_csid%u", cam->sensor);
	if (find_entity(name, &cam->csid))
		return -1;
	snprintf(name, sizeof(name), "msm_ispif%u", cam->sensor);
	if (find_entity(name, &cam->ispif))
		return -1;
	snprintf(name, sizeof(name), "msm_vfe%u_rdi%u", cam->vfe_id,
		 cam->rdi_id);
	if (find_entity(name, &cam->vfe))
		return -1;
	snprintf(name, sizeof(name), "msm_vfe%u_video%u", cam->vfe_id,
		 cam->rdi_id);
	if (find_entity(name, &cam->video))
		return -1;

	if (connect_nodes(&cam->phy, cam->phy_source_pad, &cam->csid, 0) ||
	    connect_nodes(&cam->csid, 1, &cam->ispif, 0) ||
	    connect_nodes(&cam->ispif, 1, &cam->vfe, 0))
		return -1;

	if (set_subdev_format(&cam->phy, cam->phy_format_pad) ||
	    set_subdev_format(&cam->csid, 0) ||
	    set_subdev_format(&cam->ispif, 0) ||
	    set_subdev_format(&cam->vfe, 0))
		return -1;

	cam->fd = open_entity_node(&cam->video, "video");
	if (cam->fd < 0) {
		fprintf(stderr, "quad-stream: open %s: %s\n",
			cam->video.name, strerror(errno));
		return -1;
	}
	pix->width = WIDTH;
	pix->height = HEIGHT;
	pix->pixelformat = V4L2_PIX_FMT_GREY;
	pix->field = V4L2_FIELD_NONE;
	if (ioctl_checked(cam->fd, VIDIOC_S_FMT, &fmt, "set video format"))
		return -1;
	if (pix->pixelformat != V4L2_PIX_FMT_GREY || pix->width != WIDTH ||
	    pix->height != HEIGHT || pix->num_planes != 1 ||
	    pix->plane_fmt[0].bytesperline < WIDTH ||
	    pix->plane_fmt[0].bytesperline > 8192 ||
	    pix->plane_fmt[0].sizeimage <
		pix->plane_fmt[0].bytesperline * HEIGHT) {
		fprintf(stderr,
			"quad-stream: %s returned format %ux%u, fourcc %#x, "
			"planes %u, stride %u, size %u\n",
			cam->video.name, pix->width, pix->height, pix->pixelformat,
			pix->num_planes, pix->plane_fmt[0].bytesperline,
			pix->plane_fmt[0].sizeimage);
		return -1;
	}
	cam->stride = pix->plane_fmt[0].bytesperline;
	cam->sizeimage = pix->plane_fmt[0].sizeimage;
	cam->min_payload = SIZE_MAX;
	cam->min_pixel = 255;
	printf("sensor %u -> PHY%u/CSID%u/ISPIF%u -> VFE%u RDI%u: "
	       "%ux%u Y8, stride %u, image buffer %u\n",
	       cam->sensor, cam->phy_id, cam->sensor, cam->sensor, cam->vfe_id,
	       cam->rdi_id, pix->width, pix->height, cam->stride, cam->sizeimage);
	return 0;
}

static int queue_buffer(struct camera *cam, unsigned int index)
{
	struct v4l2_plane plane = { .length = cam->map_size[index] };
	struct v4l2_buffer buf = {
		.type = TYPE,
		.memory = V4L2_MEMORY_MMAP,
		.index = index,
		.m.planes = &plane,
		.length = 1,
	};

	return ioctl_checked(cam->fd, VIDIOC_QBUF, &buf, "queue buffer");
}

static int prepare_buffers(struct camera *cam)
{
	struct v4l2_requestbuffers req = {
		.type = TYPE,
		.memory = V4L2_MEMORY_MMAP,
		.count = BUFS,
	};
	unsigned int i;

	if (ioctl_checked(cam->fd, VIDIOC_REQBUFS, &req, "request buffers"))
		return -1;
	cam->buffer_count = req.count;
	if (req.count < 3 || req.count > BUFS) {
		fprintf(stderr, "quad-stream: %s provided %u buffers, need 3 or 4\n",
			cam->video.name, req.count);
		return -1;
	}
	for (i = 0; i < req.count; i++) {
		struct v4l2_plane plane = { 0 };
		struct v4l2_buffer buf = {
			.type = TYPE,
			.memory = V4L2_MEMORY_MMAP,
			.index = i,
			.m.planes = &plane,
			.length = 1,
		};

		if (ioctl_checked(cam->fd, VIDIOC_QUERYBUF, &buf, "query buffer"))
			return -1;
		if (plane.length < cam->stride * HEIGHT) {
			fprintf(stderr, "quad-stream: %s buffer %u is too small (%u)\n",
				cam->video.name, i, plane.length);
			return -1;
		}
		cam->map_size[i] = plane.length;
		cam->map[i] = mmap(NULL, plane.length, PROT_READ | PROT_WRITE,
				   MAP_SHARED, cam->fd, plane.m.mem_offset);
		if (cam->map[i] == MAP_FAILED) {
			cam->map[i] = NULL;
			fprintf(stderr, "quad-stream: mmap %s buffer %u: %s\n",
				cam->video.name, i, strerror(errno));
			return -1;
		}
		if (queue_buffer(cam, i))
			return -1;
	}
	cam->timestamps = calloc(MAX_TIMESTAMPS, sizeof(*cam->timestamps));
	if (!cam->timestamps) {
		fprintf(stderr, "quad-stream: timestamp allocation: %s\n",
			strerror(errno));
		return -1;
	}
	return 0;
}

static uint64_t hash_bytes(uint64_t hash, const unsigned char *data,
			   size_t length)
{
	size_t i;

	for (i = 0; i < length; i++) {
		hash ^= data[i];
		hash *= UINT64_C(1099511628211);
	}
	return hash;
}

static void record_payload(struct camera *cam, const unsigned char *data,
			   size_t bytesused)
{
	uint64_t active_hash = UINT64_C(14695981039346656037);
	uint64_t header_hash = UINT64_C(14695981039346656037);
	unsigned int y, x;

	header_hash = hash_bytes(header_hash, data, WIDTH);
	/* Sample the image so a slow CPU can still recycle four queues. */
	for (y = 1; y < HEIGHT; y += 8) {
		const unsigned char *row = data + (size_t)y * cam->stride;

		for (x = 0; x < WIDTH; x += 8) {
			unsigned int pixel = row[x];

			active_hash = (active_hash ^ pixel) * UINT64_C(1099511628211);
			if (pixel < cam->min_pixel)
				cam->min_pixel = pixel;
			if (pixel > cam->max_pixel)
				cam->max_pixel = pixel;
			cam->pixel_sum += pixel;
			cam->pixel_count++;
		}
	}
	if (!cam->valid_frames) {
		cam->first_hash = active_hash;
		cam->first_header_hash = header_hash;
	} else if (active_hash != cam->previous_hash) {
		cam->changed_hashes++;
	}
	cam->last_hash = active_hash;
	cam->previous_hash = active_hash;
	cam->last_header_hash = header_hash;
	cam->valid_frames++;
	cam->total_payload += bytesused;
	if (bytesused < cam->min_payload)
		cam->min_payload = bytesused;
	if (bytesused > cam->max_payload)
		cam->max_payload = bytesused;
}

static uint64_t monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts)) {
		fprintf(stderr, "quad-stream: clock_gettime: %s\n", strerror(errno));
		return 0;
	}
	return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + ts.tv_nsec;
}

static int receive_one(struct camera *cam)
{
	struct v4l2_plane plane = { 0 };
	struct v4l2_buffer buf = {
		.type = TYPE,
		.memory = V4L2_MEMORY_MMAP,
		.m.planes = &plane,
		.length = 1,
	};
	uint64_t timestamp;
	int ret;

	ret = ioctl(cam->fd, VIDIOC_DQBUF, &buf);
	if (ret < 0) {
		if (errno == EAGAIN)
			return 0;
		fprintf(stderr, "quad-stream: dequeue %s: %s\n",
			cam->video.name, strerror(errno));
		return -1;
	}
	cam->dequeued++;
	if (buf.index >= cam->buffer_count || plane.bytesused > cam->map_size[buf.index]) {
		fprintf(stderr, "quad-stream: %s returned invalid buffer %u (%u bytes)\n",
			cam->video.name, buf.index, plane.bytesused);
		return -1;
	}
	if (!cam->have_sequence) {
		cam->first_sequence = buf.sequence;
		cam->have_sequence = true;
	} else {
		uint32_t step = buf.sequence - cam->last_sequence;

		if (step > 1 && step < UINT32_C(0x80000000))
			cam->sequence_gaps += step - 1;
		else if (!step)
			cam->duplicate_sequences++;
	}
	cam->last_sequence = buf.sequence;
	if (buf.flags & V4L2_BUF_FLAG_ERROR) {
		cam->error_frames++;
		return queue_buffer(cam, buf.index) ? -1 : 1;
	}
	if (plane.bytesused < cam->stride * HEIGHT) {
		cam->short_frames++;
		return queue_buffer(cam, buf.index) ? -1 : 1;
	}
	record_payload(cam, cam->map[buf.index], plane.bytesused);

	if ((buf.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) ==
	    V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
		cam->monotonic_timestamps++;
		timestamp = (uint64_t)buf.timestamp.tv_sec * UINT64_C(1000000000) +
			(uint64_t)buf.timestamp.tv_usec * 1000;
		if (timestamp) {
			if (!cam->have_timestamp) {
				cam->first_timestamp = timestamp;
				cam->have_timestamp = true;
			}
			cam->last_timestamp = timestamp;
			if (cam->timestamp_count < MAX_TIMESTAMPS) {
				const uint8_t *header = cam->map[buf.index];
				size_t n = cam->timestamp_count++;

				cam->timestamps[n] = timestamp;
				cam->counters[n] = header[FRAME_COUNTER];
				cam->meta[n] = (struct metadata) {
					.exposure = (header[6] << 8) | header[7],
					.gain = header[3],
					.id = header[82] >> 4,
					.tag = header[80] & 2 ? 0 : header[82] & 15,
				};
				if (n && (uint8_t)(cam->counters[n] - cam->counters[n - 1]) != 1)
					cam->counter_jumps++;
			} else
				cam->timestamp_overflow = true;
		}
	} else {
		cam->timestamp_flags_other++;
	}

	return queue_buffer(cam, buf.index) ? -1 : 1;
}

static void print_timestamp(uint64_t ns)
{
	printf("%" PRIu64 ".%06" PRIu64,
	       ns / UINT64_C(1000000000),
	       (ns % UINT64_C(1000000000)) / 1000);
}

static void report_settings(const struct camera *cam)
{
	const struct metadata *last = NULL;

	for (size_t n = 0; n < cam->timestamp_count; n++) {
		const struct metadata *m = &cam->meta[n];

		if (m->tag != 1)
			continue;
		if (!last || m->exposure != last->exposure || m->gain != last->gain)
			printf("sensor %u frame %zu: tag 1 exposure %u ticks, gain %u/16\n",
			       cam->sensor, n, m->exposure, m->gain);
		last = m;
	}
}

static void report_camera(const struct camera *cam, double elapsed)
{
	double wall_rate = elapsed > 0 ? cam->valid_frames / elapsed : 0;
	double timestamp_rate = 0;
	double mean_pixel = cam->pixel_count ?
		(double)cam->pixel_sum / cam->pixel_count : 0;

	if (cam->timestamp_count > 1 && cam->last_timestamp > cam->first_timestamp)
		timestamp_rate = (double)(cam->timestamp_count - 1) * 1e9 /
			(double)(cam->last_timestamp - cam->first_timestamp);
	printf("sensor %u: frames=%" PRIu64 " rate=%.2f fps (wall), "
	       "%.2f fps (V4L2 timestamps), sequence=",
	       cam->sensor, cam->valid_frames, wall_rate, timestamp_rate);
	if (cam->have_sequence)
		printf("%" PRIu32 "..%" PRIu32, cam->first_sequence,
		       cam->last_sequence);
	else
		printf("none");
	printf(" gaps=%" PRIu64 " duplicate=%" PRIu64
	       " error=%" PRIu64 " short=%" PRIu64 "\n",
	       cam->sequence_gaps, cam->duplicate_sequences, cam->error_frames,
	       cam->short_frames);
	if (cam->valid_frames) {
		printf("  payload=%zu..%zu bytes/frame, total=%" PRIu64
		       " bytes; sampled Y8 FNV64=%016llx..%016llx "
		       "changed=%" PRIu64 "; header FNV64=%016llx..%016llx\n",
		       cam->min_payload, cam->max_payload, cam->total_payload,
		       (unsigned long long)cam->first_hash,
		       (unsigned long long)cam->last_hash, cam->changed_hashes,
		       (unsigned long long)cam->first_header_hash,
		       (unsigned long long)cam->last_header_hash);
		printf("  sampled pixels: min=%u max=%u mean=%.2f across %" PRIu64
		       " pixels; V4L2 timestamps: %u/%" PRIu64
		       " monotonic, %u other clock flags, first=",
		       cam->min_pixel, cam->max_pixel, mean_pixel, cam->pixel_count,
		       cam->monotonic_timestamps, cam->dequeued,
		       cam->timestamp_flags_other);
		if (cam->have_timestamp) {
			print_timestamp(cam->first_timestamp);
			printf(" last=");
			print_timestamp(cam->last_timestamp);
		} else {
			printf("unavailable last=unavailable");
		}
		printf("\n");
	} else {
		printf("  no valid frame payload observed\n");
	}
}

/* Full scan of syncboss-frame-sync with both counters and the timestamp. */
struct pulse {
	uint32_t counter;
	uint32_t id;
	uint64_t timestamp;
};

static struct pulse pulses[2048];
static size_t pulse_count;

/* The kfifo holds the entire bounded run. Read it before stopping the cameras. */
static int read_pulses(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);

	if (fd < 0) {
		perror(path);
		return -1;
	}
	while (pulse_count < ARRAY_SIZE(pulses)) {
		ssize_t n = read(fd, pulses + pulse_count,
				 (ARRAY_SIZE(pulses) - pulse_count) * sizeof(*pulses));

		if (n < 0 && errno == EAGAIN)
			break;
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0 || n % sizeof(*pulses)) {
			fprintf(stderr, "Cannot read complete sync samples\n");
			close(fd);
			return -1;
		}
		pulse_count += n / sizeof(*pulses);
	}
	close(fd);
	if (!pulse_count || pulse_count == ARRAY_SIZE(pulses)) {
		fprintf(stderr, "Missing or full sync buffer\n");
		return -1;
	}
	for (size_t n = 1; n < pulse_count; n++) {
		uint64_t dt = pulses[n].timestamp - pulses[n - 1].timestamp;

		if (pulses[n].counter != pulses[n - 1].counter + 1 ||
		    dt < 32000000 || dt > 35000000) {
			fprintf(stderr, "Discontinuous sync at sample %zu\n", n);
			return -1;
		}
	}
	return 0;
}

struct timing {
	size_t cursor;
	size_t matches[2];
	uint64_t age[2];
	unsigned int next_tag;
};

/* Each pulse labels two consecutive frames. The ID repeats every 16 pulses. */
static bool match_pulse(struct timing *t, const size_t *next, uint64_t earliest)
{
	const struct metadata *m = &cameras[0].meta[next[0]];
	const struct pulse *p;

	for (unsigned int i = 1; i < CAMERAS; i++) {
		const struct metadata *other = &cameras[i].meta[next[i]];

		if (m->id != other->id || m->tag != other->tag)
			return false;
	}
	if (!t->matches[0] && !t->matches[1]) {
		while (t->cursor < pulse_count && pulses[t->cursor].timestamp <= earliest &&
		       (pulses[t->cursor].id != m->id ||
			earliest - pulses[t->cursor].timestamp > 50000000))
			t->cursor++;
		t->next_tag = m->tag;
	}
	if (t->cursor >= pulse_count || m->tag > 1 || t->next_tag != m->tag)
		return false;
	p = &pulses[t->cursor];
	if (p->id != m->id || p->timestamp > earliest || earliest - p->timestamp > 50000000)
		return false;
	t->age[m->tag] += earliest - p->timestamp;
	t->matches[m->tag]++;
	t->next_tag ^= 1;
	if (m->tag)
		t->cursor++;
	return true;
}

/*
 * A restart can leave one sensor a frame ahead before the first full pulse.
 * Only search the first few headers. Once aligned, never skip a gap or
 * change a sensor's counter origin to recover a match.
 */
#define STARTUP_FRAMES 3

static bool find_start(size_t *first)
{
	for (size_t n = 0; n <= STARTUP_FRAMES && n + 1 < cameras[0].timestamp_count; n++) {
		uint8_t id = cameras[0].meta[n].id;
		unsigned int i;

		if (cameras[0].meta[n].tag)
			continue;
		for (i = 0; i < CAMERAS; i++) {
			const struct camera *cam = &cameras[i];
			size_t j;

			for (j = 0; j <= STARTUP_FRAMES && j + 1 < cam->timestamp_count; j++) {
				const struct metadata *m = &cam->meta[j];

				if (m[0].id == id && m[0].tag == 0 &&
				    m[1].id == id && m[1].tag == 1)
					break;
			}
			if (j > STARTUP_FRAMES || j + 1 >= cam->timestamp_count)
				break;
			first[i] = j;
		}
		if (i == CAMERAS)
			return true;
	}
	return false;
}

static size_t report_synchronization(void)
{
	struct timing t = {};
	size_t first[CAMERAS], next[CAMERAS], sets = 0, unmatched = 0;
	uint64_t sum = 0, worst = 0;
	unsigned int i;
	uint8_t id;

	if (!find_start(first)) {
		fprintf(stderr, "No shared tag 0/1 pair at camera start\n");
		return 0;
	}
	id = cameras[0].meta[first[0]].id;
	printf("First shared pulse %u, startup frames skipped: %zu %zu %zu %zu\n",
	       id, first[0], first[1], first[2], first[3]);
	for (;;) {
		uint64_t earliest = UINT64_MAX, latest = 0;

		for (i = 0; i < CAMERAS; i++) {
			const struct camera *cam = &cameras[i];
			const struct metadata *m;
			uint64_t stamp;

			next[i] = first[i] + sets;
			if (next[i] == cam->timestamp_count)
				goto done;
			m = &cam->meta[next[i]];
			if (m->tag != (sets & 1) || m->id != ((id + sets / 2) & 15) ||
			    (uint8_t)(cam->counters[next[i]] - cam->counters[first[i]]) !=
			    (uint8_t)sets) {
				fprintf(stderr, "Header mismatch at set %zu, sensor %u\n", sets, i);
				return 0;
			}
			stamp = cam->timestamps[next[i]];
			if (stamp < earliest)
				earliest = stamp;
			if (stamp > latest)
				latest = stamp;
		}
		if (latest - earliest > MAX_SPREAD_NS) {
			fprintf(stderr, "Delivery spread exceeds 8 ms at set %zu\n", sets);
			return 0;
		}
		if (pulse_count && !match_pulse(&t, next, earliest)) {
			fprintf(stderr, "Sync mismatch at set %zu, pulse %zu, id %u tag %u\n",
				sets, t.cursor, cameras[0].meta[next[0]].id,
				cameras[0].meta[next[0]].tag);
			return 0;
		}
		sum += latest - earliest;
		if (latest - earliest > worst)
			worst = latest - earliest;
		sets++;
	}
done:
	for (i = 0; i < CAMERAS; i++) {
		const struct camera *cam = &cameras[i];

		unmatched += cam->timestamp_count - sets;
		printf("sensor %u: counter jumps=%u, unmatched=%zu%s\n", i,
		       cam->counter_jumps, cam->timestamp_count - sets,
		       cam->timestamp_overflow ? " (timestamp cap reached)" : "");
	}
	printf("Matched sets=%zu unmatched frames=%zu, four-way completion spread "
	       "mean=%.1f us max=%.1f us\n", sets, unmatched,
	       sets ? (double)sum / sets / 1000.0 : 0, (double)worst / 1000.0);
	if (pulse_count) {
		for (i = 0; i < 2; i++) {
			if (!t.matches[i])
				return 0;
			printf("Sync tag %u: %zu sets, mean pulse to first delivery %.1f us\n",
			       i, t.matches[i], (double)t.age[i] / t.matches[i] / 1000.0);
		}
	}
	return sets;
}

static int cleanup(void)
{
	int i, ret = 0;

	for (i = CAMERAS - 1; i >= 0; i--) {
		struct camera *cam = &cameras[i];

		if (cam->streaming) {
			enum v4l2_buf_type type = TYPE;

			if (ioctl(cam->fd, VIDIOC_STREAMOFF, &type) < 0) {
				ret = -1;
				fprintf(stderr, "quad-stream: stop %s: %s\n",
					cam->video.name, strerror(errno));
			}
			cam->streaming = false;
		}
	}
	for (i = CAMERAS - 1; i >= 0; i--) {
		struct camera *cam = &cameras[i];
		unsigned int j;

		for (j = 0; j < BUFS; j++)
			if (cam->map[j])
				munmap(cam->map[j], cam->map_size[j]);
		if (cam->buffer_count && cam->fd >= 0) {
			struct v4l2_requestbuffers req = {
				.type = TYPE,
				.memory = V4L2_MEMORY_MMAP,
				.count = 0,
			};

			ioctl(cam->fd, VIDIOC_REQBUFS, &req);
		}
		if (cam->fd >= 0) {
			close(cam->fd);
			cam->fd = -1;
		}
		free(cam->timestamps);
		cam->timestamps = NULL;
	}
	if (array_fd >= 0) {
		if (set_group_start(0))
			ret = -1;
		close(array_fd);
	}
	while (link_count) {
		struct media_link_desc *link = &links[--link_count];

		link->flags = 0;
		if (media_fd >= 0 && ioctl(media_fd, MEDIA_IOC_SETUP_LINK, link) < 0) {
			ret = -1;
			fprintf(stderr, "quad-stream: disconnect link: %s\n",
				strerror(errno));
		}
	}
	if (media_fd >= 0) {
		close(media_fd);
		media_fd = -1;
	}
	return ret;
}

static int parse_duration(const char *arg, unsigned int *duration)
{
	char *end;
	long value;

	errno = 0;
	value = strtol(arg, &end, 10);
	if (errno || !*arg || *end || value < 1 || value > MAX_RUN_SECONDS)
		return -1;
	*duration = value;
	return 0;
}

static void usage(FILE *out)
{
	fprintf(out,
		"Usage: quad-stream [seconds [frame-sync-device]]\n"
		"Run after load-cameras.\n"
		"Stream all four Quest tracking cameras concurrently for 5 seconds "
		"by default (1..%d).\n"
		"Frames stay in MMAP buffers; output includes payload hashes, "
		"rates, sequence gaps, timestamps, sync IDs, tags and frame counters.\n",
		MAX_RUN_SECONDS);
}

int main(int argc, char **argv)
{
	static const unsigned int vfe_ids[CAMERAS] = { 0, 0, 1, 1 };
	static const unsigned int rdi_ids[CAMERAS] = { 0, 1, 0, 1 };
	struct sigaction action = { .sa_handler = on_signal };
	struct pollfd polls[CAMERAS];
	unsigned int duration = 5, i;
	uint64_t run_start, deadline, run_end;
	double elapsed;
	int result = EXIT_FAILURE;

	setbuf(stdout, NULL);
	if (argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
		usage(stdout);
		return EXIT_SUCCESS;
	}
	if (argc > 3 || (argc >= 2 && parse_duration(argv[1], &duration))) {
		usage(stderr);
		return 2;
	}
	for (i = 0; i < CAMERAS; i++) {
		cameras[i].sensor = i;
		cameras[i].phy_id = i == 3 ? 2 : i;
		cameras[i].phy_format_pad = i == 3 ? 2 : 0;
		cameras[i].phy_source_pad = i == 3 ? 3 : 1;
		cameras[i].vfe_id = vfe_ids[i];
		cameras[i].rdi_id = rdi_ids[i];
		cameras[i].fd = -1;
		polls[i].events = POLLIN | POLLPRI;
	}
	action.sa_flags = 0;
	sigemptyset(&action.sa_mask);
	sigaction(SIGINT, &action, NULL);
	sigaction(SIGTERM, &action, NULL);

	media_fd = open("/dev/media0", O_RDWR);
	if (media_fd < 0) {
		fprintf(stderr, "quad-stream: open /dev/media0: %s\n",
			strerror(errno));
		goto out;
	}
	for (i = 0; i < CAMERAS; i++) {
		if (configure_camera(&cameras[i]))
			goto out;
		if (prepare_buffers(&cameras[i]))
			goto out;
		polls[i].fd = cameras[i].fd;
	}

	array_fd = open_entity_node(&cameras[0].sensor_node, "v4l-subdev");
	if (array_fd < 0 || set_group_start(1))
		goto out;
	puts("Starting four queued V4L2 streams; camera sensor start is shared "
	     "through SyncBoss.");
	for (i = 0; i < CAMERAS; i++) {
		enum v4l2_buf_type type = TYPE;

		if (ioctl_checked(cameras[i].fd, VIDIOC_STREAMON, &type,
				  "start stream"))
			goto out;
		cameras[i].streaming = true;
	}
	run_start = monotonic_ns();
	if (!run_start)
		goto out;
	deadline = run_start + (uint64_t)duration * UINT64_C(1000000000);
	while (!stop_requested) {
		uint64_t now = monotonic_ns();
		int wait_ms, polled;

		if (!now || now >= deadline)
			break;
		wait_ms = (int)((deadline - now + 999999) / 1000000);
		if (wait_ms > 500)
			wait_ms = 500;
		polled = poll(polls, CAMERAS, wait_ms);
		if (polled < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "quad-stream: poll: %s\n", strerror(errno));
			goto out;
		}
		if (!polled)
			continue;
		for (i = 0; i < CAMERAS; i++) {
			int receive;

			if (polls[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				fprintf(stderr,
					"quad-stream: sensor %u poll events %#x\n",
					cameras[i].sensor, polls[i].revents);
				goto out;
			}
			if (!(polls[i].revents & (POLLIN | POLLPRI)))
				continue;
			receive = receive_one(&cameras[i]);
			if (receive < 0)
				goto out;
		}
	}
	run_end = monotonic_ns();
	if (run_end < run_start)
		goto out;
	elapsed = (double)(run_end - run_start) / 1e9;
	printf("\nCapture ran for %.3f seconds%s.\n", elapsed,
	       stop_requested ? " (interrupted)" : "");
	for (i = 0; i < CAMERAS; i++) {
		report_camera(&cameras[i], elapsed);
		report_settings(&cameras[i]);
	}
	if (argc == 3 && read_pulses(argv[2]))
		goto out;
	/* Allow startup time and a partial set at the end of the timed run. */
	if (report_synchronization() >= duration * 54U)
		result = EXIT_SUCCESS;
	else
		fprintf(stderr, "Fewer than 90%% of expected 60 Hz sets arrived\n");
	if (stop_requested)
		result = 130;
	for (i = 0; i < CAMERAS; i++)
		if (!cameras[i].valid_frames || cameras[i].error_frames ||
		    cameras[i].short_frames || cameras[i].timestamp_overflow ||
		    cameras[i].duplicate_sequences || cameras[i].sequence_gaps ||
		    cameras[i].counter_jumps || !cameras[i].changed_hashes)
			result = EXIT_FAILURE;

out:
	if (cleanup())
		result = EXIT_FAILURE;
	return result;
}
