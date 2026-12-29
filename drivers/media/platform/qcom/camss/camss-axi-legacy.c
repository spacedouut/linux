// SPDX-License-Identifier: GPL-2.0-only
/* Unpublished bookkeeping for the legacy VFE AXI protocol. */
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/videodev2.h>

#include "camss-axi-legacy.h"

static struct camss_axi_slot *camss_axi_lookup(struct camss_axi_ledger *ledger,
					       u32 handle)
{
	u32 source = handle & 0xff;

	if (source >= CAMSS_AXI_SOURCES || !handle ||
	    ledger->slots[source].handle != handle)
		return NULL;
	return &ledger->slots[source];
}

int camss_axi_request(struct camss_axi_ledger *ledger,
		      const struct camss_axi_request *request, u32 *handle)
{
	struct camss_axi_slot *slot;
	u32 next;

	/* This first subset describes single-plane GREY RDI only. */
	/* The pinned CSID index spans four decoders, independent of RDI0..2. */
	if (request->source < 5 || request->source >= CAMSS_AXI_SOURCES ||
	    request->format != V4L2_PIX_FMT_GREY ||
	    request->init_frame_drop >= 31 || request->skip_pattern >= 12 ||
	    !request->width || !request->height ||
	    request->stride < request->width ||
	    request->scan_lines < request->height || request->csid_src > 3 ||
	    request->rdi_cid > 15 || request->plane_format != 0 ||
	    request->frame_base > 1 || request->buf_divert > 1 ||
	    request->controllable_output > 1 || request->rdi_input_type >= 2)
		return -EINVAL;
	slot = &ledger->slots[request->source];
	if (slot->handle)
		return -EBUSY;
	/* Never recycle a generation: fail closed on 24-bit exhaustion. */
	if (ledger->generation >= 0xffffff)
		return -EOVERFLOW;
	next = ledger->generation + 1;
	slot->request = *request;
	slot->active = false;
	slot->handle = (next << 8) | request->source;
	ledger->generation = next;
	ledger->revision++;
	*handle = slot->handle;
	return 0;
}

int camss_axi_prepare(struct camss_axi_ledger *ledger, const u32 *handles,
		      unsigned int count, bool start,
		      struct camss_axi_transaction *transaction)
{
	struct camss_axi_transaction tmp = { .start = start,
					     .revision = ledger->revision };
	struct camss_axi_slot *slot;
	unsigned int i, j;

	if (!count || count > CAMSS_AXI_MAX_BATCH)
		return -EINVAL;
	for (i = 0; i < count; i++) {
		slot = camss_axi_lookup(ledger, handles[i]);
		if (!slot || slot->active == start)
			return -EINVAL;
		/* V2 ignores duplicate handles in a batch. */
		for (j = 0; j < tmp.count; j++)
			if (tmp.handles[j] == handles[i])
				break;
		if (j == tmp.count)
			tmp.handles[tmp.count++] = handles[i];
	}
	*transaction = tmp;
	return 0;
}

int camss_axi_commit(struct camss_axi_ledger *ledger,
		     const struct camss_axi_transaction *transaction)
{
	struct camss_axi_transaction checked;
	unsigned int i;
	int ret;

	if (transaction->revision != ledger->revision)
		return -EINVAL;
	ret = camss_axi_prepare(ledger, transaction->handles,
				transaction->count, transaction->start, &checked);
	if (ret || checked.count != transaction->count)
		return -EINVAL;
	for (i = 0; i < checked.count; i++)
		camss_axi_lookup(ledger, checked.handles[i])->active = checked.start;
	ledger->revision++;
	return 0;
}

int camss_axi_release(struct camss_axi_ledger *ledger, u32 handle)
{
	struct camss_axi_slot *slot = camss_axi_lookup(ledger, handle);

	if (!slot || slot->active)
		return -EINVAL;
	memset(slot, 0, sizeof(*slot));
	ledger->revision++;
	return 0;
}
