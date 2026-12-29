// SPDX-License-Identifier: GPL-2.0-only
/* Private legacy media enumeration endpoint for CAMSS. */
#include <linux/err.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <media/media-device.h>
#include <media/media-devnode.h>

#include <media/v4l2-subdev.h>
#include <linux/version.h>
#include "camss-legacy-snapshot.h"
#include "camss-legacy-media.h"

struct camss_legacy_media {
	struct list_head list;
	struct media_devnode *node;
	struct camss_legacy_snapshot snapshot;
};

static LIST_HEAD(camss_legacy_nodes);
static DEFINE_MUTEX(camss_legacy_lock);

/* The media core pins node for the duration of every file operation. */
static struct camss_legacy_media *camss_legacy_lookup(struct file *file)
{
	struct camss_legacy_media *legacy;

	list_for_each_entry(legacy, &camss_legacy_nodes, list)
		if (legacy->node == media_devnode_data(file))
			return legacy;
	return NULL;
}

static int camss_legacy_open(struct file *file)
{
	int ret;

	mutex_lock(&camss_legacy_lock);
	ret = camss_legacy_lookup(file) ? 0 : -ENODEV;
	mutex_unlock(&camss_legacy_lock);
	return ret;
}

static long camss_legacy_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct camss_legacy_media *legacy;
	struct media_entity_desc entity;
	struct media_device_info info;
	void __user *user = (void __user *)arg;
	int ret = 0;

	if (cmd == MEDIA_IOC_ENUM_ENTITIES &&
	    copy_from_user(&entity, user, sizeof(entity)))
		return -EFAULT;
	if (cmd != MEDIA_IOC_ENUM_ENTITIES && cmd != MEDIA_IOC_DEVICE_INFO)
		return -ENOTTY;

	mutex_lock(&camss_legacy_lock);
	legacy = camss_legacy_lookup(file);
	if (!legacy)
		ret = -ENODEV;
	else if (cmd == MEDIA_IOC_DEVICE_INFO)
		info = legacy->snapshot.info;
	else
		ret = camss_legacy_find_entity(&legacy->snapshot, &entity);
	mutex_unlock(&camss_legacy_lock);
	if (ret)
		return ret;
	if (cmd == MEDIA_IOC_DEVICE_INFO)
		return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
	return copy_to_user(user, &entity, sizeof(entity)) ? -EFAULT : 0;
}

static const struct media_file_operations camss_legacy_fops = {
	.owner = THIS_MODULE,
	.open = camss_legacy_open,
	.ioctl = camss_legacy_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = camss_legacy_ioctl,
#endif
};

static int append_entity(struct camss_legacy_snapshot *s, struct video_device *vdev,
			 unsigned int type, unsigned int group)
{
	struct media_entity_desc *e;
	unsigned int i;
	dev_t devt;

	if (!vdev || !video_is_registered(vdev) || !vdev->dev.devt)
		return -ENODEV;
	if (s->count >= ARRAY_SIZE(s->entities))
		return -E2BIG;
	devt = vdev->dev.devt;
	for (i = 0; i < s->count; i++)
		if (s->entities[i].dev.major == MAJOR(devt) &&
		    s->entities[i].dev.minor == MINOR(devt))
			return -EINVAL;
	e = &s->entities[s->count];
	if (strscpy(e->name, video_device_node_name(vdev)) < 0)
		return -ENAMETOOLONG;
	e->id = ++s->count;
	e->type = type;
	e->group_id = group;
	e->dev.major = MAJOR(devt);
	e->dev.minor = MINOR(devt);
	return 0;
}

static int append_subdevs(struct camss_legacy_snapshot *s, struct media_device *mdev,
			  const struct legacy_subdevs *sd)
{
	struct v4l2_subdev * const *groups[] = { sd->phy, sd->csid, &sd->ispif, sd->vfe };
	unsigned int counts[] = { ARRAY_SIZE(sd->phy), ARRAY_SIZE(sd->csid),
					1, ARRAY_SIZE(sd->vfe) };
	unsigned int i, j;
	int ret;

	for (i = 0; i < ARRAY_SIZE(groups); i++) {
		for (j = 0; j < counts[i]; j++) {
			struct v4l2_subdev *sub = groups[i][j];

			if (!sub || sub->entity.graph_obj.mdev != mdev ||
			    !sub->devnode || sub->devnode->vfl_type != VFL_TYPE_SUBDEV ||
			    video_get_drvdata(sub->devnode) != sub)
				return -ENODEV;
			ret = append_entity(s, sub->devnode, MEDIA_ENT_F_V4L2_SUBDEV_UNKNOWN, i);
			if (ret)
				return ret;
		}
	}
	return 0;
}

void camss_legacy_withdraw(struct legacy_catalog *catalog)
{
	unsigned int i;

	mutex_lock(&camss_legacy_lock);
	for (i = 0; i < LEGACY_NODES; i++)
		if (catalog->nodes[i])
			list_del_init(&catalog->nodes[i]->list);
	mutex_unlock(&camss_legacy_lock);

	for (i = 0; i < LEGACY_NODES; i++) {
		struct camss_legacy_media *entry = catalog->nodes[i];

		if (!entry)
			continue;
		if (entry->node) {
			media_devnode_unregister_prepare(entry->node);
			media_devnode_unregister(entry->node);
		}
		catalog->nodes[i] = NULL;
		kfree(entry);
	}
}

int camss_legacy_publish(struct legacy_catalog *catalog, struct media_device *mdev,
			 struct video_device **videos, const struct legacy_subdevs *sd)
{
	unsigned int i, j;
	int ret;

	if (!mdev || !mdev->dev || !mdev->dev->driver || !videos || !sd || catalog->nodes[0])
		return -EINVAL;

	for (i = 0; i < LEGACY_NODES; i++) {
		struct camss_legacy_media *entry;
		struct media_devnode *node;
		struct camss_legacy_snapshot *s;

		ret = -EINVAL;
		if (!videos[i] || videos[i]->vfl_type != VFL_TYPE_VIDEO)
			goto fail;
		for (j = 0; j < i; j++)
			if (videos[i] == videos[j])
				goto fail;
		ret = -ENOMEM;
		entry = kzalloc(sizeof(*entry), GFP_KERNEL);
		if (!entry)
			goto fail;
		INIT_LIST_HEAD(&entry->list);
		catalog->nodes[i] = entry;
		s = &entry->snapshot;
		strscpy(s->info.driver, dev_driver_string(mdev->dev));
		strscpy(s->info.model, i ? "msm_camera" : "msm_config");
		/* Downstream include/uapi/linux/media.h MEDIA_API_VERSION. */
		s->info.media_version = KERNEL_VERSION(0, 1, 0);
		ret = append_entity(s, videos[i], MEDIA_ENT_F_IO_V4L, 2);
		if (!ret && !i)
			ret = append_subdevs(s, mdev, sd);
		if (!ret)
			ret = camss_legacy_validate_snapshot(s);
		if (ret)
			goto fail;
		ret = -ENOMEM;
		node = kzalloc(sizeof(*node), GFP_KERNEL);
		if (!node)
			goto fail;
		node->parent = mdev->dev;
		node->fops = &camss_legacy_fops;
		ret = media_devnode_register(mdev, node, THIS_MODULE);
		if (ret)
			goto fail; /* The media core consumed node. */
		entry->node = node;
	}
	/* Early opens fail until every media node is registered. */
	mutex_lock(&camss_legacy_lock);
	for (i = 0; i < LEGACY_NODES; i++)
		list_add(&catalog->nodes[i]->list, &camss_legacy_nodes);
	mutex_unlock(&camss_legacy_lock);
	return 0;
fail:
	camss_legacy_withdraw(catalog);
	return ret;
}
