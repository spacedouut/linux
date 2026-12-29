// SPDX-License-Identifier: GPL-2.0-only
/* Quest 1 legacy LP64 CSID configuration snapshot. No hardware access. */
#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include "monterey-csid-compat.h"

/* Layout from the effective 4.4 msm_camsensor_sdk.h, LP64 only. */
struct csid_legacy_lp64 {
	u8 lane_cnt;
	u16 lane_assign;
	u8 phy_sel;
	u32 csi_clk;
	struct {
		u8 num_cid;
		struct monterey_csid_entry inline_entries[MONTEREY_CSID_MAX_CID];
		__aligned_u64 entries[MONTEREY_CSID_MAX_CID];
	} lut;
	u8 csi_3p_sel;
};

static_assert(sizeof(struct monterey_csid_entry) == 3);
static_assert(offsetof(struct csid_legacy_lp64, lut.entries) == 72);
static_assert(offsetof(struct csid_legacy_lp64, csi_3p_sel) == 200);
static_assert(sizeof(struct csid_legacy_lp64) == 208);

int monterey_csid_copy_config(struct monterey_csid_config *out,
			     const void __user *arg)
{
	struct monterey_csid_config result = {};
	struct csid_legacy_lp64 raw;
	unsigned int i;
	u32 seen_cids = 0;

	if (!out)
		return -EINVAL;
	if (copy_from_user(&raw, arg, sizeof(raw)))
		return -EFAULT;
	if (!raw.lut.num_cid || raw.lut.num_cid > MONTEREY_CSID_MAX_CID ||
	    !raw.lane_cnt || raw.lane_cnt > 4 || raw.phy_sel > 2 ||
	    raw.csi_3p_sel > 1)
		return -EINVAL;
	/* The 4.4 mapping processes all four nibbles, even unused lanes. */
	for (i = 0; i < 4; i++)
		if (((raw.lane_assign >> (4 * i)) & 0xf) >= 5)
			return -EINVAL;

	result.lane_cnt = raw.lane_cnt;
	result.lane_assign = raw.lane_assign;
	result.phy_sel = raw.phy_sel;
	result.csi_clk = raw.csi_clk;
	result.csi_3p_sel = raw.csi_3p_sel;
	result.num_cid = raw.lut.num_cid;
	for (i = 0; i < result.num_cid; i++) {
		struct monterey_csid_entry *entry = &result.entries[i];

		if (copy_from_user(entry, u64_to_user_ptr(raw.lut.entries[i]),
				   sizeof(*entry)))
			return -EFAULT;
		/* The SDK defines decode values 0..5. */
		if (entry->cid >= MONTEREY_CSID_MAX_CID || entry->dt < 0x12 ||
		    entry->dt > 0x37 || entry->decode_format > 5)
			return -EINVAL;
		/* A CID selects one hardware LUT slot; do not overwrite it. */
		if (seen_cids & (1U << entry->cid))
			return -EINVAL;
		seen_cids |= 1U << entry->cid;
	}
	*out = result;
	return 0;
}
