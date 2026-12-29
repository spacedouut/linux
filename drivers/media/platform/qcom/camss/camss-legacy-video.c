// SPDX-License-Identifier: GPL-2.0-only
/* Standalone ownership for the legacy camera discovery video nodes. */
#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/iommu.h>
#include <linux/math64.h>
#include <linux/poll.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-event.h>
#include <linux/compat.h>
#include <linux/err.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <linux/uaccess.h>
#include <media/v4l2-device.h>
#include <media/v4l2-dev.h>
#include <media/v4l2-fh.h>

#include <media/v4l2-mc.h>
#include "camss.h"
#include "camss-legacy-native.h"

#include "camss-legacy-media.h"
#define LEGACY_STREAMS 32
#define MSM_CAMERA_PRIV_G_SESSION_ID (V4L2_CID_PRIVATE_BASE + 14)

/* Layout of msm_v4l2_format_data in the effective V2 UAPI. */
struct legacy_format {
	__u32 type, width, height, pixelformat;
	__u8 num_planes;
	__u32 plane_sizes[VIDEO_MAX_PLANES];
};

struct legacy_slot {
	/* HAL preparation survives DQBUF until the ISP queue is released. */
	struct camss_legacy_buffer_refs prepared;
	struct camss_legacy_buffer_refs refs;
	u32 fd;
	bool completed;
	u32 sequence;
	u64 timestamp;
};

struct legacy_fh {
	struct file *file;
	struct monterey_csid_config csi;
	struct legacy_ispif_cfg ispif;
	struct camss_axi_request request;
	bool armed, failed;
	struct legacy_slot *slots;
	unsigned int count, active, done;
	struct legacy_batch batch;
	u8 fifo[LEGACY_MAX_BUFFERS];
	unsigned int head;
	struct v4l2_fh fh;
	unsigned int camera, stream;
	bool stream_created, format_valid;
	struct legacy_format format;
};
/* msm_v4l2_event_data is sixteen 32-bit words on both ABIs. */
#define MSM_CAM_NOTIFY _IOW('V', BASE_VIDIOC_PRIVATE + 30, __u32[16])
#define MSM_CAMERA_EVENT (V4L2_EVENT_PRIVATE_START + 0x2000)
#define MSM_CAMERA_NOTIFY_ID 7
#define MSM_CAMERA_SHUTDOWN (V4L2_CID_PRIVATE_BASE + 12)
#define MSM_CAM_DAEMON_DISABLED _IOW('V', BASE_VIDIOC_PRIVATE + 35, __u32[16])

/* Effective msmb_isp.h. These private ioctls use fixed-width inline data. */
struct legacy_plane_wire {
	u32 width, height, stride, lines, format, offset;
	u8 csid, cid;
};

struct legacy_request_wire {
	u32 session, stream, vt, format, source;
	struct legacy_plane_wire plane[3];
	u32 burst, hfr;
	u8 frame_base;
	u32 drop, skip;
	u8 divert;
	u32 handle, controllable, burst_len, input;
};

/* msmb_isp.h: the PIX member determines the union size even on RDI.
 * CAMIF (20 words), testgen (8), fetch (8), then five PIX fields.
 */
struct legacy_input_wire {
	union {
		u32 pix[41];
		struct {
			u8 cid, frame_based;
		} rdi;
	};
	u32 source, pixel_clock;
};

static_assert(offsetof(struct legacy_input_wire, source) == 164);
static_assert(sizeof(struct legacy_input_wire) == 172);

struct legacy_update_wire {
	u32 count, operation;
	struct {
		u32 handle, format, stream, frame, skip;
		u32 other[26];
	} entry[15];
};

static_assert(sizeof(struct legacy_update_wire) == 1868);
#define LEGACY_UPDATE_STREAM _IOWR('V', BASE_VIDIOC_PRIVATE + 13, struct legacy_update_wire)
#define LEGACY_DEQUEUE_BUF _IOWR('V', BASE_VIDIOC_PRIVATE + 21, struct legacy_enqueue_wire)

struct legacy_cfg_wire {
	u8 count;
	u32 handles[8], command;
	u8 sync;
};

struct legacy_ext_wire {
	u32 type;
	__aligned_u64 data;
	u32 size;
};

struct legacy_ext_params {
	u32 num;
	struct legacy_ispif_entry entries[LEGACY_ISPIF_MAX_ROUTES];
	u32 pack[16][3];
	u32 right[LEGACY_ISPIF_MAX_ROUTES][4];
	u32 stereo;
	u16 width[2];
};

static_assert(sizeof(struct legacy_ext_wire) == 24);
static_assert(sizeof(struct legacy_ext_params) == 724);
static_assert(offsetof(struct legacy_cfg_wire, command) == 36);
static_assert(offsetof(struct legacy_cfg_wire, sync) == 40);
#define LEGACY_ISPIF_EXT _IOWR('V', BASE_VIDIOC_PRIVATE + 1, struct legacy_ext_wire)

/* Snapshot nested userspace data before taking either graph lock. */
static noinline_for_stack int legacy_copy_ext(struct legacy_ispif_cfg *cfg,
					      const struct legacy_ext_wire *wire)
{
	struct legacy_ext_params p;

	if (wire->size != sizeof(p))
		return -EINVAL;
	if (copy_from_user(&p, u64_to_user_ptr(wire->data), sizeof(p)))
		return -EFAULT;
	if (p.stereo || memchr_inv(p.pack, 0, sizeof(p.pack)))
		return -EOPNOTSUPP;
	cfg->type = wire->type;
	cfg->num = p.num;
	memcpy(cfg->entries, p.entries, sizeof(p.entries));
	return 0;
}

struct legacy_enqueue_wire {
	u32 handle;
	s32 index;
	struct {
		u32 fd, offset, length;
	} planes[3];
	u32 num_planes, dirty;
};

static_assert(sizeof(struct legacy_enqueue_wire) == 52);

struct legacy_queue_wire {
	u32 session, stream;
	u8 count;
	u32 handle, type;
};

struct legacy_phy_params {
	u8 lanes, settle;
	u16 mask;
	u8 combo, csid;
	u32 clock;
	u8 three_phase;
	__aligned_u64 data_rate;
};

struct legacy_lane_params {
	u16 assign, mask;
};

static_assert(sizeof(struct legacy_phy_params) == 24);
static_assert(offsetof(struct legacy_phy_params, data_rate) == 16);

struct legacy_csid_wire {
	u32 command;
	union {
		__aligned_u64 params;
		u32 version;
	};
};

static_assert(sizeof(struct legacy_csid_wire) == 16);
static_assert(offsetof(struct legacy_csid_wire, version) == 8);
static_assert(sizeof(struct legacy_request_wire) == 144);
static_assert(offsetof(struct legacy_request_wire, handle) == 128);
static_assert(sizeof(struct legacy_cfg_wire) == 44);
static_assert(sizeof(struct legacy_queue_wire) == 20);
static_assert(sizeof(struct legacy_ispif_cfg) == 368);

#define LEGACY_ISPIF_CFG _IOWR('V', BASE_VIDIOC_PRIVATE, struct legacy_ispif_cfg)
#define LEGACY_PHY_CFG _IOWR('V', BASE_VIDIOC_PRIVATE + 4, struct legacy_csid_wire)
#define LEGACY_CSID_CFG _IOWR('V', BASE_VIDIOC_PRIVATE + 5, struct legacy_csid_wire)
#define LEGACY_CSID_RELEASE _IOWR('V', BASE_VIDIOC_PRIVATE + 12, __u64)
#define LEGACY_REQ_BUF _IOWR('V', BASE_VIDIOC_PRIVATE + 1, struct legacy_queue_wire)
#define LEGACY_ENQUEUE_BUF _IOWR('V', BASE_VIDIOC_PRIVATE + 2, struct legacy_enqueue_wire)
#define LEGACY_REL_BUF _IOWR('V', BASE_VIDIOC_PRIVATE + 3, struct legacy_queue_wire)
#define LEGACY_REQ_STREAM _IOWR('V', BASE_VIDIOC_PRIVATE + 4, struct legacy_request_wire)
#define LEGACY_CFG_STREAM _IOWR('V', BASE_VIDIOC_PRIVATE + 5, struct legacy_cfg_wire)
#define LEGACY_REL_STREAM _IOWR('V', BASE_VIDIOC_PRIVATE + 6, u32)

#define LEGACY_INPUT_CFG _IOWR('V', BASE_VIDIOC_PRIVATE + 7, struct legacy_input_wire)
#define LEGACY_AHB_CFG _IOWR('V', BASE_VIDIOC_PRIVATE + 25, u32[3])
#define LEGACY_SMMU_ATTACH _IOWR('V', BASE_VIDIOC_PRIVATE + 15, u32[2])
#define LEGACY_REG_UPDATE _IOWR('V', BASE_VIDIOC_PRIVATE + 12, u32)

struct legacy_control {
	struct v4l2_subdev_fh *owner;
	struct camss_axi_ledger ledger;
	struct monterey_csid_config csi;
	struct legacy_ispif_cfg ispif;
	u32 handle;
	u32 input_source; /* VFE_RAW_0..2 (1..3), zero when unconfigured */
	bool decoder, routed, queue, streaming, provisional;
	bool immediate_stop, peer_retired;
	u32 bound_queue;
};

static long legacy_control_ioctl(struct v4l2_subdev_fh *fh, unsigned int cmd, void *arg);
static void legacy_control_close(struct v4l2_subdev_fh *fh);

struct camss_legacy_video {
	/* The catalog owns the sessions. One mutex serializes all queue
	 * transitions, including partial starts and coordinated shutdown.
	 */
	struct camss_legacy_video *parent, *sessions[LEGACY_CAMERAS];
	u32 queue_generation;
	struct legacy_control ctl;
	struct v4l2_subdev_fh *decoder_owner, *route_owner, *phy_owner;
	struct v4l2_subdev *phy_sd;
	u16 phy_mask;
	bool decoder_fault;
	struct legacy_fh *target;
	struct v4l2_subdev *decoder_sd, *ispif_sd;
	struct video_device *shared_input, *shared_output;
	struct v4l2_subdev_fh *ispif_owner;
	u32 ispif_vfes;
	struct clk *ahb_vote;
	struct v4l2_subdev_fh *vote_owner, *dma_owner;
	u32 dma_refs;
	struct kref refs;
	struct v4l2_device v4l2_dev;
	atomic_t releases;
	bool ready;
	struct legacy_catalog catalog;
	struct mutex lock;
	wait_queue_head_t wait;
	struct video_device *nodes[LEGACY_NODES];
	unsigned int native_users;
	unsigned int camera_users;
	__u32 streams[LEGACY_CAMERAS];
	bool config_open;
	bool daemon_present;
	bool dead;
	struct camss_legacy_native *native;
	struct legacy_listener *listeners;
	struct work_struct collect;
	bool notified;
	struct camss_legacy_lifecycle lc;
	void (*drain)(void *);
};

static struct camss_legacy_video *legacy_master(struct camss_legacy_video *l)
{
	return l->parent ?: l;
}

static struct camss_legacy_video *legacy_session(struct video_device *vdev)
{
	struct camss_legacy_video *root = video_get_drvdata(vdev);
	unsigned int i;

	for (i = 0; i < LEGACY_CAMERAS; i++)
		if (root->nodes[i + 1] == vdev)
			return root->sessions[i] ?: root;
	return root;
}

/* Called with bridge_lock. Node assignments are immutable after publish.
 * PHY2 INIT has no lane argument. Assign the first unclaimed half, then
 * require the matching CSID and mask at CFG. Never steal a live half.
 */
static struct camss_legacy_video *
listener_session(struct camss_legacy_video *root, struct video_device *node,
		 struct v4l2_subdev_fh *fh, bool init)
{
	struct camss_legacy_video *first = NULL;
	unsigned int i;

	if (!root || !root->sessions[0])
		return root;
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = root->sessions[i];

		if (!l || !l->native)
			continue;
		if (node == l->native->vfe_events || node == l->decoder_sd->devnode ||
		    node == l->ispif_sd->devnode)
			return l;
		if (node != l->phy_sd->devnode)
			continue;
		if (fh && l->phy_owner == fh)
			return l;
		if (!first && (!init || !l->phy_owner))
			first = l;
	}
	return first;
}

static void legacy_free(struct kref *ref)
{
	struct camss_legacy_video *legacy =
		container_of(ref, struct camss_legacy_video, refs);

	unsigned int i;

	for (i = 0; i < LEGACY_CAMERAS; i++)
		if (legacy->sessions[i] != legacy)
			kfree(legacy->sessions[i]);
	mutex_destroy(&legacy_master(legacy)->lock);
	kfree(legacy);
}

static void legacy_parent_release(struct v4l2_device *v4l2_dev)
{
	struct camss_legacy_video *legacy =
		container_of(v4l2_dev, struct camss_legacy_video, v4l2_dev);

	kref_put(&legacy_master(legacy)->refs, legacy_free);
}

static void legacy_vdev_release(struct video_device *vdev)
{
	struct camss_legacy_video *legacy = video_get_drvdata(vdev);

	atomic_inc(&legacy->releases);
	video_device_release(vdev);
	kref_put(&legacy_master(legacy)->refs, legacy_free);
}

static int legacy_open(struct file *file)
{
	struct video_device *vdev = video_devdata(file);
	struct camss_legacy_video *legacy = video_get_drvdata(vdev);
	struct legacy_fh *ctx;
	unsigned int i, slot;
	int ret = 0;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	mutex_lock(&legacy_master(legacy)->lock);
	if (legacy->dead || !legacy->ready)
		ret = -ENODEV;
	else if (legacy->native_users)
		ret = -EBUSY;
	else if (vdev == legacy->nodes[0]) {
		/* An older config owner may still have referenced camera files. */
		if (legacy_master(legacy)->config_open || legacy_master(legacy)->camera_users)
			ret = -EBUSY;
		else
			legacy_master(legacy)->config_open = true;
	} else if (!legacy_master(legacy)->config_open) {
		ret = -EACCES;
	} else {
		for (i = 0; i < LEGACY_CAMERAS; i++)
			if (vdev == legacy->nodes[i + 1])
				break;
		if (i == LEGACY_CAMERAS) {
			ret = -ENODEV;
		} else {
			for (slot = 0; slot < LEGACY_STREAMS; slot++)
				if (!(legacy_master(legacy)->streams[i] & (1U << slot)))
					break;
			if (slot == LEGACY_STREAMS) {
				ret = -EMFILE;
			} else {
				ctx->camera = i + 1;
				ctx->stream = slot;
				legacy_master(legacy)->streams[i] |= 1U << slot;
				legacy_master(legacy)->camera_users++;
			}
		}
	}
	if (!ret) {
		ctx->file = file;
		legacy = legacy_session(vdev);
		if (ctx->camera && legacy->native && !legacy->native->group &&
		    vdev->num == legacy->native->session_id &&
		    ctx->stream == legacy->native->stream_id)
			legacy->target = ctx;
		v4l2_fh_init(&ctx->fh, vdev);
		v4l2_fh_add(&ctx->fh, file);
		kref_get(&legacy_master(legacy)->refs);
	}
	mutex_unlock(&legacy_master(legacy)->lock);
	if (ret)
		kfree(ctx);
	return ret;
}

int camss_legacy_bind(struct camss_legacy_video *legacy,
		      const struct camss_legacy_backend_ops *ops, void *data,
		      void (*drain)(void *))
{
	guard(mutex)(&legacy_master(legacy)->lock);
	if (!ops || !drain)
		return -EINVAL;
	if (legacy->dead || legacy->ready || legacy->lc.ops)
		return -EBUSY;
	camss_legacy_lifecycle_init(&legacy->lc, ops, data);
	legacy->drain = drain;
	return 0;
}

/* Order: bridge_lock, legacy->lock, queue or graph mutex. Neither
 * notifier invalidation nor native release holds graph_mutex on entry.
 */
static DEFINE_MUTEX(bridge_lock);

/* isp/msm_isp_util.c expands the subscription mask on the VFE fd.
 * Keep the id and flags. Only the non-diverting buffer path is implemented.
 */
#define LEGACY_SUB_BUF_DIVERT (1U << 6)
#define LEGACY_BUF_DIVERT (V4L2_EVENT_PRIVATE_START + (1U << 8))
#define LEGACY_SUB_BUF_DONE (1U << 9)
#define LEGACY_BUF_DONE (V4L2_EVENT_PRIVATE_START + 7)

struct legacy_listener {
	struct legacy_listener *next;
	struct v4l2_fh *fh;
	struct v4l2_event_subscription sub;
};

/* Serialized with subdev close, before v4l2_fh_exit(). Revoke outstanding
 * subscriptions before another config owner can inherit the route.
 */
/* The open callback runs after fh_add. Serialize admission with detach
 * and with session shutdown, including handles with no subscriptions yet.
 */
int camss_legacy_vfe_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct vfe_line *line = v4l2_get_subdevdata(sd);
	struct camss_legacy_video *legacy;

	guard(mutex)(&bridge_lock);
	legacy = listener_session(line->video_out.camss->bridge, sd->devnode, NULL, false);
	if (!legacy)
		return -EBUSY;
	guard(mutex)(&legacy_master(legacy)->lock);
	if ((legacy->shared_output && legacy->shared_output != sd->devnode) ||
	    !legacy->native || legacy->native->event_sd != sd ||
	    fh->vfh.vdev != sd->devnode)
		return -EBUSY;
	if (!legacy->ready || legacy->dead || !legacy_master(legacy)->config_open ||
	    legacy_master(legacy)->daemon_present)
		return -ENODEV;
	if (in_compat_syscall())
		return -EOPNOTSUPP;
	fh->events_only = true;
	fh->listener_ioctl = legacy_control_ioctl;
	return 0;
}

static void legacy_revoke_listeners(struct video_device *node)
{
	struct v4l2_fh *fh;

	spin_lock_irq(&node->fh_lock);
	list_for_each_entry(fh, &node->fh_list, list) {
		struct v4l2_subdev_fh *listener = to_v4l2_subdev_fh(fh);

		if (!listener->events_only)
			continue;
		WRITE_ONCE(listener->revoked, true);
		wake_up_interruptible(&fh->wait);
	}
	spin_unlock_irq(&node->fh_lock);
}

/* The provider keeps its own pipeline reference until disconnect. Never
 * power down a shared sensor or VFE directly from a CSID ioctl.
 */
static void legacy_route_put(struct camss_legacy_video *legacy)
{
	lockdep_assert_held(&legacy_master(legacy)->lock);
	if (legacy->route_owner)
		camss_ispif_unprepare(legacy->ispif_sd);
	legacy->route_owner = NULL;
	legacy->ctl.immediate_stop = false;
	legacy->ctl.peer_retired = false;
	legacy->ctl.provisional = false;
	legacy->ctl.routed = false;
}

static void legacy_decoder_put(struct camss_legacy_video *legacy)
{
	lockdep_assert_held(&legacy_master(legacy)->lock);
	if (!legacy->decoder_owner)
		return;
	legacy->decoder_owner = NULL;
	legacy->ctl.decoder = false;
	legacy_route_put(legacy);
	v4l2_pipeline_pm_put(&legacy->native->video->vdev.entity);
}

static int legacy_decoder_init(struct camss_legacy_video *legacy,
			       struct v4l2_subdev_fh *fh, struct legacy_csid_wire *wire)
{
	struct csid_device *csid = v4l2_get_subdevdata(legacy->decoder_sd);
	struct media_entity *entity = &legacy->native->video->vdev.entity;
	int ret;

	lockdep_assert_held(&legacy_master(legacy)->lock);
	if (legacy->decoder_owner)
		return -EINVAL;
	if (legacy->lc.owner)
		return -EBUSY;
	if (legacy->decoder_fault || READ_ONCE(csid->camss->stop_fault))
		return -EIO;
	ret = v4l2_pipeline_pm_get(entity);
	if (ret)
		return ret;
	if (!csid->power_on) {
		v4l2_pipeline_pm_put(entity);
		return -EIO;
	}
	wire->version = csid_hw_version(csid);
	ret = csid->res->hw_ops->reset(csid);
	if (ret) {
		/* An outstanding reset IRQ must not satisfy a subsequent INIT. */
		legacy->decoder_fault = true;
		v4l2_pipeline_pm_put(entity);
		return ret;
	}
	csid->phy.need_vc_update = true;
	legacy->decoder_owner = fh;
	return 0;
}

static void legacy_phy_put(struct camss_legacy_video *legacy)
{
	struct csiphy_device *phy;

	if (!legacy->phy_owner)
		return;
	phy = v4l2_get_subdevdata(legacy->phy_sd);
	mutex_lock(&phy->camss->stream_lock);
	legacy->phy_mask = 0;
	phy->legacy_timing = false;
	for (unsigned int i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *other = legacy_master(legacy)->sessions[i];

		if (other && other->phy_sd == legacy->phy_sd && other->phy_mask)
			phy->legacy_timing = true;
	}
	mutex_unlock(&phy->camss->stream_lock);
	legacy->phy_owner = NULL;
	legacy->phy_mask = 0;
	v4l2_pipeline_pm_put(&legacy->native->video->vdev.entity);
}

static int legacy_phy_command(struct camss_legacy_video *legacy, struct v4l2_subdev_fh *fh,
			      u32 op, const struct legacy_phy_params *p, u16 release_mask)
{
	struct camss_legacy_native *n = legacy->native;
	struct csiphy_device *phy = v4l2_get_subdevdata(legacy->phy_sd);
	struct media_pad *src;
	u16 mask;
	int ret;

	if (legacy->lc.owner || (legacy->phy_owner && legacy->phy_owner != fh))
		return -EBUSY;
	if (!op) {
		if (legacy->phy_owner)
			return -EBUSY;
		ret = v4l2_pipeline_pm_get(&n->video->vdev.entity);
		if (ret)
			return ret;
		legacy->phy_owner = fh;
		return 0;
	}
	if (!legacy->phy_owner)
		return -EINVAL;
	if (op == 2) {
		if (release_mask && legacy->phy_mask && release_mask != legacy->phy_mask)
			return -EINVAL;
		legacy_phy_put(legacy);
		return 0;
	}

	guard(mutex)(&phy->camss->stream_lock);
	src = media_pad_remote_pad_unique(&phy->camss->csid[n->route.csid].pads[MSM_CSID_PAD_SINK]);
	if (src == &phy->pads[MSM_CSIPHY_PAD_SRC])
		mask = BIT(0) | BIT(1);
	else if (phy->combo_mode && src == &phy->pads[MSM_CSIPHY_PAD_SRC + 2])
		mask = BIT(3) | BIT(4);
	else
		return -ENOLINK;
	/* The native provider pins the full downstream timer rate. Never
	 * reinterpret a count supplied for another clock or lane pair.
	 */
	/* The HAL configures the low pair as a single sensor first.
	 * combo_mode describes the graph capacity, not whether the
	 * second PHY2 lane pair was requested by this particular CFG.
	 */
	if (p->lanes != 1 || p->mask != mask ||
	    (p->combo != phy->combo_mode &&
	     !(phy->combo_mode && !p->combo && mask == (BIT(0) | BIT(1)))) ||
	    p->csid != n->route.csid || p->three_phase ||
	    phy->timer_clk_rate != 200000000 || (p->clock && p->clock != phy->timer_clk_rate))
		return -EOPNOTSUPP;
	if (phy->legacy_timing && phy->legacy_settle != p->settle)
		return -EBUSY;
	phy->legacy_settle = p->settle;
	phy->legacy_timing = true;
	legacy->phy_mask = mask;
	return 0;
}

/* INIT has no CSID. Only an unconfigured reservation may move when
 * the first CFG identifies the other leg of a combo PHY. With two INITs
 * both pipelines already have PM references, so swap just the owners.
 */
static int legacy_phy_config(struct camss_legacy_video *from, struct v4l2_subdev_fh *fh,
			     const struct legacy_phy_params *p)
{
	unsigned int i;

	if (from->phy_owner != fh || from->phy_mask || from->lc.owner ||
	    from->native->route.csid == p->csid)
		return legacy_phy_command(from, fh, 1, p, 0);
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *to = legacy_master(from)->sessions[i];
		struct v4l2_subdev_fh *prior;
		int ret;

		if (!to || !to->native || to->phy_sd != from->phy_sd ||
		    to->native->route.csid != p->csid)
			continue;
		if (!to->ready || to->dead || to->phy_mask || to->lc.owner)
			return -EBUSY;
		prior = to->phy_owner;
		if (!prior) {
			ret = v4l2_pipeline_pm_get(&to->native->video->vdev.entity);
			if (ret)
				return ret;
		}
		to->phy_owner = fh;
		ret = legacy_phy_command(to, fh, 1, p, 0);
		if (ret)
			to->phy_owner = prior;
		else
			from->phy_owner = prior;
		if (!prior) {
			struct camss_legacy_video *drop = ret ? to : from;

			v4l2_pipeline_pm_put(&drop->native->video->vdev.entity);
		}
		return ret;
	}
	return -ENOLINK;
}

/* These requests are per VFE, before an RDI or session is selected.
 * listener_session resolves the same first line for a shared endpoint.
 */
static void legacy_vfe_drop(struct camss_legacy_video *l, struct v4l2_subdev_fh *fh)
{
	if (l->ahb_vote && (!fh || l->vote_owner == fh)) {
		if (clk_set_min_rate(l->ahb_vote, 0))
			dev_warn(l->native->video->camss->dev, "AHB vote release failed\n");
		l->ahb_vote = NULL;
		l->vote_owner = NULL;
	}
	if (!fh || l->dma_owner == fh) {
		l->dma_owner = NULL;
		l->dma_refs = 0;
	}
}

static int legacy_vfe_global(struct camss_legacy_video *l, struct v4l2_subdev_fh *fh,
			     unsigned int cmd, const u32 *w)
{
	struct camss *camss = l->native->video->camss;
	struct vfe_device *vfe = &camss->vfe[l->native->route.vfe];
	struct clk *ahb = NULL, *core = NULL;
	unsigned long rate;
	int ret, i;

	if (!l->ready || l->dead || !legacy_master(l)->config_open ||
	    legacy_master(l)->daemon_present || READ_ONCE(camss->stop_fault))
		return -ENODEV;
	if (cmd == LEGACY_SMMU_ATTACH) {
		/* VB2 maps through the already attached non-secure platform
		 * domain. Each open owns its legacy attachment references.
		 */
		/* DETACH carries no security selector. It can only release
		 * this file's previously accepted non-secure attachment.
		 */
		if (w[1] > 1 || (w[0] != 1 && !(w[1] && !w[0])))
			return -EOPNOTSUPP;
		if (!device_iommu_mapped(camss->dev))
			return -ENODEV;
		if (l->dma_owner && l->dma_owner != fh)
			return -EBUSY;
		if (w[1]) {
			if (!l->dma_refs)
				return -EINVAL;
			if (!--l->dma_refs)
				l->dma_owner = NULL;
		} else {
			if (l->dma_refs == U32_MAX)
				return -EOVERFLOW;
			l->dma_owner = fh;
			l->dma_refs++;
		}
		return 0;
	}
	if (!w[0] || w[0] > 4)
		return -EINVAL;
	if (l->vote_owner && l->vote_owner != fh)
		return -EBUSY;
	guard(mutex)(&vfe->power_lock);
	if (!vfe->power_count)
		return -EPIPE;
	for (i = 0; i < vfe->nclocks; i++) {
		struct camss_clock *c = &vfe->clock[i];

		if (!strcmp(c->name, "ahb"))
			ahb = c->clk;
		if (c->nfreqs && !strncmp(c->name, "vfe", 3))
			core = c->clk;
	}
	if (!ahb || !core)
		return -ENODEV;
	/* 8998 has one high level for nominal and turbo. Match the
	 * source-clock floor even when userspace drops its own vote.
	 */
	rate = w[0] == 2 || w[0] == 3 || clk_get_rate(core) > 480000000 ?
		80000000 : 37500000;
	/* Request the bandwidth floor in cycles, not the nominal PLL
	 * table value. Fractional dividers may round it by a few Hz.
	 */
	ret = clk_set_min_rate(ahb, rate);
	pr_info_ratelimited("q1cam ahb floor=%lu actual=%lu result=%d\n",
			    rate, clk_get_rate(ahb), ret);
	if (ret)
		return ret;
	l->ahb_vote = ahb;
	l->vote_owner = fh;
	return clk_get_rate(ahb) >= rate ? 0 : -ERANGE;
}

static void legacy_drop_events(struct camss_legacy_video *legacy, struct v4l2_fh *fh)
{
	struct legacy_listener **link = &legacy->listeners;

	if (!fh && legacy->native) {
		legacy_vfe_drop(legacy, NULL);
		legacy_master(legacy)->ispif_owner = NULL;
		legacy_master(legacy)->ispif_vfes = 0;
		legacy_decoder_put(legacy);
		legacy_phy_put(legacy);
		if (legacy->phy_sd)
			legacy_revoke_listeners(legacy->phy_sd->devnode);
		legacy->route_owner = NULL;
		legacy->ctl.routed = false;
		legacy_revoke_listeners(legacy->native->vfe_events);
		if (legacy->decoder_sd)
			legacy_revoke_listeners(legacy->decoder_sd->devnode);
		if (legacy->ispif_sd)
			legacy_revoke_listeners(legacy->ispif_sd->devnode);
	}
	while (*link) {
		struct legacy_listener *entry = *link;

		if (fh && entry->fh != fh) {
			link = &entry->next;
			continue;
		}
		v4l2_event_unsubscribe(entry->fh, &entry->sub);
		*link = entry->next;
		kfree(entry);
	}
}

static int legacy_vfe_one(struct camss_legacy_video *legacy, struct v4l2_fh *fh,
			  const struct v4l2_event_subscription *sub, u32 type, bool add)
{
	struct legacy_listener **link, *entry;
	struct v4l2_event_subscription event = *sub;
	int ret;

	event.type = type;
	for (link = &legacy->listeners; *link; link = &(*link)->next)
		if ((*link)->fh == fh && (*link)->sub.id == event.id &&
		    (*link)->sub.type == type)
			break;
	entry = *link;
	if (!add) {
		ret = v4l2_event_unsubscribe(fh, &event);
		if (!ret && entry) {
			*link = entry->next;
			kfree(entry);
		}
		return ret;
	}
	if (entry)
		return 0;
	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;
	ret = v4l2_event_subscribe(fh, &event, 100, NULL);
	if (ret) {
		kfree(entry);
		return ret;
	}
	entry->fh = fh;
	entry->sub = event;
	*link = entry;
	return 0;
}

static int legacy_vfe_change(struct v4l2_subdev *sd, struct v4l2_fh *fh,
			     const struct v4l2_event_subscription *sub, bool add)
{
	struct vfe_line *line = v4l2_get_subdevdata(sd);
	struct camss_legacy_video *legacy;
	u32 mask;
	int ret;

	guard(mutex)(&bridge_lock);
	legacy = listener_session(line->video_out.camss->bridge, sd->devnode, NULL, false);
	if (!legacy)
		return -ENOIOCTLCMD;
	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy->native || legacy->native->vfe_events != sd->devnode ||
	    legacy->native->video != &line->video_out || fh->vdev != sd->devnode)
		return -ENOIOCTLCMD;
	if (!to_v4l2_subdev_fh(fh)->events_only ||
	    READ_ONCE(to_v4l2_subdev_fh(fh)->revoked))
		return -ENODEV;
	if (!sub) {
		legacy_drop_events(legacy, fh);
		return 0;
	}
	if (!legacy->ready || legacy->dead || !legacy_master(legacy)->config_open ||
	    legacy_master(legacy)->daemon_present)
		return -ENODEV;
	/* Meta scans indices 0 through 12, in order, without rollback. */
	mask = sub->type & ((1U << 13) - 1);
	if (!mask)
		return 0;
	if (in_compat_syscall())
		return -EOPNOTSUPP;
	for (unsigned int bit = 0; bit < 13; bit++) {
		/* msmb_isp.h and msm_isp_subscribe_event_mask(): expand
		 * stats into 15 counters and source events into PIX/RDI0-2.
		 * Only actual CAMSS events may wake these subscriptions.
		 */
		static const u16 offsets[] = {
			0x200, 10, 9, 0x400, 0, 0x300, 0x100, 0x20f,
			8, 7, 13, 12, 14
		};
		unsigned int count = !bit ? 15 : bit >= 3 && bit <= 5 ? 4 : 1;

		if (!(mask & BIT(bit)))
			continue;
		for (unsigned int i = 0; i < count; i++) {
			u32 type = V4L2_EVENT_PRIVATE_START + offsets[bit] + i;

			ret = legacy_vfe_one(legacy, fh, sub, type, add);
			if (ret)
				return ret;
		}
	}
	return 0;
}

int camss_legacy_vfe_subscribe(struct v4l2_subdev *sd, struct v4l2_fh *fh,
			       struct v4l2_event_subscription *sub)
{
	return legacy_vfe_change(sd, fh, sub, true);
}

int camss_legacy_vfe_unsubscribe(struct v4l2_subdev *sd, struct v4l2_fh *fh,
				 struct v4l2_event_subscription *sub)
{
	return legacy_vfe_change(sd, fh, sub, false);
}

int camss_legacy_vfe_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	if (fh->events_only) {
		legacy_control_close(fh);
		if (!READ_ONCE(fh->revoked))
			legacy_vfe_change(sd, &fh->vfh, NULL, false);
	}
	return 0;
}

int camss_capture_get(struct camss *camss)
{
	guard(mutex)(&bridge_lock);
	if (camss->bridge)
		return -EBUSY;
	camss->capture_users++;
	return 0;
}

void camss_capture_put(struct camss *camss)
{
	guard(mutex)(&bridge_lock);
	camss->capture_users--;
}

static void legacy_collect_work(struct work_struct *work);

static void legacy_unpin_routes(struct camss_legacy_native *n)
{
	struct camss_legacy_native *routes = n->group ?: n;

	while (n->pinned) {
		struct video_device *vdev = &routes[--n->pinned].video->vdev;

		video_device_pipeline_stop(vdev);
		v4l2_pipeline_pm_put(&vdev->entity);
	}
}

static int legacy_pin_routes(struct camss_legacy_native *n)
{
	struct camss_legacy_native *routes = n->group ?: n;
	unsigned int count = n->group ? 4 : 1;
	int ret;

	while (n->pinned < count) {
		struct video_device *vdev = &routes[n->pinned].video->vdev;

		ret = v4l2_pipeline_pm_get(&vdev->entity);
		if (ret)
			goto fail;
		ret = video_device_pipeline_alloc_start(vdev);
		if (ret) {
			v4l2_pipeline_pm_put(&vdev->entity);
			goto fail;
		}
		n->pinned++;
	}
	return 0;
fail:
	legacy_unpin_routes(n);
	return ret;
}

int camss_legacy_bind_native(struct camss_legacy_video *legacy,
			     struct camss_legacy_native *n)
{
	struct camss *camss;
	struct video_device *vdev;
	struct v4l2_subdev *sd = NULL;
	unsigned int i;
	int ret;

	guard(mutex)(&bridge_lock);
	guard(mutex)(&legacy_master(legacy)->lock);
	if (!n || !n->video || !n->fence || !n->vfe_events ||
	    n->vfe_events->vfl_type != VFL_TYPE_SUBDEV || !n->bufq_handle)
		return -EINVAL;
	if (legacy->dead || legacy->ready || legacy->lc.ops || n->wait ||
	    n->listening || n->allocated || n->started)
		return -EBUSY;
	camss = n->video->camss;
	vdev = &n->video->vdev;
	if (camss->res->version != CAMSS_8998 || !video_is_registered(vdev))
		return -ENODEV;
	if ((unsigned int)n->route.vfe >= camss->res->vfe_num)
		return -EINVAL;
	for (i = 0; i < camss->vfe[n->route.vfe].res->line_num; i++) {
		struct vfe_line *line = &camss->vfe[n->route.vfe].line[i];

		if (&line->video_out == n->video)
			sd = &line->subdev;
	}
	if (!sd || sd->devnode != n->vfe_events || !video_is_registered(sd->devnode))
		return -ENODEV;
	if (!camss->vfe[n->route.vfe].vbif_base)
		return -ENODEV;
	if (sd->flags & V4L2_SUBDEV_FL_HAS_EVENTS)
		return -EBUSY;
	if (camss->capture_users || camss->bridge || legacy->native_users)
		return -EBUSY;
	{
		struct vb2_queue *q = &n->video->vb2_q;

		guard(mutex)(&n->video->q_lock);
		if (q->owner || vb2_is_busy(q) || vb2_is_streaming(q))
			return -EBUSY;
	}
	if (READ_ONCE(camss->stop_fault))
		return -EIO;
	ret = camss_provider_reserve(camss, n);
	if (ret)
		return ret;
	ret = legacy_pin_routes(n);
	if (ret) {
		camss_provider_release(camss);
		return ret;
	}
	n->event_sd = sd;
	camss->bridge = legacy;
	INIT_WORK(&legacy->collect, legacy_collect_work);
	n->collect = &legacy->collect;
	n->wait = &legacy->wait;
	n->notified = &legacy->notified;
	legacy->native = n;
	camss_legacy_lifecycle_init(&legacy->lc, &camss_native_ops, n);
	legacy->drain = camss_native_drain;
	return 0;
}

/* Called under legacy->lock. Only the single-plane Y8 path is supported. */
static void legacy_unprepare(struct legacy_fh *ctx)
{
	unsigned int i;

	if (ctx)
		for (i = 0; i < ctx->count; i++)
			camss_legacy_buffer_release(&ctx->slots[i].prepared);
}

static void legacy_flush(struct legacy_fh *ctx)
{
	unsigned int i;

	for (i = 0; i < ctx->count; i++)
		camss_legacy_buffer_release(&ctx->slots[i].refs);
	legacy_unprepare(ctx);
	kfree(ctx->slots);
	ctx->slots = NULL;
	ctx->count = 0;
	ctx->done = 0;
	ctx->head = 0;
	ctx->batch = (struct legacy_batch) {};
	ctx->armed = false;
	ctx->failed = false;
}

static bool legacy_live(struct camss_legacy_video *legacy, struct legacy_fh *ctx)
{
	return legacy->ready && !legacy->dead && legacy_master(legacy)->config_open &&
	       !legacy_master(legacy)->daemon_present && ctx->camera && ctx->stream_created;
}

static int legacy_get_fmt(struct file *file, void *priv, struct v4l2_format *fmt)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);

	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx))
		return -ENODEV;
	if (!ctx->format_valid || fmt->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return -EINVAL;
	memcpy(fmt->fmt.raw_data, &ctx->format, sizeof(ctx->format));
	return 0;
}

static int legacy_reqbufs(struct file *file, void *priv, struct v4l2_requestbuffers *req)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	struct legacy_slot *slots = NULL;

	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx))
		return -ENODEV;
	if (legacy->lc.owner == file ||
	    (ctx == legacy->target && (legacy->ctl.queue || legacy->ctl.streaming)))
		return -EBUSY;
	if (req->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ||
	    req->memory != V4L2_MEMORY_USERPTR || !ctx->format_valid ||
	    ctx->format.num_planes != 1 || !ctx->format.plane_sizes[0])
		return -EINVAL;
	if (req->count) {
		req->count = min(req->count, LEGACY_MAX_BUFFERS);
		slots = kcalloc(req->count, sizeof(*slots), GFP_KERNEL);
		if (!slots)
			return -ENOMEM;
	}
	legacy_flush(ctx);
	ctx->slots = slots;
	ctx->count = req->count;
	req->capabilities = V4L2_BUF_CAP_SUPPORTS_USERPTR;
	return 0;
}

static bool legacy_valid_planes(struct v4l2_buffer *b)
{
	return b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE &&
	       b->m.planes && b->length && b->length <= VIDEO_MAX_PLANES;
}

static bool legacy_conflict(struct legacy_fh *ctx, struct legacy_slot *self,
			    struct dma_buf *buf)
{
	unsigned int i;

	for (i = 0; i < ctx->count; i++) {
		struct legacy_slot *slot = &ctx->slots[i];

		if (slot != self && (slot->refs.planes[0].buf == buf ||
				     slot->prepared.planes[0].buf == buf))
			return true;
	}
	return false;
}

/* The master lock serializes both import orders. Never use the fd number
 * as identity. Only video QBUF may append to the batch or submit to VB2.
 */
static int legacy_import(struct camss_legacy_video *legacy, struct legacy_fh *ctx,
			 unsigned int index, const struct camss_legacy_plane_input *input,
			 bool prepare)
{
	struct camss_legacy_video *root = legacy_master(legacy);
	struct legacy_slot *slot = &ctx->slots[index];
	struct camss_legacy_buffer_refs *dst = prepare ? &slot->prepared : &slot->refs;
	struct camss_legacy_buffer_refs *other = prepare ? &slot->refs : &slot->prepared;
	struct dma_buf *buf;
	unsigned int i;
	int ret;

	if (input->length < ctx->format.plane_sizes[0])
		return -EINVAL;
	ret = camss_legacy_buffer_acquire(dst, input, 1);
	if (ret)
		return ret;
	buf = dst->planes[0].buf;
	/* ENQUEUE_BUF declares allocation capacity, QBUF the payload.
	 * Both spans must independently cover S_FMT and fit the same
	 * DMA object. The ISP may round its length to a page boundary.
	 */
	if (other->count && other->planes[0].buf != buf) {
		ret = -EINVAL;
		goto release;
	}
	ret = -EBUSY;
	if (legacy_conflict(ctx, slot, buf))
		goto release;
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *peer = root->sessions[i];

		if (peer && peer->target && peer->target != ctx &&
		    legacy_conflict(peer->target, NULL, buf))
			goto release;
	}
	return 0;

release:
	camss_legacy_buffer_release(dst);
	return ret;
}

static int legacy_enqueue(struct camss_legacy_video *legacy,
			  const struct legacy_enqueue_wire *e)
{
	struct legacy_fh *ctx = legacy->target;
	struct camss_legacy_plane_input input = {
		.fd = e->planes[0].fd,
		.length = e->planes[0].length,
	};

	if (!legacy->ctl.queue || e->handle != legacy->native->bufq_handle ||
	    e->index < 0 || e->index >= ctx->count)
		return -EINVAL;
	if (e->dirty)
		return -EOPNOTSUPP;
	if (e->num_planes != 1 || e->planes[0].offset)
		return -EINVAL;
	if (ctx->failed)
		return -EIO;
	if (ctx->slots[e->index].completed)
		return -EBUSY;
	return legacy_import(legacy, ctx, e->index, &input, true);
}

static int legacy_qbuf(struct file *file, void *priv, struct v4l2_buffer *b)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	struct camss_legacy_plane_input input;
	struct legacy_slot *slot;
	int ret;

	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx))
		return -ENODEV;
	if (!legacy_valid_planes(b) || b->memory != V4L2_MEMORY_USERPTR ||
	    b->index >= ctx->count ||
	    b->m.planes[0].data_offset || b->flags & V4L2_BUF_FLAG_REQUEST_FD)
		return -EINVAL;
	if (ctx->failed)
		return -EIO;
	slot = &ctx->slots[b->index];
	if (slot->refs.count)
		return -EBUSY;
	input.fd = b->m.planes[0].m.userptr;
	input.length = b->m.planes[0].length;
	ret = legacy_import(legacy, ctx, b->index, &input, false);
	if (ret)
		return ret;
	if (legacy->native && legacy->lc.owner == file) {
		struct camss_legacy_native *n = legacy->native;

		if (!n->started || n->capacity <= 1 || !legacy->lc.running)
			ret = -EBUSY;
		else
			ret = camss_legacy_native_submit(n, b->index, &slot->refs);
		if (ret) {
			/* PREPARE may have pinned a rejected import until STREAMOFF. */
			camss_legacy_buffer_release(&slot->refs);
			ctx->failed = true;
			wake_up_interruptible(&legacy->wait);
			return ret;
		}
	}
	if (legacy->native && ctx->count > 1) {
		ctx->batch.order[ctx->batch.queued++] = b->index;
		ctx->batch.refs[b->index] = &slot->refs;
	}
	slot->fd = input.fd;
	b->length = 1;
	b->bytesused = 0;
	b->reserved2 = 0;
	b->reserved = 0;
	b->flags = V4L2_BUF_FLAG_QUEUED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	return 0;
}

static void legacy_record(struct legacy_fh *ctx,
			  const struct camss_legacy_buf_event_input *input)
{
	struct legacy_slot *slot = &ctx->slots[input->buf_idx];

	pr_info_ratelimited("q1cam completed camera=%u frame=%u\n",
			    ctx->camera, input->frame_id);
	slot->sequence = input->frame_id;
	slot->timestamp = input->timestamp_ns;
	slot->completed = true;
	ctx->fifo[(ctx->head + ctx->done) % ctx->count] = input->buf_idx;
	ctx->done++;
}

/* Consume only in process context under legacy->lock. No async file pointer. */
static void legacy_collect(struct camss_legacy_video *legacy, const struct file *file,
			   struct legacy_fh *ctx)
{
	struct camss_legacy_buf_event_input input = { .buf_idx = ctx->active };
	struct camss_legacy_lifecycle *lc = &legacy->lc;
	int ret;

	if (!legacy->native || lc->owner != file || !lc->running ||
	    !lc->queued || ctx->failed || !READ_ONCE(legacy->notified))
		return;
	/* One IRQ wake can cover several completions. No QBUF can refill
	 * the queue while we hold legacy->lock, so this drain is bounded.
	 */
	for (;;) {
		struct camss_legacy_native *n = legacy->native;
		struct v4l2_event done = { .type = LEGACY_BUF_DONE };
		bool continuous = n->capacity > 1;

		ret = camss_legacy_native_dequeue(n, &input);
		if (ret == -EAGAIN)
			break;
		if (ret || !ctx->slots[input.buf_idx].refs.count ||
		    ctx->slots[input.buf_idx].completed || !lc->active) {
			ctx->failed = true;
			break;
		}
		if (continuous) {
			/* VB2 DQBUF retired this slot. Keep the AXI transaction
			 * and all other imports live until explicit cancellation.
			 */
			input.session_id = lc->request.session_id;
			input.stream_id = lc->request.stream_id;
			input.output_format = lc->request.format;
			input.handle = n->bufq_handle;
			camss_legacy_encode_buf_event(&n->completion, &input);
		} else {
			ret = camss_legacy_lifecycle_complete(lc, file, lc->handle, &input);
			if (ret || camss_legacy_lifecycle_stop(lc, file)) {
				ctx->failed = true;
				break;
			}
		}
		static_assert(sizeof(n->completion) == sizeof(done.u.data));
		memcpy(done.u.data, &n->completion, sizeof(done.u.data));
		legacy_record(ctx, &input);
		v4l2_event_queue(legacy->shared_output ?: n->vfe_events, &done);
		if (!continuous)
			break;
	}
	wake_up_interruptible(&legacy->wait);
}

/*
 * VFE listeners may never poll the capture fd. Resolve the owner under
 * the same lock that clears it before release frees the file context.
 * A concurrent poll, stop or disconnect can consume the wake first.
 */
static void legacy_collect_work(struct work_struct *work)
{
	struct camss_legacy_video *legacy =
		container_of(work, struct camss_legacy_video, collect);
	const struct file *file;
	struct legacy_fh *ctx;

	guard(mutex)(&legacy_master(legacy)->lock);
	file = legacy->lc.owner;
	if (!legacy->ready || !legacy->native || !file || !READ_ONCE(legacy->notified))
		return;
	ctx = container_of(file->private_data, struct legacy_fh, fh);
	legacy_collect(legacy, file, ctx);
}

static int legacy_try_dqbuf(struct file *file, void *priv, struct v4l2_buffer *b)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	struct legacy_slot *slot;
	struct v4l2_plane *plane = b->m.planes;

	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx))
		return -ENODEV;
	if (!legacy_valid_planes(b))
		return -EINVAL;
	legacy_collect(legacy, file, ctx);
	if (ctx->failed)
		return -EIO;
	if (!ctx->done)
		return (file->f_flags & O_NONBLOCK) || legacy->lc.owner == file ?
		       -EAGAIN : -EPIPE;
	/* DQBUF takes array capacity and returns the actual plane count. */
	b->memory = V4L2_MEMORY_USERPTR;
	b->length = 1;
	b->bytesused = 0;
	b->reserved2 = 0;
	b->reserved = 0;
	b->index = ctx->fifo[ctx->head];
	slot = &ctx->slots[b->index];
	*plane = (struct v4l2_plane) {
		.m.userptr = slot->fd,
		.length = slot->refs.planes[0].length,
		.bytesused = ctx->format.plane_sizes[0],
	};
	b->sequence = slot->sequence;
	b->timestamp.tv_sec = div_u64(slot->timestamp, NSEC_PER_SEC);
	b->timestamp.tv_usec = div_u64(slot->timestamp % NSEC_PER_SEC, NSEC_PER_USEC);
	b->flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	b->field = V4L2_FIELD_NONE;
	camss_legacy_buffer_release(&slot->refs);
	if (ctx->batch.queued) {
		unsigned int i;

		for (i = 0; i < ctx->batch.queued; i++) {
			if (ctx->batch.order[i] == b->index) {
				ctx->batch.queued--;
				memmove(&ctx->batch.order[i], &ctx->batch.order[i + 1],
					ctx->batch.queued - i);
				ctx->batch.refs[b->index] = NULL;
				break;
			}
		}
	}
	slot->completed = false;
	ctx->head = (ctx->head + 1) % ctx->count;
	ctx->done--;
	ctx->armed = false;
	ctx->failed = false;
	return 0;
}

static int legacy_dqbuf(struct file *file, void *priv, struct v4l2_buffer *b)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	int ret;

	for (;;) {
		ret = legacy_try_dqbuf(file, priv, b);
		if (ret != -EAGAIN || file->f_flags & O_NONBLOCK)
			return ret;
		ret = wait_event_interruptible(legacy->wait,
				READ_ONCE(ctx->done) || READ_ONCE(ctx->failed) ||
				READ_ONCE(legacy->notified) || !READ_ONCE(legacy->ready) ||
				!READ_ONCE(legacy_master(legacy)->config_open) ||
				READ_ONCE(legacy->lc.owner) != file);
		if (ret)
			return ret;
	}
}

static void legacy_shutdown_one(struct camss_legacy_video *legacy);

static void stop_peers(struct camss_legacy_video *legacy, bool all);

static void legacy_group_stop(struct camss_legacy_video *legacy, bool enable)
{
#ifdef CAMSS_LEGACY_LINE_RETIRE
	unsigned int i;

	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = legacy_master(legacy)->sessions[i];

		if (l && l->native)
			l->native->group_stop = enable;
	}
#endif
}

/* Only a provider with a line-local DMA fence can leave siblings live.
 * On a failed fence the lifecycle still owns its buffers. Gate all inputs
 * before retrying through the coordinated halt path.
 */
static int legacy_retire(struct camss_legacy_video *legacy, struct file *file)
{
	int ret;

	if (legacy->lc.owner != file)
		return -EPERM;
#ifdef CAMSS_LEGACY_LINE_RETIRE
	if (legacy->native && legacy->native->group) {
		ret = camss_legacy_lifecycle_stop(&legacy->lc, file);
		if (!ret)
			return 0;
	}
#endif
	legacy_group_stop(legacy, true);
	stop_peers(legacy, false);
	ret = camss_legacy_lifecycle_stop(&legacy->lc, file);
	legacy_group_stop(legacy, false);
	return ret;
}

static void stop_peers(struct camss_legacy_video *legacy, bool all)
{
	unsigned int i;

	if (legacy->native && READ_ONCE(legacy->native->video->camss->stop_fault))
		all = true;

	/* Quiesce inputs before the first VFE-wide halt. A failed boundary
	 * remains pending for native_stop_queue, including forced close.
	 */
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = legacy_master(legacy)->sessions[i];

		if (!l || !l->native || !l->native->started)
			continue;
		/* A line timeout requires the other writers on this VFE to
		 * drain. Config close and removal must cover both engines,
		 * even after a previous immediate stop on the first line.
		 */
		if (!all && l->native->route.vfe != legacy->native->route.vfe)
			continue;
		if (legacy->ctl.immediate_stop && !l->ctl.immediate_stop)
			camss_ispif_route_command(l->ispif_sd, 7);
		if (camss_ispif_stop_legacy(l->native->video, &l->native->route))
			camss_ispif_route_command(l->ispif_sd, 7);
	}

	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *other = legacy_master(legacy)->sessions[i];

		if (!other || other == legacy || !other->lc.owner)
			continue;
		if (!all &&
		    (!other->native || other->native->route.vfe != legacy->native->route.vfe))
			continue;
		legacy_shutdown_one(other);
		/* A forced shutdown marks the session dead. Only remember
		 * clean retirement until this route is released.
		 */
		if (!all && other->native && !other->dead &&
		    !other->lc.owner && !other->native->started &&
		    !READ_ONCE(other->native->video->camss->stop_fault))
			other->ctl.peer_retired = true;
		other->ctl.streaming = false;
		if (other->target)
			other->target->failed = true;
		wake_up_interruptible(&other->wait);
	}
}

static int legacy_stop_locked(struct file *file, enum v4l2_buf_type type)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	unsigned int i;
	int ret;

	lockdep_assert_held(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx))
		return -ENODEV;
	if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE || !ctx->count)
		return -EINVAL;
	if (legacy->lc.owner == file) {
		ret = legacy_retire(legacy, file);
		if (ret) {
			ctx->failed = true;
			wake_up_interruptible(&legacy->wait);
			return ret;
		}
	}
	for (i = 0; i < ctx->count; i++) {
		camss_legacy_buffer_release(&ctx->slots[i].refs);
		ctx->slots[i].completed = false;
	}
	if (ctx == legacy->target)
		legacy->ctl.streaming = false;
	if (ctx == legacy->target)
		legacy_route_put(legacy);
	ctx->done = 0;
	ctx->head = 0;
	ctx->batch = (struct legacy_batch) {};
	ctx->armed = false;
	ctx->failed = false;
	wake_up_interruptible(&legacy->wait);
	return 0;
}

static int legacy_streamoff(struct file *file, void *priv, enum v4l2_buf_type type)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));

	guard(mutex)(&legacy_master(legacy)->lock);
	return legacy_stop_locked(file, type);
}

static int legacy_subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	struct camss_legacy_video *legacy = legacy_session(fh->vdev);
	struct legacy_fh *ctx = container_of(fh, struct legacy_fh, fh);

	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy->ready || legacy->dead || !legacy_master(legacy)->config_open || !ctx->camera)
		return -ENODEV;
	if (sub->type != MSM_CAMERA_EVENT)
		return -EINVAL;
	return v4l2_event_subscribe(fh, sub, 5, NULL);
}

/* msmb_camera.h msm_v4l2_event_data words 2, 9 and 10 select the session,
 * event type and event id. Only the config owner can notify a camera.
 */
static int legacy_notify(struct camss_legacy_video *legacy, const u32 *data)
{
	struct v4l2_event event = { .type = data[9], .id = data[10] };
	unsigned int i;

	if (event.type != MSM_CAMERA_EVENT)
		return -EINVAL;
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct video_device *node = legacy->nodes[i + 1];

		if (legacy_master(legacy)->streams[i] && node->num == data[2]) {
			memcpy(event.u.data, data, sizeof(event.u.data));
			v4l2_event_queue(node, &event);
			return 0;
		}
	}
	return -EINVAL;
}

static void legacy_notify_shutdown(struct camss_legacy_video *legacy)
{
	struct v4l2_event event = {
		.type = MSM_CAMERA_EVENT,
		.id = MSM_CAMERA_NOTIFY_ID,
	};
	u32 command = MSM_CAMERA_SHUTDOWN;
	unsigned int i;

	memcpy(event.u.data, &command, sizeof(command));
	for (i = 0; i < LEGACY_CAMERAS; i++)
		if (legacy_master(legacy)->streams[i])
			v4l2_event_queue(legacy->nodes[i + 1], &event);
}

static int legacy_start_locked(struct file *file, enum v4l2_buf_type type)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	u32 handle;
	int ret;

	lockdep_assert_held(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx) || legacy->native_users)
		return -ENODEV;
	if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE || !ctx->armed)
		return -EINVAL;
	if (legacy->lc.owner || ctx->done || ctx->failed)
		return -EBUSY;
	for (unsigned int i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = legacy_master(legacy)->sessions[i];

		if (l && (l->dead || !l->native || l->native->stopping))
			return -EIO;
	}
	ctx->armed = false;
	if (!legacy->native)
		return -ENODEV;
	if (ctx->count > 1) {
		ctx->batch.count = ctx->count;
		legacy->native->batch = &ctx->batch;
	}
	ret = camss_legacy_lifecycle_start_config(&legacy->lc, file, &ctx->csi,
			&ctx->ispif, &ctx->request, &ctx->slots[ctx->active].refs, &handle);
	legacy->native->batch = NULL;
#ifdef CAMSS_LEGACY_LINE_RETIRE
	/* A staged start that unwound fully never armed a writer. */
	if (ret && !legacy->lc.owner && !legacy->native->started &&
	    !READ_ONCE(legacy->native->video->camss->stop_fault))
		return ret;
#endif
	if (ret) {
		legacy_group_stop(legacy, true);
		stop_peers(legacy, true);
		legacy_group_stop(legacy, false);
	}
	if (!ret && ctx->count > 1) {
		/* Each queued slot owns its reference through userspace DQBUF. */
		camss_legacy_buffer_release(&legacy->lc.buffer);
	} else if (ret && legacy->lc.owner == file) {
		ctx->failed = true;
	}
	return ret;
}

static int legacy_streamon(struct file *file, void *priv, enum v4l2_buf_type type)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);

	guard(mutex)(&legacy_master(legacy)->lock);
	/* As in camera_v2, the video queue and AXI engine have separate
	 * starts. The latter owns hardware submission.
	 */
	if (ctx == legacy->target && !ctx->armed) {
		if (!legacy_live(legacy, ctx))
			return -ENODEV;
		if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE || ctx->count < 2 ||
		    ctx->failed || !ctx->batch.queued)
			return -EINVAL;
		if (legacy->ctl.streaming || legacy->lc.owner)
			return -EBUSY;
		legacy->ctl.streaming = true;
		return 0;
	}
	return legacy_start_locked(file, type);
}

static const struct v4l2_ioctl_ops legacy_ops = {
	.vidioc_streamon = legacy_streamon,
	.vidioc_subscribe_event = legacy_subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
	.vidioc_g_fmt_vid_cap_mplane = legacy_get_fmt,
	.vidioc_reqbufs = legacy_reqbufs,
	.vidioc_streamoff = legacy_streamoff,
	.vidioc_qbuf = legacy_qbuf,
	.vidioc_dqbuf = legacy_dqbuf,
};

/* Only called for a referenced legacy file, never an arbitrary user fd. */
static int legacy_begin(struct file *file, const void __user *csi,
		       const struct legacy_ispif_cfg *ispif,
		       const struct camss_axi_request *req,
		       unsigned int index, u32 *handle, bool arm)
{
	struct video_device *vdev = video_devdata(file);
	struct camss_legacy_video *legacy = legacy_session(vdev);
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);

	guard(mutex)(&legacy_master(legacy)->lock);
	if (legacy->dead || !legacy->ready || !legacy_master(legacy)->config_open ||
	    legacy_master(legacy)->daemon_present || legacy->native_users)
		return -ENODEV;
	if (legacy->ctl.owner || legacy->ctl.streaming || legacy->route_owner ||
	    legacy->phy_owner || legacy->decoder_owner)
		return -EBUSY;
	if (ctx->done || ctx->armed || ctx->failed)
		return -EBUSY;
	if (!ctx->camera || !ctx->stream_created || !ctx->format_valid ||
	    !req || index >= ctx->count || !ctx->slots[index].refs.count ||
	    req->session_id != vdev->num ||
	    req->stream_id != ctx->stream || ctx->format.num_planes != 1 ||
	    req->width != ctx->format.width || req->height != ctx->format.height ||
	    req->format != ctx->format.pixelformat ||
	    (u64)req->stride * req->scan_lines + req->offset >
	    ctx->slots[index].refs.planes[0].length)
		return -EINVAL;
	if (legacy->native && (u64)req->stride * req->scan_lines !=
	    ctx->format.plane_sizes[0])
		return -EINVAL;
	if (legacy->lc.owner)
		return -EBUSY;
	if (arm) {
		int ret;

		if (!legacy->native || !ispif || !csi)
			return -EINVAL;
		ret = monterey_csid_copy_config(&ctx->csi, csi);
		if (ret)
			return ret;
		ctx->ispif = *ispif;
		ctx->request = *req;
		ctx->armed = true;
	}
	ctx->active = index;
	if (arm)
		return 0;
	return camss_legacy_lifecycle_start(&legacy->lc, file, csi, ispif,
					    req, &ctx->slots[index].refs, handle);
}

int camss_legacy_arm(struct file *file, const void __user *csi,
		     const struct legacy_ispif_cfg *ispif,
		     const struct camss_axi_request *req, unsigned int index)
{
	return legacy_begin(file, csi, ispif, req, index, NULL, true);
}

int camss_legacy_start(struct file *file, const void __user *csi,
		       const struct legacy_ispif_cfg *ispif,
		       const struct camss_axi_request *req,
		       unsigned int index, u32 *handle)
{
	return legacy_begin(file, csi, ispif, req, index, handle, false);
}

int camss_legacy_complete(struct file *file, u32 handle,
			  const struct camss_legacy_buf_event_input *event)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	int ret;

	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy_live(legacy, ctx))
		return -ENODEV;
	if (legacy->native)
		return -EOPNOTSUPP;
	if (!event || event->buf_idx < 0 || (unsigned int)event->buf_idx != ctx->active)
		return -EINVAL;
	ret = camss_legacy_lifecycle_complete(&legacy->lc, file, handle, event);
	if (!ret) {
		legacy_record(ctx, event);
		wake_up_interruptible(&legacy->wait);
	}
	return ret;
}

int camss_legacy_stop(struct file *file)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));

	int ret;

	guard(mutex)(&legacy_master(legacy)->lock);
	ret = legacy_retire(legacy, file);
	if (ret && legacy->lc.owner == file) {
		struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);

		ctx->failed = true;
	}
	wake_up_interruptible(&legacy->wait);
	return ret;
}

static void legacy_shutdown(struct camss_legacy_video *legacy)
{
	legacy_group_stop(legacy, true);
	stop_peers(legacy, true);
	legacy_shutdown_one(legacy);
	legacy_group_stop(legacy, false);
}

static void legacy_shutdown_one(struct camss_legacy_video *legacy)
{
	struct camss_legacy_lifecycle *lc = &legacy->lc;

	if (!lc->owner || !camss_legacy_lifecycle_stop(lc, lc->owner))
		return;

	/* Close cannot return ownership for a retry. Drain before dropping
	 * references and permanently disable this instance after a fault.
	 */
	if (legacy->native && legacy->native->group)
		WRITE_ONCE(legacy->native->video->camss->stop_fault, -EIO);
	legacy->drain(lc->ctx);
	camss_legacy_buffer_release(&lc->buffer);
	lc->owner = NULL;
	legacy->ready = false;
	camss_legacy_withdraw(&legacy->catalog);
	legacy_drop_events(legacy, NULL);
	wake_up_interruptible(&legacy->wait);
	legacy->dead = true;
}

/* msm_cam_sensor.h. The HAL enumerates CSI nodes before opening
 * msm-config. A discovery handle never gains control permissions.
 */
#define LEGACY_GET_SUBDEV_ID _IOWR('V', BASE_VIDIOC_PRIVATE + 3, __u32)

static long legacy_query_id(struct v4l2_subdev_fh *fh, unsigned int cmd, void *arg)
{
	struct video_device *node = fh->vfh.vdev;
	struct camss *camss = container_of(node->v4l2_dev, struct camss, v4l2_dev);
	struct camss_legacy_video *legacy;

	if (cmd != LEGACY_GET_SUBDEV_ID)
		return -ENOTTY;
	guard(mutex)(&bridge_lock);
	if (READ_ONCE(fh->revoked) || !camss->bridge)
		return -ENODEV;
	guard(mutex)(&legacy_master(camss->bridge)->lock);
	legacy = listener_session(camss->bridge, node, NULL, false);
	if (!legacy || !legacy->ready || !legacy->native || legacy->dead)
		return -ENODEV;
	if (legacy->phy_sd && node == legacy->phy_sd->devnode)
		*(__u32 *)arg = legacy->native->csi.phy_sel;
	else if (legacy->decoder_sd && node == legacy->decoder_sd->devnode)
		*(__u32 *)arg = legacy->native->route.csid;
	else
		return -ENOTTY;
	return 0;
}

/* Only the route pinned by bind can be configured. No general subdev
 * operations or register access are forwarded on restricted handles.
 */
int camss_legacy_route_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct camss *camss = container_of(sd->v4l2_dev, struct camss, v4l2_dev);
	struct camss_legacy_video *legacy;

	guard(mutex)(&bridge_lock);
	legacy = camss->bridge;
	if (!legacy)
		return -EBUSY;
	guard(mutex)(&legacy_master(legacy)->lock);
	legacy = listener_session(legacy, sd->devnode, NULL, false);
	if (legacy && legacy->ready && !legacy->dead && legacy->native &&
	    !in_compat_syscall() && (sd == legacy->decoder_sd || sd == legacy->phy_sd) &&
	    (!legacy_master(legacy)->config_open || legacy_master(legacy)->daemon_present)) {
		fh->events_only = true;
		fh->listener_ioctl = legacy_query_id;
		return 0;
	}
	if (!legacy || !legacy->ready || legacy->dead || !legacy_master(legacy)->config_open ||
	    legacy_master(legacy)->daemon_present || !legacy->native || in_compat_syscall() ||
	    (sd == legacy->ispif_sd && legacy->shared_input &&
	     legacy->shared_input != sd->devnode) ||
	    (sd != legacy->decoder_sd && sd != legacy->ispif_sd && sd != legacy->phy_sd))
		return -EBUSY;
	fh->events_only = true;
	fh->listener_ioctl = legacy_control_ioctl;
	return 0;
}

static void legacy_reset_control(struct camss_legacy_video *legacy)
{
	struct legacy_control *ctl = &legacy->ctl;
	u32 generation = ctl->ledger.generation;

	legacy_route_put(legacy);
	legacy_unprepare(legacy->target);
	*ctl = (struct legacy_control) {};
	ctl->ledger.generation = generation;
}

static void close_session_controls(struct camss_legacy_video *legacy,
				   struct v4l2_subdev_fh *fh)
{
	legacy_vfe_drop(legacy, fh);
	if (legacy_master(legacy)->ispif_owner == fh) {
		legacy_master(legacy)->ispif_owner = NULL;
		legacy_master(legacy)->ispif_vfes = 0;
	}
	if (legacy->decoder_owner == fh || legacy->route_owner == fh || legacy->phy_owner == fh) {
		if (legacy->target && legacy->lc.owner == legacy->target->file &&
		    legacy_stop_locked(legacy->target->file, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE))
			legacy_shutdown(legacy);
		if (legacy->phy_owner == fh)
			legacy_phy_put(legacy);
		if (legacy->decoder_owner == fh)
			legacy_decoder_put(legacy);
		if (legacy->route_owner == fh)
			legacy_route_put(legacy);
	}
	if (legacy->ctl.owner == fh) {
		if (legacy->ctl.streaming && legacy->target &&
		    legacy_stop_locked(legacy->target->file, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE))
			legacy_shutdown(legacy);
		legacy_reset_control(legacy);
	}
}

static void legacy_control_close(struct v4l2_subdev_fh *fh)
{
	struct camss_legacy_video *legacy;
	struct camss *camss;

	guard(mutex)(&bridge_lock);
	if (READ_ONCE(fh->revoked))
		return;
	camss = container_of(fh->vfh.vdev->v4l2_dev, struct camss, v4l2_dev);
	legacy = camss->bridge;
	if (!legacy)
		return;
	guard(mutex)(&legacy_master(legacy)->lock);
	if (!legacy->sessions[0]) {
		close_session_controls(legacy, fh);
		return;
	}
	/* One shared file may own controls on several lines. */
	for (unsigned int i = 0; i < LEGACY_CAMERAS; i++)
		if (legacy->sessions[i])
			close_session_controls(legacy->sessions[i], fh);
}

int camss_legacy_route_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	if (fh->events_only)
		legacy_control_close(fh);
	return 0;
}

/* msm_isp48 uses msm_vfe47_cfg_rdi_reg. Native VFE enable programs
 * the same stream selector and CID 0 before committing the writer.
 * Stage that binding here, without touching a powered-down VFE.
 */
static int legacy_input_config(struct camss_legacy_video *legacy,
			       struct legacy_input_wire *w)
{
	struct legacy_control *ctl = &legacy->ctl;
	struct vfe_line *line = container_of(legacy->native->video, struct vfe_line,
					     video_out);
	struct vfe_device *vfe = to_vfe(line);
	char name[7];
	int i;

	if (!w->source || w->source > 3 || w->source != line->id + 1)
		return -EINVAL;
	if (legacy->lc.owner || legacy->native->started || legacy->native->stopping)
		return -EBUSY;
	/* msm_vfe47_cfg_rdi_reg uses CID, while the write master
	 * selects frame mode in the stream request. Native CAMSS
	 * enables frame mode on all MSM8998 RDI lines.
	 */
	if (w->rdi.cid || w->rdi.frame_based > 1)
		return -EOPNOTSUPP;
	if (ctl->handle && (ctl->handle & 0xff) != w->source + 4)
		return -EINVAL;

	/* msm_isp_cfg_input raises the core clock only when necessary.
	 * Accept only rates covered even by CAMSS's lowest core level.
	 */
	snprintf(name, sizeof(name), "vfe%d", vfe->id);
	for (i = 0; i < vfe->nclocks; i++) {
		struct camss_clock *clock = &vfe->clock[i];

		if (strcmp(clock->name, name))
			continue;
		if (!clock->nfreqs || w->pixel_clock > clock->freq[0])
			return -ERANGE;
		ctl->input_source = w->source;
		return 0;
	}
	return -ENODEV;
}

static int legacy_reg_update(struct camss_legacy_video *legacy, u32 source)
{
	struct camss_legacy_native *n = legacy->native;
	struct vfe_line *line = container_of(n->video, struct vfe_line, video_out);
	struct vfe_device *vfe = to_vfe(line);
	unsigned long flags;
	int ret = 0;

	if (!source || source > 3 || source != line->id + 1 ||
	    (legacy->ctl.handle & 0xff) != source + 4)
		return -EINVAL;
	if (!n->started || n->stopping || legacy->lc.owner != legacy->target->file)
		return -EPIPE;

	/* Serialize with retirement and IRQ-side changes to reg_update. */
	guard(mutex)(&vfe->stream_lock);
	spin_lock_irqsave(&vfe->output_lock, flags);
	if (!vfe->stream_count || vfe->drain_state != VFE_DRAIN_IDLE ||
	    line->output.rdi_state != RDI_RUNNING)
		ret = -EBUSY;
	else
		vfe->res->hw_ops->reg_update(vfe, line->id);
	spin_unlock_irqrestore(&vfe->output_lock, flags);
	return ret;
}

static int legacy_request_stream(struct camss_legacy_video *l, struct legacy_request_wire *w)
{
	struct legacy_control *ctl = &l->ctl;
	struct legacy_fh *ctx = l->target;
	struct legacy_plane_wire *p = &w->plane[0];
	struct camss_axi_request req = {
		.session_id = w->session, .stream_id = w->stream,
		.format = w->format, .source = w->source, .vt_enable = w->vt,
		.width = p->width, .height = p->height, .stride = p->stride,
		.scan_lines = p->lines, .plane_format = p->format, .offset = p->offset,
		.csid_src = p->csid, .rdi_cid = p->cid, .burst_count = w->burst,
		.hfr_mode = w->hfr, .frame_base = w->frame_base, .init_frame_drop = w->drop,
		.skip_pattern = w->skip, .buf_divert = w->divert,
		.controllable_output = w->controllable, .burst_len = w->burst_len,
		.rdi_input_type = w->input,
	};
	int ret;

	if (ctl->handle)
		return -EBUSY;
	/* QCamera leaves the plane descriptor clear in frame mode.
	 * VFE48 then ignores line geometry and uses the CID programmed
	 * via INPUT_CFG. Recover only from this session's exact S_FMT
	 * and the pinned graph, never from allocation size or open order.
	 */
	if (req.frame_base == 1 && !memchr_inv(p, 0, sizeof(*p))) {
		if (!ctx->format_valid || !ctx->count || ctx->format.num_planes != 1 ||
		    ctx->format.pixelformat != V4L2_PIX_FMT_GREY ||
		    w->format != ctx->format.pixelformat ||
		    (u64)ctx->format.width * ctx->format.height != ctx->format.plane_sizes[0])
			return -EINVAL;
		req.width = req.stride = ctx->format.width;
		req.height = req.scan_lines = ctx->format.height;
		req.csid_src = l->native->route.csid;
	}
	if (req.rdi_cid || req.csid_src != l->native->route.csid)
		return -EOPNOTSUPP;
	if (ctl->input_source && req.source != ctl->input_source + 4)
		return -EINVAL;
	if (req.buf_divert || req.controllable_output || req.burst_count ||
	    req.frame_base > 1 || req.hfr_mode || req.init_frame_drop || req.skip_pattern ||
	    req.offset || req.vt_enable || req.burst_len || req.rdi_input_type)
		return -EOPNOTSUPP;
	ret = camss_axi_request(&ctl->ledger, &req, &ctl->handle);
	if (!ret)
		w->handle = ctl->handle;
	return ret;
}

static int legacy_check_stream(struct camss_legacy_video *legacy, bool start)
{
	struct legacy_control *ctl = &legacy->ctl;
	struct legacy_fh *ctx = legacy->target;
	struct camss_axi_request *r;

	if (!start)
		return (legacy->lc.owner == ctx->file || ctl->peer_retired) &&
		       ctx->count ? 0 : -EINVAL;
	if (legacy->native_users)
		return -ENODEV;
	if (!legacy->phy_owner || !legacy->phy_mask)
		return -EPIPE;
	if (legacy->native->group && ctl->bound_queue != legacy->native->bufq_handle)
		return -EPIPE;
	if (!ctl->routed && (!legacy->native->group || !legacy_master(legacy)->ispif_owner))
		return -EPIPE;
	if (!ctl->decoder || !ctl->queue || !ctl->streaming)
		return -EPIPE;
	if (legacy->lc.owner || ctx->armed || ctx->failed || ctx->done)
		return -EBUSY;
	r = &ctl->ledger.slots[ctl->handle & 0xff].request;
	if (r->csid_src != legacy->native->route.csid || r->rdi_cid ||
	    r->scan_lines != r->height)
		return -EOPNOTSUPP;
	if (ctx->count < 2 || !ctx->batch.queued ||
	    ctx->format.num_planes != 1 || r->width != ctx->format.width ||
	    r->height != ctx->format.height || r->format != ctx->format.pixelformat ||
	    (u64)r->stride * r->scan_lines != ctx->format.plane_sizes[0])
		return -EINVAL;
	return 0;
}

static int legacy_start_stream(struct camss_legacy_video *legacy)
{
	struct legacy_control *ctl = &legacy->ctl;
	struct legacy_fh *ctx = legacy->target;
	struct camss_axi_request *r = &ctl->ledger.slots[ctl->handle & 0xff].request;
	int ret;

	/* The HAL starts the AXI writer before ISPIF_CFG. CAMSS needs
	 * a route at VB2 stream-on, so prepare the graph's pinned route
	 * with CID0 gated. Accept the subsequent ISPIF_CFG only if it
	 * validates against this same line. No frames are enabled here.
	 */
	if (!ctl->routed) {
		struct legacy_ispif_native_route *route = &legacy->native->route;
		struct camss_legacy_video *root = legacy_master(legacy);

		if (!root->ispif_owner || route->vfe >= root->ispif_vfes)
			return -EPIPE;
		ret = camss_ispif_route_command(legacy->ispif_sd, 3);
		if (ret)
			return ret;
		ctl->ispif = (struct legacy_ispif_cfg) {
			.type = 3, .num = 1,
			.entries[0] = {
				.vfe = route->vfe, .intf = route->intf,
				.num_cids = 1, .csid = route->csid,
			},
		};
		legacy->route_owner = root->ispif_owner;
		ctl->provisional = true;
		ctl->routed = true;
	}
	ctx->active = ctx->batch.order[0];
	ctx->request = *r;
	ctx->csi = ctl->csi;
	ctx->ispif = ctl->ispif;
	ctx->armed = true;
	ret = legacy_start_locked(ctx->file, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	ctx->armed = false;
	if (ret && !legacy->lc.owner)
		legacy_route_put(legacy);
	return ret;
}

/* bridge_lock and the catalog lock pin all session and route pointers.
 * Never infer an owner from open order or from a handle on another VFE.
 */
static struct camss_legacy_video *
shared_session(struct camss_legacy_video *endpoint, unsigned int cmd, void *arg)
{
	static const int interfaces[] = { 1, 3, 4 };
	struct camss_legacy_video *root = legacy_master(endpoint);
	struct camss_legacy_video *found = NULL;
	struct legacy_ispif_cfg *cfg = arg;
	struct legacy_request_wire *req = arg;
	struct legacy_queue_wire *q = arg;
	struct legacy_cfg_wire *stream = arg;
	struct legacy_input_wire *input = arg;
	unsigned int i;

	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = root->sessions[i];
		struct camss_legacy_native *n;
		u32 handle;

		if (!l || !l->native)
			continue;
		n = l->native;
		if (cmd == LEGACY_ISPIF_CFG) {
			if (cfg->num != 1 || cfg->entries[0].csid != n->route.csid)
				continue;
		} else {
			if (l->shared_output != endpoint->shared_output)
				continue;
			switch (cmd) {
			case LEGACY_INPUT_CFG:
			case LEGACY_REG_UPDATE: {
				u32 src = cmd == LEGACY_INPUT_CFG ? input->source : *(u32 *)arg;

				if (!src || src > ARRAY_SIZE(interfaces) ||
				    interfaces[src - 1] != n->route.intf)
					continue;
				break;
			}
			case LEGACY_REQ_STREAM:
				if (req->session != n->session_id || req->source < 5 ||
				    req->source > 7 || interfaces[req->source - 5] != n->route.intf)
					continue;
				break;
			case LEGACY_REQ_BUF:
				if (q->session != n->session_id)
					continue;
				break;
			case LEGACY_DEQUEUE_BUF:
			case LEGACY_ENQUEUE_BUF:
				if (!l->ctl.queue ||
				    ((struct legacy_enqueue_wire *)arg)->handle != n->bufq_handle)
					continue;
				break;
			case LEGACY_REL_BUF:
				if (!l->ctl.queue || q->handle != n->bufq_handle)
					continue;
				break;
			case LEGACY_CFG_STREAM:
			case LEGACY_REL_STREAM:
				handle = cmd == LEGACY_REL_STREAM ? *(u32 *)arg : stream->handles[0];
				if (!handle || handle != l->ctl.handle)
					continue;
				break;
			default:
				return NULL;
			}
		}
		if (found)
			return NULL;
		found = l;
	}
	return found;
}

/* 4.4 UPDATE_STREAM_ADD_BUFQ and REMOVE_BUFQ. This provider has
 * one private queue per stream. Validate the entire VFE-local set
 * before changing any binding. Never detach during active DMA.
 */
static int legacy_update_queue(struct camss_legacy_video *endpoint,
			       struct v4l2_subdev_fh *fh, struct legacy_update_wire *w)
{
	struct camss_legacy_video *lines[LEGACY_CAMERAS];
	unsigned int i, j;

	if (!w->count || w->count > ARRAY_SIZE(lines))
		return -EINVAL;
	if (w->operation != 6 && w->operation != 7)
		return -EOPNOTSUPP;
	for (i = 0; i < w->count; i++) {
		struct camss_legacy_video *l = endpoint;
		u32 handle = w->entry[i].handle;

		if (endpoint->shared_output)
			l = shared_session(endpoint, LEGACY_REL_STREAM, &handle);
		if (!l || !l->native || !l->target || !legacy_live(l, l->target))
			return -ENODEV;
		if (!handle || l->ctl.handle != handle || !l->ctl.queue ||
		    l->native->stream_id != w->entry[i].stream)
			return -EINVAL;
		if (l->ctl.owner != fh || l->lc.owner || l->target->armed)
			return -EBUSY;
		for (j = 0; j < i; j++)
			if (lines[j] == l)
				return -EINVAL;
		lines[i] = l;
	}
	for (i = 0; i < w->count; i++)
		lines[i]->ctl.bound_queue = w->operation == 6 ?
					    lines[i]->native->bufq_handle : 0;
	return 0;
}

/* Resolve the complete VFE-local set under the catalog lock. A native
 * failure can quiesce peers, so never re-resolve handles during unwind.
 */
static int legacy_config_stream(struct camss_legacy_video *endpoint,
				struct v4l2_subdev_fh *fh, struct legacy_cfg_wire *w)
{
	struct camss_legacy_video *lines[LEGACY_CAMERAS];
	unsigned int i, j, count = 0;
	int ret, first = 0;

	if (!w->count || w->count > CAMSS_AXI_MAX_BATCH)
		return -EINVAL;
	if (w->command > 2 || (w->command == 1 && w->sync))
		return -EOPNOTSUPP;
	for (i = 0; i < w->count; i++) {
		struct camss_legacy_video *l = endpoint;
		u32 handle = w->handles[i];

		if (endpoint->shared_output)
			l = shared_session(endpoint, LEGACY_REL_STREAM, &handle);
		if (!l || !handle || l->ctl.handle != handle)
			return -EINVAL;
		for (j = 0; j < count; j++)
			if (lines[j] == l)
				break;
		if (j < count) {
			w->handles[i] = 0;
			continue;
		}
		if (!l->native || !l->target || !legacy_live(l, l->target))
			return -ENODEV;
		if (l->ctl.owner != fh || l->target->armed)
			return -EBUSY;
		ret = legacy_check_stream(l, w->command == 1);
		if (ret)
			return ret;
		lines[count++] = l;
	}

	if (w->command == 1) {
		for (i = 0; i < count; i++) {
			ret = legacy_start_stream(lines[i]);
			if (ret) {
				while (i)
					legacy_stop_locked(lines[--i]->target->file,
							   V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
				return ret;
			}
		}
		return 0;
	}
	/* Disable all requested inputs before the first shared VFE drain. */
	if (w->command == 2) {
		for (i = 0; i < count; i++) {
			if (lines[i]->ctl.peer_retired)
				continue;
			ret = camss_ispif_route_command(lines[i]->ispif_sd, 7);
			if (!ret)
				lines[i]->ctl.immediate_stop = true;
			if (ret && !first)
				first = ret;
		}
	}
	for (i = 0; i < count; i++) {
		ret = legacy_stop_locked(lines[i]->target->file,
					 V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		if (ret && !first)
			first = ret;
	}
	return first;
}

/* The 4.4 inline command carries an array. Check every pinned route and
 * owner before programming the first line. Each session retains just its
 * own CFG for the subsequent native queue validation.
 */
static int legacy_ispif_command(struct camss_legacy_video *endpoint,
				struct v4l2_subdev_fh *fh, const struct legacy_ispif_cfg *input)
{
	struct camss_legacy_video *lines[LEGACY_CAMERAS];
	struct legacy_ispif_cfg cfg = { .type = 3, .num = 1 };
	struct camss_legacy_video *root = legacy_master(endpoint);
	struct camss *camss = endpoint->native->video->camss;
	struct legacy_ispif_routes routes;
	unsigned int op = input->type;
	unsigned int i, j;
	int ret, first = 0;

	/* SET_VFE_INFO and INIT overlay params.num with num_vfe and
	 * csid_version respectively. CAMSS powers and resets the two
	 * interfaces when the provider pins the graph. Never reset a
	 * sibling that may already be receiving frames.
	 */
	if (root->ispif_owner && root->ispif_owner != fh)
		return -EBUSY;
	if (op == 10) {
		if (!input->num || input->num > camss->res->vfe_num)
			return -EINVAL;
		if (root->ispif_owner)
			return -EBUSY;
		root->ispif_vfes = input->num;
		return 0;
	}
	if (op == 2) {
		if (!root->ispif_vfes || !endpoint->decoder_owner)
			return -EPIPE;
		if (root->ispif_owner)
			return -EBUSY;
		if (READ_ONCE(camss->stop_fault))
			return -EIO;
		root->ispif_owner = fh;
		return 0;
	}
	if (op == 8) {
		if (!root->ispif_owner)
			return -EINVAL;
		for (i = 0; i < LEGACY_CAMERAS; i++) {
			struct camss_legacy_video *l = root->sessions[i];

			if (l && l->route_owner == fh && l->lc.owner)
				return -EBUSY;
		}
		for (i = 0; i < LEGACY_CAMERAS; i++)
			if (root->sessions[i] && root->sessions[i]->route_owner == fh)
				legacy_route_put(root->sessions[i]);
		root->ispif_owner = NULL;
		root->ispif_vfes = 0;
		return 0;
	}
	if (op != 3 && op != 4 && op != 6 && op != 7 && op != 11)
		return -EOPNOTSUPP;
	if (!input->num || input->num > LEGACY_CAMERAS ||
	    (!endpoint->shared_input && input->num != 1))
		return -EINVAL;

	for (i = 0; i < input->num; i++) {
		struct camss_legacy_video *l = endpoint;
		struct legacy_fh *ctx;

		cfg.entries[0] = input->entries[i];
		if (root->ispif_vfes && cfg.entries[0].vfe >= root->ispif_vfes)
			return -EINVAL;
		ret = camss_ispif_parse_legacy(&cfg, &routes);
		if (ret)
			return ret;
		if (endpoint->shared_input)
			l = shared_session(endpoint, LEGACY_ISPIF_CFG, &cfg);
		if (!l || !l->native || !l->ready || l->dead ||
		    l->shared_input != endpoint->shared_input)
			return -ENODEV;
		for (j = 0; j < i; j++)
			if (lines[j] == l)
				return -EINVAL;
		ret = camss_ispif_validate_native_route(&routes, &l->native->route);
		if (ret)
			return ret;
		ctx = l->target;
		if (!l->decoder_owner)
			return -EPIPE;
		if ((l->route_owner && l->route_owner != fh) || (ctx && ctx->armed))
			return -EBUSY;
		if (op == 3) {
			if (l->ctl.provisional) {
				if (l->route_owner != fh || !ctx || l->lc.owner != ctx->file ||
				    !l->native->started || l->native->stopping)
					return -EPIPE;
			} else if (l->lc.owner || l->route_owner) {
				return -EBUSY;
			}
		} else {
			if (!l->ctl.routed || l->route_owner != fh || !ctx)
				return -EPIPE;
			if (op == 7 && l->ctl.peer_retired) {
				if (l->lc.owner || l->native->started || READ_ONCE(camss->stop_fault))
					return -EIO;
				lines[i] = l;
				continue;
			}
			if (l->lc.owner != ctx->file || !l->native->started)
				return -EPIPE;
			if (op == 4 && (ctx->failed || l->native->stopping))
				return -EIO;
		}
		lines[i] = l;
	}

	for (i = 0; i < input->num; i++) {
		struct camss_legacy_video *l = lines[i];
		struct camss_legacy_native *n = l->native;

		if ((op == 3 && l->ctl.provisional) ||
		    (op == 7 && l->ctl.peer_retired))
			continue;
		if (op == 6)
			ret = camss_ispif_stop_legacy(n->video, &n->route);
		else
			ret = camss_ispif_route_command(l->ispif_sd, op);
		if (ret) {
			if (op == 3 || op == 4)
				goto rollback;
			/* A failed stop must not skip the other requested lines. */
			if (!first)
				first = ret;
		} else if (op == 7 || op == 4) {
			l->ctl.immediate_stop = op == 7;
		} else if (op == 3) {
			cfg.entries[0] = input->entries[i];
			l->route_owner = fh;
			l->ctl.ispif = cfg;
			l->ctl.routed = true;
		}
	}
	if (op == 3 || op == 4)
		for (i = 0; i < input->num; i++)
			lines[i]->ctl.provisional = false;
	return first;

rollback:
	while (i) {
		struct camss_legacy_video *l = lines[--i];
		struct camss_legacy_native *n = l->native;

		if (op == 3) {
			if (!l->ctl.provisional)
				legacy_route_put(l);
		} else if (camss_ispif_stop_legacy(n->video, &n->route))
			camss_ispif_route_command(l->ispif_sd, 7);
	}
	return ret;
}

static long legacy_ctl_impl(struct v4l2_subdev_fh *fh, unsigned int cmd, void *arg)
{
	struct legacy_ispif_cfg ext;
	struct monterey_csid_config csi;
	struct legacy_phy_params phy = {};
	struct legacy_lane_params lanes = {};
	struct legacy_csid_wire *cs = arg;
	struct legacy_queue_wire *q = arg;
	struct legacy_request_wire *w = arg;
	struct camss_legacy_video *legacy;
	struct camss_legacy_native *n;
	struct legacy_control *ctl;
	struct camss *camss;
	struct legacy_fh *ctx;
	int ret;

	/* Nested user access must not block graph withdrawal under bridge_lock. */
	if (cmd == LEGACY_ISPIF_EXT) {
		ret = legacy_copy_ext(&ext, arg);
		if (ret)
			return ret;
		cmd = LEGACY_ISPIF_CFG;
		arg = &ext;
	} else if (cmd == LEGACY_ISPIF_CFG && ((struct legacy_ispif_cfg *)arg)->type == 11) {
		/* The inline ABI lacks the CFG2 packing fields. */
		return -EINVAL;
	}
	if (cmd == LEGACY_PHY_CFG) {
		if (cs->command > 2)
			return -EOPNOTSUPP;
		if (cs->command == 1 &&
		    copy_from_user(&phy, u64_to_user_ptr(cs->params), sizeof(phy)))
			return -EFAULT;
		if (cs->command == 2 &&
		    copy_from_user(&lanes, u64_to_user_ptr(cs->params), sizeof(lanes)))
			return -EFAULT;
	}
	if (cmd == LEGACY_CSID_CFG && cs->command == 1) {
		ret = monterey_csid_copy_config(&csi, u64_to_user_ptr(cs->params));
		if (ret)
			return ret;
	}
	guard(mutex)(&bridge_lock);
	if (READ_ONCE(fh->revoked))
		return -ENODEV;
	camss = container_of(fh->vfh.vdev->v4l2_dev, struct camss, v4l2_dev);
	legacy = camss->bridge;
	if (!legacy)
		return -ENODEV;
	guard(mutex)(&legacy_master(legacy)->lock);
	legacy = listener_session(legacy, fh->vfh.vdev, fh,
				  cmd == LEGACY_PHY_CFG && !cs->command);
	if (!legacy)
		return -EBUSY;
	if (legacy->native && cmd == LEGACY_UPDATE_STREAM &&
	    fh->vfh.vdev == (legacy->shared_output ?: legacy->native->vfe_events))
		return legacy_update_queue(legacy, fh, arg);
	if (legacy->native && (cmd == LEGACY_AHB_CFG || cmd == LEGACY_SMMU_ATTACH) &&
	    fh->vfh.vdev == (legacy->shared_output ?: legacy->native->vfe_events))
		return legacy_vfe_global(legacy, fh, cmd, arg);
	if (legacy->shared_output && fh->vfh.vdev == legacy->shared_output) {
		if (cmd == LEGACY_ISPIF_CFG)
			return -ENOTTY;
		legacy = shared_session(legacy, cmd, arg);
	}
	if (!legacy)
		return -EINVAL;
	n = legacy->native;
	ctl = &legacy->ctl;
	ctx = legacy->target;
	if (!n || !legacy->ready || legacy->dead || !legacy_master(legacy)->config_open ||
	    legacy_master(legacy)->daemon_present || READ_ONCE(fh->revoked))
		return -ENODEV;
	if (ctx && ctx->armed)
		return -EBUSY;
	if (cmd == LEGACY_PHY_CFG && fh->vfh.vdev == legacy->phy_sd->devnode) {
		if (cs->command == 1)
			return legacy_phy_config(legacy, fh, &phy);
		return legacy_phy_command(legacy, fh, cs->command, &phy, lanes.mask);
	}
	if ((cmd == LEGACY_CSID_CFG || cmd == LEGACY_CSID_RELEASE) &&
	    fh->vfh.vdev == legacy->decoder_sd->devnode) {
		u32 op = cmd == LEGACY_CSID_RELEASE ? 3 : cs->command;

		if (!op)
			return legacy_decoder_init(legacy, fh, cs);
		if (op != 1 && op != 3)
			return -EOPNOTSUPP;
		if (!legacy->decoder_owner)
			return -EINVAL;
		if (legacy->decoder_owner != fh)
			return -EPERM;
		if (legacy->lc.owner)
			return -EBUSY;
		if (op == 3) {
			legacy_decoder_put(legacy);
			return 0;
		}
		if (csi.num_cid != 1 || !camss_provider_csi(&camss->csiphy[n->csi.phy_sel],
						&camss->csid[n->route.csid], &csi))
			return -ENOLINK;
		/* Native CAMSS owns clock selection. Preserve the HAL field for
		 * snapshot equality without treating it as a clock request.
		 */
		if (n->group)
			n->csi.csi_clk = csi.csi_clk;
		ctl->csi = csi;
		ctl->decoder = true;
		return 0;
	}
	if (cmd == LEGACY_ISPIF_CFG &&
	    fh->vfh.vdev == (legacy->shared_input ?: legacy->ispif_sd->devnode))
		return legacy_ispif_command(legacy, fh, arg);
	if (fh->vfh.vdev != (legacy->shared_output ?: n->vfe_events))
		return -ENOTTY;
	if (!ctx || !legacy_live(legacy, ctx))
		return -ENODEV;
	if (ctl->owner && ctl->owner != fh)
		return -EBUSY;
	switch (cmd) {
	case LEGACY_INPUT_CFG:
		ret = legacy_input_config(legacy, arg);
		if (!ret)
			ctl->owner = fh;
		return ret;
	case LEGACY_REG_UPDATE:
		if (ctl->owner != fh)
			return -EACCES;
		return legacy_reg_update(legacy, *(u32 *)arg);
	case LEGACY_REQ_STREAM:
		if (w->session != n->session_id || w->stream != n->stream_id)
			return -EINVAL;
		ret = legacy_request_stream(legacy, w);
		if (!ret)
			ctl->owner = fh;
		return ret;
	case LEGACY_REQ_BUF:
		if (ctl->queue || legacy->lc.owner)
			return -EBUSY;
		if (q->session != n->session_id || q->stream != n->stream_id ||
		    q->type || q->count < 2 || q->count != ctx->count)
			return -EINVAL;
		/* Keep the provider slot byte, retire old handles even across
		 * video close/reopen, and never wrap into a stale generation.
		 */
		if (legacy_master(legacy)->queue_generation == (U32_MAX >> 8))
			return -EOVERFLOW;
		n->bufq_handle = (++legacy_master(legacy)->queue_generation << 8) |
				 (n->bufq_handle & 0xff);
		ctl->owner = fh;
		ctl->queue = true;
		q->handle = n->bufq_handle;
		return 0;
	case LEGACY_ENQUEUE_BUF:
		return legacy_enqueue(legacy, arg);
	case LEGACY_DEQUEUE_BUF: {
		struct legacy_enqueue_wire *e = arg;

		if (!ctl->queue || e->handle != n->bufq_handle ||
		    e->index < 0 || e->index >= ctx->count)
			return -EINVAL;
		if (legacy->lc.owner || ctx->slots[e->index].completed)
			return -EBUSY;
		camss_legacy_buffer_release(&ctx->slots[e->index].prepared);
		return 0;
	}
	case LEGACY_REL_BUF:
		if (legacy->lc.owner)
			return -EBUSY;
		if (!ctl->queue || q->handle != n->bufq_handle)
			return -EINVAL;
		legacy_unprepare(ctx);
		ctl->bound_queue = 0;
		ctl->queue = false;
		break;
	case LEGACY_REL_STREAM:
		if (legacy->lc.owner)
			return -EBUSY;
		if (!ctl->handle || *(u32 *)arg != ctl->handle)
			return -EINVAL;
		ret = camss_axi_release(&ctl->ledger, ctl->handle);
		if (ret)
			return ret;
		ctl->bound_queue = 0;
		ctl->handle = 0;
		break;
	case LEGACY_CFG_STREAM:
		return legacy_config_stream(legacy, fh, arg);
	default:
		return -ENOTTY;
	}
	if (!ctl->handle && !ctl->queue) {
		ctl->input_source = 0;
		ctl->owner = NULL;
	}
	return 0;
}

static void drop_sessions(struct camss_legacy_video *root)
{
	unsigned int i;

	/* Shutdown has fenced every writer. Camera files may outlive
	 * config or unbind, but cannot dequeue their old completions.
	 */
	legacy_reset_control(root);
	if (root->target)
		legacy_flush(root->target);

	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = root->sessions[i];

		if (!l || l == root)
			continue;
		legacy_reset_control(l);
		if (l->target)
			legacy_flush(l->target);
		legacy_drop_events(l, NULL);
		wake_up_interruptible(&l->wait);
	}
}

static long legacy_control_ioctl(struct v4l2_subdev_fh *fh, unsigned int cmd, void *arg)
{
	long ret;

	if (cmd == LEGACY_GET_SUBDEV_ID)
		return legacy_query_id(fh, cmd, arg);
	ret = legacy_ctl_impl(fh, cmd, arg);

	pr_info_ratelimited("q1cam control %s %x result=%ld\n",
			    fh->vfh.vdev->name, cmd, ret);
	return ret;
}

static int legacy_release(struct file *file)
{
	struct video_device *vdev = video_devdata(file);
	struct camss_legacy_video *legacy = legacy_session(vdev);
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);

	mutex_lock(&legacy_master(legacy)->lock);
	if (!ctx->camera || (legacy->lc.owner == file && legacy_retire(legacy, file)))
		legacy_shutdown(legacy);
	if (ctx == legacy->target)
		legacy_reset_control(legacy);
	if (ctx == legacy->target)
		legacy->target = NULL;
	if (!ctx->camera) {
		legacy_master(legacy)->config_open = false;
		drop_sessions(legacy);
		legacy_drop_events(legacy, NULL);
		/* msm_close shuts down all subdevices before notifying the HAL. */
		if (legacy->ready && !legacy->dead)
			legacy_notify_shutdown(legacy);
		legacy_master(legacy)->daemon_present = true;
		wake_up_interruptible(&legacy->wait);
	} else {
		legacy_master(legacy)->streams[ctx->camera - 1] &= ~(1U << ctx->stream);
		legacy_flush(ctx);
		legacy_master(legacy)->camera_users--;
	}
	mutex_unlock(&legacy_master(legacy)->lock);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
	kref_put(&legacy_master(legacy)->refs, legacy_free);
	return 0;
}

static long legacy_do_ioctl(struct file *file, unsigned int cmd, void *arg)
{
	struct video_device *vdev = video_devdata(file);
	struct camss_legacy_video *legacy = legacy_session(vdev);
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	struct v4l2_control *ctrl = arg;
	struct v4l2_streamparm *parm = arg;
	struct v4l2_format *fmt = arg;
	struct legacy_format format;
	int ret = 0;

	mutex_lock(&legacy_master(legacy)->lock);
	if (legacy->dead || !legacy->ready || !legacy_master(legacy)->config_open) {
		ret = -ENODEV;
	} else if (!ctx->camera) {
		if (cmd == MSM_CAM_DAEMON_DISABLED)
			legacy_master(legacy)->daemon_present = false;
		else if (cmd == MSM_CAM_NOTIFY)
			ret = legacy_notify(legacy, arg);
		else
			ret = -ENOTTY;
	} else switch (cmd) {
	case VIDIOC_G_CTRL:
		if (ctrl->id != MSM_CAMERA_PRIV_G_SESSION_ID)
			ret = -EINVAL;
		else
			ctrl->value = vdev->num;
		break;
	case VIDIOC_S_PARM:
		if (legacy_master(legacy)->daemon_present)
			ret = -EOPNOTSUPP;
		else if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
			ret = -EINVAL;
		else if (ctx->stream_created)
			ret = -EBUSY;
		else if (legacy->native && legacy->native->group && legacy->target)
			ret = -EBUSY;
		else {
			/* camera_v2 allocates the ID on open, but creates the
			 * stream at S_PARM. The HAL retains a session-only fd.
			 */
			if (legacy->native && legacy->native->group) {
				legacy->native->stream_id = ctx->stream;
				legacy->target = ctx;
			}
			ctx->stream_created = true;
			parm->parm.capture.extendedmode = ctx->stream;
		}
		break;
	case VIDIOC_S_FMT:
		if (legacy->lc.owner == file || ctx->count) {
			ret = -EBUSY;
			break;
		}
		if (legacy_master(legacy)->daemon_present) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (fmt->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			ret = -EINVAL;
			break;
		}
		memcpy(&format, fmt->fmt.raw_data, sizeof(format));
		if (format.num_planes > VIDEO_MAX_PLANES) {
			ret = -EINVAL;
			break;
		}
		ctx->format = format;
		ctx->format_valid = true;
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&legacy_master(legacy)->lock);
	return ret;
}

/* The compat v4l2_format union begins at byte 4, not byte 8. */
struct legacy_format32 {
	__u32 type;
	__u8 raw_data[200];
};
#define LEGACY_S_FMT32 _IOWR('V', 5, struct legacy_format32)

static long legacy_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	union {
		struct v4l2_control control;
		struct v4l2_streamparm parm;
		struct v4l2_format format;
		__u32 daemon[16];
	} data;
	size_t size;
	long ret;

#ifdef CONFIG_COMPAT
	/* Let V4L2 translate compat plane pointers and timestamps. */
	if (in_compat_syscall() && _IOC_TYPE(cmd) == 'V') {
		switch (_IOC_NR(cmd)) {
		case _IOC_NR(VIDIOC_QBUF):
		case _IOC_NR(VIDIOC_DQBUF):
			return video_ioctl2(file, cmd, arg);
		case _IOC_NR(VIDIOC_DQEVENT):
			if (!(file->f_flags & O_NONBLOCK))
				return -EOPNOTSUPP;
			return video_ioctl2(file, cmd, arg);
		}
	}
	if (in_compat_syscall() && cmd == LEGACY_S_FMT32) {
		struct legacy_format32 fmt32;

		if (copy_from_user(&fmt32, user, sizeof(fmt32)))
			return -EFAULT;
		memset(&data, 0, sizeof(data));
		data.format.type = fmt32.type;
		memcpy(data.format.fmt.raw_data, fmt32.raw_data, sizeof(fmt32.raw_data));
		ret = legacy_do_ioctl(file, VIDIOC_S_FMT, &data.format);
		if (ret)
			return ret;
		fmt32.type = data.format.type;
		memcpy(fmt32.raw_data, data.format.fmt.raw_data, sizeof(fmt32.raw_data));
		return copy_to_user(user, &fmt32, sizeof(fmt32)) ? -EFAULT : 0;
	}
#endif
	switch (cmd) {
	case MSM_CAM_NOTIFY:
		if (copy_from_user(data.daemon, user, sizeof(data.daemon)))
			return -EFAULT;
		return legacy_do_ioctl(file, cmd, data.daemon);
	case VIDIOC_DQEVENT:
		if (!(file->f_flags & O_NONBLOCK))
			return -EOPNOTSUPP;
		fallthrough;
	case VIDIOC_SUBSCRIBE_EVENT:
	case VIDIOC_UNSUBSCRIBE_EVENT:
	case VIDIOC_STREAMON:
	case VIDIOC_STREAMOFF:
	case VIDIOC_REQBUFS:
	case VIDIOC_QBUF:
	case VIDIOC_DQBUF:
		return video_ioctl2(file, cmd, arg);
	case VIDIOC_G_CTRL:
		size = sizeof(data.control);
		break;
	case VIDIOC_S_PARM:
		size = sizeof(data.parm);
		break;
	case VIDIOC_G_FMT:
	case VIDIOC_S_FMT:
		size = sizeof(data.format);
		break;
	case MSM_CAM_DAEMON_DISABLED:
		/* This command does not consume its nominal argument. */
		return legacy_do_ioctl(file, cmd, NULL);
	default:
		return -ENOTTY;
	}
	if (copy_from_user(&data, user, size))
		return -EFAULT;
	if (cmd == VIDIOC_G_FMT)
		ret = legacy_get_fmt(file, NULL, &data.format);
	else
		ret = legacy_do_ioctl(file, cmd, &data);
	if (ret)
		return ret;
	return copy_to_user(user, &data, size) ? -EFAULT : 0;
}

static __poll_t legacy_poll(struct file *file, poll_table *wait)
{
	struct camss_legacy_video *legacy = legacy_session(video_devdata(file));
	struct legacy_fh *ctx = container_of(file->private_data, struct legacy_fh, fh);
	__poll_t mask;

	poll_wait(file, &legacy->wait, wait);
	poll_wait(file, &ctx->fh.wait, wait);
	guard(mutex)(&legacy_master(legacy)->lock);
	mask = v4l2_event_pending(&ctx->fh) ? EPOLLPRI : 0;
	if (!legacy->ready || legacy->dead || !legacy_master(legacy)->config_open)
		return mask | EPOLLERR | EPOLLHUP;
	legacy_collect(legacy, file, ctx);
	if (ctx->failed)
		return mask | EPOLLERR;
	return mask | (ctx->done ? EPOLLIN | EPOLLRDNORM : 0);
}

static long legacy_log_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	long ret = legacy_ioctl(file, cmd, arg);

	if (ret < 0 && ret != -EAGAIN)
		pr_info_ratelimited("q1cam error %s %x result=%ld\n",
				    video_devdata(file)->name, cmd, ret);
	else
		pr_info_ratelimited("q1cam video %s %x result=%ld\n",
				    video_devdata(file)->name, cmd, ret);
	return ret;
}

static const struct v4l2_file_operations legacy_fops = {
	.owner = THIS_MODULE,
	.open = legacy_open,
	.poll = legacy_poll,
	.release = legacy_release,
	.unlocked_ioctl = legacy_log_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl32 = legacy_ioctl,
#endif
};

int camss_legacy_native_open(struct camss_legacy_video *legacy)
{
	int ret = 0;

	mutex_lock(&legacy_master(legacy)->lock);
	if (legacy->dead)
		ret = -ENODEV;
	else if (legacy_master(legacy)->config_open || legacy_master(legacy)->camera_users)
		ret = -EBUSY;
	else {
		legacy->native_users++;
		kref_get(&legacy_master(legacy)->refs);
	}
	mutex_unlock(&legacy_master(legacy)->lock);
	return ret;
}

void camss_legacy_native_close(struct camss_legacy_video *legacy)
{
	mutex_lock(&legacy_master(legacy)->lock);
	legacy->native_users--;
	mutex_unlock(&legacy_master(legacy)->lock);
	kref_put(&legacy_master(legacy)->refs, legacy_free);
}

bool camss_legacy_daemon_present(struct camss_legacy_video *legacy)
{
	bool present;

	mutex_lock(&legacy_master(legacy)->lock);
	present = !legacy->dead && legacy_master(legacy)->daemon_present;
	mutex_unlock(&legacy_master(legacy)->lock);
	return present;
}

/* Called with bridge_lock held, before native entity teardown. */
static void legacy_disconnect(struct camss_legacy_video *legacy)
{
	bool bound;

	mutex_lock(&legacy_master(legacy)->lock);
	legacy->ready = false;
	camss_legacy_withdraw(&legacy->catalog);
	legacy->dead = true;
	legacy_shutdown(legacy);
	drop_sessions(legacy);
	legacy_drop_events(legacy, NULL);
	wake_up_interruptible(&legacy->wait);
	bound = !!legacy->native;
	if (bound) {
		struct camss_video *video = legacy->native->video;

		for (unsigned int i = 0; i < LEGACY_CAMERAS; i++) {
			struct camss_legacy_video *l = legacy->sessions[i];

			if (!l || l == legacy)
				continue;
			l->ready = false;
			l->dead = true;
			l->native = NULL;
			l->lc.ctx = NULL;
			l->lc.ops = NULL;
			l->drain = NULL;
		}
		legacy_unpin_routes(legacy->native);
		legacy->native->event_sd = NULL;
		video->camss->bridge = NULL;
		camss_provider_release(video->camss);
		legacy->lc.ctx = NULL;
		legacy->lc.ops = NULL;
		legacy->drain = NULL;
		legacy->native->collect = NULL;
		legacy->native->wait = NULL;
		legacy->native->notified = NULL;
		legacy->native = NULL;
	}
	mutex_unlock(&legacy_master(legacy)->lock);
	/* The VB2 waiter is detached. No IRQ can queue another collection. */
	if (bound) {
		cancel_work_sync(&legacy->collect);
		for (unsigned int i = 0; i < LEGACY_CAMERAS; i++)
			if (legacy->sessions[i] && legacy->sessions[i] != legacy)
				cancel_work_sync(&legacy->sessions[i]->collect);
	}
}

void camss_bridge_revoke(struct camss *camss)
{
	guard(mutex)(&bridge_lock);
	if (camss->bridge)
		legacy_disconnect(camss->bridge);
}

void camss_legacy_video_unregister(struct camss_legacy_video *legacy)
{
	unsigned int i;

	mutex_lock(&bridge_lock);
	legacy_disconnect(legacy);
	mutex_unlock(&bridge_lock);
	for (i = 0; i < LEGACY_NODES; i++)
		if (legacy->nodes[i])
			video_unregister_device(legacy->nodes[i]);
	v4l2_device_unregister(&legacy->v4l2_dev);
	v4l2_device_put(&legacy->v4l2_dev);
	kref_put(&legacy_master(legacy)->refs, legacy_free);
}

struct camss_legacy_video *
camss_legacy_video_register(void)
{
	struct camss_legacy_video *legacy;
	struct video_device *vdev;
	unsigned int i;
	int releases;
	int ret;
	legacy = kzalloc(sizeof(*legacy), GFP_KERNEL);
	if (!legacy)
		return ERR_PTR(-ENOMEM);
	kref_init(&legacy_master(legacy)->refs);
	mutex_init(&legacy_master(legacy)->lock);
	init_waitqueue_head(&legacy->wait);
	legacy_master(legacy)->daemon_present = true;
	strscpy(legacy->v4l2_dev.name, "camss-legacy", sizeof(legacy->v4l2_dev.name));
	legacy->v4l2_dev.release = legacy_parent_release;
	ret = v4l2_device_register(NULL, &legacy->v4l2_dev);
	if (ret) {
		kref_put(&legacy_master(legacy)->refs, legacy_free);
		return ERR_PTR(ret);
	}
	/* The V4L2 device owns this reference until its last video node dies. */
	kref_get(&legacy_master(legacy)->refs);

	for (i = 0; i < LEGACY_NODES; i++) {
		vdev = video_device_alloc();
		if (!vdev) {
			ret = -ENOMEM;
			goto fail;
		}
		vdev->v4l2_dev = &legacy->v4l2_dev;
		vdev->fops = &legacy_fops;
		vdev->ioctl_ops = &legacy_ops;
		vdev->release = legacy_vdev_release;
		vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE_MPLANE;
		if (i)
			vdev->device_caps |= V4L2_CAP_STREAMING;
		strscpy(vdev->name, i ? "msm-sensor" : "msm-config",
			sizeof(vdev->name));
		video_set_drvdata(vdev, legacy);
		kref_get(&legacy_master(legacy)->refs);
		/* Publish the identity before registration makes the node visible. */
		legacy->nodes[i] = vdev;
		releases = atomic_read(&legacy->releases);
		ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
		if (ret) {
			legacy->nodes[i] = NULL;
			/* device_register failure may already have released vdev. */
			if (atomic_read(&legacy->releases) == releases)
				legacy_vdev_release(vdev);
			goto fail;
		}
	}
	return legacy;

fail:
	camss_legacy_video_unregister(legacy);
	return ERR_PTR(ret);
}


static int legacy_publish_catalog(struct camss_legacy_video *legacy,
				  struct media_device *mdev, const struct legacy_subdevs *sd)
{
	int ret;

	lockdep_assert_held(&legacy_master(legacy)->lock);
	if (legacy->dead)
		return -ENODEV;
	if (legacy->ready || legacy_master(legacy)->config_open ||
	    legacy_master(legacy)->camera_users || legacy->native_users)
		return -EBUSY;
	ret = camss_legacy_publish(&legacy->catalog, mdev, legacy->nodes, sd);
	if (!ret)
		legacy->ready = true;
	return ret;
}

static int publish_group(struct camss_legacy_video *root, struct camss *camss,
			 struct legacy_subdevs *sd)
{
	struct camss_legacy_native *group = root->native->group;
	unsigned int i, j;
	int ret;

	/* Refuse a duplicate before changing any route or session pointers. */
	if (root->ready || root->config_open || root->camera_users || root->native_users)
		return -EBUSY;
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_native *n = &group[i];
		struct camss_legacy_video *l = root;
		struct vfe_line *line = container_of(n->video, struct vfe_line, video_out);
		struct media_pad *src = media_pad_remote_pad_unique(&line->pads[MSM_VFE_PAD_SINK]);

		for (j = 0; j < camss->ispif->line_num; j++)
			if (src == &camss->ispif->line[j].pads[MSM_ISPIF_PAD_SRC])
				break;
		if (j == camss->ispif->line_num || !video_is_registered(n->vfe_events))
			return -ENOLINK;
		/* A failed catalog registration or unpublish can be retried.
		 * Keep each child tied to its root until legacy_free().
		 */
		if (root->sessions[i]) {
			l = root->sessions[i];
			if (l->native != n || l->dead)
				return -ENODEV;
		} else if (n != root->native) {
			l = kzalloc_obj(*l);
			if (!l)
				return -ENOMEM;
			l->parent = root;
			init_waitqueue_head(&l->wait);
			INIT_WORK(&l->collect, legacy_collect_work);
			n->group = group;
			n->fence = root->native->fence;
			n->event_sd = &line->subdev;
			n->collect = &l->collect;
			n->wait = &l->wait;
			n->notified = &l->notified;
			l->native = n;
			camss_legacy_lifecycle_init(&l->lc, &camss_native_ops, n);
			l->drain = camss_native_drain;
		}
		if (l != root) {
			memcpy(l->nodes, root->nodes, sizeof(l->nodes));
			n->session_id = root->nodes[i + 1]->num;
		}
		root->sessions[i] = l;
		l->decoder_sd = sd->csid[n->route.csid];
		l->phy_sd = sd->phy[n->csi.phy_sel];
		l->ispif_sd = &camss->ispif->line[j].subdev;
		if ((unsigned int)n->route.vfe >= ARRAY_SIZE(sd->vfe))
			return -EINVAL;
		if (!sd->ispif)
			sd->ispif = l->ispif_sd;
		if (!sd->vfe[n->route.vfe])
			sd->vfe[n->route.vfe] = n->event_sd;
	}
	for (i = 0; i < LEGACY_CAMERAS; i++) {
		struct camss_legacy_video *l = root->sessions[i];

		l->shared_input = sd->ispif->devnode;
		l->shared_output = sd->vfe[group[i].route.vfe]->devnode;
		l->native->shared_events = l->shared_output;
	}
	ret = legacy_publish_catalog(root, &camss->media_dev, sd);
	if (!ret)
		for (i = 0; i < LEGACY_CAMERAS; i++)
			root->sessions[i]->ready = true;
	return ret;
}

int camss_legacy_video_publish(struct camss_legacy_video *legacy, unsigned int peer_rdi)
{
	struct legacy_subdevs sd = {};
	struct camss_legacy_native *n;
	struct media_pad *source;
	struct vfe_line *active;
	struct camss *camss;
	unsigned int peer, i;

	guard(mutex)(&bridge_lock);
	guard(mutex)(&legacy_master(legacy)->lock);
	if (legacy->dead)
		return -ENODEV;
	n = legacy->native;
	if (!n)
		return -EOPNOTSUPP;
	camss = n->video->camss;
	guard(mutex)(&camss->media_dev.graph_mutex);
	if (!camss->inventory_ready || !camss->graph_reserved || camss->bridge != legacy ||
	    camss->res->csiphy_num != ARRAY_SIZE(sd.phy) ||
	    camss->res->csid_num != ARRAY_SIZE(sd.csid) ||
	    camss->res->vfe_num != ARRAY_SIZE(sd.vfe) || !camss->ispif)
		return -ENODEV;
	if ((unsigned int)n->route.vfe >= ARRAY_SIZE(sd.vfe))
		return -EINVAL;
	peer = n->route.vfe ^ 1;
	if (peer_rdi > VFE_LINE_RDI2 || peer_rdi >= camss->vfe[peer].res->line_num)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(sd.phy); i++)
		sd.phy[i] = &camss->csiphy[i].subdev;
	for (i = 0; i < ARRAY_SIZE(sd.csid); i++)
		sd.csid[i] = &camss->csid[i].subdev;
	if (n->group)
		return publish_group(legacy, camss, &sd);
	sd.vfe[peer] = &camss->vfe[peer].line[peer_rdi].subdev;
	sd.vfe[n->route.vfe] = n->event_sd;
	active = container_of(n->event_sd, struct vfe_line, subdev);
	source = media_pad_remote_pad_unique(&active->pads[MSM_VFE_PAD_SINK]);
	for (i = 0; i < camss->ispif->line_num; i++) {
		struct ispif_line *line = &camss->ispif->line[i];

		if (source == &line->pads[MSM_ISPIF_PAD_SRC]) {
			sd.ispif = &line->subdev;
			legacy->ispif_sd = sd.ispif;
			legacy->decoder_sd = sd.csid[n->route.csid];
			legacy->phy_sd = sd.phy[n->csi.phy_sel];
			return legacy_publish_catalog(legacy, &camss->media_dev, &sd);
		}
	}
	return -ENOLINK;
}

/* A provider supplies the sensor identity, peer RDI and a synchronous
 * recovery fence. Resolve the session only after video registration.
 * The caller pins the provider and native storage through unregister.
 */
struct camss_legacy_video *
camss_legacy_register_route(struct camss_legacy_native *n, unsigned int camera,
			    unsigned int peer_rdi)
{
	struct camss_legacy_video *legacy;
	int ret;

	if (!n || !n->fence || !n->video || !n->bufq_handle ||
	    camera >= LEGACY_CAMERAS || n->stream_id >= LEGACY_STREAMS)
		return ERR_PTR(-EINVAL);
	legacy = camss_legacy_video_register();
	if (IS_ERR(legacy))
		return legacy;
	n->session_id = legacy->nodes[camera + 1]->num;
	ret = camss_legacy_bind_native(legacy, n);
	if (!ret)
		ret = camss_legacy_video_publish(legacy, peer_rdi);
	if (ret) {
		camss_legacy_video_unregister(legacy);
		return ERR_PTR(ret);
	}
	return legacy;
}

void camss_legacy_video_unpublish(struct camss_legacy_video *legacy)
{
	mutex_lock(&legacy_master(legacy)->lock);
	legacy->ready = false;
	camss_legacy_withdraw(&legacy->catalog);
	legacy_shutdown(legacy);
	drop_sessions(legacy);
	for (unsigned int i = 0; i < LEGACY_CAMERAS; i++)
		if (legacy->sessions[i])
			legacy->sessions[i]->ready = false;
	legacy_drop_events(legacy, NULL);
	wake_up_interruptible(&legacy->wait);
	mutex_unlock(&legacy_master(legacy)->lock);
}
