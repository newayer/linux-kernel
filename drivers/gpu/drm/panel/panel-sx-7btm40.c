#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fb.h>
#include <linux/kernel.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>
#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_print.h>

struct sx7btm40_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct backlight_device *backlight;
	struct regulator *supply;

	struct {
		struct gpio_desc *reset;
	} gpios;
};


static inline struct sx7btm40_panel *panel_to_sx7btm40_panel(struct drm_panel *panel)
{
	return container_of(panel, struct sx7btm40_panel, panel);
}

static int sx7btm40_panel_prepare(struct drm_panel *panel)
{
	struct sx7btm40_panel *ctx = panel_to_sx7btm40_panel(panel);
	int ret;

	ret = regulator_enable(ctx->supply);
	if (ret < 0) {
		DRM_DEV_ERROR(&ctx->dsi->dev, "Failed to enable supply: %d\n", ret);
		return ret;
	}
	gpiod_set_value(ctx->gpios.reset, 0);
	msleep(10);
	gpiod_set_value(ctx->gpios.reset, 1);
	msleep(30);
	return 0;
}

static int sx7btm40_panel_unprepare(struct drm_panel *panel)
{
	struct sx7btm40_panel *ctx = panel_to_sx7btm40_panel(panel);
	gpiod_set_value(ctx->gpios.reset, 0);
	regulator_disable(ctx->supply);
	return 0;
}

struct cmd_set_entry {
	u8 cmd;
	u8 param;
};

static const struct cmd_set_entry manufacturer_cmd_set[] = {
	{0x80, 0xAC},
	{0x81, 0xb8},
	{0x82, 0x09},
	{0x83, 0x78},
	{0x84, 0x7f},
	{0x85, 0xbb},
	{0x86, 0x70},
};

static int rad_panel_push_cmd_list(struct mipi_dsi_device *dsi)
{
	size_t i;
	size_t count = ARRAY_SIZE(manufacturer_cmd_set);
	int ret = 0;

	for (i = 0; i < count; i++) {
		const struct cmd_set_entry *entry = &manufacturer_cmd_set[i];
		u8 payload[1];

		DRM_DEV_DEBUG(&dsi->dev, "send cmd[0x%x] param[0x%x]\n",entry->cmd, entry->param);
		payload[0] = entry->param;
		ret = mipi_dsi_dcs_write(dsi, entry->cmd, payload, sizeof(payload));
		if (ret < 0)
			return ret;
	}

	return ret;
};

static int sx7btm40_panel_enable(struct drm_panel *panel)
{
	struct sx7btm40_panel *ctx = panel_to_sx7btm40_panel(panel);
	int ret;

	ret = backlight_enable(ctx->backlight);
	if (ret)
		goto out;

	/*  Software reset */
	ret = mipi_dsi_dcs_soft_reset(ctx->dsi);
	if (ret < 0) {
		DRM_DEV_ERROR(&ctx->dsi->dev, "Failed to sofe reset\n");
		goto out;
	}
	msleep(30);

	ret = rad_panel_push_cmd_list(ctx->dsi);
	if (ret < 0) {
		DRM_DEV_ERROR(&ctx->dsi->dev, "Failed to send init cmd\n");
		goto out;
	}

	/*exit sleep mode*/
	ret = mipi_dsi_dcs_exit_sleep_mode(ctx->dsi);
	if (ret < 0) {
		DRM_DEV_ERROR(&ctx->dsi->dev, "Failed to exit sleep mode\n");
		goto out;
	}
	msleep(30);
	ret = mipi_dsi_dcs_set_display_on(ctx->dsi);
	if (ret < 0) {
		DRM_DEV_ERROR(&ctx->dsi->dev, "Failed to set display on\n");
		goto out;
	}

	return 0;

out:
	mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
	return ret;
}

static int sx7btm40_panel_disable(struct drm_panel *panel)
{
	struct sx7btm40_panel *ctx = panel_to_sx7btm40_panel(panel);
	backlight_disable(ctx->backlight);
	return mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
}

/* Default timings */
static const struct drm_display_mode default_mode = {
	.clock		= 51206,
	.hdisplay	= 1024,
	.hsync_start	= 1024 + 160,
	.hsync_end	= 1024 + 160 + 160,
	.htotal		= 1024 + 160 + 160 + 10,
	.vdisplay	= 600,
	.vsync_start	= 600 + 23,
	.vsync_end	= 600 + 23 + 12,
	.vtotal		= 600 + 23 + 12 + 1,
	.vrefresh	= 60,
	.width_mm	= 154,
	.height_mm	= 85,
};

static int sx7btm40_panel_get_modes(struct drm_panel *panel)
{
	struct drm_connector *connector = panel->connector;
	struct sx7btm40_panel *ctx = panel_to_sx7btm40_panel(panel);
	struct drm_display_mode *mode;
	static const u32 bus_format = MEDIA_BUS_FMT_RGB888_1X24;

	mode = drm_mode_duplicate(panel->drm, &default_mode);
	if (!mode) {
		DRM_DEV_ERROR(&ctx->dsi->dev,
				"Failed to add mode " DRM_MODE_FMT "\n",
				DRM_MODE_ARG(&default_mode));
		return -EINVAL;
	}

	drm_mode_set_name(mode);

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);

	panel->connector->display_info.bpc = 8;
	panel->connector->display_info.width_mm = mode->width_mm;
	panel->connector->display_info.height_mm = mode->height_mm;
	drm_display_info_set_bus_formats(&connector->display_info, &bus_format, 1);

	return 1;
}

static const struct drm_panel_funcs sx7btm40_panel_funcs = {
	.get_modes	= sx7btm40_panel_get_modes,
	.prepare	= sx7btm40_panel_prepare,
	.enable		= sx7btm40_panel_enable,
	.disable	= sx7btm40_panel_disable,
	.unprepare	= sx7btm40_panel_unprepare,
};

static int sx7btm40_panel_dsi_probe(struct mipi_dsi_device *dsi)
{
	struct sx7btm40_panel *ctx;
	int ret;
	u32 video_mode;

	ctx = devm_kzalloc(&dsi->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->supply = devm_regulator_get(&dsi->dev, "vcc-lcd");
	if (IS_ERR(ctx->supply))
		return PTR_ERR(ctx->supply);

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->dsi = dsi;

	drm_panel_init(&ctx->panel);
	ctx->panel.dev = &dsi->dev;
	ctx->panel.funcs = &sx7btm40_panel_funcs;

	ctx->gpios.reset = devm_gpiod_get(&dsi->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->gpios.reset)) {
		dev_err(&dsi->dev, "Couldn't get our reset GPIO\n");
		return PTR_ERR(ctx->gpios.reset);
	}

	ctx->backlight = devm_of_find_backlight(&dsi->dev);
	if (IS_ERR(ctx->backlight)) {
		dev_err(&dsi->dev, "Couldn't get our backlight\n");
		return PTR_ERR(ctx->backlight);
	}

	ret = drm_panel_add(&ctx->panel);
	if (ret < 0)
		return ret;

	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 4;
	dsi->mode_flags = MIPI_DSI_MODE_EOT_PACKET | MIPI_DSI_MODE_VIDEO_HSE | MIPI_DSI_MODE_VIDEO;

	ret = of_property_read_u32(dsi->dev.of_node, "video-mode", &video_mode);
	if (!ret) {
		switch (video_mode) {
		case 0:
			/* burst mode */
			dsi->mode_flags |= MIPI_DSI_MODE_VIDEO_BURST;
			break;
		case 1:
			/* non-burst mode with sync event */
			break;
		case 2:
			/* non-burst mode with sync pulse */
			dsi->mode_flags |= MIPI_DSI_MODE_VIDEO_SYNC_PULSE;
			break;
		default:
			dev_warn(&dsi->dev, "invalid video mode %d\n", video_mode);
			break;
		}
	}
	dev_info(&dsi->dev, "dsi video mode[0x%lx]\n", dsi->mode_flags);

	return mipi_dsi_attach(dsi);
}

static int sx7btm40_panel_dsi_remove(struct mipi_dsi_device *dsi)
{
	struct sx7btm40_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);

	return 0;
}

static const struct of_device_id sx7btm40_panel_of_match[] = {
	{ .compatible = "sx7btm40" },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, sx7btm40_panel_of_match);

static struct mipi_dsi_driver sx7btm40_panel_driver = {
	.probe = sx7btm40_panel_dsi_probe,
	.remove = sx7btm40_panel_dsi_remove,
	.driver = {
		.name = "panel-sx7btm40",
		.of_match_table	= sx7btm40_panel_of_match,
	},
};
module_mipi_dsi_driver(sx7btm40_panel_driver);

MODULE_AUTHOR("tronlong");
MODULE_DESCRIPTION("SX-7BTM40 Panel Driver");
MODULE_LICENSE("GPL");
