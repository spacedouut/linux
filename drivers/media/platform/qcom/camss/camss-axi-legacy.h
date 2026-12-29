/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef CAMSS_AXI_LEGACY_H
#define CAMSS_AXI_LEGACY_H

#include <linux/types.h>

/* Internal bookkeeping only. Callers must serialize all operations. */
#define CAMSS_AXI_SOURCES 8
#define CAMSS_AXI_MAX_BATCH 7

struct camss_axi_request {
	u32 session_id, stream_id, format, source;
	u32 width, height, stride, scan_lines, plane_format, offset;
	u32 burst_count, hfr_mode, init_frame_drop, skip_pattern;
	u32 controllable_output, burst_len, rdi_input_type, vt_enable;
	u8 csid_src, rdi_cid, frame_base, buf_divert;
};

struct camss_axi_slot {
	struct camss_axi_request request;
	u32 handle;
	bool active;
};

struct camss_axi_ledger {
	struct camss_axi_slot slots[CAMSS_AXI_SOURCES];
	u32 generation;
	u64 revision;
};

struct camss_axi_transaction {
	u64 revision;
	u32 handles[CAMSS_AXI_MAX_BATCH];
	u8 count;
	bool start;
};

int camss_axi_request(struct camss_axi_ledger *ledger,
		      const struct camss_axi_request *request, u32 *handle);
int camss_axi_prepare(struct camss_axi_ledger *ledger, const u32 *handles,
		      unsigned int count, bool start,
		      struct camss_axi_transaction *transaction);
int camss_axi_commit(struct camss_axi_ledger *ledger,
		     const struct camss_axi_transaction *transaction);
int camss_axi_release(struct camss_axi_ledger *ledger, u32 handle);
#endif
