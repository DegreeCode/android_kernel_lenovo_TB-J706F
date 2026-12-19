// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generated with linux-mdss-dsi-panel-driver-generator from vendor device tree.
 * Copyright (c) 2024 David Wronek <david@mainlining.org>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct rm69380_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *reset_gpio;
	bool j706f;
	struct mutex bl_lock;
	bool bl_ready;
	u8 applied_brightness;
};

static inline
struct rm69380_panel *to_rm69380_panel(struct drm_panel *panel)
{
	return container_of(panel, struct rm69380_panel, panel);
}

static void rm69380_reset(struct rm69380_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(15000, 16000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	if (ctx->j706f)
		usleep_range(10000, 11000);
	else
		msleep(30);
}

/*
 * EDO command-mode initialization from Lenovo's GPL-2.0 TB-J706F
 * dsi-panel-rm69380-amoled-2k-cmd.dtsi, timing@0. These are long
 * DCS writes, even though each payload fits in a short packet.
 * Both controllers are synchronized. DSI1 triggers the transfer.
 */
static const u8 rm69380_j706f_init[][2] = {
	{ 0xfe, 0x62 }, { 0x00, 0xd4 }, { 0xfe, 0x60 }, { 0x9e, 0x9a },
	{ 0x38, 0xd4 }, { 0xfe, 0x40 }, { 0xb6, 0x02 }, { 0xfe, 0x96 },
	{ 0x00, 0x00 }, { 0x02, 0x4b }, { 0xfe, 0xd0 }, { 0x48, 0x00 },
	{ 0x76, 0x80 }, { 0xfe, 0xd4 }, { 0x00, 0x80 }, { 0xfe, 0x96 },
	{ 0x03, 0x81 }, { 0x05, 0xd0 }, { 0xfe, 0x96 }, { 0x19, 0x26 },
	{ 0xfe, 0xa0 }, { 0x4d, 0xc4 }, { 0x04, 0x80 }, { 0xfe, 0x90 },
	{ 0x52, 0x20 }, { 0x53, 0x60 }, { 0x54, 0x00 }, { 0x56, 0x00 },
	{ 0x58, 0x60 }, { 0x59, 0x20 }, { 0x5b, 0x00 }, { 0x5c, 0x60 },
	{ 0x5d, 0x20 }, { 0x5f, 0x20 }, { 0x60, 0x60 }, { 0x61, 0x00 },
	{ 0x63, 0x00 }, { 0x64, 0x60 }, { 0x65, 0x20 }, { 0x67, 0x00 },
	{ 0x68, 0x60 }, { 0x69, 0x20 }, { 0x6b, 0x00 }, { 0x6c, 0x60 },
	{ 0x6d, 0x20 }, { 0x6f, 0x20 }, { 0x70, 0x60 }, { 0x71, 0x00 },
	{ 0x73, 0x00 }, { 0x74, 0x60 }, { 0x75, 0x20 }, { 0x77, 0x00 },
	{ 0x78, 0x60 }, { 0x79, 0x20 }, { 0x7b, 0x20 }, { 0x7c, 0x60 },
	{ 0x7d, 0x00 }, { 0x7f, 0x00 }, { 0x80, 0x60 }, { 0x81, 0x20 },
	{ 0x92, 0x20 }, { 0x93, 0x60 }, { 0x94, 0x00 }, { 0x96, 0x20 },
	{ 0x97, 0x60 }, { 0x98, 0x00 }, { 0x9a, 0x00 }, { 0x9b, 0x60 },
	{ 0x9c, 0x20 }, { 0x9e, 0x00 }, { 0x9f, 0x60 }, { 0xa0, 0x20 },
	{ 0xa3, 0x00 }, { 0xa4, 0x60 }, { 0xa5, 0x20 }, { 0xa7, 0x00 },
	{ 0xa9, 0x60 }, { 0xaa, 0x20 }, { 0xac, 0x20 }, { 0xad, 0x60 },
	{ 0xae, 0x00 }, { 0xb0, 0x20 }, { 0xb1, 0x60 }, { 0xb2, 0x00 },
	{ 0xb4, 0x00 }, { 0xb5, 0x60 }, { 0xb6, 0x20 }, { 0xb8, 0x00 },
	{ 0xb9, 0x60 }, { 0xba, 0x20 }, { 0xbc, 0x00 }, { 0xbd, 0x60 },
	{ 0xbe, 0x20 }, { 0xc0, 0x00 }, { 0xc1, 0x60 }, { 0xc2, 0x20 },
	{ 0xc4, 0x20 }, { 0xc5, 0x60 }, { 0xc6, 0x00 }, { 0xc8, 0x20 },
	{ 0xc9, 0x60 }, { 0xca, 0x00 }, { 0xcc, 0x00 }, { 0xcd, 0x60 },
	{ 0xce, 0x20 }, { 0xd0, 0x00 }, { 0xd1, 0x60 }, { 0xd2, 0x20 },
	{ 0xd4, 0x00 }, { 0xd5, 0x60 }, { 0xd6, 0x20 }, { 0xd8, 0x00 },
	{ 0xd9, 0x60 }, { 0xda, 0x20 }, { 0xdc, 0x20 }, { 0xdd, 0x60 },
	{ 0xde, 0x00 }, { 0xe0, 0x20 }, { 0xe1, 0x60 }, { 0xe2, 0x00 },
	{ 0xe4, 0x00 }, { 0xe5, 0x60 }, { 0xe6, 0x20 }, { 0xe8, 0x00 },
	{ 0xe9, 0x60 }, { 0xea, 0x20 }, { 0xec, 0x00 }, { 0xed, 0x60 },
	{ 0xee, 0x20 }, { 0xf0, 0x00 }, { 0xf2, 0x60 }, { 0xf3, 0x20 },
	{ 0x83, 0x02 }, { 0x84, 0x0c }, { 0x85, 0x02 }, { 0x86, 0x02 },
	{ 0x87, 0x0c }, { 0x88, 0x02 }, { 0x89, 0x02 }, { 0x8a, 0x0c },
	{ 0x8b, 0x02 }, { 0x8c, 0x0c }, { 0x8d, 0x0c }, { 0x8e, 0x0c },
	{ 0x8f, 0x0c }, { 0x90, 0x0c }, { 0x91, 0x0c }, { 0xfe, 0x00 },
	{ 0x53, 0x28 }, { 0xc2, 0x08 }, { 0x35, 0x00 },
};

static int rm69380_j706f_write(struct mipi_dsi_device *dsi, const u8 *buf,
			      size_t len, u16 flags)
{
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_DCS_LONG_WRITE,
		.flags = flags,
		.tx_buf = buf,
		.tx_len = len,
	};
	ssize_t ret;

	if (!dsi->host->ops || !dsi->host->ops->transfer)
		return -EOPNOTSUPP;

	ret = dsi->host->ops->transfer(dsi->host, &msg);
	if (ret < 0)
		return ret;

	/* The MSM host reports the padded DMA packet length. */
	return (size_t)ret < len ? -EIO : 0;
}

static int rm69380_j706f_on(struct mipi_dsi_device *dsi)
{
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(rm69380_j706f_init); i++) {
		ret = rm69380_j706f_write(dsi, rm69380_j706f_init[i],
					  sizeof(rm69380_j706f_init[i]),
					  MIPI_DSI_MSG_USE_LPM);
		if (ret)
			return ret;
	}

	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 20);
	mipi_dsi_dcs_set_display_on_multi(&ctx);
	mipi_dsi_msleep(&ctx, 36);
	return ctx.accum_err;
}

static int rm69380_on(struct rm69380_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	if (ctx->dsi[1])
		ctx->dsi[1]->mode_flags |= MIPI_DSI_MODE_LPM;

	if (ctx->j706f)
		return rm69380_j706f_on(ctx->dsi[1]);

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfe, 0xd4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfe, 0xd0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x48, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfe, 0x26);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x75, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x1a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfe, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x28);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xc2, 0x08);

	mipi_dsi_dcs_set_tear_on_multi(&dsi_ctx, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);

	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 36);

	return dsi_ctx.accum_err;
}

static void rm69380_off(struct rm69380_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (ctx->dsi[1])
		ctx->dsi[1]->mode_flags &= ~MIPI_DSI_MODE_LPM;

	if (ctx->j706f)
		dsi_ctx.dsi = ctx->dsi[1];
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 35);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
}

static int rm69380_power_on(struct rm69380_panel *ctx)
{
	int ret;

	if (!ctx->j706f)
		return regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	ret = regulator_enable(ctx->supplies[0].consumer);
	if (ret)
		return ret;

	usleep_range(2000, 3000);
	ret = regulator_enable(ctx->supplies[1].consumer);
	if (ret)
		regulator_disable(ctx->supplies[0].consumer);
	return ret;
}

static void rm69380_power_off(struct rm69380_panel *ctx)
{
	if (!ctx->j706f) {
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return;
	}

	usleep_range(2000, 3000);
	regulator_disable(ctx->supplies[1].consumer);
	usleep_range(3000, 4000);
	regulator_disable(ctx->supplies[0].consumer);
}

static void rm69380_set_bl_ready(struct rm69380_panel *ctx, bool ready)
{
	if (!ctx->j706f)
		return;

	guard(mutex)(&ctx->bl_lock);
	ctx->bl_ready = ready;
	ctx->applied_brightness = 0;
}

static int rm69380_prepare(struct drm_panel *panel)
{
	struct rm69380_panel *ctx = to_rm69380_panel(panel);
	int ret;

	ret = rm69380_power_on(ctx);
	if (ret < 0)
		return ret;

	rm69380_reset(ctx);

	ret = rm69380_on(ctx);
	if (ret < 0) {
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		rm69380_power_off(ctx);
	} else {
		rm69380_set_bl_ready(ctx, true);
	}

	return ret;
}

static int rm69380_unprepare(struct drm_panel *panel)
{
	struct rm69380_panel *ctx = to_rm69380_panel(panel);

	rm69380_set_bl_ready(ctx, false);
	rm69380_off(ctx);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	rm69380_power_off(ctx);

	return 0;
}

static const struct drm_display_mode rm69380_mode = {
	.clock = (2560 + 32 + 12 + 38) * (1600 + 20 + 4 + 8) * 90 / 1000,
	.hdisplay = 2560,
	.hsync_start = 2560 + 32,
	.hsync_end = 2560 + 32 + 12,
	.htotal = 2560 + 32 + 12 + 38,
	.vdisplay = 1600,
	.vsync_start = 1600 + 20,
	.vsync_end = 1600 + 20 + 4,
	.vtotal = 1600 + 20 + 4 + 8,
	.width_mm = 248,
	.height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER,
};

/* DRM uses the combined mode. The bonded host halves horizontal timings. */
static const struct drm_display_mode rm69380_j706f_mode = {
	.clock = 2 * (1280 + 32 + 12 + 38) * (1600 + 20 + 4 + 8) * 60 / 1000,
	.hdisplay = 2560,
	.hsync_start = 2560 + 2 * 32,
	.hsync_end = 2560 + 2 * (32 + 12),
	.htotal = 2560 + 2 * (32 + 12 + 38),
	.vdisplay = 1600,
	.vsync_start = 1600 + 20,
	.vsync_end = 1600 + 20 + 4,
	.vtotal = 1600 + 20 + 4 + 8,
	.width_mm = 248,
	.height_mm = 155,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int rm69380_get_modes(struct drm_panel *panel,
					struct drm_connector *connector)
{
	const struct drm_display_mode *mode = &rm69380_mode;

	if (to_rm69380_panel(panel)->j706f)
		mode = &rm69380_j706f_mode;
	return drm_connector_helper_get_modes_fixed(connector, mode);
}

static const struct drm_panel_funcs rm69380_panel_funcs = {
	.prepare = rm69380_prepare,
	.unprepare = rm69380_unprepare,
	.get_modes = rm69380_get_modes,
};

static int rm69380_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness = backlight_get_brightness(bl);
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	if (ret < 0)
		return ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return 0;
}

static int rm69380_bl_get_brightness(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	u16 brightness;
	int ret;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_get_display_brightness_large(dsi, &brightness);
	if (ret < 0)
		return ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	return brightness;
}

static const struct backlight_ops rm69380_bl_ops = {
	.update_status = rm69380_bl_update_status,
	.get_brightness = rm69380_bl_get_brightness,
};

/* The Lenovo lights HAL writes 8-bit levels to panel0-backlight. */
static int rm69380_j706f_bl_update(struct backlight_device *bl)
{
	struct rm69380_panel *ctx = bl_get_data(bl);
	unsigned int level = backlight_get_brightness(bl);
	u8 cmd[] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, 0, 0 };
	unsigned int dbv;
	int ret;

	if (level > 255)
		return -EINVAL;

	guard(mutex)(&ctx->bl_lock);
	if (!ctx->bl_ready)
		return 0;

	/* Keep the normal 11-bit range and the original integer scaling. */
	dbv = level * 2047 / 255;
	cmd[1] = dbv >> 8;
	cmd[2] = dbv;
	ret = rm69380_j706f_write(ctx->dsi[1], cmd, sizeof(cmd), 0);
	if (!ret)
		ctx->applied_brightness = level;

	return ret;
}

static int rm69380_j706f_bl_get(struct backlight_device *bl)
{
	struct rm69380_panel *ctx = bl_get_data(bl);

	guard(mutex)(&ctx->bl_lock);
	return ctx->applied_brightness;
}

static const struct backlight_ops rm69380_j706f_bl_ops = {
	.update_status = rm69380_j706f_bl_update,
	.get_brightness = rm69380_j706f_bl_get,
};

static struct backlight_device *
rm69380_create_backlight(struct rm69380_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	struct device *dev = &dsi->dev;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 511,
		.max_brightness = 2047,
	};

	if (ctx->j706f) {
		mutex_init(&ctx->bl_lock);
		props.power = BACKLIGHT_POWER_OFF;
		props.brightness = 63;
		props.max_brightness = 255;
		return devm_backlight_device_register(dev, "panel0-backlight", dev,
						      ctx, &rm69380_j706f_bl_ops, &props);
	}

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &rm69380_bl_ops, &props);
}

static int rm69380_probe(struct mipi_dsi_device *dsi)
{
	struct mipi_dsi_host *dsi_sec_host;
	struct rm69380_panel *ctx;
	struct device *dev = &dsi->dev;
	struct device_node *dsi_sec;
	int ret, i;

	ctx = devm_drm_panel_alloc(dev, struct rm69380_panel, panel,
				   &rm69380_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->j706f = of_device_is_compatible(dev->of_node, "lenovo,j706f-edo-rm69380");
	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "avdd";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	dsi_sec = of_graph_get_remote_node(dsi->dev.of_node, 1, -1);

	if (!dsi_sec && ctx->j706f)
		return dev_err_probe(dev, -EINVAL, "Missing secondary link\n");

	if (dsi_sec) {
		const struct mipi_dsi_device_info info = { "RM69380 DSI1", 0,
							   dsi_sec };

		dsi_sec_host = of_find_mipi_dsi_host_by_node(dsi_sec);
		of_node_put(dsi_sec);
		if (!dsi_sec_host)
			return dev_err_probe(dev, -EPROBE_DEFER,
					     "Cannot get secondary DSI host\n");

		ctx->dsi[1] =
			devm_mipi_dsi_device_register_full(dev, dsi_sec_host, &info);
		if (IS_ERR(ctx->dsi[1]))
			return dev_err_probe(dev, PTR_ERR(ctx->dsi[1]),
					     "Cannot get secondary DSI node\n");

		mipi_dsi_set_drvdata(ctx->dsi[1], ctx);
	}

	ctx->dsi[0] = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = rm69380_create_backlight(ctx);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		if (!ctx->dsi[i])
			continue;

		dev_dbg(&ctx->dsi[i]->dev, "Binding DSI %d\n", i);

		ctx->dsi[i]->lanes = 4;
		ctx->dsi[i]->format = MIPI_DSI_FMT_RGB888;
		ctx->dsi[i]->mode_flags = MIPI_DSI_MODE_VIDEO_BURST |
					  MIPI_DSI_CLOCK_NON_CONTINUOUS;

		ret = devm_mipi_dsi_attach(dev, ctx->dsi[i]);
		if (ret < 0) {
			drm_panel_remove(&ctx->panel);
			return dev_err_probe(dev, ret,
					     "Failed to attach to DSI%d\n", i);
		}
	}

	return 0;
}

static void rm69380_remove(struct mipi_dsi_device *dsi)
{
	struct rm69380_panel *ctx = mipi_dsi_get_drvdata(dsi);

	rm69380_set_bl_ready(ctx, false);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id rm69380_of_match[] = {
	{ .compatible = "lenovo,j706f-edo-rm69380" },
	{ .compatible = "lenovo,j716f-edo-rm69380" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rm69380_of_match);

static struct mipi_dsi_driver rm69380_panel_driver = {
	.probe = rm69380_probe,
	.remove = rm69380_remove,
	.driver = {
		.name = "panel-raydium-rm69380",
		.of_match_table = rm69380_of_match,
	},
};
module_mipi_dsi_driver(rm69380_panel_driver);

MODULE_AUTHOR("David Wronek <david@mainlining.org");
MODULE_DESCRIPTION("DRM driver for Raydium RM69380-equipped DSI panels");
MODULE_LICENSE("GPL");
