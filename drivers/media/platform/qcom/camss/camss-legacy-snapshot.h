/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_LEGACY_SNAPSHOT_H
#define CAMSS_LEGACY_SNAPSHOT_H

#include <linux/errno.h>
#include <linux/media.h>

/* Bounded, self-contained ioctl data; entries must have unique nonzero IDs. */
#define CAMSS_LEGACY_MAX_ENTITIES 32
struct camss_legacy_snapshot {
	struct media_device_info info;
	unsigned int count;
	struct media_entity_desc entities[CAMSS_LEGACY_MAX_ENTITIES];
};

/* Reject ambiguous IDs before a snapshot can be published. */
static inline int
camss_legacy_validate_snapshot(const struct camss_legacy_snapshot *snapshot)
{
	unsigned int i, j;

	if (!snapshot || !snapshot->count ||
	    snapshot->count > CAMSS_LEGACY_MAX_ENTITIES)
		return -EINVAL;
	for (i = 0; i < snapshot->count; i++) {
		u32 id = snapshot->entities[i].id;

		if (!id || (id & MEDIA_ENT_ID_FLAG_NEXT))
			return -EINVAL;
		for (j = 0; j < i; j++)
			if (snapshot->entities[j].id == id)
				return -EINVAL;
	}
	return 0;
}

static inline int
camss_legacy_find_entity(const struct camss_legacy_snapshot *snapshot,
			 struct media_entity_desc *result)
{
	const struct media_entity_desc *found = NULL;
	unsigned int i, id = result->id & ~MEDIA_ENT_ID_FLAG_NEXT;
	int next = result->id & MEDIA_ENT_ID_FLAG_NEXT;

	if (snapshot->count > CAMSS_LEGACY_MAX_ENTITIES)
		return -EINVAL;
	for (i = 0; i < snapshot->count; i++) {
		const struct media_entity_desc *entity = &snapshot->entities[i];

		if ((!next && entity->id == id) ||
		    (next && entity->id > id &&
		     (!found || entity->id < found->id)))
			found = entity;
	}
	if (!found)
		return -EINVAL;
	*result = *found;
	return 0;
}
#endif
