/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MONTEREY_MDSS_H
#define MONTEREY_MDSS_H

/* Meta msm_mdp{,_ext}.h, LP64. The ioctl encodes a pointer size. */
#define MSMFB_ATOMIC_COMMIT		_IOWR('S', 128, __u64)
#define MSMFB_OVERLAY_VSYNC_CTRL	_IOW('m', 160, int)
#define MDP_COMMIT_VERSION_1_0		0x10000
#define MDP_LAYER_SOLID_FILL		0x20
#define MDP_RGBA_8888			13
#define MDP_BGRA_8888			14
#define MDP_RGBA_8888_UBWC		45
#define BLEND_OP_OPAQUE			1
#define MDP_CSC_ITU_R_709		2

struct mdss_rect {
	u32 x, y, w, h;
};

struct mdss_buffer {
	u32 width, height, format;
	struct {
		s32 fd;
		u32 offset, stride;
	} planes[4];
	u32 plane_count, comp_ratio[2];
	s32 fence;
	u32 reserved;
};

struct mdss_layer {
	u32 flags, pipe_ndx;
	u8 horz_deci, vert_deci, alpha;
	u16 z_order;
	u32 transp_mask, bg_color, blend_op, color_space;
	struct mdss_rect src, dst;
	u64 scale;
	struct mdss_buffer buffer;
	u64 pp_info;
	s32 error_code;
	u32 rect_num, reserved[5];
};

struct mdss_commit {
	u32 version, pad;
	u32 flags;
	s32 release_fence;
	struct mdss_rect roi[2];
	u64 layers;
	u32 count;
	u64 output;
	s32 retire_fence;
	u64 scaler;
	u32 scaler_count, brightness, reserved[3];
};

static_assert(sizeof(struct mdss_commit) == 112);
static_assert(offsetof(struct mdss_commit, layers) == 48);
static_assert(offsetof(struct mdss_commit, retire_fence) == 72);
static_assert(sizeof(struct mdss_layer) == 192);
static_assert(offsetof(struct mdss_layer, buffer) == 72);
static_assert(offsetof(struct mdss_layer, error_code) == 160);

#endif
