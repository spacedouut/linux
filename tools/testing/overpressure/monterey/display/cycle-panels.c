// SPDX-License-Identifier: GPL-2.0-only
/* Exercise two independent DSI outputs in one atomic modeset. */
#include <nolibc.h>
#include <drm/drm.h>
#include "pattern.h"

#define LIMIT 64
#define PTR(x) ((uintptr_t)(x))

/* Only the QEMU harness builds with a synthetic mode. */
#ifdef TEST_VKMS
#define OUTPUT_TYPE DRM_MODE_CONNECTOR_VIRTUAL
#else
#define OUTPUT_TYPE DRM_MODE_CONNECTOR_DSI
#endif

static int card;

static void require(int ok, const char *what)
{
	if (!ok) {
		printf("Failed: %s\n", what);
		exit(1);
	}
}

#define request(cmd, arg) do {						\
	if (ioctl(card, DRM_IOCTL_##cmd, &(arg)) < 0) {			\
		perror(#cmd);						\
		exit(1);						\
	}								\
} while (0)

struct eye {
	uint32_t connector, crtc, plane, fb, mode;
};

struct commit {
	uint32_t objects[6], counts[6], props[28];
	uint64_t values[28];
	int n, used;
};

struct properties {
	uint32_t id[LIMIT];
	uint64_t value[LIMIT];
	uint32_t count;
};

static void read_properties(struct properties *p, uint32_t id, uint32_t type)
{
	struct drm_mode_obj_get_properties get = {
		.obj_id = id, .obj_type = type, .count_props = LIMIT,
		.props_ptr = PTR(p->id), .prop_values_ptr = PTR(p->value),
	};

	request(MODE_OBJ_GETPROPERTIES, get);
	require(get.count_props <= LIMIT, "too many properties");
	p->count = get.count_props;
}

static int find(struct properties *p, const char *name)
{
	for (int i = 0; i < p->count; i++) {
		struct drm_mode_get_property get = { .prop_id = p->id[i] };

		request(MODE_GETPROPERTY, get);
		if (!strcmp(get.name, name))
			return i;
	}
	require(0, name);
	return -1;
}

static void add_object(struct commit *c, struct properties *p, uint32_t id, uint32_t type)
{
	read_properties(p, id, type);
	require(c->n < 6, "object count");
	c->objects[c->n++] = id;
}

static void set(struct commit *c, struct properties *p, const char *name, uint64_t value)
{
	require(c->used < 28, "property count");
	c->counts[c->n - 1]++;
	c->props[c->used] = p->id[find(p, name)];
	c->values[c->used++] = value;
}

static void configure(struct commit *c, struct eye *e, int on)
{
	struct properties p;

	add_object(c, &p, e->connector, DRM_MODE_OBJECT_CONNECTOR);
#ifndef TEST_VKMS
	/* DRM's "Upside Down" connector property value. */
	require(p.value[find(&p, "panel orientation")] == 1, "panel orientation");
#endif
	set(c, &p, "CRTC_ID", on ? e->crtc : 0);
	add_object(c, &p, e->crtc, DRM_MODE_OBJECT_CRTC);
	set(c, &p, "ACTIVE", on);
	set(c, &p, "MODE_ID", on ? e->mode : 0);
	add_object(c, &p, e->plane, DRM_MODE_OBJECT_PLANE);
	set(c, &p, "CRTC_ID", on ? e->crtc : 0);
	set(c, &p, "FB_ID", on ? e->fb : 0);
	if (!on)
		return;
	set(c, &p, "rotation", DRM_MODE_ROTATE_180);
	set(c, &p, "SRC_X", 0);
	set(c, &p, "SRC_Y", 0);
	set(c, &p, "SRC_W", WIDTH << 16);
	set(c, &p, "SRC_H", HEIGHT << 16);
	set(c, &p, "CRTC_X", 0);
	set(c, &p, "CRTC_Y", 0);
	set(c, &p, "CRTC_W", WIDTH);
	set(c, &p, "CRTC_H", HEIGHT);
}

static void apply(struct commit *c, int test)
{
	struct drm_mode_atomic req = {
		.flags = DRM_MODE_ATOMIC_ALLOW_MODESET | (test ? DRM_MODE_ATOMIC_TEST_ONLY : 0),
		.count_objs = c->n, .objs_ptr = PTR(c->objects),
		.count_props_ptr = PTR(c->counts), .props_ptr = PTR(c->props),
		.prop_values_ptr = PTR(c->values),
	};

	request(MODE_ATOMIC, req);
}

static uint32_t find_primary(uint32_t index, uint32_t taken)
{
	uint32_t ids[LIMIT];
	struct drm_mode_get_plane_res res = { .count_planes = LIMIT, .plane_id_ptr = PTR(ids) };

	request(MODE_GETPLANERESOURCES, res);
	require(res.count_planes <= LIMIT, "plane count");
	for (int i = 0; i < res.count_planes; i++) {
		struct drm_mode_get_plane plane = { .plane_id = ids[i] };
		struct properties p;

		request(MODE_GETPLANE, plane);
		if (ids[i] == taken || !(plane.possible_crtcs & (1U << index)))
			continue;
		read_properties(&p, ids[i], DRM_MODE_OBJECT_PLANE);
		if (p.value[find(&p, "type")] == 1) {
			require(!plane.fb_id, "primary plane in use");
			return ids[i];
		}
	}
	require(0, "no primary plane");
	return 0;
}

static uint32_t picture(int right)
{
	struct drm_mode_create_dumb bo = { .width = WIDTH, .height = HEIGHT, .bpp = 32 };
	struct drm_mode_fb_cmd fb = { .width = WIDTH, .height = HEIGHT, .bpp = 32, .depth = 24 };
	struct drm_mode_map_dumb map = {};
	uint8_t *base;

	request(MODE_CREATE_DUMB, bo);
	map.handle = bo.handle;
	request(MODE_MAP_DUMB, map);
	base = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, card, map.offset);
	require(base != MAP_FAILED, "mapping pixels");
	for (int y = 0; y < HEIGHT; y++) {
		uint32_t *row = (uint32_t *)(base + bo.pitch * y);

		for (int x = 0; x < WIDTH; x++)
			row[x] = pixel(x, y, right);
	}
	munmap(base, bo.size);
	fb.pitch = bo.pitch;
	fb.handle = bo.handle;
	request(MODE_ADDFB, fb);
	return fb.fb_id;
}

static void discover(struct eye eyes[2])
{
	uint32_t crtcs[LIMIT], connectors[LIMIT];
	struct drm_mode_card_res res = {
		.count_crtcs = LIMIT, .crtc_id_ptr = PTR(crtcs),
		.count_connectors = LIMIT, .connector_id_ptr = PTR(connectors),
	};
	int n = 0;

	request(MODE_GETRESOURCES, res);
	require(res.count_crtcs >= 2 && res.count_crtcs <= 32 &&
		res.count_connectors <= LIMIT, "display resources");

	for (int i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_connector conn = { .connector_id = connectors[i] };
		struct drm_mode_modeinfo m;
		struct drm_mode_create_blob blob = { .data = PTR(&m), .length = sizeof(m) };
		struct drm_mode_get_encoder enc = {};
		uint32_t encoder;
		struct eye *e;
		int idx;

		request(MODE_GETCONNECTOR, conn);
		if (conn.connector_type != OUTPUT_TYPE)
			continue;
		require(n < 2 && conn.connection == 1 &&
			conn.count_encoders == 1 && !conn.encoder_id, "expected idle connector");
		conn.encoders_ptr = PTR(&encoder);
#ifdef TEST_VKMS
		/* VKMS has no physical panel to supply a preferred mode. */
		m = (struct drm_mode_modeinfo) {
			.type = DRM_MODE_TYPE_USERDEF, .name = "1440x1600",
			.clock = (1870 * 1624 * 72 + 500) / 1000,
			.hdisplay = WIDTH, .hsync_start = 1690, .hsync_end = 1760, .htotal = 1870,
			.vdisplay = HEIGHT, .vsync_start = 1610, .vsync_end = 1618, .vtotal = 1624,
		};
		conn.count_modes = 0;
#else
		require(conn.count_modes == 1, "fixed panel mode");
		conn.modes_ptr = PTR(&m);
#endif
		conn.count_props = 0;
		request(MODE_GETCONNECTOR, conn);
#ifndef TEST_VKMS
		require(conn.count_modes == 1, "fixed panel mode");
#endif
		require(conn.count_encoders == 1 &&
			m.hdisplay == WIDTH && m.vdisplay == HEIGHT &&
			m.htotal == 1870 && m.vtotal == 1624 &&
			m.clock == (1870 * 1624 * 72 + 500) / 1000, "Lightman mode");

		enc.encoder_id = encoder;
		request(MODE_GETENCODER, enc);
		for (idx = 0; idx < res.count_crtcs; idx++)
			if ((enc.possible_crtcs & (1U << idx)) && (!n || eyes[0].crtc != crtcs[idx]))
				break;
		require(idx < res.count_crtcs, "independent display controller");
		e = &eyes[n];
		e->crtc = crtcs[idx];
		e->connector = conn.connector_id;
		e->plane = find_primary(idx, n ? eyes[0].plane : 0);
		request(MODE_CREATEPROPBLOB, blob);
		e->mode = blob.blob_id;
		e->fb = picture(n);
		printf("Output %u connector %u CRTC %u plane %u clock %u kHz\n",
		       conn.connector_type_id, e->connector, e->crtc, e->plane, m.clock);
		n++;
	}
	require(n == 2, "both eyes");
}

static uint64_t frames(struct eye *e, int on)
{
	struct drm_mode_crtc crtc = { .crtc_id = e->crtc };
	struct drm_crtc_get_sequence seq = { .crtc_id = e->crtc };

	request(MODE_GETCRTC, crtc);
	require(!!crtc.mode_valid == on && crtc.fb_id == (on ? e->fb : 0), "CRTC state");
	if (!on)
		return 0;
	request(CRTC_GET_SEQUENCE, seq);
	require(seq.active, "active display");
	return seq.sequence;
}

int main(int argc, char **argv)
{
	struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_ATOMIC, .value = 1 };
	struct eye eyes[2] = {};
	struct commit on = {}, off = {};
	int test = argc == 2 && !strcmp(argv[1], "--check");

	require(test || argc == 1, "usage: cycle-panels [--check]");
	card = open("/dev/dri/card0", O_RDWR);
	require(card >= 0, "DRM card");
	request(SET_CLIENT_CAP, cap);
	discover(eyes);
	for (int i = 0; i < 2; i++) {
		configure(&on, &eyes[i], 1);
		configure(&off, &eyes[i], 0);
	}
	apply(&on, 1);
	puts("Both panels passed the atomic check");
	if (test)
		return 0;
	for (int pass = 1; pass <= 2; pass++) {
		uint64_t start[2], count[2];

		apply(&on, 0);
		printf("Pass %d on\n", pass);
		/*
		 * Keep vblank interrupts enabled for the entire measurement.
		 * The DPU reports serviced interrupts, which stop when idle.
		 * Disabling each CRTC completes its outstanding event.
		 */
		for (int i = 0; i < 2; i++) {
			struct drm_crtc_queue_sequence event = {
				.crtc_id = eyes[i].crtc,
				.flags = DRM_CRTC_SEQUENCE_RELATIVE,
				.sequence = 2 * 5 * 72,
			};

			request(CRTC_QUEUE_SEQUENCE, event);
			start[i] = frames(&eyes[i], 1);
		}
		sleep(5);
		for (int i = 0; i < 2; i++)
			count[i] = frames(&eyes[i], 1) - start[i];
		apply(&off, 0);
		for (int i = 0; i < 2; i++)
			frames(&eyes[i], 0);
		printf("Pass %d off, frames %llu %llu\n", pass,
		       (unsigned long long)count[0], (unsigned long long)count[1]);
		for (int i = 0; i < 2; i++)
			require(count[i] >= 350 && count[i] <= 375, "72 Hz");
		sleep(3);
	}
	puts("Both display cycles passed");
	return 0;
}
