// SPDX-License-Identifier: GPL-2.0-only
/* One pinned Monterey RDI queue. No registration or graph programming. */
#include <linux/scatterlist.h>
#include <media/videobuf2-dma-sg.h>
#include <media/v4l2-event.h>
#include "camss.h"
#include "camss-legacy-native.h"

/* The provider holds graph ownership through detach. Check actual enabled
 * links as well as cached selectors, which can survive a link removal.
 */
static int native_graph(struct camss_legacy_native *n, unsigned int rdi)
{
	struct camss *camss = n->video->camss;
	struct legacy_ispif_native_route *r = &n->route;
	const struct monterey_csid_config *cfg = &n->csi;
	const struct csid_format_info *fmt;
	struct csiphy_device *phy;
	struct csid_device *csid;
	struct vfe_line *line;
	struct media_pad *pad;
	unsigned int i;

	if (camss->res->version != CAMSS_8998 || !camss->ispif ||
	    (unsigned int)r->vfe >= camss->res->vfe_num ||
	    (unsigned int)r->csid >= camss->res->csid_num ||
	    cfg->phy_sel >= camss->res->csiphy_num ||
	    rdi >= camss->vfe[r->vfe].res->line_num)
		return -ENOLINK;
	line = &camss->vfe[r->vfe].line[rdi];
	csid = &camss->csid[r->csid];
	phy = &camss->csiphy[cfg->phy_sel];
	if (&line->video_out != n->video ||
	    media_pad_remote_pad_unique(&n->video->pad) != &line->pads[MSM_VFE_PAD_SRC] ||
	    !camss_provider_csi(phy, csid, cfg) ||
	    csid->testgen.enabled || csid->tpg_linked || cfg->csi_3p_sel ||
	    csid->phy.csiphy_id != cfg->phy_sel || csid->phy.lane_cnt != cfg->lane_cnt ||
	    csid->fmt[MSM_CSID_PAD_SINK].code != MEDIA_BUS_FMT_Y8_1X8)
		return -ENOLINK;
	fmt = csid_get_fmt_entry(csid->res->formats->formats,
				 csid->res->formats->nformats, MEDIA_BUS_FMT_Y8_1X8);
	if (!fmt || fmt->code != MEDIA_BUS_FMT_Y8_1X8 ||
	    fmt->data_type != cfg->entries[0].dt ||
	    fmt->decode_format != cfg->entries[0].decode_format)
		return -ENOLINK;

	pad = media_pad_remote_pad_unique(&line->pads[MSM_VFE_PAD_SINK]);
	for (i = 0; i < camss->ispif->line_num; i++) {
		struct ispif_line *in = &camss->ispif->line[i];

		if (pad == &in->pads[MSM_ISPIF_PAD_SRC] && in->csid_id == r->csid &&
		    in->vfe_id == r->vfe && in->interface == r->intf &&
		    media_pad_remote_pad_unique(&in->pads[MSM_ISPIF_PAD_SINK]) ==
			    &csid->pads[MSM_CSID_PAD_SRC])
			return 0;
	}
	return -ENOLINK;
}

static int native_configure(void *data, const struct monterey_csid_config *csi,
			    const struct legacy_ispif_routes *routes)
{
	struct camss_legacy_native *n = data;
	const struct monterey_csid_config *p = &n->csi;
	struct legacy_ispif_native_route live;
	struct camss_video *video;
	struct vb2_queue *q = &n->video->vb2_q;
	struct v4l2_requestbuffers req = {
		.type = q->type, .memory = V4L2_MEMORY_DMABUF,
		.count = n->batch ? n->batch->count : 1,
	};
	int ret;

	ret = camss_ispif_resolve_legacy(n->video->camss, routes, &live, &video);
	if (ret)
		return ret;
	if (video != n->video)
		return -ENOLINK;
	ret = camss_ispif_validate_native_route(routes, &n->route);
	if (ret)
		return ret;
	if (csi->num_cid != 1 || p->num_cid != 1 || csi->entries[0].cid ||
	    csi->lane_cnt != p->lane_cnt || csi->lane_assign != p->lane_assign ||
	    csi->phy_sel != p->phy_sel || csi->csi_clk != p->csi_clk ||
	    csi->csi_3p_sel != p->csi_3p_sel ||
	    memcmp(csi->entries, p->entries, sizeof(p->entries[0])))
		return -ENOLINK;

	guard(mutex)(&n->video->q_lock);
	/* A binding can outlive a failed stop on the previous request. */
	if (READ_ONCE(n->video->camss->stop_fault))
		return -EIO;
	if (q->min_queued_buffers > 1 || q->owner || vb2_is_busy(q) || vb2_is_streaming(q))
		return -EBUSY;
	ret = vb2_reqbufs(q, &req);
	if (!ret) {
		if (n->batch && req.count < n->batch->count) {
			vb2_queue_release(q);
			return -ENOMEM;
		}
		n->capacity = n->batch ? n->batch->count : 1;
		q->owner = n;
		n->allocated = true;
	}
	return ret;
}

static int native_unconfigure(void *data)
{
	struct camss_legacy_native *n = data;
	struct vb2_queue *q = &n->video->vb2_q;

	guard(mutex)(&n->video->q_lock);
	if (n->allocated) {
		vb2_queue_release(q);
		q->owner = NULL;
		n->allocated = false;
		n->capacity = 0;
	}
	return 0;
}

/* CAMSS programs one base address. As in vb2-dma-contig, adjacent
 * mapped segments can cover a single linear plane.
 */
static bool legacy_dma_covers(struct sg_table *sgt, u32 length)
{
	struct scatterlist *sg;
	unsigned int i;
	u64 next;

	if (!sgt || !sgt->sgl || !length)
		return false;
	next = sg_dma_address(sgt->sgl);
	if (next > U32_MAX - (length - 1))
		return false;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		if (sg_dma_address(sg) != next || !sg_dma_len(sg))
			return false;
		if (sg_dma_len(sg) >= length)
			return true;
		length -= sg_dma_len(sg);
		next += sg_dma_len(sg);
	}
	return false;
}

int camss_legacy_native_submit(struct camss_legacy_native *n, unsigned int index,
			       const struct camss_legacy_buffer_refs *refs)
{
	struct vb2_queue *q = &n->video->vb2_q;
	const struct camss_legacy_plane_ref *ref = refs->planes;
	struct v4l2_plane plane = { .m.fd = ref->fd, .length = ref->length };
	struct v4l2_buffer b = {
		.type = q->type, .memory = V4L2_MEMORY_DMABUF,
		.length = 1, .m.planes = &plane,
	};
	struct vb2_buffer *vb;
	struct sg_table *sgt;
	int ret;

	guard(mutex)(&n->video->q_lock);
	if (READ_ONCE(n->video->camss->stop_fault))
		return -EIO;
	if (n->stopping)
		return -EBUSY;
	if (index >= n->capacity || q->owner != n)
		return -EINVAL;
	b.index = index;
	if (refs->count != 1 || !ref->length || ref->offset || ref->length > U32_MAX ||
	    n->video->active_fmt.fmt.pix_mp.num_planes != 1 ||
	    n->video->has_custom_plane_layout || n->video->has_extra_output_plane_cfg ||
	    n->video->required_extrabuffer_size)
		return -EINVAL;
	/* PREPARE imports without submission. QBUF reuses the prepared object.
	 * A closed or replaced fd can fail this request but cannot redirect DMA.
	 */
	ret = vb2_prepare_buf(q, NULL, &b);
	if (ret)
		return ret;
	vb = vb2_get_buffer(q, index);
	if (!vb || !vb->prepared || vb->planes[0].dbuf != ref->buf)
		return -ESTALE;
	sgt = vb2_dma_sg_plane_desc(vb, 0);
	if (!legacy_dma_covers(sgt, ref->length))
		return -ERANGE;
	return vb2_qbuf(q, NULL, &b);
}

static int native_queue(void *data, const struct camss_legacy_buffer_refs *refs)
{
	struct camss_legacy_native *n = data;
	const struct legacy_batch *batch = n->batch;
	unsigned int i;
	int ret;

	if (!batch)
		return camss_legacy_native_submit(n, 0, refs);

	for (i = 0; i < batch->queued; i++) {
		unsigned int index = batch->order[i];

		ret = camss_legacy_native_submit(n, index, batch->refs[index]);
		if (ret)
			return ret;
	}
	return 0;
}

/* Called under done_wq.lock, possibly in IRQ context. Never touch a file,
 * sleep, take the ownership mutex or attempt to consume the buffer here.
 */
static int native_wake(wait_queue_entry_t *entry, unsigned int mode,
		       int flags, void *key)
{
	struct camss_legacy_native *n =
		container_of(entry, struct camss_legacy_native, entry);

	WRITE_ONCE(*n->notified, true);
	schedule_work(n->collect);
	wake_up_interruptible(n->wait);
	return 0;
}

static void native_detach(struct camss_legacy_native *n)
{
	if (n->listening) {
		remove_wait_queue(&n->video->vb2_q.done_wq, &n->entry);
		n->listening = false;
	}
	WRITE_ONCE(*n->notified, false);
}

void camss_native_abort_start(struct camss_legacy_native *n)
{
	/* The writer is staged until camss_8998_stream succeeds. Even a
	 * failure before VFE enable must leave an active sibling alone.
	 */
	native_detach(n);
}

static int native_start(void *data, const struct camss_axi_request *r)
{
	struct camss_legacy_native *n = data;
	struct camss_video *v = n->video;
	struct vb2_queue *q = &v->vb2_q;
	const struct v4l2_pix_format_mplane *fmt = &v->active_fmt.fmt.pix_mp;
	static const int interfaces[] = { 1, 3, 4 }; /* RDI0, RDI1, RDI2 */
	int ret;

	guard(mutex)(&v->q_lock);
	if (r->session_id != n->session_id || r->stream_id != n->stream_id ||
	    r->source < 5 || r->source > 7 ||
	    n->route.intf != interfaces[r->source - 5] ||
	    n->route.csid != r->csid_src || r->rdi_cid ||
	    r->width != fmt->width || r->height != fmt->height ||
	    r->format != fmt->pixelformat || r->stride != fmt->plane_fmt[0].bytesperline ||
	    r->scan_lines != r->height ||
	    (u64)r->stride * r->height != fmt->plane_fmt[0].sizeimage ||
	    r->offset || r->burst_count || r->hfr_mode || r->init_frame_drop ||
	    r->skip_pattern || r->controllable_output || r->burst_len ||
	    r->rdi_input_type || r->vt_enable || r->frame_base > 1 || r->buf_divert)
		return -EOPNOTSUPP;
	ret = native_graph(n, r->source - 5);
	if (ret)
		return ret;
	init_waitqueue_func_entry(&n->entry, native_wake);
	add_wait_queue(&q->done_wq, &n->entry);
	n->listening = true;
	v->legacy_start = n;
	ret = vb2_streamon(q, q->type);
	v->legacy_start = NULL;
	if (ret) {
		/* Stage failures already detached before native unwind. */
		if (n->listening)
			camss_native_abort_start(n);
		return ret;
	}
	n->started = true;
	return 0;
}

static int native_stop_queue(void *data, bool force)
{
	struct camss_legacy_native *n = data;
	struct vb2_queue *q = &n->video->vb2_q;
	int ret;

	guard(mutex)(&n->video->q_lock);
	native_detach(n);
	if (!n->started)
		return 0;
	n->stopping = true;
	/* Keep input live for both pseudo-SOFs. Only the final writer or
	 * coordinated group teardown may halt and reset the whole VFE.
	 */
	if (!n->group_stop) {
		ret = vfe_48_retire_line(n->video, force);
		if (ret < 0)
			return ret;
		if (ret > 0) {
			if (!force) {
				ret = camss_ispif_stop_legacy(n->video, &n->route);
				if (ret)
					return ret;
			}
			goto retired;
		}
	}
	if (!force) {
		ret = camss_ispif_stop_legacy(n->video, &n->route);
		if (ret)
			return ret;
	}
	ret = vfe_48_drain(n->video);
	if (ret && !force)
		return ret;
	/* On forced close the provider must still guarantee retirement,
	 * including recovery from an unacknowledged halt. Forbid reuse.
	 */
	if (ret)
		WRITE_ONCE(n->video->camss->stop_fault, -EIO);
	n->fence(n->video);
retired:
	ret = vb2_streamoff(q, q->type);
	if (!ret) {
		n->started = false;
		n->stopping = false;
		/* V4L2 may mask subdevice stop failures. Keep the slot for
		 * explicit cancellation and never emit a successful frame.
		 */
		if (READ_ONCE(n->video->camss->stop_fault))
			return -EIO;
	}
	return ret;
}

static int native_stop(void *data)
{
	return native_stop_queue(data, false);
}

void camss_native_drain(void *data)
{
	struct camss_legacy_native *n = data;

	native_stop_queue(n, true);
	native_unconfigure(n);
	n->started = false;
}

static void native_event(void *data, const struct camss_legacy_buf_event *event)
{
	struct camss_legacy_native *n = data;

	/* The queue handle is distinct from the AXI stream handle. */
	n->completion = *event;
	n->completion.handle = n->bufq_handle;
}

int camss_legacy_native_dequeue(struct camss_legacy_native *n,
				struct camss_legacy_buf_event_input *input)
{
	struct vb2_queue *q = &n->video->vb2_q;
	struct v4l2_plane plane = {};
	struct v4l2_buffer b = {
		.type = q->type, .memory = V4L2_MEMORY_DMABUF,
		.length = 1, .m.planes = &plane,
	};
	int ret;

	guard(mutex)(&n->video->q_lock);
	WRITE_ONCE(*n->notified, false);
	if (n->stopping)
		return -EBUSY;
	ret = vb2_dqbuf(q, &b, true);
	if (ret)
		return ret;
	if (n->capacity > 1 && READ_ONCE(n->video->camss->stop_fault))
		return -EIO;
	if (b.index >= n->capacity ||
	    plane.bytesused != n->video->active_fmt.fmt.pix_mp.plane_fmt[0].sizeimage ||
	    b.flags & V4L2_BUF_FLAG_ERROR ||
	    b.timestamp.tv_sec < 0 || b.timestamp.tv_usec < 0 ||
	    b.timestamp.tv_usec >= USEC_PER_SEC)
		return -EIO;
	if (n->capacity > 1)
		input->buf_idx = b.index;
	input->frame_id = b.sequence;
	input->timestamp_ns = (u64)b.timestamp.tv_sec * NSEC_PER_SEC +
			      b.timestamp.tv_usec * NSEC_PER_USEC;
	return 0;
}

const struct camss_legacy_backend_ops camss_native_ops = {
	.configure = native_configure,
	.unconfigure = native_unconfigure,
	.queue = native_queue,
	/* Fence before the lifecycle releases its reference or emits an event. */
	.unqueue = native_stop,
	.start = native_start,
	.stop = native_stop,
	.event = native_event,
};
