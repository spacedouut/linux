// SPDX-License-Identifier: GPL-2.0-only
/* Parser only: no ioctl, graph, power or register integration. */
#include <linux/errno.h>
#include <linux/string.h>

#include "camss-ispif-legacy.h"

int camss_ispif_parse_legacy(const struct legacy_ispif_cfg *cfg,
			     struct legacy_ispif_routes *out)
{
	struct legacy_ispif_routes routes = {};
	unsigned int i, j, k;

	if (!cfg || !out)
		return -EINVAL;
	/* Only the inline configuration operation is understood here. */
	if (cfg->type != 3)
		return -EOPNOTSUPP;
	if (!cfg->num || cfg->num > LEGACY_ISPIF_MAX_ROUTES)
		return -EINVAL;

	for (i = 0; i < cfg->num; i++) {
		const struct legacy_ispif_entry *e = &cfg->entries[i];
		struct legacy_ispif_entry *r = &routes.entries[i];

		if (e->vfe < 0 || e->vfe >= 2 || e->intf < 0 ||
		    e->intf >= 5 || e->csid < 0 || e->csid >= 4 ||
		    e->num_cids <= 0 || e->num_cids > LEGACY_ISPIF_MAX_CIDS ||
		    (e->crop_enable != 0 && e->crop_enable != 1))
			return -EINVAL;
		/* Only PIX0 and PIX1 have crop registers. */
		if (e->crop_enable && ((e->intf != 0 && e->intf != 2) ||
				       e->crop_start > e->crop_end))
			return -EINVAL;
		/* Each VFE/interface has one input selector and one CID mask. */
		for (j = 0; j < i; j++)
			if (routes.entries[j].vfe == e->vfe &&
			    routes.entries[j].intf == e->intf)
				return -EINVAL;
		for (j = 0; j < (unsigned int)e->num_cids; j++) {
			if (e->cids[j] < 0 || e->cids[j] >= 16)
				return -EINVAL;
			for (k = 0; k < j; k++)
				if (e->cids[j] == e->cids[k])
					return -EINVAL;
		}
		r->vfe = e->vfe;
		r->intf = e->intf;
		r->num_cids = e->num_cids;
		for (j = 0; j < (unsigned int)e->num_cids; j++)
			r->cids[j] = e->cids[j];
		r->csid = e->csid;
		r->crop_enable = e->crop_enable;
		if (e->crop_enable) {
			r->crop_start = e->crop_start;
			r->crop_end = e->crop_end;
		}
	}
	routes.num = cfg->num;
	*out = routes;
	return 0;
}

int camss_ispif_validate_native_route(const struct legacy_ispif_routes *routes,
				     const struct legacy_ispif_native_route *native)
{
	const struct legacy_ispif_entry *entry;

	if (!routes || !native || routes->num != 1)
		return -EINVAL;
	entry = &routes->entries[0];
	/* Native ISPIF emits CID 0 and has no PIX1 or crop support. */
	if (entry->num_cids != 1 || entry->cids[0] != 0 ||
	    entry->crop_enable || entry->intf == 2)
		return -EOPNOTSUPP;
	/* Do not trust a stale or partially linked line. */
	if (!native->sink_linked || !native->source_linked)
		return -ENOLINK;
	if (entry->vfe < 0 || entry->vfe >= 2 || entry->csid < 0 ||
	    entry->csid >= 4 || entry->intf < 0 || entry->intf >= 5)
		return -EINVAL;
	if (entry->vfe != native->vfe || entry->csid != native->csid ||
	    entry->intf != native->intf)
		return -ENOLINK;
	return 0;
}
