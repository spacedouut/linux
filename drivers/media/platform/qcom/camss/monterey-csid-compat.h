/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MONTEREY_CSID_COMPAT_H
#define MONTEREY_CSID_COMPAT_H

#include <linux/types.h>

#define MONTEREY_CSID_MAX_CID 16

struct monterey_csid_entry {
	u8 cid;
	u8 dt;
	u8 decode_format;
};

/* Owned snapshot: never contains user addresses. */
struct monterey_csid_config {
	u8 lane_cnt;
	u16 lane_assign;
	u8 phy_sel;
	u32 csi_clk;
	u8 csi_3p_sel;
	u8 num_cid;
	struct monterey_csid_entry entries[MONTEREY_CSID_MAX_CID];
};

int monterey_csid_copy_config(struct monterey_csid_config *out,
			     const void __user *arg);
#endif
