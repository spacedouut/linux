// SPDX-License-Identifier: GPL-2.0-only
/* QEMU only. Terminate a real DSI panel driver and record its transfers. */
#include <linux/hex.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <drm/display/drm_dsc.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct mock {
	struct drm_device drm;
	struct drm_connector connector;
	struct mipi_dsi_host host;
	struct drm_panel *panel;
	struct mutex lock;
	bool reject_pps;
};

static int mock_attach(struct mipi_dsi_host *host, struct mipi_dsi_device *dsi)
{
	struct mock *mock = container_of(host, struct mock, host);
	struct drm_dsc_config *dsc = dsi->dsc;
	struct drm_panel *panel;

	if (dsi->channel || dsi->lanes != 4 || dsi->format != MIPI_DSI_FMT_RGB888 ||
	    dsi->mode_flags != (MIPI_DSI_MODE_VIDEO | MIPI_DSI_CLOCK_NON_CONTINUOUS) ||
	    !dsc || dsi->dsc_slice_per_pkt != 1 ||
	    dsc->slice_count != 1 || dsc->slice_width != dsc->pic_width)
		return -EINVAL;

	panel = of_drm_find_panel(dsi->dev.of_node);
	if (IS_ERR(panel))
		return PTR_ERR(panel);

	guard(mutex)(&mock->lock);
	mock->panel = panel;
	return 0;
}

static int mock_detach(struct mipi_dsi_host *host, struct mipi_dsi_device *dsi)
{
	struct mock *mock = container_of(host, struct mock, host);

	guard(mutex)(&mock->lock);
	mock->panel = NULL;
	return 0;
}

static ssize_t mock_transfer(struct mipi_dsi_host *host, const struct mipi_dsi_msg *msg)
{
	struct mock *mock = container_of(host, struct mock, host);
	const u8 *data = msg->tx_buf;
	char hex[2 * 89 + 1];

	if (!msg->tx_len || msg->tx_len > 89 || msg->rx_len || msg->channel)
		return -EINVAL;

	if (mock->reject_pps && data[0] == 0xe4) {
		dev_info(host->dev, "reject PPS\n");
		return -EIO;
	}

	*bin2hex(hex, data, msg->tx_len) = 0;
	dev_info(host->dev, "tx %lld %02x %s %s\n", ktime_to_us(ktime_get()),
		 msg->type, msg->flags & MIPI_DSI_MSG_USE_LPM ? "LP" : "HS", hex);
	return msg->tx_len;
}

static const struct mipi_dsi_host_ops mock_ops = {
	.attach = mock_attach,
	.detach = mock_detach,
	.transfer = mock_transfer,
};

/* Hand the panel's actual mode to the guest's virtio KMS client. */
static ssize_t timing_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct mock *mock = dev_get_drvdata(dev);
	struct drm_connector *conn = &mock->connector;
	struct drm_display_mode *mode, *next;
	int ret = -EINVAL;

	guard(mutex)(&mock->lock);
	if (!mock->panel)
		return -ENODEV;

	guard(mutex)(&mock->drm.mode_config.mutex);
	if (drm_panel_get_modes(mock->panel, conn) == 1) {
		mode = list_first_entry(&conn->probed_modes, struct drm_display_mode, head);
		ret = sysfs_emit(buf, "%d %u %u %u %u %u %u %u %u\n", mode->clock,
				 mode->hdisplay, mode->hsync_start, mode->hsync_end, mode->htotal,
				 mode->vdisplay, mode->vsync_start, mode->vsync_end, mode->vtotal);
	}

	list_for_each_entry_safe(mode, next, &conn->probed_modes, head) {
		list_del(&mode->head);
		drm_mode_destroy(conn->dev, mode);
	}

	return ret;
}
static DEVICE_ATTR_RO(timing);

static ssize_t state_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct mock *mock = dev_get_drvdata(dev);
	struct drm_panel *panel;

	guard(mutex)(&mock->lock);
	panel = mock->panel;
	if (!panel)
		return -ENODEV;

	mock->reject_pps = sysfs_streq(buf, "fault");
	if (!panel->prepared && (mock->reject_pps || sysfs_streq(buf, "on"))) {
		drm_panel_prepare(panel);
		if (!panel->prepared)
			return -EIO;
		drm_panel_enable(panel);
	} else if (panel->prepared && sysfs_streq(buf, "off")) {
		drm_panel_disable(panel);
		drm_panel_unprepare(panel);
	} else {
		return -EINVAL;
	}

	dev_info(dev, "state %lld %s\n", ktime_to_us(ktime_get()),
		 panel->prepared ? "on" : "off");
	return count;
}
static DEVICE_ATTR_WO(state);

static struct attribute *mock_attrs[] = {
	&dev_attr_timing.attr,
	&dev_attr_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mock);

static const struct drm_driver mock_drm = {
	.driver_features = DRIVER_MODESET,
	.name = "mock-dsi",
	.desc = "QEMU panel test",
};

static int mock_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mock *mock;
	int ret;

	mock = devm_drm_dev_alloc(dev, &mock_drm, struct mock, drm);
	if (IS_ERR(mock))
		return PTR_ERR(mock);

	ret = drmm_mode_config_init(&mock->drm);
	if (ret)
		return ret;

	mutex_init(&mock->lock);
	mock->connector.dev = &mock->drm;
	INIT_LIST_HEAD(&mock->connector.probed_modes);
	mock->host.dev = dev;
	mock->host.ops = &mock_ops;
	platform_set_drvdata(pdev, mock);

	return mipi_dsi_host_register(&mock->host);
}

static void mock_remove(struct platform_device *pdev)
{
	struct mock *mock = platform_get_drvdata(pdev);

	mipi_dsi_host_unregister(&mock->host);
}

static const struct of_device_id mock_match[] = {
	{ .compatible = "test,monterey-dsi" },
	{ }
};

static struct platform_driver mock_driver = {
	.probe = mock_probe,
	.remove = mock_remove,
	.driver = {
		.name = "mock-dsi",
		.of_match_table = mock_match,
		.dev_groups = mock_groups,
	},
};
module_platform_driver(mock_driver);

MODULE_DESCRIPTION("QEMU-only Monterey DSI test host");
MODULE_LICENSE("GPL");
