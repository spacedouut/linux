// SPDX-License-Identifier: GPL-2.0-only
/* Samsung and AUO Lightman dual OLED panels in the Oculus Quest. */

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
#include "panel-samsung-lightman-timing.h"
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

#include <video/mipi_display.h>

static const char * const lightman_supplies[] = {
	"vdd", "avdd", "vddio", "vci",
};

struct lightman {
	struct drm_panel panel;
	struct backlight_device *bl;
	struct mipi_dsi_device *dsi[2];
	struct drm_dsc_config dsc;
	struct gpio_descs *reset;
	struct mutex lock; /* Serializes power transitions and backlight commands. */
	bool auo;
	bool awake;
	int brightness; /* Paired write result or negative transfer error. */
	struct regulator *supply[ARRAY_SIZE(lightman_supplies)];
};

/* The bonded host halves all horizontal timings before applying DSC. */
static const struct drm_display_mode lightman_mode = {
	.clock = 437311, /* 3740 x 1624 x 72 Hz, rounded to kHz */
	.hdisplay = 2880,
	.hsync_start = 2880 + 500,
	.hsync_end = 2880 + 500 + 140,
	.htotal = 2880 + 500 + 140 + 220,
	.vdisplay = 1600,
	.vsync_start = 1600 + 10,
	.vsync_end = 1600 + 10 + 8,
	.vtotal = 1600 + 10 + 8 + 6,
	.width_mm = 118,
	.height_mm = 66,
	.type = DRM_MODE_TYPE_DRIVER,
};

/*
 * AUO DSC+SPR config0. Per link, 480 compressed pixels plus 32 blank.
 * MDSS adds floor(512 * 12 / 60) = 102 HFP clocks at 60 Hz. Scale the
 * DRM clock for the host's compressed/uncompressed htotal conversion.
 */
static const struct drm_display_mode auo_modes[] = {
	{
		.clock = 345932,
		.hdisplay = 2880, .hsync_start = 2912, .hsync_end = 2928, .htotal = 2944,
		.vdisplay = 1600, .vsync_start = 1616, .vsync_end = 1624, .vtotal = 1632,
		.width_mm = 118, .height_mm = 66,
		.type = DRM_MODE_TYPE_DRIVER,
	}, {
		.clock = 308453,
		.hdisplay = 2880, .hsync_start = 3116, .hsync_end = 3132, .htotal = 3148,
		.vdisplay = 1600, .vsync_start = 1616, .vsync_end = 1624, .vtotal = 1632,
		.width_mm = 118, .height_mm = 66,
		.type = DRM_MODE_TYPE_DRIVER,
	},
};

static int lightman_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct lightman *lm = container_of(panel, struct lightman, panel);
	struct drm_display_mode *mode;

	if (!lm->auo) {
		static const unsigned int rates[] = { 60, 80, 90, 104 };
		struct drm_display_mode timing;
		int i, count;

		count = drm_connector_helper_get_modes_fixed(connector, &lightman_mode);
		if (!count)
			return 0;
		for (i = 0; i < ARRAY_SIZE(rates); i++) {
			if (rates[i] == 104) {
				/* Nicolas panel-104hz.patch, HFP 128 per link. */
				timing = lightman_mode;
				timing.hsync_start = timing.hdisplay + 2 * 128;
				timing.hsync_end = timing.hsync_start + 140;
				timing.htotal = timing.hsync_end + 220;
			} else if (lightman_fixed_clock_mode(&lightman_mode, 2, 1440,
							     8, rates[i], &timing)) {
				continue;
			}
			/* The DSI host scales clock by compressed / DRM total. */
			timing.clock = DIV_ROUND_CLOSEST(timing.htotal * timing.vtotal *
							 rates[i], 1000);
			mode = drm_mode_duplicate(connector->dev, &timing);
			if (!mode)
				break;
			drm_mode_set_name(mode);
			drm_mode_probed_add(connector, mode);
			count++;
		}
		return count;
	}
	if (!drm_connector_helper_get_modes_fixed(connector, &auo_modes[0]))
		return 0;
	mode = drm_mode_duplicate(connector->dev, &auo_modes[1]);
	if (!mode)
		return 1;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 2;
}

/* The vendor E4 command takes only PPS bytes 0..87, with per-eye width. */
static const u8 lightman_pps[] = {
	0xe4,
	0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x06, 0x40,
	0x05, 0xa0, 0x00, 0x10, 0x05, 0xa0, 0x05, 0xa0,
	0x02, 0x00, 0x03, 0xd0, 0x00, 0x20, 0x02, 0x33,
	0x00, 0x14, 0x00, 0x0c, 0x06, 0x67, 0x02, 0x63,
	0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
	0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38,
	0x46, 0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7b,
	0x7d, 0x7e, 0x01, 0x02, 0x01, 0x00, 0x09, 0x40,
	0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa, 0x19, 0xf8,
	0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
	0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4,
};

static int lightman_write_level(struct lightman *lm, u8 level)
{
	u8 cmd[] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, level };
	int i, ret, err = 0;

	/* A failed first transfer must not suppress zero on the other link. */
	for (i = 0; i < ARRAY_SIZE(lm->dsi); i++) {
		struct mipi_dsi_device *dsi = lm->dsi[i];

		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
		ret = mipi_dsi_dcs_write_buffer_chatty(dsi, cmd, sizeof(cmd));
		dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		if (ret && !err)
			err = ret;
		if (ret && level)
			break;
	}
	usleep_range(1000, 2000);
	/* A partial write invalidates the previous level for rate restoration. */
	lm->brightness = err ? err : level;
	return err;
}

static int lightman_update_status(struct backlight_device *bl)
{
	struct lightman *lm = bl_get_data(bl);
	int level = backlight_get_brightness(bl);
	int ret;

	guard(mutex)(&lm->lock);
	/* The core caches the request even if update_status fails. */
	if (!lm->awake || backlight_is_blank(bl)) {
		bl->props.brightness = 0;
		if (!lm->awake)
			return level ? -EBUSY : 0;
	}

	ret = lightman_write_level(lm, level);
	if (ret && level) {
		bl->props.brightness = 0;
		/* One eye may have accepted the command. Preserve the error. */
		lightman_write_level(lm, 0);
	}
	return ret;
}

static int lightman_get_brightness(struct backlight_device *bl)
{
	struct lightman *lm = bl_get_data(bl);

	guard(mutex)(&lm->lock);
	return lm->brightness;
}

/* A generic fbdev unblank must not replay a previous brightness request. */
static bool lightman_controls_device(struct backlight_device *bl, struct device *dev)
{
	return false;
}

static const struct backlight_ops lightman_bl_ops = {
	.update_status = lightman_update_status,
	.get_brightness = lightman_get_brightness,
	.controls_device = lightman_controls_device,
};

static void lightman_sleep(struct lightman *lm)
{
	struct mipi_dsi_multi_context ctx[ARRAY_SIZE(lm->dsi)] = {};
	unsigned int i;

	/* A failed command on one panel must not suppress its peer. */
	for (i = 0; i < ARRAY_SIZE(lm->dsi); i++) {
		ctx[i].dsi = lm->dsi[i];
		mipi_dsi_dcs_set_display_off_multi(&ctx[i]);
	}
	if (lm->auo)
		msleep(50);

	/* Try sleep-in even if display-off failed. */
	for (i = 0; i < ARRAY_SIZE(lm->dsi); i++) {
		ctx[i].accum_err = 0;
		mipi_dsi_dcs_enter_sleep_mode_multi(&ctx[i]);
	}
	msleep(120);
	lm->awake = false;
	lm->brightness = 0;
}

/* AUO Lightman DSC+SPR operating sequence, including the repeated TE write. */
static int auo_init(struct lightman *lm, struct drm_dsc_picture_parameter_set *pps)
{
	struct mipi_dsi_multi_context ctx = {};
	struct mipi_dsi_device **dsi = lm->dsi;
	int i;

	for (i = 0; i < 2; i++)
		dsi[i]->mode_flags |= MIPI_DSI_MODE_LPM;

#define auo_dcs(seq...) mipi_dsi_dual_dcs_write_seq_multi(&ctx, dsi[0], dsi[1], seq)
	auo_dcs(0xfe, 0x09);
	auo_dcs(0x12, 0x18);
	auo_dcs(0x13, 0x86);
	auo_dcs(0x14, 0x61);
	auo_dcs(0x15, 0x18);
	auo_dcs(0x16, 0x86);
	auo_dcs(0x17, 0x61);
	auo_dcs(0x18, 0x18);
	auo_dcs(0x19, 0x86);
	auo_dcs(0x1a, 0x61);
	auo_dcs(0x1b, 0x18);
	auo_dcs(0x1c, 0x86);
	auo_dcs(0x1d, 0x61);
	auo_dcs(0x1e, 0x18);
	auo_dcs(0x1f, 0x86);
	auo_dcs(0x20, 0x61);
	auo_dcs(0x21, 0x18);
	auo_dcs(0x22, 0x86);
	auo_dcs(0x23, 0x61);
	auo_dcs(0xa2, 0xb4);
	auo_dcs(0xfe, 0x04);
	auo_dcs(0x0d, 0x40);
	auo_dcs(0x0e, 0x40);
	auo_dcs(0x0f, 0x90);
	auo_dcs(0x10, 0x01);
	auo_dcs(0xb7, 0x24);
	auo_dcs(0xb8, 0x6d);
	auo_dcs(0xb9, 0x0b);
	auo_dcs(0xba, 0x24);
	auo_dcs(0xbb, 0xb9);
	auo_dcs(0xbc, 0x6d);
	auo_dcs(0xbd, 0xb6);
	auo_dcs(0xbe, 0x0d);
	auo_dcs(0xbf, 0x00);
	auo_dcs(0xc0, 0x49);
	auo_dcs(0xc1, 0x42);
	auo_dcs(0xc2, 0x92);
	auo_dcs(0xc3, 0xdb);
	auo_dcs(0xc4, 0x96);
	auo_dcs(0x4e, 0x00);
	auo_dcs(0x4f, 0x20);
	auo_dcs(0x50, 0x49);
	auo_dcs(0x51, 0x92);
	auo_dcs(0x52, 0x64);
	auo_dcs(0x53, 0xdb);
	auo_dcs(0xfe, 0x0a);
	auo_dcs(0x25, 0x00);
	auo_dcs(0xfe, 0x0d);
	auo_dcs(0xaf, 0x00);
	auo_dcs(0xfe, 0x04);
	auo_dcs(0x1d, 0x30);
	auo_dcs(0x1e, 0x03);
	auo_dcs(0xfe, 0x0d);
	auo_dcs(0x7d, 0x84);
	auo_dcs(0xfe, 0x04);
	auo_dcs(0x66, 0x01);
	auo_dcs(0xfe, 0x00);
	auo_dcs(0xc2, 0x03);
	auo_dcs(0x35, 0x00);
	auo_dcs(0x44, 0x00, 0x00);
	auo_dcs(0x35, 0x00);
	mipi_dsi_dual(mipi_dsi_compression_mode_multi, &ctx, dsi[0], dsi[1], true);
	mipi_dsi_msleep(&ctx, 10);
	auo_dcs(0x11);
	mipi_dsi_msleep(&ctx, 60);
	/* Keep both eyes dark before display-on. */
	auo_dcs(MIPI_DCS_SET_DISPLAY_BRIGHTNESS, 0x00);
	auo_dcs(0x29);
	mipi_dsi_msleep(&ctx, 60);
#undef auo_dcs

	for (i = 0; i < 2; i++)
		dsi[i]->mode_flags &= ~MIPI_DSI_MODE_LPM;

	pps->pic_width = cpu_to_be16(auo_modes[0].hdisplay);
	mipi_dsi_dual(mipi_dsi_picture_parameter_set_multi, &ctx, dsi[0], dsi[1], pps);
	mipi_dsi_msleep(&ctx, 10);
	return ctx.accum_err;
}

static int lightman_init(struct lightman *lm, struct drm_dsc_picture_parameter_set *pps)
{
	struct mipi_dsi_multi_context ctx = {};
	struct mipi_dsi_device **dsi = lm->dsi;
	int i;

	for (i = 0; i < 2; i++)
		dsi[i]->mode_flags |= MIPI_DSI_MODE_LPM;

#define lightman_dcs(seq...) mipi_dsi_dual_dcs_write_seq_multi(&ctx, dsi[0], dsi[1], seq)
	lightman_dcs(MIPI_DCS_NOP);
	/* Repeat timing control after sleep-out. */
	lightman_dcs(0xfc, 0x5a, 0x5a);
	lightman_dcs(0xb0, 0x2f);
	lightman_dcs(0xfe, 0x21);
	lightman_dcs(0xfc, 0xa5, 0xa5);
	lightman_dcs(MIPI_DCS_EXIT_SLEEP_MODE);
	mipi_dsi_usleep_range(&ctx, 5000, 6000);
	lightman_dcs(0xfc, 0x5a, 0x5a);
	lightman_dcs(0xb0, 0x2f);
	lightman_dcs(0xfe, 0x21);
	lightman_dcs(0xfc, 0xa5, 0xa5);

	/* DSC interface and decoder setup. */
	lightman_dcs(0xf0, 0x5a, 0x5a);
	lightman_dcs(0xf9, 0x00);
	lightman_dcs(0xc4, 0x07);
	lightman_dcs(0xf2, 0x41, 0x5a);
	lightman_dcs(0xc2, 0x00, 0x00, 0xd8, 0xd8, 0x00, 0x80, 0x2b, 0x05,
		     0x08, 0x0e, 0x07, 0x0b, 0x05, 0x0d, 0x0a, 0x15, 0x13, 0x20, 0x1e);
	lightman_dcs(0xf0, 0xa5, 0xa5);
	lightman_dcs(0xf0, 0x5a, 0x5a);
	mipi_dsi_dual_dcs_write_buffer_multi(&ctx, dsi[0], dsi[1],
					     lightman_pps, sizeof(lightman_pps));
	lightman_dcs(0xf0, 0xa5, 0xa5);
	mipi_dsi_dual(mipi_dsi_compression_mode_multi, &ctx, dsi[0], dsi[1], true);
	mipi_dsi_msleep(&ctx, 120);

	/* Horizontal flip, then porch adjustment. */
	lightman_dcs(0xf0, 0x5a, 0x5a);
	lightman_dcs(0xcb, 0x10);
	lightman_dcs(0xf7, 0x03);
	lightman_dcs(0xf0, 0xa5, 0xa5);
	lightman_dcs(0xf0, 0x5a, 0x5a);
	lightman_dcs(0xb0, 0x06);
	lightman_dcs(0xf2, 0x10, 0x08);
	lightman_dcs(0xb0, 0x0e);
	lightman_dcs(0xcb, 0x08);
	lightman_dcs(0xb0, 0x17);
	lightman_dcs(0xcb, 0x14);
	lightman_dcs(0xf7, 0x03);
	lightman_dcs(0xf0, 0xa5, 0xa5);

	/* Start dark on every prepare, including after a bright session. */
	lightman_dcs(MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20);
	lightman_dcs(MIPI_DCS_SET_DISPLAY_BRIGHTNESS, 0x00);
	lightman_dcs(MIPI_DCS_SET_TEAR_SCANLINE, 0x00, 0x00);
	lightman_dcs(MIPI_DCS_SET_TEAR_ON, 0x00);
	lightman_dcs(MIPI_DCS_SET_COLUMN_ADDRESS, 0x00, 0x00, 0x05, 0x9f);
	lightman_dcs(MIPI_DCS_SET_DISPLAY_ON);
	mipi_dsi_usleep_range(&ctx, 5000, 6000);
#undef lightman_dcs

	for (i = 0; i < 2; i++)
		dsi[i]->mode_flags &= ~MIPI_DSI_MODE_LPM;

	/* MDSS sends a second, standard HS PPS for the full split picture. */
	pps->pic_width = cpu_to_be16(lightman_mode.hdisplay);
	mipi_dsi_dual(mipi_dsi_picture_parameter_set_multi, &ctx, dsi[0], dsi[1], pps);
	mipi_dsi_usleep_range(&ctx, 10000, 11000);

	return ctx.accum_err;
}

static void lightman_disable_supplies(struct lightman *lm, int count)
{
	while (count--)
		if (regulator_disable(lm->supply[count]))
			dev_err(lm->panel.dev, "Failed to disable %s\n", lightman_supplies[count]);
}

static int lightman_enable_supplies(struct lightman *lm)
{
	static const unsigned int delay_us[] = { 10000, 5000, 5000, 10000 };
	int i, ret;

	/* AVDD enable arms the shared panel-request handshake. */
	for (i = 0; i < ARRAY_SIZE(lm->supply); i++) {
		ret = regulator_enable(lm->supply[i]);
		if (ret) {
			lightman_disable_supplies(lm, i);
			return ret;
		}
		usleep_range(delay_us[i], delay_us[i] + 1000);
	}

	return 0;
}

static void lightman_power_off(struct lightman *lm)
{
	unsigned long asserted = GENMASK(1, 0);

	if (gpiod_multi_set_value_cansleep(lm->reset, &asserted))
		dev_err(lm->panel.dev, "Failed to assert resets\n");
	usleep_range(10000, 15000);
	lightman_disable_supplies(lm, ARRAY_SIZE(lm->supply));
}

/* Take over the boot-on rails before disturbing either inherited reset. */
static int lightman_takeover(struct lightman *lm)
{
	int i, ret, err = 0;

	ret = lightman_enable_supplies(lm);
	if (ret)
		return ret;

	for (i = 0; i < lm->reset->ndescs; i++) {
		ret = gpiod_direction_output(lm->reset->desc[i], 1);
		if (ret && !err)
			err = ret;
	}
	usleep_range(10000, 15000);
	lightman_disable_supplies(lm, ARRAY_SIZE(lm->supply));

	return err;
}

static int lightman_prepare(struct drm_panel *panel)
{
	struct lightman *lm = container_of(panel, struct lightman, panel);
	struct drm_dsc_picture_parameter_set pps;
	unsigned long reset;
	int i, ret;

	guard(mutex)(&lm->lock);

	/* The MSM host has populated the link parameters before panel prepare. */
	drm_dsc_pps_payload_pack(&pps, &lm->dsc);
	if (lm->auo) {
		if (lm->dsc.pic_width != 1440 || lm->dsc.pic_height != 1600 ||
		    lm->dsc.slice_width != 1440 || lm->dsc.slice_height != 400)
			return -EINVAL;
	} else if (memcmp(&pps, lightman_pps + 1, sizeof(lightman_pps) - 1)) {
		dev_err(panel->dev, "Unexpected DSC link parameters\n");
		return -EINVAL;
	}

	ret = lightman_enable_supplies(lm);
	if (ret)
		return ret;

	/* Physical high, low, high on both active-low reset lines. */
	for (i = 0; i < 3; i++) {
		reset = i == 1 ? GENMASK(1, 0) : 0;
		ret = gpiod_multi_set_value_cansleep(lm->reset, &reset);
		if (ret)
			goto power_off;
		if (lm->auo && i == 2)
			msleep(50);
		else
			usleep_range(10000, 11000);
	}

	ret = lm->auo ? auo_init(lm, &pps) : lightman_init(lm, &pps);
	if (!ret) {
		lm->awake = true;
		return 0;
	}

	lightman_sleep(lm);
power_off:
	lightman_power_off(lm);
	return ret;
}

static int lightman_disable(struct drm_panel *panel)
{
	struct lightman *lm = container_of(panel, struct lightman, panel);

	/* Send HS display-off and sleep-in while video timing still runs. */
	guard(mutex)(&lm->bl->ops_lock);
	guard(mutex)(&lm->lock);
	lm->bl->props.brightness = 0;
	if (lm->awake)
		lightman_sleep(lm);

	return 0;
}

static int lightman_unprepare(struct drm_panel *panel)
{
	struct lightman *lm = container_of(panel, struct lightman, panel);

	guard(mutex)(&lm->bl->ops_lock);
	guard(mutex)(&lm->lock);
	lm->bl->props.brightness = 0;
	if (lm->awake)
		lightman_sleep(lm);
	lightman_power_off(lm);
	return 0;
}

static const struct drm_panel_funcs lightman_funcs = {
	.prepare = lightman_prepare,
	.disable = lightman_disable,
	.unprepare = lightman_unprepare,
	.get_modes = lightman_get_modes,
};

static int lightman_probe(struct mipi_dsi_device *dsi)
{
	const struct mipi_dsi_device_info info = { .type = "dsi-secondary" };
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 255,
		.brightness = 0,
	};
	struct device *dev = &dsi->dev;
	struct backlight_device *bl;
	struct mipi_dsi_host *host;
	struct device_node *node;
	struct lightman *lm;
	int i, ret;

	lm = devm_drm_panel_alloc(dev, struct lightman, panel, &lightman_funcs,
				  DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(lm))
		return PTR_ERR(lm);

	lm->auo = of_device_is_compatible(dev->of_node, "auo,lightman-spr");
	ret = devm_mutex_init(dev, &lm->lock);
	if (ret)
		return ret;

	/* Require real providers. Never fall back to dummy supplies. */
	for (i = 0; i < ARRAY_SIZE(lm->supply); i++) {
		lm->supply[i] = devm_regulator_get_optional(dev, lightman_supplies[i]);
		if (IS_ERR(lm->supply[i]))
			return dev_err_probe(dev, PTR_ERR(lm->supply[i]),
					     "Missing %s supply\n", lightman_supplies[i]);
	}

	/* PM8998 L14 has one 32 mA vote per link in the original driver. */
	ret = regulator_set_load(lm->supply[0], 2 * 32000);
	if (ret)
		return ret;

	lm->reset = devm_gpiod_get_array(dev, "panel-reset", GPIOD_ASIS);
	if (IS_ERR(lm->reset))
		return dev_err_probe(dev, PTR_ERR(lm->reset), "Failed to get resets\n");
	if (lm->reset->ndescs != 2)
		return dev_err_probe(dev, -EINVAL, "Expected two reset GPIOs\n");

	for (i = 0; i < lm->reset->ndescs; i++)
		if (!gpiod_is_active_low(lm->reset->desc[i]))
			return dev_err_probe(dev, -EINVAL, "Expected active-low resets\n");

	/* Quiesce inherited scanout even if DSI1 has yet to register. */
	ret = lightman_takeover(lm);
	if (ret)
		return dev_err_probe(dev, ret, "Panel takeover failed\n");

	node = of_graph_get_remote_node(dev->of_node, 1, -1);
	if (!node)
		return dev_err_probe(dev, -ENODEV, "Missing second DSI link\n");
	host = of_find_mipi_dsi_host_by_node(node);
	of_node_put(node);
	if (!host)
		return dev_err_probe(dev, -EPROBE_DEFER, "Waiting for second DSI host\n");

	bl = devm_backlight_device_register(dev, dev_name(dev), dev, lm, &lightman_bl_ops, &props);
	if (IS_ERR(bl))
		return dev_err_probe(dev, PTR_ERR(bl), "Failed to register backlight\n");

	lm->bl = bl;
	lm->dsi[0] = dsi;
	lm->dsi[1] = devm_mipi_dsi_device_register_full(dev, host, &info);
	if (IS_ERR(lm->dsi[1]))
		return dev_err_probe(dev, PTR_ERR(lm->dsi[1]), "Failed to register DSI1\n");

	lm->dsc = (struct drm_dsc_config) {
		.dsc_version_major = 1,
		.dsc_version_minor = 1,
		.slice_width = 1440,
		.slice_height = lm->auo ? 400 : 16,
		.slice_count = 1,
		.bits_per_component = 8,
		.bits_per_pixel = 8 << 4,
		.block_pred_enable = true,
	};

	lm->panel.prepare_prev_first = true;
	ret = devm_drm_panel_add(dev, &lm->panel);
	if (ret)
		return ret;

	for (i = 0; i < 2; i++) {
		dsi = lm->dsi[i];
		dsi->lanes = 4;
		dsi->format = MIPI_DSI_FMT_RGB888;
		dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_NO_EOT_PACKET |
				  MIPI_DSI_CLOCK_NON_CONTINUOUS;
		dsi->dsc = &lm->dsc;
		dsi->dsc_slice_per_pkt = 1;
		ret = devm_mipi_dsi_attach(dev, dsi);
		if (ret)
			return dev_err_probe(dev, ret, "Failed to attach DSI%d\n", i);
	}

	return 0;
}

static const struct of_device_id lightman_of_match[] = {
	{ .compatible = "auo,lightman-spr" },
	{ .compatible = "samsung,lightman" },
	{ }
};
MODULE_DEVICE_TABLE(of, lightman_of_match);

static struct mipi_dsi_driver lightman_driver = {
	.probe = lightman_probe,
	.driver = {
		.name = "panel-samsung-lightman",
		.of_match_table = lightman_of_match,
	},
};
module_mipi_dsi_driver(lightman_driver);

MODULE_DESCRIPTION("Samsung and AUO Lightman dual OLED panel driver");
MODULE_LICENSE("GPL");
