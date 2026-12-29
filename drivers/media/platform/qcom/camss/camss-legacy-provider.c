// SPDX-License-Identifier: GPL-2.0-only
/* Reserve preconfigured Monterey RDI paths for the restricted HAL. */
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/monterey-soc.h>
#include <media/v4l2-mc.h>
#include "camss.h"
#include "camss-legacy-native.h"

/* subdev_open adds the fh before invoking internal_ops->open. Thus either
 * the scan sees an existing opener or its open callback sees our reservation.
 */
static bool provider_busy(struct media_device *mdev)
{
	struct media_entity *entity;

	media_device_for_each_entity(entity, mdev) {
		struct video_device *node;
		bool busy;

		if (!is_media_entity_v4l2_subdev(entity))
			continue;
		node = media_entity_to_v4l2_subdev(entity)->devnode;
		if (!node)
			continue;
		spin_lock_irq(&node->fh_lock);
		busy = !list_empty(&node->fh_list);
		spin_unlock_irq(&node->fh_lock);
		if (busy)
			return true;
	}
	return false;
}

/* qcom,csid-v5.0 uses the v3.5 selector table. HAL lane numbers
 * include a clock at 1, while native DL selectors omit that clock.
 */
static bool provider_lanes(u32 raw, u32 expected)
{
	static const u8 map[] = { 0, 4, 1, 2, 3 };
	unsigned int i;
	u32 decoded = 0;

	for (i = 0; i < 16; i += 4) {
		unsigned int lane = (raw >> i) & 0xf;

		if (lane >= ARRAY_SIZE(map))
			return false;
		decoded |= map[lane] << i;
	}
	return !(raw >> 16) && decoded == expected;
}

bool camss_provider_csi(struct csiphy_device *phy, struct csid_device *csid,
			const struct monterey_csid_config *cfg)
{
	struct media_pad *source, *sensor;
	struct csiphy_config *input;
	struct csiphy_lanes_cfg *lanes;
	unsigned int sink;
	u32 expected;

	source = media_pad_remote_pad_unique(&csid->pads[MSM_CSID_PAD_SINK]);
	if (source == &phy->pads[MSM_CSIPHY_PAD_SRC])
		sink = MSM_CSIPHY_PAD_SINK;
	else if (phy->combo_mode && source == &phy->pads[MSM_CSIPHY_PAD_SRC + 2])
		sink = MSM_CSIPHY_PAD_SINK + 2;
	else
		return false;

	input = sink ? &phy->cfg2 : &phy->cfg;
	sensor = media_pad_remote_pad_unique(&phy->pads[sink]);
	if (IS_ERR_OR_NULL(sensor) || sensor->entity->function != MEDIA_ENT_F_CAM_SENSOR ||
	    sensor->entity->graph_obj.mdev != &phy->camss->media_dev ||
	    media_pad_remote_pad_unique(source) != &csid->pads[MSM_CSID_PAD_SINK] ||
	    !input->csi2 || input->csid_id != csid->id ||
	    (phy->combo_mode && phy->id != 2) ||
	    csid->phy.csiphy_id != phy->id || cfg->phy_sel != phy->id ||
	    csid->phy.lane_cnt != 1 || cfg->lane_cnt != 1 || cfg->csi_3p_sel ||
	    cfg->num_cid != 1 || cfg->entries[0].cid)
		return false;

	lanes = &input->csi2->lane_cfg;
	expected = sink ? 0x0002 : 0x3210;
	return lanes->num_data == 1 && lanes->data && lanes->data[0].pos == sink &&
	       lanes->clk.pos == sink + 1 && !lanes->data[0].pol && !lanes->clk.pol &&
	       csid->phy.lane_assign == (sink ? expected : 0) &&
	       provider_lanes(cfg->lane_assign, expected);
}

static int provider_route(struct camss *camss, struct camss_legacy_native *n)
{
	static const int interfaces[] = { RDI0, RDI1, RDI2 };
	const struct legacy_ispif_native_route *route = &n->route;
	struct csiphy_device *phy;
	struct csid_device *csid;
	struct media_pad *upstream;
	struct vfe_line *line;
	unsigned int i;

	if (!camss->ispif || (unsigned int)route->vfe >= camss->res->vfe_num ||
	    (unsigned int)route->csid >= camss->res->csid_num ||
	    n->csi.phy_sel >= camss->res->csiphy_num ||
	    !route->sink_linked || !route->source_linked ||
	    n->csi.num_cid != 1 || n->csi.entries[0].cid)
		return -ENOLINK;

	phy = &camss->csiphy[n->csi.phy_sel];
	csid = &camss->csid[route->csid];
	if (!camss_provider_csi(phy, csid, &n->csi))
		return -ENOLINK;

	for (i = 0; i < ARRAY_SIZE(interfaces); i++)
		if (interfaces[i] == route->intf)
			break;
	if (i == ARRAY_SIZE(interfaces) || i >= camss->vfe[route->vfe].res->line_num)
		return -ENOLINK;
	line = &camss->vfe[route->vfe].line[i];
	if (n->video != &line->video_out ||
	    media_pad_remote_pad_unique(&n->video->pad) != &line->pads[MSM_VFE_PAD_SRC])
		return -ENOLINK;

	upstream = media_pad_remote_pad_unique(&line->pads[MSM_VFE_PAD_SINK]);
	for (i = 0; i < camss->ispif->line_num; i++) {
		struct ispif_line *in = &camss->ispif->line[i];

		if (upstream == &in->pads[MSM_ISPIF_PAD_SRC] &&
		    in->csid_id == route->csid && in->vfe_id == route->vfe &&
		    in->interface == route->intf &&
		    media_pad_remote_pad_unique(&in->pads[MSM_ISPIF_PAD_SINK]) ==
			    &csid->pads[MSM_CSID_PAD_SRC])
			return 0;
	}
	return -ENOLINK;
}

int camss_provider_reserve(struct camss *camss, struct camss_legacy_native *n)
{
	int ret;

	guard(mutex)(&camss->media_dev.graph_mutex);
	if (!camss->inventory_ready || camss->graph_reserved ||
	    media_pad_pipeline(&n->video->pad) || provider_busy(&camss->media_dev))
		return -EBUSY;
	if (n->group) {
		unsigned int i, j;

		for (i = 0; i < 4; i++) {
			struct camss_legacy_native *route = &n->group[i];

			if (media_pad_pipeline(&route->video->pad) ||
			    route->video->active_fmt.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_GREY)
				return -ENOLINK;
			for (j = 0; j < i; j++)
				if (route->video == n->group[j].video ||
				    route->route.csid == n->group[j].route.csid)
					return -EBUSY;
			ret = provider_route(camss, route);
			if (ret)
				return ret;
		}
	}
	ret = provider_route(camss, n);
	if (!ret)
		camss->graph_reserved = true;
	return ret;
}

void camss_provider_release(struct camss *camss)
{
	guard(mutex)(&camss->media_dev.graph_mutex);
	camss->graph_reserved = false;
}

int camss_provider_link_notify(struct media_link *link, u32 flags,
			       unsigned int notification)
{
	struct media_device *mdev = link->source->graph_obj.mdev;
	struct camss *camss = container_of(mdev, struct camss, media_dev);

	/* __media_entity_setup_link holds graph_mutex across both callbacks. */
	if (notification == MEDIA_DEV_NOTIFY_PRE_LINK_CH && camss->graph_reserved)
		return -EBUSY;
	return v4l2_pipeline_link_notify(link, flags, notification);
}

struct monterey_camera {
	struct device_node *node;
	u32 phy;
	u32 csid;
};

#define MONTEREY_CAMERAS 4

/* SyncBoss owns the sensors. The disabled CCI controller supplies only
 * the HAL catalog, indexed by cell-index rather than child order.
 */
static int monterey_catalog(struct camss *camss, struct monterey_camera *catalog)
{
	struct device_node *cci __free(device_node) =
		of_parse_phandle(camss->dev->of_node, "oculus,legacy-cci", 0);
	unsigned long decoders = 0;

	if (!cci)
		return -ENODEV;
	for_each_available_child_of_node_scoped(cci, node) {
		struct monterey_camera *entry;
		u32 id;

		if (!of_device_is_compatible(node, "oculus,camera"))
			continue;
		if (of_property_read_u32(node, "cell-index", &id) ||
		    id >= MONTEREY_CAMERAS || catalog[id].node)
			return -EINVAL;
		entry = &catalog[id];
		if (of_property_read_u32(node, "qcom,csiphy-sd-index", &entry->phy) ||
		    of_property_read_u32(node, "qcom,csid-sd-index", &entry->csid) ||
		    entry->phy >= camss->res->csiphy_num ||
		    entry->csid >= camss->res->csid_num || (decoders & BIT(entry->csid)))
			return -EINVAL;
		decoders |= BIT(entry->csid);
		entry->node = of_node_get(node);
	}
	return hweight_long(decoders) == MONTEREY_CAMERAS ? 0 : -ENODEV;
}

static int monterey_route(struct camss *camss, struct camss_legacy_native *n,
			  const struct monterey_camera *entry, unsigned int camera)
{
	static const int interfaces[] = { RDI0, RDI1, RDI2 };
	struct csid_device *csid = &camss->csid[entry->csid];
	struct csiphy_device *phy = &camss->csiphy[entry->phy];
	struct media_pad *source;
	const struct csid_format_info *fmt;
	unsigned int v, i;

	fmt = csid_get_fmt_entry(csid->res->formats->formats,
				 csid->res->formats->nformats, MEDIA_BUS_FMT_Y8_1X8);
	if (!fmt || fmt->code != MEDIA_BUS_FMT_Y8_1X8 ||
	    csid->fmt[MSM_CSID_PAD_SINK].code != fmt->code ||
	    csid->testgen.enabled || csid->tpg_linked)
		return -ENOLINK;
	/* Use the enabled CSIPHY output to select the HAL lane encoding.
	 * provider_route checks the actual data and clock lanes as well.
	 */
	source = media_pad_remote_pad_unique(&csid->pads[MSM_CSID_PAD_SINK]);
	if (IS_ERR_OR_NULL(source) || source->entity != &phy->subdev.entity)
		return -ENOLINK;
	n->csi = (struct monterey_csid_config) {
		.phy_sel = entry->phy,
		.lane_cnt = 1,
		.lane_assign = source == &phy->pads[MSM_CSIPHY_PAD_SRC] ? 0x4320 : 0x0003,
		.num_cid = 1,
		.entries[0] = { .dt = fmt->data_type, .decode_format = fmt->decode_format },
	};
	for (v = 0; v < 2; v++) {
		for (i = 0; i < ARRAY_SIZE(interfaces); i++) {
			struct legacy_ispif_routes routes = {
				.num = 1,
				.entries[0] = { .csid = entry->csid, .vfe = v,
						.intf = interfaces[i], .num_cids = 1 },
			};
			struct vfe_line *line;

			if (camss_ispif_resolve_legacy(camss, &routes, &n->route, &n->video))
				continue;
			line = &camss->vfe[v].line[i];
			if (!camss->vfe[v].vbif_base ||
			    camss->vfe[v].res->hw_ops != &vfe_ops_4_8 ||
			    !line->subdev.devnode || media_pad_pipeline(&n->video->pad))
				return -ENODEV;
			n->vfe_events = line->subdev.devnode;
			n->bufq_handle = camera + 1;
			return provider_route(camss, n);
		}
	}
	return -ENOLINK;
}

static void monterey_retire(struct camss_video *video)
{
	struct vfe_line *line = container_of(video, struct vfe_line, video_out);
	struct vfe_device *vfe = to_vfe(line);

	/* An exclusive queue is the only possible writer. Keep the original
	 * halt armed, power and imports pinned even on file release. Never
	 * report a missing ACK as success or reuse its completion.
	 */
	while (vfe_48_drain(video)) {
		WRITE_ONCE(video->camss->stop_fault, -EIO);
		dev_err_ratelimited(video->camss->dev, "waiting for VFE retirement\n");
		msleep(20);
	}
	guard(mutex)(&vfe->stream_lock);
	if (!vfe->stream_count)
		return;
	/* Drain already synchronized the halt IRQ. Reset the disabled bus
	 * and WMs before VB2 can drop mappings. No second reset on timeout.
	 */
	if (vfe_reset(vfe)) {
		WRITE_ONCE(video->camss->stop_fault, -EIO);
		wait_for_completion(&vfe->reset_complete);
	}
	synchronize_irq(vfe->irq);
}

static DEFINE_MUTEX(monterey_lock);

/*
 * The bionic camera driver walks the original CCI parent and reads these
 * two properties through of_node. On 7.2 the MCU owns the sensors. Export
 * links to the board nodes only for the lifetime of the legacy catalog.
 * The single Monterey catalog and its paths are serialized by monterey_lock.
 */
static struct device *camera_soc;
static struct kobject *camera_cci;
static struct kobject *camera_sensor[MONTEREY_CAMERAS];

static void monterey_remove_topology(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(camera_sensor); i++) {
		if (camera_sensor[i]) {
			sysfs_remove_link(camera_sensor[i], "of_node");
			kobject_put(camera_sensor[i]);
			camera_sensor[i] = NULL;
		}
	}
	kobject_put(camera_cci);
	camera_cci = NULL;
	if (camera_soc)
		monterey_soc_put();
	camera_soc = NULL;
}

static int monterey_add_topology(const struct monterey_camera *catalog)
{
	unsigned int i;
	int ret;

	if (camera_soc)
		return -EBUSY;
	camera_soc = monterey_soc_get();
	if (IS_ERR(camera_soc)) {
		ret = PTR_ERR(camera_soc);
		camera_soc = NULL;
		return ret;
	}
	camera_cci = kobject_create_and_add("ca0c000.qcom,cci", &camera_soc->kobj);
	if (!camera_cci) {
		ret = -ENOMEM;
		goto fail;
	}
	for (i = 0; i < ARRAY_SIZE(camera_sensor); i++) {
		char path[80];

		snprintf(path, sizeof(path), "ca0c000.qcom,cci:oculus,camera@%u", i);
		camera_sensor[i] = kobject_create_and_add(path, camera_cci);
		ret = camera_sensor[i] ?
			sysfs_create_link(camera_sensor[i], &catalog[i].node->kobj,
					  "of_node") : -ENOMEM;
		if (ret)
			goto fail;
	}
	return 0;
fail:
	monterey_remove_topology();
	return ret;
}

void camss_monterey_withdraw(struct camss *camss)
{
	guard(mutex)(&monterey_lock);
	if (camss->monterey_owner) {
		camss_legacy_video_unregister(camss->monterey_owner);
		monterey_remove_topology();
		camss->monterey_owner = NULL;
		kfree(camss->monterey_routes);
		camss->monterey_routes = NULL;
	}
}

static ssize_t monterey_camera_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct camss *camss = dev_get_drvdata(dev);
	struct monterey_camera catalog[MONTEREY_CAMERAS] = {};
	struct camss_legacy_native *routes, *n;
	struct camss_legacy_video *owner;
	unsigned int camera, i, peer;
	int ret;

	if (sysfs_streq(buf, "off")) {
		camss_monterey_withdraw(camss);
		return count;
	}
	if (kstrtouint(buf, 10, &camera) || camera >= ARRAY_SIZE(catalog))
		return -EINVAL;
	guard(mutex)(&monterey_lock);
	if (camss->monterey_owner)
		return -EBUSY;
	routes = kcalloc(ARRAY_SIZE(catalog), sizeof(*routes), GFP_KERNEL);
	if (!routes)
		return -ENOMEM;
	n = &routes[camera];
	{
		guard(mutex)(&camss->media_dev.graph_mutex);
		ret = -ENODEV;
		if (!camss->inventory_ready || !camss->ispif || provider_busy(&camss->media_dev) ||
		    camss->res->csid_num != ARRAY_SIZE(catalog) ||
		    camss->res->csiphy_num != 3 || camss->res->vfe_num != 2)
			goto fail;
		ret = monterey_catalog(camss, catalog);
		if (ret)
			goto fail;
		for (i = 0; i < ARRAY_SIZE(catalog); i++) {
			ret = monterey_route(camss, &routes[i], &catalog[i], i);
			if (ret)
				goto fail;
		}
	}
	for (i = 0; i < ARRAY_SIZE(catalog); i++)
		if (routes[i].route.vfe != n->route.vfe)
			break;
	if (i == ARRAY_SIZE(catalog)) {
		ret = -ENOLINK;
		goto fail;
	}
	peer = container_of(routes[i].video, struct vfe_line, video_out)->id;
	n->group = routes;
	n->fence = monterey_retire;
	ret = monterey_add_topology(catalog);
	if (ret)
		goto fail;
	owner = camss_legacy_register_route(n, camera, peer);
	if (IS_ERR(owner)) {
		monterey_remove_topology();
		ret = PTR_ERR(owner);
		goto fail;
	}
	camss->monterey_routes = routes;
	camss->monterey_owner = owner;
	routes = NULL;
fail:
	for (i = 0; i < ARRAY_SIZE(catalog); i++)
		of_node_put(catalog[i].node);
	kfree(routes);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(monterey_camera);

static umode_t monterey_visible(struct kobject *kobj, struct attribute *attr, int index)
{
	struct camss *camss = dev_get_drvdata(kobj_to_dev(kobj));

	return camss->res->version == CAMSS_8998 &&
		(of_machine_is_compatible("oculus,monterey-pvt-b-auo") ||
		 of_machine_is_compatible("oculus,monterey-pvt-b-sdc") ||
		 of_machine_is_compatible("oculus,monterey-pvt-auo") ||
		 of_machine_is_compatible("oculus,monterey-pvt-sdc")) ? attr->mode : 0;
}

static struct attribute *monterey_attrs[] = {
	&dev_attr_monterey_camera.attr, NULL,
};
static const struct attribute_group monterey_group = {
	.attrs = monterey_attrs,
	.is_visible = monterey_visible,
};
const struct attribute_group *camss_monterey_groups[] = { &monterey_group, NULL };
