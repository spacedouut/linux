// SPDX-License-Identifier: GPL-2.0-only
/*
 * One Samsung Lightman OLED per DSI host on the original Oculus Quest.
 * Timing and commands from Oculus' dsi-panel-sdc-lightman-video.dtsi.
 */
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>
#include <video/mipi_display.h>

static const struct drm_display_mode lightman_mode = {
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

/* Enable in order. Both displays share all four supplies. */
static const char * const lightman_supplies[] = { "vdd", "avdd", "vddio", "vci" };

struct lightman {
	struct drm_panel panel;
	enum drm_panel_orientation orientation;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[ARRAY_SIZE(lightman_supplies)];
	struct drm_dsc_config dsc;
	/* Serialize brightness transfers with startup and sleep. */
	struct mutex lock;
	u8 brightness;
	bool awake;
};

static int lightman_init_dsc(struct drm_dsc_config *dsc)
{
	int ret;

	dsc->dsc_version_major = 1;
	dsc->dsc_version_minor = 1;
	dsc->bits_per_component = 8;
	dsc->bits_per_pixel = 8 << 4;
	dsc->pic_width = lightman_mode.hdisplay;
	dsc->pic_height = lightman_mode.vdisplay;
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
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->panel.dev);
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
	mipi_dsi_dcs_set_column_address_multi(&ctx, 0, lightman_mode.hdisplay - 1);
	mipi_dsi_dcs_set_display_on_multi(&ctx);
	mipi_dsi_usleep_range(&ctx, 5000, 6000);
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	return ctx.accum_err;
}

static void lightman_power_off(struct lightman *ctx, int count)
{
	gpiod_set_value_cansleep(ctx->reset, 1);
	while (count--)
		regulator_disable(ctx->supplies[count].consumer);
}

static int lightman_prepare(struct drm_panel *panel)
{
	struct lightman *ctx = container_of(panel, struct lightman, panel);
	static const unsigned int delays_ms[] = { 10, 5, 5, 10 };
	int i, ret;

	guard(mutex)(&ctx->lock);
	for (i = 0; i < ARRAY_SIZE(ctx->supplies); i++) {
		ret = regulator_enable(ctx->supplies[i].consumer);
		if (ret)
			goto power_off;
		fsleep(delays_ms[i] * USEC_PER_MSEC);
	}

	/* Active low reset, physical sequence high, low, high. */
	gpiod_set_value_cansleep(ctx->reset, 0);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset, 0);
	usleep_range(10000, 11000);

	ret = lightman_on(to_mipi_dsi_device(panel->dev), ctx->brightness);
	if (!ret) {
		ctx->awake = true;
		return 0;
	}

power_off:
	lightman_power_off(ctx, i);
	return ret;
}

static int lightman_disable(struct drm_panel *panel)
{
	struct lightman *ctx = container_of(panel, struct lightman, panel);
	struct mipi_dsi_multi_context dsi = { .dsi = to_mipi_dsi_device(panel->dev) };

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

	guard(mutex)(&ctx->lock);
	ctx->awake = false;
	lightman_power_off(ctx, ARRAY_SIZE(ctx->supplies));
	return 0;
}

static int lightman_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &lightman_mode);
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
		ctx->supplies[i].supply = lightman_supplies[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get supplies\n");

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "Failed to get reset\n");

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
	ctx->panel.prepare_prev_first = true;
	mutex_init(&ctx->lock);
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
