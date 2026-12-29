/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_ISPIF_LEGACY_H
#define CAMSS_ISPIF_LEGACY_H

#include <linux/types.h>

/* Wire layout of the inline 4.4 ISPIF_CFG; this is not CFG_EXT. */
#define LEGACY_ISPIF_MAX_ROUTES 10
#define LEGACY_ISPIF_MAX_CIDS 3

struct legacy_ispif_entry {
	__s32 vfe, intf, num_cids;
	__s32 cids[LEGACY_ISPIF_MAX_CIDS];
	__s32 csid, crop_enable;
	__u16 crop_start, crop_end;
};

struct legacy_ispif_cfg {
	__s32 type;
	__u32 num;
	struct legacy_ispif_entry entries[LEGACY_ISPIF_MAX_ROUTES];
};

struct legacy_ispif_routes {
	__u32 num;
	struct legacy_ispif_entry entries[LEGACY_ISPIF_MAX_ROUTES];
};

/* Caller supplies a copied, aligned inline ioctl payload. Output is unchanged on error. */
int camss_ispif_parse_legacy(const struct legacy_ispif_cfg *cfg,
			     struct legacy_ispif_routes *out);
/* Snapshot of an enabled native line; caller must hold graph ownership from
 * capture through any use and retain the CAMSS and line lifetimes.
 */
struct legacy_ispif_native_route {
	int csid, vfe, intf;
	bool sink_linked, source_linked;
};

int camss_ispif_validate_native_route(const struct legacy_ispif_routes *routes,
				     const struct legacy_ispif_native_route *native);

struct camss;
struct camss_video;

/* Hold graph_mutex or the pinned provider reservation through selection. */
int camss_ispif_resolve_legacy(struct camss *camss, const struct legacy_ispif_routes *routes,
			       struct legacy_ispif_native_route *out, struct camss_video **video);
struct v4l2_subdev;
int camss_ispif_route_command(struct v4l2_subdev *sd, unsigned int op);
void camss_ispif_unprepare(struct v4l2_subdev *sd);
int camss_ispif_stop_legacy(struct camss_video *video,
			    const struct legacy_ispif_native_route *route);
#endif
