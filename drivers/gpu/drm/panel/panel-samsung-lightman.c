// SPDX-License-Identifier: GPL-2.0-only
/*
 * Two Samsung Lightman OLEDs form one bonded DSI display on Monterey.
 * Timing and commands from Oculus' dsi-panel-sdc-lightman-video.dtsi.
 */
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <video/mipi_display.h>

static const struct drm_display_mode lightman_single_mode = {
	.clock = (1870 * 1624 * 72 + 500) / 1000,
	.hdisplay = 1440,
	.hsync_start = 1440 + 250,
	.hsync_end = 1440 + 250 + 70,
	.htotal = 1870,
	.vdisplay = 1600,
	.vsync_start = 1600 + 10,
	.vsync_end = 1600 + 10 + 8,
	.vtotal = 1624,
	.width_mm = 59,
	.height_mm = 66,
	.type = DRM_MODE_TYPE_DRIVER,
};

/* The bonded mode is the complete tiled display; each link carries 1440 px. */
static const struct drm_display_mode lightman_bonded_mode = {
	.clock = (3740 * 1624 * 72 + 500) / 1000,
	.hdisplay = 2880,
	.hsync_start = 2880 + 500,
	.hsync_end = 2880 + 500 + 140,
	.htotal = 3740,
	.vdisplay = 1600,
	.vsync_start = 1600 + 10,
	.vsync_end = 1600 + 10 + 8,
	.vtotal = 1624,
	.width_mm = 118,
	.height_mm = 66,
	.type = DRM_MODE_TYPE_DRIVER,
};

static bool lightman_is_bonded(struct mipi_dsi_device *dsi)
{
	return of_property_read_bool(dsi->dev.of_node->parent,
				     "qcom,dual-dsi-mode");
}

struct lightman_supply_config {
	const char *name;
	unsigned int enable_load;
	unsigned int disable_load;
	unsigned int pre_on_us;
	unsigned int post_on_us;
};

/*
 * Each panel is a separate regulator consumer. The regulator core combines
 * requests when both panels use the same physical supply.
 */
static const struct lightman_supply_config lightman_supplies[] = {
	{
		.name = "vdd",
		.enable_load = 32000,
		.disable_load = 80,
	},
	{
		.name = "avdd",
		.enable_load = 300000,
		.disable_load = 100,
		.pre_on_us = 10000,
	},
	{
		.name = "vddio",
		.enable_load = 300000,
		.disable_load = 100,
		.post_on_us = 5000,
	},
	{
		.name = "vci",
		.enable_load = 300000,
		.disable_load = 100,
		.post_on_us = 10000,
	},
};

struct lightman {
	struct drm_panel panel;
	enum drm_panel_orientation orientation;
	struct gpio_descs *resets;
	struct mipi_dsi_device *cmd;
	struct regulator_bulk_data supplies[ARRAY_SIZE(lightman_supplies)];
	struct drm_dsc_config dsc;
	/* Serialize brightness transfers with startup and sleep. */
	struct mutex lock;
	u8 brightness;
	bool powered;
	bool awake;
};

static int lightman_reset(struct lightman *ctx, bool asserted)
{
	unsigned long bits = asserted ? GENMASK(ctx->resets->ndescs - 1, 0) : 0;

	return gpiod_set_array_value_cansleep(ctx->resets->ndescs,
					      ctx->resets->desc, ctx->resets->info, &bits);
}

static int lightman_init_dsc(struct drm_dsc_config *dsc)
{
	int ret;

	dsc->dsc_version_major = 1;
	dsc->dsc_version_minor = 1;
	dsc->bits_per_component = 8;
	dsc->bits_per_pixel = 8 << 4;
	/* Meta config0: one 1440x16 slice on each bonded link. */
	dsc->pic_width = lightman_single_mode.hdisplay;
	dsc->pic_height = lightman_single_mode.vdisplay;
	dsc->slice_width = dsc->pic_width;
	dsc->slice_height = 16;
	dsc->slice_count = 1;
	dsc->block_pred_enable = true;
	dsc->convert_rgb = true;
	dsc->line_buf_depth = 9;

	drm_dsc_set_const_params(dsc);
	drm_dsc_set_rc_buf_thresh(dsc);
	ret = drm_dsc_setup_rc_params(dsc, DRM_DSC_1_1_PRE_SCR);
	if (ret)
		return ret;

	dsc->initial_scale_value = drm_dsc_initial_scale_value(dsc);
	return drm_dsc_compute_rc_parameters(dsc);
}

static void lightman_timing(struct mipi_dsi_multi_context *ctx)
{
	mipi_dsi_dcs_write_seq_multi(ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xb0, 0x2f);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xfe, 0x21);
	mipi_dsi_dcs_write_seq_multi(ctx, 0xfc, 0xa5, 0xa5);
}

static int lightman_update_status(struct backlight_device *bl)
{
	struct lightman *ctx = bl_get_data(bl);
	struct mipi_dsi_device *dsi = ctx->cmd;
	ssize_t ret;

	guard(mutex)(&ctx->lock);
	ctx->brightness = backlight_get_brightness(bl);
	if (!ctx->awake)
		return 0;

	/* Lightman takes one byte, unlike the 16-bit DCS helper. */
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	ret = mipi_dsi_dcs_write(dsi, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
				 &ctx->brightness, sizeof(ctx->brightness));
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	return ret < 0 ? ret : 0;
}

static const struct backlight_ops lightman_bl_ops = {
	.update_status = lightman_update_status,
};

static int lightman_on(struct mipi_dsi_device *dsi, u8 brightness)
{
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	struct drm_dsc_picture_parameter_set pps;
	u8 cmd[89] = { 0xe4 };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x00);
	lightman_timing(&ctx);
	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_usleep_range(&ctx, 5000, 6000);
	lightman_timing(&ctx);

	/* Samsung compression interface and first 88 bytes of the DSC PPS. */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf9, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xc4, 0x07);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf2, 0x41, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xc2, 0x00, 0x00, 0xd8, 0xd8, 0x00, 0x80,
				     0x2b, 0x05, 0x08, 0x0e, 0x07, 0x0b, 0x05, 0x0d,
				     0x0a, 0x15, 0x13, 0x20, 0x1e);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	drm_dsc_pps_payload_pack(&pps, dsi->dsc);
	memcpy(cmd + 1, &pps, sizeof(cmd) - 1);
	mipi_dsi_dcs_write_buffer_multi(&ctx, cmd, sizeof(cmd));
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_compression_mode_multi(&ctx, true);
	mipi_dsi_usleep_range(&ctx, 120000, 121000);

	/* Horizontal flip and porch adjustment. */
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xcb, 0x10);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf7, 0x03);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x06);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf2, 0x10, 0x08);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x0e);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xcb, 0x08);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x17);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xcb, 0x14);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf7, 0x03);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);

	mipi_dsi_dcs_write_seq_multi(&ctx, 0x53, 0x20);
	mipi_dsi_dcs_write_var_seq_multi(&ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS, brightness);
	mipi_dsi_dcs_set_tear_scanline_multi(&ctx, 0);
	mipi_dsi_dcs_set_tear_on_multi(&ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_set_column_address_multi(&ctx, 0,
					       lightman_single_mode.hdisplay - 1);
	mipi_dsi_dcs_set_display_on_multi(&ctx);
	mipi_dsi_usleep_range(&ctx, 5000, 6000);
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	return ctx.accum_err;
}

static int lightman_power_off(struct lightman *ctx, unsigned int count)
{
	int first_err = 0, ret;

	ctx->powered = false;
	ret = lightman_reset(ctx, true);
	if (ret)
		first_err = ret;
	if (count)
		usleep_range(10000, 15000);

	while (count) {
		const struct lightman_supply_config *supply;
		struct regulator *regulator;
		unsigned int i = --count;

		supply = &lightman_supplies[i];
		regulator = ctx->supplies[i].consumer;

		ret = regulator_set_load(regulator, supply->disable_load);
		if (ret && !first_err)
			first_err = ret;

		ret = regulator_disable(regulator);
		if (ret && !first_err)
			first_err = ret;
	}

	return first_err;
}

static int lightman_power_on(struct lightman *ctx)
{
	struct drm_panel *panel = &ctx->panel;
	int i, ret, cleanup_ret;

	if (ctx->powered)
		return 0;

	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++) {
		const struct lightman_supply_config *supply =
			&lightman_supplies[i];
		struct regulator *regulator = ctx->supplies[i].consumer;
		int was_enabled;

		was_enabled = regulator_is_enabled(regulator);
		if (was_enabled < 0) {
			ret = was_enabled;
			goto power_off;
		}
		if (!was_enabled && supply->pre_on_us)
			usleep_range(supply->pre_on_us, supply->pre_on_us);

		ret = regulator_set_load(regulator, supply->enable_load);
		if (ret)
			goto power_off;

		ret = regulator_enable(regulator);
		if (!was_enabled && supply->post_on_us)
			usleep_range(supply->post_on_us, supply->post_on_us);
		if (ret) {
			cleanup_ret = regulator_set_load(regulator,
							supply->disable_load);
			if (cleanup_ret)
				dev_warn(panel->dev,
					 "Failed to reset %s load after enable error: %d\n",
					 supply->name, cleanup_ret);
			goto power_off;
		}
	}

	ctx->powered = true;
	return 0;

power_off:
	cleanup_ret = lightman_power_off(ctx, i);
	if (cleanup_ret)
		dev_warn(panel->dev, "Supply rollback failed: %d\n", cleanup_ret);
	return ret;
}

static void lightman_release_supplies(void *data)
{
	struct lightman *ctx = data;

	guard(mutex)(&ctx->lock);
	if (ctx->powered)
		lightman_power_off(ctx, ARRAY_SIZE(ctx->supplies));
}

/*
 * The firmware leaves both panels running. Take a reference on each
 * inherited supply before resetting the panel. Otherwise a camera probe
 * can become the only consumer of VDD and shut it off under VCI/VDDIO.
 * Reuse these references on first prepare and drop them on unprepare.
 */
static int lightman_handoff(struct lightman *ctx)
{
	int i, ret;

	for (i = 0; i < ctx->resets->ndescs; i++) {
		ret = gpiod_get_value_cansleep(ctx->resets->desc[i]);
		if (ret < 0)
			return ret;
		if (!ret)
			break;
	}
	if (i == ctx->resets->ndescs)
		return 0;

	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++) {
		ret = regulator_is_enabled(ctx->supplies[i].consumer);
		if (ret <= 0)
			return ret;
	}

	return lightman_power_on(ctx);
}

static int lightman_prepare(struct drm_panel *panel)
{
	struct lightman *ctx = container_of(panel, struct lightman, panel);
	int ret, cleanup_ret;

	guard(mutex)(&ctx->lock);
	ret = lightman_power_on(ctx);
	if (ret)
		return ret;

	/* Active low reset, physical sequence high, low, high. */
	ret = lightman_reset(ctx, false);
	if (ret)
		goto power_off;
	usleep_range(10000, 11000);
	ret = lightman_reset(ctx, true);
	if (ret)
		goto power_off;
	usleep_range(10000, 11000);
	ret = lightman_reset(ctx, false);
	if (ret)
		goto power_off;
	usleep_range(10000, 11000);

	ret = lightman_on(ctx->cmd, ctx->brightness);
	if (!ret) {
		ctx->awake = true;
		return 0;
	}

power_off:
	cleanup_ret = lightman_power_off(ctx, ARRAY_SIZE(ctx->supplies));
	if (cleanup_ret)
		dev_warn(panel->dev, "Supply rollback failed: %d\n", cleanup_ret);
	return ret;
}

static int lightman_disable(struct drm_panel *panel)
{
	struct lightman *ctx = container_of(panel, struct lightman, panel);
	struct mipi_dsi_multi_context dsi = { .dsi = ctx->cmd };

	guard(mutex)(&ctx->lock);
	ctx->awake = false;

	/* High-speed sleep commands need the video link still running. */
	mipi_dsi_dcs_set_display_off_multi(&dsi);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi);
	usleep_range(120000, 121000);
	if (dsi.accum_err)
		dev_warn(panel->dev, "Sleep commands failed: %d\n", dsi.accum_err);

	return 0;
}

static int lightman_unprepare(struct drm_panel *panel)
{
	struct lightman *ctx = container_of(panel, struct lightman, panel);
	int ret;

	guard(mutex)(&ctx->lock);
	ctx->awake = false;
	ret = lightman_power_off(ctx, ARRAY_SIZE(ctx->supplies));
	if (ret)
		dev_err(panel->dev, "Failed to release panel supplies: %d\n", ret);

	return ret;
}

static int lightman_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(panel->dev);
	const struct drm_display_mode *mode = lightman_is_bonded(dsi) ?
		&lightman_bonded_mode : &lightman_single_mode;

	return drm_connector_helper_get_modes_fixed(connector, mode);
}

static enum drm_panel_orientation lightman_get_orientation(struct drm_panel *panel)
{
	struct lightman *ctx = container_of(panel, struct lightman, panel);

	return ctx->orientation;
}

static const struct drm_panel_funcs lightman_funcs = {
	.prepare = lightman_prepare,
	.disable = lightman_disable,
	.unprepare = lightman_unprepare,
	.get_modes = lightman_get_modes,
	.get_orientation = lightman_get_orientation,
};

static int lightman_probe(struct mipi_dsi_device *dsi)
{
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 255,
		.brightness = 255,
	};
	struct device *dev = &dsi->dev;
	struct backlight_device *bl;
	struct lightman *ctx;
	int i, ret;

	ctx = devm_drm_panel_alloc(dev, struct lightman, panel, &lightman_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++)
		ctx->supplies[i].supply = lightman_supplies[i].name;

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get supplies\n");

	ctx->resets = devm_gpiod_get_array(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->resets))
		return dev_err_probe(dev, PTR_ERR(ctx->resets), "Failed to get resets\n");
	if (ctx->resets->ndescs != (lightman_is_bonded(dsi) ? 2 : 1))
		return -EINVAL;

	ctx->cmd = dsi;
	if (lightman_is_bonded(dsi)) {
		const struct mipi_dsi_device_info info = { .type = "lightman-secondary" };
		struct device_node *node;
		struct mipi_dsi_host *host;

		node = of_graph_get_remote_node(dev->of_node, 1, -1);
		if (!node)
			return -ENODEV;
		host = of_find_mipi_dsi_host_by_node(node);
		of_node_put(node);
		if (!host)
			return -EPROBE_DEFER;

		/* MSM triggers a synchronized write to both hosts from DSI1. */
		ctx->cmd = devm_mipi_dsi_device_register_full(dev, host, &info);
		if (IS_ERR(ctx->cmd))
			return PTR_ERR(ctx->cmd);
	}

	mutex_init(&ctx->lock);
	ret = devm_add_action_or_reset(dev, lightman_release_supplies, ctx);
	if (ret)
		return ret;

	ret = lightman_handoff(ctx);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to claim boot supplies\n");

	for (i = 0; i < ctx->resets->ndescs; i++) {
		ret = gpiod_direction_output(ctx->resets->desc[i], 1);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to assert reset\n");
	}

	ret = of_drm_get_panel_orientation(dev->of_node, &ctx->orientation);
	if (ret)
		return dev_err_probe(dev, ret, "Invalid panel orientation\n");

	ret = lightman_init_dsc(&ctx->dsc);
	if (ret)
		return dev_err_probe(dev, ret, "Invalid DSC configuration\n");

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_CLOCK_NON_CONTINUOUS;
	dsi->dsc = &ctx->dsc;
	dsi->dsc_slice_per_pkt = 1;
	if (ctx->cmd != dsi) {
		ctx->cmd->lanes = dsi->lanes;
		ctx->cmd->format = dsi->format;
		ctx->cmd->mode_flags = dsi->mode_flags;
		ctx->cmd->dsc = dsi->dsc;
		ctx->cmd->dsc_slice_per_pkt = 1;
		ret = devm_mipi_dsi_attach(dev, ctx->cmd);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to attach DSI1\n");
	}
	ctx->panel.prepare_prev_first = true;
	ctx->brightness = props.brightness;
	bl = devm_backlight_device_register(dev, dev_name(dev), dev, ctx,
					    &lightman_bl_ops, &props);
	if (IS_ERR(bl))
		return dev_err_probe(dev, PTR_ERR(bl), "Failed to register backlight\n");

	mipi_dsi_set_drvdata(dsi, ctx);
	drm_panel_add(&ctx->panel);
	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret)
		drm_panel_remove(&ctx->panel);

	return ret;
}

static void lightman_remove(struct mipi_dsi_device *dsi)
{
	struct lightman *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id lightman_of_match[] = {
	{ .compatible = "samsung,lightman" },
	{ }
};
MODULE_DEVICE_TABLE(of, lightman_of_match);

static struct mipi_dsi_driver lightman_driver = {
	.probe = lightman_probe,
	.remove = lightman_remove,
	.driver = {
		.name = "panel-samsung-lightman",
		.of_match_table = lightman_of_match,
	},
};
module_mipi_dsi_driver(lightman_driver);

MODULE_DESCRIPTION("Samsung Lightman OLED panel");
MODULE_LICENSE("GPL");
