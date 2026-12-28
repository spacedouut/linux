// SPDX-License-Identifier: GPL-2.0-only
/* Quest 1 SteamOS two-eye scanout on the bonded Lightman DRM connector. */
#include <linux/backlight.h>
#include <linux/dma-buf.h>
#include <linux/leds.h>
#include <linux/fb.h>
#include <linux/file.h>
#include <linux/sync_file.h>

#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_property.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_work.h>

#include "../drm_internal.h"
#include "msm_drv.h"
#include "msm_gem.h"
#include "monterey_mdss.h"

#define EYE_WIDTH 1440
#define EYE_HEIGHT 1600

struct mdss_imports {
	struct drm_gem_object *bo[2];
};

struct mdss_display {
	struct mutex lock; /* Also covers sysfs blank outside info->lock. */
	struct drm_connector *connector;
	struct drm_display_mode mode;
	struct drm_crtc *crtc;
	struct drm_plane *plane[2];
	struct fb_info *info;
	struct drm_vblank_work work;
	atomic64_t timestamp;
	unsigned int users;
	bool notify_vsync;
	struct backlight_device *bl;
	struct led_classdev led;
	struct work_struct brightness_work;
	atomic_t request;
	struct monterey_pcc pcc;
	struct drm_property_blob *gamma;
	/* Protected by master_mutex, including native takeover. */
	struct mdss_imports recent[3];
	unsigned int next;
	bool attrs_registered;
	bool led_registered;
	bool dead;
};

#define MDSS_OFF (-2)
#define MDSS_IDLE (-1)

static bool mdss_active(struct mdss_display *d)
{
	return atomic_read(&d->request) != MDSS_OFF;
}

/* LED core can call this in atomic context. Never save an off-screen write. */
static void mdss_set_level(struct led_classdev *led, enum led_brightness level)
{
	struct mdss_display *d = container_of(led, struct mdss_display, led);
	int old = atomic_read(&d->request);

	do {
		if (old == MDSS_OFF)
			return;
	} while (!atomic_try_cmpxchg(&d->request, &old, level));
	schedule_work(&d->brightness_work);
}

static enum led_brightness mdss_get_level(struct led_classdev *led)
{
	struct mdss_display *d = container_of(led, struct mdss_display, led);
	struct backlight_device *bl = d->bl;
	int level = 0;

	guard(mutex)(&bl->ops_lock);
	if (bl->ops && bl->ops->get_brightness)
		level = bl->ops->get_brightness(bl);
	return max(level, 0);
}

static void mdss_brightness_work(struct work_struct *work)
{
	struct mdss_display *d = container_of(work, struct mdss_display, brightness_work);
	struct drm_device *dev = d->crtc->dev;
	int level;

	guard(mutex)(&dev->master_mutex);
	if (dev->master || !mdss_active(d))
		return;
	level = atomic_xchg(&d->request, MDSS_IDLE);
	if (level >= 0 && backlight_device_set_brightness(d->bl, level))
		drm_err_ratelimited(dev, "Lightman brightness write failed\n");
}

static void mdss_drop_imports(struct mdss_imports *pair)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(pair->bo); i++) {
		if (!pair->bo[i])
			continue;
		msm_gem_vma_put(pair->bo[i]);
		drm_gem_object_put(pair->bo[i]);
		pair->bo[i] = NULL;
	}
}

/* Serialize all ownership transitions with the worker, including DRM open. */
static void mdss_revoke(struct mdss_display *d)
{
	int i;

	lockdep_assert_held(&d->crtc->dev->master_mutex);
	if (atomic_xchg(&d->request, MDSS_OFF) == MDSS_OFF)
		return;
	drm_vblank_work_cancel_sync(&d->work);
	atomic64_set(&d->timestamp, 0);
	sysfs_notify(&d->info->dev->kobj, NULL, "show_blank_event");
	if (backlight_device_set_brightness(d->bl, 0))
		drm_err(d->crtc->dev, "Lightman blank write failed\n");
	for (i = 0; i < ARRAY_SIZE(d->recent); i++)
		mdss_drop_imports(&d->recent[i]);
}

void monterey_mdss_master_set(struct drm_device *dev, struct drm_file *file, bool from_open)
{
	struct msm_drm_private *priv = dev->dev_private;

	if (priv->mdss_fb)
		mdss_revoke(priv->mdss_fb->par);
}

struct mdss_fence {
	struct dma_fence base;
	spinlock_t lock;
	atomic_t pending;
};

static const char *mdss_name(struct dma_fence *fence)
{
	return "monterey-mdss";
}

static const struct dma_fence_ops mdss_fence_ops = {
	.get_driver_name = mdss_name,
	.get_timeline_name = mdss_name,
};

static struct dma_fence *mdss_fence_create(void)
{
	struct mdss_fence *f = kzalloc_obj(*f);

	if (!f)
		return NULL;
	spin_lock_init(&f->lock);
	atomic_set(&f->pending, 2);
	dma_fence_init(&f->base, &mdss_fence_ops, &f->lock, dma_fence_context_alloc(1), 1);
	return &f->base;
}

/* Either KMS or a later legacy commit can replace one or both eyes. */
void monterey_mdss_put(struct dma_fence *fence)
{
	struct mdss_fence *f = container_of(fence, struct mdss_fence, base);

	if (atomic_dec_and_test(&f->pending))
		dma_fence_signal(fence);
	dma_fence_put(fence);
}

static struct file *mdss_sync_file(struct dma_fence *fence)
{
	struct sync_file *sync = sync_file_create(fence);

	return sync ? sync->file : ERR_PTR(-ENOMEM);
}

static int mdss_validate(const struct mdss_layer *l, int eye)
{
	const struct mdss_buffer *b = &l->buffer;

	if (l->pipe_ndx != (64 << eye) || l->alpha != 255 || l->z_order ||
	    l->horz_deci || l->vert_deci || l->transp_mask || l->pp_info ||
	    l->scale || l->rect_num || l->blend_op != BLEND_OP_OPAQUE ||
	    l->color_space != MDP_CSC_ITU_R_709 || b->fence != -1 ||
	    l->src.y || l->src.w != EYE_WIDTH || l->src.h != EYE_HEIGHT ||
	    l->dst.x != eye * EYE_WIDTH || l->dst.y || l->dst.w != EYE_WIDTH ||
	    l->dst.h != EYE_HEIGHT || b->height != EYE_HEIGHT ||
	    b->width < EYE_WIDTH || b->width > 4096 ||
	    l->src.x > b->width - EYE_WIDTH || b->planes[0].offset)
		return -EINVAL;

	if (l->flags == MDP_LAYER_SOLID_FILL)
		return b->plane_count || b->format != MDP_RGBA_8888 ? -EINVAL : 0;

	if (l->flags || b->plane_count != 1 || b->planes[0].stride != b->width * 4)
		return -EINVAL;

	switch (b->format) {
	case MDP_RGBA_8888:
	case MDP_BGRA_8888:
		return 0;
	case MDP_RGBA_8888_UBWC:
		return IS_ALIGNED(b->width, 64) ? 0 : -EINVAL;
	default:
		return -EINVAL;
	}
}

static struct drm_gem_object *mdss_solid(struct drm_device *dev, size_t size, u32 color)
{
	struct drm_gem_object *bo;
	void *vaddr;

	bo = msm_gem_new(dev, size, MSM_BO_SCANOUT | MSM_BO_WC);
	if (IS_ERR(bo))
		return bo;
	vaddr = msm_gem_get_vaddr(bo);
	if (IS_ERR(vaddr)) {
		drm_gem_object_put(bo);
		return ERR_CAST(vaddr);
	}
	memset32(vaddr, color, size / 4);
	msm_gem_put_vaddr(bo);
	return bo;
}

/*
 * The two pipes can fetch opposite halves of one DMA-BUF. Compare live
 * buffer identities, never fd numbers. Each eye still owns its framebuffer
 * and its reference to the replacement fence.
 */
static struct drm_gem_object *mdss_import_bo(struct mdss_display *d,
					     struct dma_buf *buf,
					     struct drm_framebuffer *first)
{
	struct drm_device *dev = d->crtc->dev;
	struct drm_gem_object *bo = first ? first->obj[0] : NULL;
	int i, j;

	if (bo && drm_gem_is_imported(bo) && bo->import_attach->dmabuf == buf) {
		drm_gem_object_get(bo);
		return bo;
	}

	scoped_guard(mutex, &dev->master_mutex) {
		for (i = 0; i < ARRAY_SIZE(d->recent); i++) {
			for (j = 0; j < ARRAY_SIZE(d->recent[i].bo); j++) {
				bo = d->recent[i].bo[j];
				if (bo && bo->import_attach->dmabuf == buf) {
					drm_gem_object_get(bo);
					return bo;
				}
			}
		}
	}

	return msm_gem_prime_import(dev, buf);
}

/*
 * MDSS kept lazy SMMU mappings across the three rotating images. Retain
 * just the PRIME objects and their KMS VMAs, never the framebuffers.
 * Allow padding and UBWC metadata but bound retention to 20 MiB per pair.
 */
static void mdss_keep_imports(struct mdss_display *d, struct drm_framebuffer **fb)
{
	struct drm_gem_object *a = fb[0]->obj[0], *b = fb[1]->obj[0];
	struct mdss_imports *pair;
	int i;

	lockdep_assert_held(&d->crtc->dev->master_mutex);
	if (!drm_gem_is_imported(a) || !drm_gem_is_imported(b))
		return;
	if (a == b)
		b = NULL;
	if (a->size > 20 * SZ_1M || (b && b->size > 20 * SZ_1M - a->size))
		return;

	for (i = 0; i < ARRAY_SIZE(d->recent); i++) {
		pair = &d->recent[i];
		if (pair->bo[0] == a && pair->bo[1] == b)
			return;
	}

	pair = &d->recent[d->next];
	d->next = (d->next + 1) % ARRAY_SIZE(d->recent);
	mdss_drop_imports(pair);
	pair->bo[0] = a;
	pair->bo[1] = b;
	for (i = 0; i < ARRAY_SIZE(pair->bo); i++) {
		if (!pair->bo[i])
			continue;
		drm_gem_object_get(pair->bo[i]);
		msm_gem_vma_get(pair->bo[i]);
	}
}

static struct drm_framebuffer *mdss_import(struct mdss_display *d,
					   const struct mdss_layer *l,
					   struct dma_fence *release,
					   struct drm_framebuffer *first)
{
	struct drm_device *dev = d->crtc->dev;
	const struct mdss_buffer *b = &l->buffer;
	struct drm_mode_fb_cmd2 cmd = {
		.width = b->width,
		.height = EYE_HEIGHT,
		.pitches = { b->width * 4 },
		.pixel_format = DRM_FORMAT_XBGR8888,
	};
	struct drm_framebuffer *fb;
	struct drm_gem_object *bo;
	struct dma_buf *buf;
	size_t size = cmd.pitches[0] * cmd.height;

	if (l->flags == MDP_LAYER_SOLID_FILL) {
		cmd.pixel_format = DRM_FORMAT_XRGB8888;
		bo = mdss_solid(dev, size, l->bg_color);
	} else {
		if (b->format == MDP_BGRA_8888)
			cmd.pixel_format = DRM_FORMAT_XRGB8888;
		if (b->format == MDP_RGBA_8888_UBWC) {
			/* dpu_formats.c: RGB metadata precedes the bitstream. */
			size = ALIGN(size, SZ_4K) +
			       ALIGN(ALIGN(DIV_ROUND_UP(b->width, 16), 64) *
				     ALIGN(DIV_ROUND_UP(EYE_HEIGHT, 4), 16), SZ_4K);
			cmd.modifier[0] = DRM_FORMAT_MOD_QCOM_COMPRESSED;
			cmd.flags = DRM_MODE_FB_MODIFIERS;
		}
		buf = dma_buf_get(b->planes[0].fd);
		if (IS_ERR(buf))
			return ERR_CAST(buf);
		if (buf->size < size) {
			dma_buf_put(buf);
			return ERR_PTR(-EINVAL);
		}
		bo = mdss_import_bo(d, buf, first);
		dma_buf_put(buf);
	}
	if (IS_ERR(bo))
		return ERR_CAST(bo);
	fb = monterey_mdss_fb(dev, &cmd, bo, release);
	if (IS_ERR(fb))
		drm_gem_object_put(bo);
	return fb;
}

static int mdss_modeset(struct mdss_display *d, struct drm_atomic_commit *state,
			struct drm_framebuffer **fb, const struct mdss_layer *layers)
{
	struct drm_crtc_state *cs;
	struct drm_plane *plane;
	struct drm_plane_state *ps;
	int i, ret;

	cs = drm_atomic_get_crtc_state(state, d->crtc);
	if (IS_ERR(cs))
		return PTR_ERR(cs);

	/*
	 * Only blank and unblank change the fixed DSI route. Including the
	 * connector on every flip makes the atomic helpers briefly clear
	 * encoder->crtc while the DPU vblank IRQ can still read it.
	 */
	if (!fb || !mdss_active(d)) {
		struct drm_connector_state *conn;

		conn = drm_atomic_get_connector_state(state, d->connector);
		if (IS_ERR(conn))
			return PTR_ERR(conn);
		ret = drm_atomic_set_crtc_for_connector(conn, fb ? d->crtc : NULL);
		if (ret)
			return ret;
		ret = drm_atomic_set_mode_for_crtc(cs, fb ? &d->mode : NULL);
		if (ret)
			return ret;
		cs->active = !!fb;
	}

	/*
	 * A previous DRM master may have left a cursor or overlay above
	 * the black unblank frame. Retire it in the same atomic update.
	 */
	drm_for_each_plane_mask(plane, d->crtc->dev, cs->plane_mask) {
		if (plane == d->plane[0] || plane == d->plane[1])
			continue;
		ps = drm_atomic_get_plane_state(state, plane);
		if (IS_ERR(ps))
			return PTR_ERR(ps);
		ret = drm_atomic_set_crtc_for_plane(ps, NULL);
		if (ret)
			return ret;
		drm_atomic_set_fb_for_plane(ps, NULL);
	}

	cs->color_mgmt_changed |= drm_property_replace_blob(&cs->gamma_lut, fb ? d->gamma : NULL);
	if (fb) {
		/* Legacy color state replaces the previous master's transform. */
		cs->color_mgmt_changed |= drm_property_replace_blob(&cs->degamma_lut, NULL);
		cs->color_mgmt_changed |= drm_property_replace_blob(&cs->ctm, NULL);
		monterey_mdss_color(cs, &d->pcc);
	}

	for (i = 0; i < 2; i++) {
		ps = drm_atomic_get_plane_state(state, d->plane[i]);
		if (IS_ERR(ps))
			return PTR_ERR(ps);
		ret = drm_atomic_set_crtc_for_plane(ps, fb ? d->crtc : NULL);
		if (ret)
			return ret;
		drm_atomic_set_fb_for_plane(ps, fb ? fb[i] : NULL);
		if (!fb)
			continue;
		if (!drm_plane_has_format(d->plane[i], fb[i]->format->format,
					  fb[i]->modifier))
			return -EINVAL;
		ps->src_x = layers[i].src.x << 16;
		ps->src_y = 0;
		ps->src_w = EYE_WIDTH << 16;
		ps->src_h = EYE_HEIGHT << 16;
		/* Meta swaps mixers. DRM columns 0..1439 drive the left lens. */
		ps->crtc_x = (1 - i) * EYE_WIDTH;
		ps->crtc_y = 0;
		ps->crtc_w = EYE_WIDTH;
		ps->crtc_h = EYE_HEIGHT;
		ps->rotation = DRM_MODE_ROTATE_0;
		ps->alpha = DRM_BLEND_ALPHA_OPAQUE;
		ps->zpos = i;
	}
	return drm_atomic_commit(state);
}

static int mdss_queue_vblank(struct mdss_display *d, u64 count)
{
	int ret = drm_vblank_work_schedule(&d->work, count + 1, true);

	if (ret < 0) {
		atomic64_set(&d->timestamp, 0);
		drm_err_ratelimited(d->crtc->dev, "Cannot arm legacy vblank: %d\n", ret);
	}
	return min(ret, 0);
}

static int mdss_present(struct mdss_display *d, struct drm_framebuffer **fb,
			const struct mdss_layer *layers, bool unblank)
{
	struct drm_device *dev = d->crtc->dev;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *state;
	int ret;

	if (!drm_master_internal_acquire(dev))
		return -EBUSY;

	/* A native master may have come and gone during DMA-BUF import. */
	if (!unblank && !mdss_active(d)) {
		drm_master_internal_release(dev);
		return fb ? -EPIPE : 0;
	}
	/* A native master can leave the same mode running at nonzero drive. */
	if (unblank) {
		ret = backlight_device_set_brightness(d->bl, 0);
		if (ret) {
			drm_master_internal_release(dev);
			return ret;
		}
	}
	if (!fb)
		mdss_revoke(d);

	DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, 0, ret);
	state = drm_atomic_commit_alloc(dev);
	if (state) {
		state->acquire_ctx = &ctx;
		ret = mdss_modeset(d, state, fb, layers);
		drm_atomic_commit_put(state);
	} else {
		ret = -ENOMEM;
	}
	DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
	if (!ret && fb)
		mdss_keep_imports(d, fb);
	/* An unsuccessful disable leaves the previous mode running. */
	if ((!ret && unblank) || (ret && !fb)) {
		atomic_set(&d->request, MDSS_IDLE);
		mdss_queue_vblank(d, drm_crtc_vblank_count(d->crtc));
		sysfs_notify(&d->info->dev->kobj, NULL, "show_blank_event");
	}
	drm_master_internal_release(dev);
	return ret;
}

static int mdss_submit(struct mdss_display *d, struct mdss_layer *layers,
		       struct dma_fence *release)
{
	struct drm_framebuffer *fb[2];
	int i, ret;

	for (i = 0; i < 2; i++) {
		fb[i] = mdss_import(d, &layers[i], release, i ? fb[0] : NULL);
		if (IS_ERR(fb[i])) {
			ret = PTR_ERR(fb[i]);
			goto out;
		}
	}
	ret = mdss_present(d, fb, layers, !release);
out:
	while (i)
		drm_framebuffer_put(fb[--i]);
	return ret;
}

static int mdss_flip(struct mdss_display *d, struct mdss_commit __user *arg,
		     struct mdss_layer *layers, struct dma_fence *release)
{
	int ret;

	if (!release)
		return -ENOMEM;
	FD_PREPARE(rel, O_CLOEXEC, mdss_sync_file(release));
	if (rel.err)
		return rel.err;

	/*
	 * Video MDSS targets both fds at timeline + pending commits + 2.
	 * This flip accounts for only the first tick. Give each fd its
	 * own sync_file on the same fence so both wait for replacement
	 * or disable of both eyes, even across native KMS takeover.
	 */
	FD_PREPARE(done, O_CLOEXEC, mdss_sync_file(release));
	if (done.err)
		return done.err;

	/* Fault before changing scanout. Publish both fds only on success. */
	if (put_user(fd_prepare_fd(rel), &arg->release_fence))
		return -EFAULT;
	if (put_user(fd_prepare_fd(done), &arg->retire_fence)) {
		put_user(-1, &arg->release_fence);
		return -EFAULT;
	}
	ret = mdss_submit(d, layers, release);
	if (ret) {
		put_user(-1, &arg->release_fence);
		put_user(-1, &arg->retire_fence);
		return ret;
	}

	fd_publish(rel);
	fd_publish(done);
	return 0;
}

static int mdss_commit(struct mdss_display *d, struct mdss_commit __user *arg)
{
	struct mdss_layer layers[2], __user *user;
	struct dma_fence *release;
	struct mdss_commit c;
	int i, ret;

	/* Vendor padding differs with __LP64. Only read defined fields. */
	if (copy_from_user(&c, arg, offsetof(struct mdss_commit, reserved)))
		return -EFAULT;
	if (c.version != MDP_COMMIT_VERSION_1_0 || c.count != 2 || c.flags ||
	    c.output || c.scaler || c.scaler_count || c.brightness ||
	    memchr_inv(c.roi, 0, sizeof(c.roi)))
		return -EINVAL;
	user = u64_to_user_ptr(c.layers);
	if (copy_from_user(layers, user, sizeof(layers)))
		return -EFAULT;
	for (i = 0; i < 2; i++) {
		ret = mdss_validate(&layers[i], i);
		if (put_user(ret, &user[i].error_code))
			return -EFAULT;
		if (ret)
			return ret;
	}

	release = mdss_fence_create();
	ret = mdss_flip(d, arg, layers, release);
	dma_fence_put(release);
	return ret;
}

static ssize_t vsync_event_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct fb_info *info = dev_get_drvdata(dev);
	struct mdss_display *d = info->par;
	s64 timestamp = atomic64_read(&d->timestamp);

	if (!mdss_active(d) || !timestamp)
		return -EAGAIN;
	return sysfs_emit(buf, "VSYNC=%lld\n", timestamp);
}
static DEVICE_ATTR_RO(vsync_event);

/* Report whether the legacy pipes are available, including master handoff. */
static ssize_t show_blank_event_show(struct device *dev, struct device_attribute *attr,
				     char *buf)
{
	struct fb_info *info = dev_get_drvdata(dev);

	return sysfs_emit(buf, "panel_power_on = %d\n", mdss_active(info->par));
}
static DEVICE_ATTR_RO(show_blank_event);

static ssize_t msm_fb_panel_info_show(struct device *dev, struct device_attribute *attr,
				      char *buf)
{
	struct fb_info *info = dev_get_drvdata(dev);
	struct mdss_display *d = info->par;
	int hz = drm_mode_vrefresh(&d->mode);

	return sysfs_emit(buf, "dyn_fps_en=0\nmin_fps=%d\nmax_fps=%d\ndual_dsi=1\n"
			  "panel_name=Dual Samsung video mode dsi panel\n", hz, hz);
}
static DEVICE_ATTR_RO(msm_fb_panel_info);

static ssize_t dynamic_fps_show(struct device *dev, struct device_attribute *attr,
				char *buf)
{
	struct fb_info *info = dev_get_drvdata(dev);
	struct mdss_display *d = info->par;

	if (!mdss_active(d))
		return 0;
	return sysfs_emit(buf, "%d\n", drm_mode_vrefresh(&d->mode));
}
static DEVICE_ATTR_RO(dynamic_fps);

static ssize_t power_on_fps_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct fb_info *info = dev_get_drvdata(dev);
	struct mdss_display *d = info->par;

	return sysfs_emit(buf, "%d\n", drm_mode_vrefresh(&d->mode));
}
static DEVICE_ATTR_RO(power_on_fps);

static struct attribute *mdss_attrs[] = {
	&dev_attr_vsync_event.attr,
	&dev_attr_show_blank_event.attr,
	&dev_attr_msm_fb_panel_info.attr,
	&dev_attr_dynamic_fps.attr,
	&dev_attr_power_on_fps.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mdss);

static void mdss_vblank(struct kthread_work *work)
{
	struct mdss_display *d = container_of(to_drm_vblank_work(work),
					      struct mdss_display, work);
	ktime_t timestamp;
	u64 count;

	count = drm_crtc_vblank_count_and_time(d->crtc, &timestamp);
	/* Keep Meta's readable clock even when Monado stops polling. */
	atomic64_set(&d->timestamp, ktime_to_ns(timestamp));
	if (timestamp && READ_ONCE(d->notify_vsync))
		sysfs_notify(&d->info->dev->kobj, NULL, "vsync_event");
	mdss_queue_vblank(d, count);
}

/* LP64 msmfb_mdp_pp, diagonal PCC and display-wide PGC v1.7. */
#define MSMFB_MDP_PP _IOWR('m', 156, u8[344])
#define MDSS_SPLIT_LEFT  0x10000000
#define MDSS_SPLIT_RIGHT 0x20000000
#define MDSS_WRITE_ENABLE 5
#define MDSS_WRITE_DISABLE 12
#define MDSS_PGC_ENTRIES 1024

/* Convert the three DSPP tables to a DRM gamma LUT for the next commit. */
static int mdss_set_pgc(struct mdss_display *d, u32 flags, void __user *payload)
{
	struct {
		u32 len, pad;
		u64 channel[3];
	} pgc;
	struct drm_color_lut *lut __free(kfree) = NULL;
	u32 *values __free(kfree) = NULL;
	unsigned int i, c;

	if (flags != MDSS_WRITE_ENABLE && flags != MDSS_WRITE_DISABLE)
		return -EOPNOTSUPP;
	if (!mdss_active(d))
		return -EPIPE;
	if (copy_from_user(&pgc, payload, sizeof(pgc)) || pgc.len != MDSS_PGC_ENTRIES)
		return -EFAULT;

	/* The v1.7 WRITE operation copies all three arrays even on disable. */
	values = kmalloc_array(pgc.len, sizeof(*values), GFP_KERNEL);
	if (!values)
		return -ENOMEM;
	if (flags == MDSS_WRITE_ENABLE) {
		lut = kcalloc(pgc.len, sizeof(*lut), GFP_KERNEL);
		if (!lut)
			return -ENOMEM;
	}

	for (c = 0; c < ARRAY_SIZE(pgc.channel); c++) {
		if (copy_from_user(values, u64_to_user_ptr(pgc.channel[c]),
				   pgc.len * sizeof(*values)))
			return -EFAULT;
		if (!lut)
			continue;
		/* Keep black dark during takeover and proximity blanking. */
		if (values[0] & 0x3ff)
			return -EINVAL;
		for (i = 0; i < pgc.len; i++) {
			u16 value = DIV_ROUND_CLOSEST((values[i] & 0x3ff) * 65535, 1023);

			/* DSPP order is green, blue, red. */
			if (c == 0)
				lut[i].green = value;
			else if (c == 1)
				lut[i].blue = value;
			else
				lut[i].red = value;
		}
	}

	return drm_property_replace_global_blob(d->crtc->dev, &d->gamma,
						pgc.len * sizeof(*lut), lut, NULL, NULL);
}

static int mdss_set_pp(struct mdss_display *d, void __user *arg)
{
	struct {
		u32 op, pad;
		union {
			struct {
				u32 version, block, ops;
			};
			struct {
				u32 type, pad, version, block, flags;
				u32 stages;
				u64 unused[3], payload;
			} lut;
		};
		u32 unused[26];
		u64 payload;
	} pp;
	u32 coeff[3][8];
	int eye, i, j;

	static_assert(offsetof(typeof(pp), lut.flags) == 24);
	static_assert(offsetof(typeof(pp), lut.payload) == 56);
	static_assert(offsetof(typeof(pp), payload) == 168);
	if (copy_from_user(&pp, arg, sizeof(pp)))
		return -EFAULT;
	/* mdp_op_lut_cfg, mdp_lut_pgc, v1.7, display 0. */
	if (pp.op == 2 && pp.lut.type == 1 && pp.lut.version == 5 && pp.lut.block == 16)
		return mdss_set_pgc(d, pp.lut.flags, u64_to_user_ptr(pp.lut.payload));

	if (pp.op || pp.version != 13 || pp.block != 16)
		return -EOPNOTSUPP;
	if (pp.ops == (MDSS_SPLIT_RIGHT | MDSS_WRITE_ENABLE))
		eye = 0; /* Legacy right half drives DRM mixer 0. */
	else if (pp.ops == (MDSS_SPLIT_LEFT | MDSS_WRITE_ENABLE))
		eye = 1;
	else
		return -EOPNOTSUPP;
	if (copy_from_user(coeff, u64_to_user_ptr(pp.payload), sizeof(coeff)))
		return -EFAULT;
	for (i = 0; i < 3; i++)
		for (j = 0; j < 8; j++)
			if (coeff[i][j] > (j == i + 1 ? 0x8000 : 0))
				return -EINVAL;
	if (!mdss_active(d))
		return -EPIPE;
	for (i = 0; i < 3; i++)
		d->pcc.gain[eye][i] = coeff[i][i + 1];
	return 0;
}

static int mdss_ioctl(struct fb_info *info, unsigned int cmd, unsigned long arg)
{
	struct mdss_display *d = info->par;
	void __user *ptr = (void __user *)arg;
	int on;

	guard(mutex)(&d->lock);
	if (d->dead)
		return -ENODEV;
	switch (cmd) {
	case MSMFB_MDP_PP:
		return mdss_set_pp(d, ptr);
	case MSMFB_ATOMIC_COMMIT:
		if (!mdss_active(d))
			return -EPERM;
		return mdss_commit(d, ptr);
	case MSMFB_OVERLAY_VSYNC_CTRL:
		if (get_user(on, (int __user *)ptr))
			return -EFAULT;
		WRITE_ONCE(d->notify_vsync, !!on);
		if (on) {
			guard(mutex)(&d->crtc->dev->master_mutex);

			if (mdss_active(d))
				return mdss_queue_vblank(d, drm_crtc_vblank_count(d->crtc));
		}
		return 0;
	default:
		return -ENOTTY;
	}
}

static int mdss_set_blank(struct mdss_display *d, int blank)
{
	struct mdss_layer black[2] = {};
	int i;

	if (d->dead)
		return -ENODEV;
	if (mdss_active(d) == !blank)
		return 0;
	if (blank)
		return mdss_present(d, NULL, NULL, false);

	drm_property_replace_blob(&d->gamma, NULL);
	for (i = 0; i < 2; i++) {
		black[i].flags = MDP_LAYER_SOLID_FILL;
		black[i].buffer.width = EYE_WIDTH;
		memset32(d->pcc.gain[i], 0x8000, 3);
	}
	return mdss_submit(d, black, NULL);
}

static int mdss_blank(int blank, struct fb_info *info)
{
	struct mdss_display *d = info->par;

	guard(mutex)(&d->lock);
	return mdss_set_blank(d, blank);
}

/* Opening fb0 never turns the panels on. */
static int mdss_open(struct fb_info *info, int user)
{
	struct mdss_display *d = info->par;

	guard(mutex)(&d->lock);
	if (d->dead)
		return -ENODEV;
	d->users++;
	return 0;
}

static int mdss_close(struct fb_info *info, int user)
{
	struct mdss_display *d = info->par;

	guard(mutex)(&d->lock);
	if (!--d->users && !d->dead) {
		WRITE_ONCE(d->notify_vsync, false);
		if (!mdss_set_blank(d, FB_BLANK_POWERDOWN))
			info->blank = FB_BLANK_POWERDOWN;
	}
	return 0;
}

static ssize_t mdss_read(struct fb_info *info, char __user *buf, size_t n, loff_t *pos)
{
	return -EOPNOTSUPP;
}

static ssize_t mdss_write(struct fb_info *info, const char __user *buf, size_t n, loff_t *pos)
{
	return -EOPNOTSUPP;
}

static int mdss_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	return -ENODEV;
}

static const struct fb_ops mdss_ops = {
	.owner = THIS_MODULE,
	.fb_open = mdss_open,
	.fb_release = mdss_close,
	.fb_ioctl = mdss_ioctl,
	.fb_blank = mdss_blank,
	.fb_read = mdss_read,
	.fb_write = mdss_write,
	.fb_mmap = mdss_mmap,
	.fb_destroy = framebuffer_release,
};

static bool mdss_find_display(struct drm_device *dev, struct mdss_display *d)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *connector;
	struct drm_display_mode *mode;
	struct drm_plane *plane;

	if (dev->mode_config.num_crtc != 1)
		return false;
	d->crtc = drm_crtc_from_index(dev, 0);
	d->plane[0] = d->crtc->primary;
	drm_for_each_plane(plane, dev) {
		if (plane->type == DRM_PLANE_TYPE_OVERLAY &&
		    (plane->possible_crtcs & drm_crtc_mask(d->crtc))) {
			d->plane[1] = plane;
			break;
		}
	}
	if (!d->plane[1])
		return false;

	guard(mutex)(&dev->mode_config.mutex);
	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(connector, &iter) {
		if (connector->connector_type != DRM_MODE_CONNECTOR_DSI)
			continue;
		connector->funcs->fill_modes(connector, 2880, 1600);
		list_for_each_entry(mode, &connector->modes, head) {
			if (mode->hdisplay == 2880 && mode->vdisplay == 1600 &&
			    drm_mode_vrefresh(mode) == 72) {
				drm_mode_copy(&d->mode, mode);
				drm_connector_get(connector);
				d->connector = connector;
				break;
			}
		}
		break;
	}
	drm_connector_list_iter_end(&iter);
	return !!d->connector;
}

void monterey_mdss_unregister(struct drm_device *dev)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct fb_info *info = priv->mdss_fb;
	struct mdss_display *d;

	if (!info)
		return;
	d = info->par;
	mutex_lock(&d->lock);
	d->dead = true;
	drm_property_replace_blob(&d->gamma, NULL);
	mutex_lock(&dev->master_mutex);
	priv->mdss_fb = NULL;
	mdss_revoke(d);
	mutex_unlock(&dev->master_mutex);
	drm_vblank_work_cancel_sync(&d->work);
	mutex_unlock(&d->lock);
	if (d->attrs_registered)
		device_remove_groups(info->dev, mdss_groups);
	if (d->led_registered)
		led_classdev_unregister(&d->led);
	cancel_work_sync(&d->brightness_work);
	put_device(&d->bl->dev);
	drm_connector_put(d->connector);
	unregister_framebuffer(info);
}

void monterey_mdss_register(struct drm_device *dev)
{
	struct msm_drm_private *priv = dev->dev_private;
	struct mdss_display *d;
	struct fb_info *info;
	struct device_node *node;
	int ret;

	if (!of_machine_is_compatible("oculus,monterey-pvt-b-sdc") &&
	    !of_machine_is_compatible("oculus,monterey-pvt-sdc"))
		return;
	info = framebuffer_alloc(sizeof(*d), dev->dev);
	if (!info)
		return;
	d = info->par;
	if (!mdss_find_display(dev, d)) {
		drm_err(dev, "Missing bonded Lightman display or overlay\n");
		goto free;
	}
	node = of_find_compatible_node(NULL, NULL, "samsung,lightman");
	if (node) {
		d->bl = of_find_backlight_by_node(node);
		of_node_put(node);
	}
	if (!d->bl) {
		drm_connector_put(d->connector);
		goto free;
	}
	atomic_set(&d->request, MDSS_OFF);
	INIT_WORK(&d->brightness_work, mdss_brightness_work);
	d->led.name = "lcd-backlight";
	d->led.max_brightness = LED_FULL;
	d->led.flags = LED_REJECT_NAME_CONFLICT;
	d->led.brightness_set = mdss_set_level;
	d->led.brightness_get = mdss_get_level;
	mutex_init(&d->lock);
	d->info = info;
	d->dead = true;
	drm_vblank_work_init(&d->work, d->crtc, mdss_vblank);
	info->fbops = &mdss_ops;
	strscpy(info->fix.id, "mdssfb");
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.line_length = 2880 * 4;
	info->var.xres = info->var.xres_virtual = 2880;
	info->var.yres = info->var.yres_virtual = 1600;
	info->var.bits_per_pixel = 32;
	ret = register_framebuffer(info);
	if (ret) {
		put_device(&d->bl->dev);
		drm_connector_put(d->connector);
		goto free;
	}
	mutex_lock(&dev->master_mutex);
	priv->mdss_fb = info;
	mutex_unlock(&dev->master_mutex);
	if (info->node || !info->dev || device_add_groups(info->dev, mdss_groups)) {
		drm_err(dev, "Cannot register legacy fb0 attributes\n");
		monterey_mdss_unregister(dev);
		return;
	}
	d->attrs_registered = true;
	ret = led_classdev_register(info->dev, &d->led);
	if (ret) {
		drm_err(dev, "Cannot register lcd-backlight: %d\n", ret);
		monterey_mdss_unregister(dev);
		return;
	}
	d->led_registered = true;
	mutex_lock(&d->lock);
	d->dead = false;
	mutex_unlock(&d->lock);
	return;
free:
	framebuffer_release(info);
}
