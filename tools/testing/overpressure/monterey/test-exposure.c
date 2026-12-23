// SPDX-License-Identifier: GPL-2.0-only
/* V4L2 exposure and analogue-gain check for the four Monterey cameras. */
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define CAMERAS 4
#define DEFAULT_EXPOSURE_US 4000
#define DEFAULT_ANALOGUE_GAIN 32
#define EXPOSURE_CONTROL_UNIT_US 100

struct camera {
	unsigned int sensor;
	int fd;
};

struct exposure_gain {
	int exposure;
	int gain;
};

static int media_fd = -1;

static int find_entity(const char *name, struct media_entity_desc *entity)
{
	struct media_entity_desc e = { 0 };

	for (;;) {
		e.id |= MEDIA_ENT_ID_FLAG_NEXT;
		if (ioctl(media_fd, MEDIA_IOC_ENUM_ENTITIES, &e) < 0) {
			fprintf(stderr,
				"test-exposure: cannot find media entity '%s': %s\n",
				name, strerror(errno));
			return -1;
		}
		if (!strcmp(name, e.name)) {
			*entity = e;
			return 0;
		}
	}
}

static int open_entity_node(const struct media_entity_desc *entity)
{
	struct stat st;
	char path[80];
	unsigned int i;

	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "/dev/v4l-subdev%u", i);
		if (stat(path, &st) || !S_ISCHR(st.st_mode) ||
		    st.st_rdev != makedev(entity->dev.major, entity->dev.minor))
			continue;
		return open(path, O_RDWR);
	}

	fprintf(stderr, "test-exposure: no /dev/v4l-subdevN node for %s\n",
		entity->name);
	errno = ENODEV;
	return -1;
}

static int read_pair(const struct camera *cam, struct exposure_gain *value)
{
	struct v4l2_ext_control controls[2] = {
		{ .id = V4L2_CID_EXPOSURE_ABSOLUTE },
		{ .id = V4L2_CID_ANALOGUE_GAIN },
	};
	struct v4l2_ext_controls ext = {
		.which = V4L2_CTRL_WHICH_CUR_VAL,
		.count = 2,
		.controls = controls,
	};

	if (ioctl(cam->fd, VIDIOC_G_EXT_CTRLS, &ext) == 0) {
		value->exposure = controls[0].value * EXPOSURE_CONTROL_UNIT_US;
		value->gain = controls[1].value;
		return 0;
	}

	perror("read exposure and gain");
	return -1;
}

static int set_one(const struct camera *cam, __u32 id, int value)
{
	struct v4l2_control ctrl = { .id = id, .value = value };

	if (id == V4L2_CID_EXPOSURE_ABSOLUTE)
		ctrl.value /= EXPOSURE_CONTROL_UNIT_US;
	if (ioctl(cam->fd, VIDIOC_S_CTRL, &ctrl) < 0) {
		perror("set single control");
		return -1;
	}
	return 0;
}

static int set_pair(const struct camera *cam,
		    const struct exposure_gain *value)
{
	struct v4l2_ext_control controls[2] = {
		{ .id = V4L2_CID_EXPOSURE_ABSOLUTE,
		  .value = value->exposure / EXPOSURE_CONTROL_UNIT_US },
		{ .id = V4L2_CID_ANALOGUE_GAIN, .value = value->gain },
	};
	struct v4l2_ext_controls ext = {
		.which = V4L2_CTRL_WHICH_CUR_VAL,
		.count = 2,
		.controls = controls,
	};

	if (ioctl(cam->fd, VIDIOC_S_EXT_CTRLS, &ext) == 0)
		return 0;

	perror("set exposure and gain");
	return -1;
}

static int read_all(const struct camera cameras[CAMERAS],
		    struct exposure_gain values[CAMERAS])
{
	unsigned int i;

	for (i = 0; i < CAMERAS; i++) {
		if (read_pair(&cameras[i], &values[i]))
			return -1;
	}
	return 0;
}

static int verify_all(const struct camera cameras[CAMERAS],
		      const struct exposure_gain expected[CAMERAS],
		      const char *action)
{
	struct exposure_gain actual[CAMERAS];
	unsigned int i;

	if (read_all(cameras, actual))
		return -1;
	for (i = 0; i < CAMERAS; i++) {
		if (actual[i].exposure != expected[i].exposure ||
		    actual[i].gain != expected[i].gain) {
			fprintf(stderr,
				"test-exposure: after %s, sensor %u has %d us/%d gain; expected %d us/%d gain\n",
				action, i, actual[i].exposure, actual[i].gain,
				expected[i].exposure, expected[i].gain);
			return -1;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	static const struct exposure_gain low[CAMERAS] = {
		{ 1000, 16 }, { 1500, 20 }, { 2000, 24 }, { 2500, 28 },
	};
	static const struct exposure_gain limits[CAMERAS] = {
		{ 100, 16 }, { 1000, 32 }, { 4000, 48 }, { 8000, 64 },
	};
	const struct exposure_gain defaults = { DEFAULT_EXPOSURE_US, DEFAULT_ANALOGUE_GAIN };
	struct camera cameras[CAMERAS];
	struct exposure_gain current[CAMERAS];
	const struct exposure_gain *target = NULL;
	unsigned int i;

	if (argc == 2 && !strcmp(argv[1], "low"))
		target = low;
	else if (argc == 2 && !strcmp(argv[1], "limits"))
		target = limits;
	else if (argc != 2 || strcmp(argv[1], "default")) {
		fprintf(stderr, "usage: test-exposure {low|limits|default}\n");
		return 2;
	}

	media_fd = open("/dev/media0", O_RDWR);
	if (media_fd < 0) {
		perror("/dev/media0");
		return 1;
	}
	for (i = 0; i < CAMERAS; i++) {
		struct media_entity_desc entity;
		char name[64];

		snprintf(name, sizeof(name), "monterey-ov7251-%u", i);
		if (find_entity(name, &entity))
			return 1;
		cameras[i].sensor = i;
		cameras[i].fd = open_entity_node(&entity);
		if (cameras[i].fd < 0) {
			perror(name);
			return 1;
		}
	}
	if (read_all(cameras, current))
		return 1;
	for (i = 0; i < CAMERAS; i++) {
		const struct camera *cam = &cameras[i];

		current[i] = target ? target[i] : defaults;
		if (set_pair(cam, &current[i]) || verify_all(cameras, current, "pair"))
			return 1;
		if (target != low)
			continue;

		/* Exercise each cluster member while checking all the others. */
		current[i].exposure = defaults.exposure;
		if (set_one(cam, V4L2_CID_EXPOSURE_ABSOLUTE, current[i].exposure) ||
		    verify_all(cameras, current, "exposure"))
			return 1;
		current[i].gain = defaults.gain;
		if (set_one(cam, V4L2_CID_ANALOGUE_GAIN, current[i].gain) ||
		    verify_all(cameras, current, "gain"))
			return 1;
		current[i] = low[i];
		if (set_pair(cam, &current[i]) || verify_all(cameras, current, "restore"))
			return 1;
	}
	printf("test-exposure: %s values verified on all four sensors.\n", argv[1]);
	return 0;
}
