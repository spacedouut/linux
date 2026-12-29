/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_LEGACY_MEDIA_H
#define CAMSS_LEGACY_MEDIA_H

struct media_device;
struct video_device;
struct v4l2_subdev;
struct camss_legacy_media;

#define LEGACY_CAMERAS 4
#define LEGACY_NODES (LEGACY_CAMERAS + 1)

struct legacy_catalog {
	struct camss_legacy_media *nodes[LEGACY_NODES];
};

struct legacy_subdevs {
	struct v4l2_subdev *phy[3], *csid[4], *ispif, *vfe[2];
};

/* Caller serializes publication and keeps devices registered until withdrawal. */
int camss_legacy_publish(struct legacy_catalog *catalog, struct media_device *mdev,
			 struct video_device **videos, const struct legacy_subdevs *sd);
void camss_legacy_withdraw(struct legacy_catalog *catalog);
#endif
