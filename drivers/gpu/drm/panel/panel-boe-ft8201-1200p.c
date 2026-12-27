// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2026 FIXME
// Generated with linux-mdss-dsi-panel-driver-generator from vendor device tree:
//   Copyright (c) 2013, The Linux Foundation. All rights reserved. (FIXME)

#include <linux/backlight.h>
#include <linux/debugfs.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/mod_devicetable.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/moduleparam.h>

#include <drm/drm_edid.h>
#include <drm/drm_mipi_dsi.h>
#include <video/mipi_display.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

/*
 * Debug knob: keep the panel exactly as the bootloader left it (no reset,
 * no init sequence). Lets us tell a broken init sequence from a broken
 * HS video link.
 */
static bool skip_init;
module_param(skip_init, bool, 0444);
MODULE_PARM_DESC(skip_init, "Do not reset/init the panel, keep bootloader state");

struct boe_ft8201_1200p {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct dentry *debugfs;
	char dbg_result[256];
};

static inline
struct boe_ft8201_1200p *to_boe_ft8201_1200p(struct drm_panel *panel)
{
	return container_of_const(panel, struct boe_ft8201_1200p, panel);
}

static void boe_ft8201_1200p_reset(struct boe_ft8201_1200p *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(35);
}

/* The stock DT sends "50 00" as a generic long write (0x29), keep that */
static void boe_generic_long_write(struct mipi_dsi_multi_context *dsi_ctx,
				   const u8 *data, size_t len)
{
	struct mipi_dsi_device *dsi = dsi_ctx->dsi;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_GENERIC_LONG_WRITE,
		.tx_buf = data,
		.tx_len = len,
		.flags = (dsi->mode_flags & MIPI_DSI_MODE_LPM) ?
			 MIPI_DSI_MSG_USE_LPM : 0,
	};
	ssize_t ret;

	if (dsi_ctx->accum_err)
		return;

	ret = dsi->host->ops->transfer(dsi->host, &msg);
	if (ret < 0) {
		dev_err(&dsi->dev, "generic long write failed: %zd\n", ret);
		dsi_ctx->accum_err = ret;
	}
}

static int boe_ft8201_1200p_on(struct boe_ft8201_1200p *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x50, 0x5a, 0x19);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0xa0, 0x00, 0x00, 0x66);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x50, 0x5a, 0x23);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x90, 0x00, 0x00);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x94, 0x24, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x29, 0x00);
	mipi_dsi_usleep_range(&dsi_ctx, 10000, 11000);
	boe_generic_long_write(&dsi_ctx, (const u8[]){ 0x50, 0x00 }, 2);

	return dsi_ctx.accum_err;
}

static int boe_ft8201_1200p_off(struct boe_ft8201_1200p *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x28, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x04, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x05, 0x5a);
	mipi_dsi_msleep(&dsi_ctx, 150);

	return dsi_ctx.accum_err;
}

static int boe_ft8201_1200p_prepare(struct drm_panel *panel)
{
	struct boe_ft8201_1200p *ctx = to_boe_ft8201_1200p(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	if (skip_init) {
		dev_info(dev, "skip_init: keeping bootloader panel state\n");
		return 0;
	}

	boe_ft8201_1200p_reset(ctx);

	ret = boe_ft8201_1200p_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		return ret;
	}

	dev_info(dev, "panel init sequence sent\n");
	return 0;
}

static int boe_ft8201_1200p_unprepare(struct drm_panel *panel)
{
	struct boe_ft8201_1200p *ctx = to_boe_ft8201_1200p(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = boe_ft8201_1200p_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	return 0;
}

static const struct drm_display_mode boe_ft8201_1200p_mode = {
	.clock = (1200 + 48 + 8 + 45) * (1920 + 155 + 8 + 32) * 60 / 1000,
	.hdisplay = 1200,
	.hsync_start = 1200 + 48,
	.hsync_end = 1200 + 48 + 8,
	.htotal = 1200 + 48 + 8 + 45,
	.vdisplay = 1920,
	.vsync_start = 1920 + 155,
	.vsync_end = 1920 + 155 + 8,
	.vtotal = 1920 + 155 + 8 + 32,
	.width_mm = 135,
	.height_mm = 217,
	.type = DRM_MODE_TYPE_DRIVER,
};

/*
 * The panel has no EDID. Without one the connector has no vendor, product
 * or serial, and userspace that keys per-monitor settings on them breaks
 * (GNOME Shell fails to save the brightness, so its slider does nothing).
 * Describe the panel with a minimal EDID 1.4 block: "BOE", product 0x8201,
 * name "BOE FT8201", 135x217 mm. Only the identity is used from it; the
 * modes still come from boe_ft8201_1200p_mode (the detailed timing below
 * is informational, its vertical front porch is capped at the 6-bit
 * field maximum).
 */
static const u8 boe_ft8201_1200p_edid[EDID_LENGTH] = {
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
	0x09, 0xe5, 0x01, 0x82, 0x01, 0x00, 0x00, 0x00,
	0x01, 0x1d, 0x01, 0x04, 0xa0, 0x0e, 0x16, 0x78,
	0x02, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26,
	0x0f, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x7e, 0x40,
	0xb0, 0x65, 0x40, 0x80, 0xc3, 0x70, 0x30, 0x08,
	0xf8, 0x0c, 0x87, 0xd9, 0x00, 0x00, 0x00, 0x18,
	0x00, 0x00, 0x00, 0xfc, 0x00, 0x42, 0x4f, 0x45,
	0x20, 0x46, 0x54, 0x38, 0x32, 0x30, 0x31, 0x0a,
	0x20, 0x20, 0x00, 0x00, 0x00, 0xff, 0x00, 0x58,
	0x37, 0x30, 0x35, 0x58, 0x30, 0x30, 0x30, 0x30,
	0x31, 0x0a, 0x20, 0x20, 0x00, 0x00, 0x00, 0x10,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3e,
};

static int boe_ft8201_1200p_get_modes(struct drm_panel *panel,
				      struct drm_connector *connector)
{
	const struct drm_edid *drm_edid;

	drm_edid = drm_edid_alloc(boe_ft8201_1200p_edid,
				  sizeof(boe_ft8201_1200p_edid));
	drm_edid_connector_update(connector, drm_edid);
	drm_edid_free(drm_edid);

	return drm_connector_helper_get_modes_fixed(connector, &boe_ft8201_1200p_mode);
}

static const struct drm_panel_funcs boe_ft8201_1200p_panel_funcs = {
	.prepare = boe_ft8201_1200p_prepare,
	.unprepare = boe_ft8201_1200p_unprepare,
	.get_modes = boe_ft8201_1200p_get_modes,
};

/*
 * This panel ignores the standard DCS brightness command (0x51). The
 * backlight PWM duty is a 16-bit value in the vendor register 0x90 of
 * command page 0x23 (the init sequence writes 0 there, which is why the
 * backlight fades out right after it). The panel closes the command page
 * on its own after a while, so it is reopened for every update and closed
 * again afterwards, like the init sequence does. Sent in LP mode, as the
 * stock driver does. DCS reads need a bus turnaround, which is unreliable
 * on the 12nm PHY, so there is no get_brightness.
 */
static int boe_ft8201_1200p_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	u16 brightness = backlight_get_brightness(bl);
	/* scale 0..4095 to the full 16-bit range */
	u16 duty = (brightness << 4) | (brightness >> 8);
	u8 duty_cmd[] = { 0x90, duty >> 8, duty & 0xff };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x50, 0x5a, 0x23);
	mipi_dsi_generic_write_multi(&dsi_ctx, duty_cmd, sizeof(duty_cmd));
	boe_generic_long_write(&dsi_ctx, (const u8[]){ 0x50, 0x00 }, 2);

	return dsi_ctx.accum_err;
}

static const struct backlight_ops boe_ft8201_1200p_bl_ops = {
	.update_status = boe_ft8201_1200p_bl_update_status,
};

static struct backlight_device *
boe_ft8201_1200p_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 4095,
		.max_brightness = 4095,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &boe_ft8201_1200p_bl_ops, &props);
}

static void boe_ft8201_1200p_panel_remove(void *data)
{
	drm_panel_remove(data);
}

/*
 * Debug interface: /sys/kernel/debug/ft8201/cmd
 *   echo "r 0a 1"     > cmd   DCS read of register 0x0a, 1 byte (LP mode)
 *   echo "rh 0a 1"    > cmd   same, HS mode
 *   echo "d 29"       > cmd   DCS write (LP), any number of bytes
 *   echo "g 50 5a 19" > cmd   generic write (LP)
 *   echo "init"       > cmd   reset + full init sequence
 *   echo "on"         > cmd   init sequence only (no reset)
 *   cat cmd                   result of the last command
 */
static ssize_t ft8201_dbg_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct boe_ft8201_1200p *ctx = file->private_data;
	struct mipi_dsi_device *dsi = ctx->dsi;
	char buf[128], *p, *tok;
	u8 data[32], rx[16];
	int n = 0, ret = 0, i, len;
	unsigned long saved = dsi->mode_flags;
	char op[8] = "";

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = 0;
	p = strim(buf);

	tok = strsep(&p, " ");
	if (!tok)
		return -EINVAL;
	strscpy(op, tok, sizeof(op));

	while (p && (tok = strsep(&p, " ")) && n < ARRAY_SIZE(data)) {
		unsigned int v;

		if (!*tok)
			continue;
		if (kstrtouint(tok, 16, &v) || v > 0xff)
			return -EINVAL;
		data[n++] = v;
	}

	if (!strcmp(op, "init")) {
		gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		msleep(35);
		ret = boe_ft8201_1200p_on(ctx);
		snprintf(ctx->dbg_result, sizeof(ctx->dbg_result),
			 "init: %d\n", ret);
	} else if (!strcmp(op, "on")) {
		ret = boe_ft8201_1200p_on(ctx);
		snprintf(ctx->dbg_result, sizeof(ctx->dbg_result),
			 "on: %d\n", ret);
	} else if (!strcmp(op, "r") || !strcmp(op, "rh")) {
		if (n < 1)
			return -EINVAL;
		len = n > 1 ? min_t(int, data[1], sizeof(rx)) : 1;
		if (op[1] == 'h')
			dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
		else
			dsi->mode_flags |= MIPI_DSI_MODE_LPM;
		memset(rx, 0, sizeof(rx));
		ret = mipi_dsi_dcs_read(dsi, data[0], rx, len);
		dsi->mode_flags = saved;
		len = scnprintf(ctx->dbg_result, sizeof(ctx->dbg_result),
				"read %02x: ret=%d data:", data[0], ret);
		for (i = 0; i < (ret > 0 ? ret : 0); i++)
			len += scnprintf(ctx->dbg_result + len,
					 sizeof(ctx->dbg_result) - len,
					 " %02x", rx[i]);
		scnprintf(ctx->dbg_result + len, sizeof(ctx->dbg_result) - len,
			  "\n");
	} else if (!strcmp(op, "d") || !strcmp(op, "g")) {
		if (n < 1)
			return -EINVAL;
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;
		if (op[0] == 'd')
			ret = mipi_dsi_dcs_write_buffer(dsi, data, n);
		else
			ret = mipi_dsi_generic_write(dsi, data, n);
		dsi->mode_flags = saved;
		snprintf(ctx->dbg_result, sizeof(ctx->dbg_result),
			 "%s write of %d bytes: %d\n", op, n, ret);
	} else {
		return -EINVAL;
	}

	dev_info(&dsi->dev, "dbg: %s", ctx->dbg_result);
	return count;
}

static ssize_t ft8201_dbg_read(struct file *file, char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct boe_ft8201_1200p *ctx = file->private_data;

	return simple_read_from_buffer(ubuf, count, ppos, ctx->dbg_result,
				       strlen(ctx->dbg_result));
}

static const struct file_operations ft8201_dbg_fops = {
	.open = simple_open,
	.write = ft8201_dbg_write,
	.read = ft8201_dbg_read,
};

static void ft8201_dbg_remove(void *data)
{
	debugfs_remove_recursive(data);
}

static int boe_ft8201_1200p_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct boe_ft8201_1200p *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct boe_ft8201_1200p, panel,
				   &boe_ft8201_1200p_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset_gpio = devm_gpiod_get(dev, "reset",
					 skip_init ? GPIOD_ASIS : GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	/*
	 * The panel needs real sync pulses (HSS + HSE): the bootloader
	 * programs PULSE_MODE_HSA_HE and no HSA power-stop. Without this the
	 * screen stays black. On msm DSI that bit is driven by
	 * MIPI_DSI_MODE_VIDEO_HSE.
	 */
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_VIDEO_SYNC_PULSE |
			  MIPI_DSI_MODE_VIDEO_HSE |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;

	ctx->panel.backlight = boe_ft8201_1200p_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);
	ret = devm_add_action_or_reset(dev, boe_ft8201_1200p_panel_remove, &ctx->panel);
	if (ret)
		return ret;

	ctx->debugfs = debugfs_create_dir("ft8201", NULL);
	debugfs_create_file("cmd", 0600, ctx->debugfs, ctx, &ft8201_dbg_fops);
	devm_add_action_or_reset(dev, ft8201_dbg_remove, ctx->debugfs);

	return devm_mipi_dsi_attach(dev, dsi);
}

static const struct of_device_id boe_ft8201_1200p_of_match[] = {
	{ .compatible = "boe,ft8201-1200p" }, // FIXME
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, boe_ft8201_1200p_of_match);

static struct mipi_dsi_driver boe_ft8201_1200p_driver = {
	.probe = boe_ft8201_1200p_probe,
	.driver = {
		.name = "panel-boe-ft8201-1200p",
		.of_match_table = boe_ft8201_1200p_of_match,
	},
};
module_mipi_dsi_driver(boe_ft8201_1200p_driver);

MODULE_AUTHOR("linux-mdss-dsi-panel-driver-generator <fix@me>"); // FIXME
MODULE_DESCRIPTION("DRM driver for boe ft8201 1200p video mode dsi panel");
MODULE_LICENSE("GPL");
