// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S6E3HAB AMB677TY01 AMOLED DSI command-mode panel driver
 *
 * Adapted from Samsung Galaxy S20+ (SM-G9860 / y2q) downstream panel
 * sequences (S6E3HAB_AMB677TY01) for mainline DRM/KMS with multi-mode
 * VESA DSC 1.1 support (1440x3200@60Hz and 1080x2400@120Hz).
 *
 * Copyright (c) 2012-2020, Samsung Electronics Co., Ltd.
 * Copyright (c) 2026, y2q mainline contributors
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#define S6E3HAB_MAX_BRIGHTNESS		255
#define S6E3HAB_DEFAULT_BRIGHTNESS	180

#define S6E3HAB_DCS_GET_ID1		0xda
#define S6E3HAB_DCS_GET_ID2		0xdb
#define S6E3HAB_DCS_GET_ID3		0xdc

/* AOR off-line range across normal brightness (2 nit .. 420 nit) */
#define S6E3HAB_AOR_MIN_BRIGHTNESS	0x0c77
#define S6E3HAB_AOR_MAX_BRIGHTNESS	0x01e4

/* Manual DBV range for DIA (register 0x6A under Lvl3 test key) */
#define S6E3HAB_DBV_MIN			0x000a
#define S6E3HAB_DBV_MAX			0x07ff

enum s6e3hab_panel_rev {
	S6E3HAB_REV_A,
	S6E3HAB_REV_B,
	S6E3HAB_REV_C,
	S6E3HAB_REV_D,
};

struct s6e3hab_mode {
	struct drm_display_mode mode;
	u16 slice_width;
	u16 slice_height;
	bool is_hs;
	u8 caset[4];
	u8 paset[4];
	u8 scaler[6];
	u8 scaler_len;
};

struct s6e3hab {
	struct drm_panel panel;
	struct drm_connector *connector;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;

	struct mutex lock;
	bool prepared;
	bool id_read;
	u8 panel_id[3];
	u8 elvss_otp;
	enum s6e3hab_panel_rev rev;
	unsigned int cur_mode;
};

/*
 * Enable order verified against y2q downstream power-on sequence:
 * vdd3 (1.8V) -> vddr (1.8V) -> vci (3.0V) + 10ms settle.
 */
static const struct regulator_bulk_data s6e3hab_supplies[] = {
	{ .supply = "vdd3" },
	{ .supply = "vddr" },
	{ .supply = "vci" },
};

static const struct s6e3hab_mode s6e3hab_modes[] = {
	{
		/* 1440x3200 @ 60Hz Normal mode, native WQHD+, DSC 720x40 */
		.mode = {
			.clock = 430128,
			.hdisplay = 1440,
			.hsync_start = 1440 + 100,
			.hsync_end = 1440 + 100 + 100,
			.htotal = 1440 + 100 + 100 + 100,
			.vdisplay = 3200,
			.vsync_start = 3200 + 520,
			.vsync_end = 3200 + 520 + 200,
			.vtotal = 3200 + 520 + 200 + 200,
			.width_mm = 69,
			.height_mm = 154,
			.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
		},
		.slice_width = 720,
		.slice_height = 40,
		.is_hs = false,
		.caset = { 0x00, 0x00, 0x05, 0x9f },
		.paset = { 0x00, 0x00, 0x0c, 0x7f },
		.scaler = { 0xba, 0x01 },
		.scaler_len = 2,
	},
	{
		/* 1080x2400 @ 120Hz High-Speed mode, 1.78x DDI scaler, DSC 540x30 */
		.mode = {
			.clock = 465088,
			.hdisplay = 1080,
			.hsync_start = 1080 + 50,
			.hsync_end = 1080 + 50 + 50,
			.htotal = 1080 + 50 + 50 + 50,
			.vdisplay = 2400,
			.vsync_start = 2400 + 551,
			.vsync_end = 2400 + 551 + 100,
			.vtotal = 2400 + 551 + 100 + 100,
			.width_mm = 69,
			.height_mm = 154,
			.type = DRM_MODE_TYPE_DRIVER,
		},
		.slice_width = 540,
		.slice_height = 30,
		.is_hs = true,
		.caset = { 0x00, 0x00, 0x04, 0x37 },
		.paset = { 0x00, 0x00, 0x09, 0x5f },
		.scaler = { 0xba, 0x02, 0x26, 0x08, 0x08, 0xf3 },
		.scaler_len = 6,
	},
};

static inline struct s6e3hab *to_s6e3hab(struct drm_panel *panel)
{
	return container_of(panel, struct s6e3hab, panel);
}

static const char *s6e3hab_rev_name(enum s6e3hab_panel_rev rev)
{
	switch (rev) {
	case S6E3HAB_REV_A:
		return "A";
	case S6E3HAB_REV_B:
		return "B";
	case S6E3HAB_REV_C:
		return "C";
	default:
		return "D";
	}
}

static enum s6e3hab_panel_rev s6e3hab_decode_rev(u8 id3)
{
	switch (id3) {
	case 0x00:
	case 0x01:
		return S6E3HAB_REV_A;
	case 0x41:
		return S6E3HAB_REV_B;
	case 0x42:
		return S6E3HAB_REV_C;
	case 0x03:
	default:
		return S6E3HAB_REV_D;
	}
}

static int s6e3hab_match_mode(const struct drm_display_mode *mode)
{
	int refresh;
	unsigned int i;

	if (!mode)
		return -EINVAL;

	refresh = drm_mode_vrefresh(mode);

	for (i = 0; i < ARRAY_SIZE(s6e3hab_modes); i++) {
		const struct drm_display_mode *m = &s6e3hab_modes[i].mode;

		if (mode->hdisplay == m->hdisplay &&
		    mode->vdisplay == m->vdisplay &&
		    (!refresh || abs(refresh - drm_mode_vrefresh(m)) <= 1))
			return i;
	}

	return -EINVAL;
}

static void s6e3hab_fill_dsc(struct drm_dsc_config *dsc,
			     const struct s6e3hab_mode *mode)
{
	memset(dsc, 0, sizeof(*dsc));

	dsc->dsc_version_major = 1;
	dsc->dsc_version_minor = 1;

	dsc->slice_height = mode->slice_height;
	dsc->slice_width = mode->slice_width;
	dsc->slice_count = mode->mode.hdisplay / mode->slice_width;
	dsc->bits_per_component = 8;
	dsc->bits_per_pixel = 8 << 4; /* 4 fractional bits */
	dsc->block_pred_enable = true;
}

static int s6e3hab_get_dsc_config(struct mipi_dsi_device *dsi,
				  const struct drm_display_mode *mode,
				  struct drm_dsc_config *dsc)
{
	int idx = s6e3hab_match_mode(mode);

	if (idx < 0)
		return idx;

	s6e3hab_fill_dsc(dsc, &s6e3hab_modes[idx]);
	return 0;
}

static unsigned int s6e3hab_get_active_mode(struct s6e3hab *priv)
{
	struct drm_connector *connector = priv->connector;
	int idx;

	if (connector && connector->state && connector->state->crtc) {
		idx = s6e3hab_match_mode(&connector->state->crtc->state->mode);
		if (idx >= 0)
			return idx;
	}

	for (idx = 0; idx < ARRAY_SIZE(s6e3hab_modes); idx++) {
		if (priv->dsc.slice_width == s6e3hab_modes[idx].slice_width &&
		    priv->dsc.slice_height == s6e3hab_modes[idx].slice_height)
			return idx;
	}

	return 0;
}

static void s6e3hab_reset(struct s6e3hab *priv)
{
	/* reset-gpios is GPIO_ACTIVE_LOW: 1 = assert LOW, 0 = deassert HIGH */
	gpiod_set_value_cansleep(priv->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(priv->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static void s6e3hab_gen_write_multi(struct mipi_dsi_multi_context *ctx,
				    const void *data, size_t len)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = MIPI_DSI_GENERIC_LONG_WRITE,
		.tx_buf = data,
		.tx_len = len,
	};
	ssize_t ret;

	if (ctx->accum_err)
		return;

	if (dsi->mode_flags & MIPI_DSI_MODE_LPM)
		msg.flags |= MIPI_DSI_MSG_USE_LPM;

	ret = dsi->host->ops->transfer(dsi->host, &msg);
	if (ret < 0) {
		ctx->accum_err = ret;
		dev_err(&dsi->dev, "generic long write (%*ph) failed: %zd\n",
			(int)min_t(size_t, len, 4), data, ret);
	}
}

#define s6e3hab_gen_seq_multi(ctx, seq...) do {				\
		static const u8 d[] = { seq };				\
		s6e3hab_gen_write_multi(ctx, d, ARRAY_SIZE(d));		\
	} while (0)

#define s6e3hab_key1_on(ctx)	s6e3hab_gen_seq_multi(ctx, 0x9f, 0xa5, 0xa5)
#define s6e3hab_key1_off(ctx)	s6e3hab_gen_seq_multi(ctx, 0x9f, 0x5a, 0x5a)
#define s6e3hab_key2_on(ctx)	s6e3hab_gen_seq_multi(ctx, 0xf0, 0x5a, 0x5a)
#define s6e3hab_key2_off(ctx)	s6e3hab_gen_seq_multi(ctx, 0xf0, 0xa5, 0xa5)
#define s6e3hab_key3_on(ctx)	s6e3hab_gen_seq_multi(ctx, 0xfc, 0x5a, 0x5a)
#define s6e3hab_key3_off(ctx)	s6e3hab_gen_seq_multi(ctx, 0xfc, 0xa5, 0xa5)

static void s6e3hab_read_panel_info(struct s6e3hab *priv)
{
	struct mipi_dsi_device *dsi = priv->dsi;
	struct device *dev = &dsi->dev;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	u8 elvss_buf[2] = { 0, 0 };
	ssize_t ret;

	if (priv->id_read)
		return;

	mipi_dsi_set_maximum_return_packet_size(dsi, 1);
	ret = mipi_dsi_dcs_read(dsi, S6E3HAB_DCS_GET_ID1, &priv->panel_id[0], 1);
	if (ret < 0)
		dev_warn(dev, "Failed to read panel ID1: %zd\n", ret);

	ret = mipi_dsi_dcs_read(dsi, S6E3HAB_DCS_GET_ID2, &priv->panel_id[1], 1);
	if (ret < 0)
		dev_warn(dev, "Failed to read panel ID2: %zd\n", ret);

	ret = mipi_dsi_dcs_read(dsi, S6E3HAB_DCS_GET_ID3, &priv->panel_id[2], 1);
	if (ret < 0) {
		dev_warn(dev, "Failed to read panel ID3, defaulting to rev D: %zd\n", ret);
		priv->rev = S6E3HAB_REV_D;
	} else {
		priv->rev = s6e3hab_decode_rev(priv->panel_id[2]);
	}

	/* Read ELVSS OTP calibration offset (0xB5 75th/76th bytes, offset 0x4A) */
	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x4a, 0xb5);
	if (!ctx.accum_err) {
		mipi_dsi_set_maximum_return_packet_size(dsi, sizeof(elvss_buf));
		ret = mipi_dsi_dcs_read(dsi, 0xb5, elvss_buf, sizeof(elvss_buf));
		if (ret > 0)
			priv->elvss_otp = elvss_buf[0];
		else
			dev_warn(dev, "Failed to read ELVSS OTP: %zd\n", ret);
	}
	s6e3hab_key2_off(&ctx);

	priv->id_read = true;
	dev_info(dev, "S6E3HAB panel ID: %02x %02x %02x (rev %s), ELVSS OTP: 0x%02x\n",
		 priv->panel_id[0], priv->panel_id[1], priv->panel_id[2],
		 s6e3hab_rev_name(priv->rev), priv->elvss_otp);
}

static void s6e3hab_calc_brightness(unsigned int level, u16 *aor, u16 *dbv,
				    u8 *elvss_mps, u8 *elvss_dim)
{
	unsigned int clamped = min_t(unsigned int, level, S6E3HAB_MAX_BRIGHTNESS);
	unsigned int num = clamped * clamped;
	unsigned int den = S6E3HAB_MAX_BRIGHTNESS * S6E3HAB_MAX_BRIGHTNESS;
	unsigned int cd;

	/*
	 * Perceptual gamma-2 curve across S6E3HAB normal range (2..420 nit):
	 * AOR controls AMOLED emission off-time (0x0C77 = dimmest, 0x01E4 = 420 nit).
	 */
	*aor = S6E3HAB_AOR_MIN_BRIGHTNESS -
	       ((S6E3HAB_AOR_MIN_BRIGHTNESS - S6E3HAB_AOR_MAX_BRIGHTNESS) * num) / den;

	*dbv = S6E3HAB_DBV_MIN +
	       ((S6E3HAB_DBV_MAX - S6E3HAB_DBV_MIN) * num) / den;

	cd = 2 + (418 * num) / den;
	*elvss_mps = (cd > 39) ? 0xdc : 0xcc;

	/* Match downstream ELVSS dim offset envelope (0x16 at 420 nit .. 0x20 mid-low) */
	if (cd >= 380)
		*elvss_dim = 0x16;
	else if (cd >= 300)
		*elvss_dim = 0x18;
	else if (cd >= 200)
		*elvss_dim = 0x1c;
	else if (cd >= 100)
		*elvss_dim = 0x1e;
	else if (cd >= 30)
		*elvss_dim = 0x20;
	else
		*elvss_dim = 0x18;
}

static void s6e3hab_write_brightness_regs(struct mipi_dsi_multi_context *ctx,
					  struct s6e3hab *priv,
					  const struct s6e3hab_mode *mode,
					  unsigned int level)
{
	u16 aor, dbv;
	u8 elvss_mps, elvss_dim;
	u8 vint_off = mode->is_hs ? 0x1c : 0x04;
	u8 aor_cmd[3], dbv_cmd[4], elvss_cmd[4], otp_cmd[2], vint_gpara[3];

	s6e3hab_calc_brightness(level, &aor, &dbv, &elvss_mps, &elvss_dim);

	/* AOR (AID duty cycle) */
	aor_cmd[0] = 0xb1;
	aor_cmd[1] = aor >> 8;
	aor_cmd[2] = aor & 0xff;
	s6e3hab_gen_write_multi(ctx, aor_cmd, sizeof(aor_cmd));

	/* Manual DBV for DIA (requires Lvl3 key) */
	dbv_cmd[0] = 0x6a;
	dbv_cmd[1] = dbv >> 8;
	dbv_cmd[2] = dbv & 0xff;
	dbv_cmd[3] = 0x01;
	s6e3hab_gen_write_multi(ctx, dbv_cmd, sizeof(dbv_cmd));

	/* MPS / ELVSS + factory OTP calibration offset */
	elvss_cmd[0] = 0xb5;
	elvss_cmd[1] = 0x19;
	elvss_cmd[2] = elvss_mps;
	elvss_cmd[3] = elvss_dim;
	s6e3hab_gen_write_multi(ctx, elvss_cmd, sizeof(elvss_cmd));
	s6e3hab_gen_seq_multi(ctx, 0xb0, 0x4a, 0xb5);
	otp_cmd[0] = 0xb5;
	otp_cmd[1] = priv->elvss_otp;
	s6e3hab_gen_write_multi(ctx, otp_cmd, sizeof(otp_cmd));

	/* VINT (offset 4 for 60Hz, offset 28 for 120Hz) + VGH 7.0V */
	vint_gpara[0] = 0xb0;
	vint_gpara[1] = vint_off;
	vint_gpara[2] = 0xf4;
	s6e3hab_gen_write_multi(ctx, vint_gpara, sizeof(vint_gpara));
	s6e3hab_gen_seq_multi(ctx, 0xf4, 0x23);
	s6e3hab_gen_seq_multi(ctx, 0xf4, 0x30);
}

static void s6e3hab_write_vrr_and_ltps(struct mipi_dsi_multi_context *ctx,
				       struct s6e3hab *priv,
				       const struct s6e3hab_mode *mode,
				       unsigned int brightness)
{
	u8 aid_cmd[2] = { 0xb1, mode->is_hs ? 0x40 : 0x80 };
	u8 osc_cmd[2] = { 0xf2, mode->is_hs ? 0xc0 : 0xc2 };
	u8 freq_cmd[2] = { 0x60, mode->is_hs ? 0x20 : 0x00 };
	u8 vfp_other_gpara[3] = { 0xb0, mode->is_hs ? 0x0b : 0x06, 0xf2 };
	u8 vfp_active_gpara[3] = { 0xb0, mode->is_hs ? 0x06 : 0x0b, 0xf2 };

	s6e3hab_key2_on(ctx);
	s6e3hab_key3_on(ctx);

	/* 60Hz normal mode LTPS timing (rev C and rev D only) */
	if (!mode->is_hs) {
		if (priv->rev == S6E3HAB_REV_C) {
			s6e3hab_gen_seq_multi(ctx, 0xb0, 0x03, 0xcb);
			s6e3hab_gen_seq_multi(ctx, 0xcb, 0x9d);
			s6e3hab_gen_seq_multi(ctx, 0xb0, 0x54, 0xcb);
			s6e3hab_gen_seq_multi(ctx, 0xcb,
					      0x0f, 0x54, 0x00, 0x00,
					      0x00, 0x40, 0x0f, 0x54);
			s6e3hab_gen_seq_multi(ctx, 0xb0, 0x8e, 0xcb);
			s6e3hab_gen_seq_multi(ctx, 0xcb,
					      0x0b, 0x2f, 0x00, 0x00,
					      0x00, 0xd8, 0x0b, 0x2f);
		} else if (priv->rev == S6E3HAB_REV_D) {
			s6e3hab_gen_seq_multi(ctx, 0xb0, 0x03, 0xcb);
			s6e3hab_gen_seq_multi(ctx, 0xcb, 0x9d);
			s6e3hab_gen_seq_multi(ctx, 0xb0, 0x54, 0xcb);
			s6e3hab_gen_seq_multi(ctx, 0xcb,
					      0x10, 0x5e, 0x00, 0x00,
					      0x00, 0x40, 0x10, 0x5e);
			s6e3hab_gen_seq_multi(ctx, 0xb0, 0x8e, 0xcb);
			s6e3hab_gen_seq_multi(ctx, 0xcb,
					      0x0c, 0x32, 0x00, 0x00,
					      0x00, 0xd8, 0x0c, 0x32);
		}
	}

	/* AID cycle, OSC, power gen done, source AMP */
	s6e3hab_gen_seq_multi(ctx, 0xb0, 0x06, 0xb1);
	s6e3hab_gen_write_multi(ctx, aid_cmd, sizeof(aid_cmd));
	s6e3hab_gen_write_multi(ctx, osc_cmd, sizeof(osc_cmd));
	s6e3hab_gen_seq_multi(ctx, 0xb0, 0x06, 0xf3);
	s6e3hab_gen_seq_multi(ctx, 0xf3, 0x00);
	s6e3hab_gen_seq_multi(ctx, 0xb0, 0x18, 0xf6);
	s6e3hab_gen_seq_multi(ctx, 0xf6, 0x01);

	/* Brightness (AOR, DBV, ELVSS, VINT) + HBM off + FQ + VFP + F7 latch */
	s6e3hab_write_brightness_regs(ctx, priv, mode, brightness);
	s6e3hab_gen_seq_multi(ctx, 0x53, 0x00);
	s6e3hab_gen_write_multi(ctx, freq_cmd, sizeof(freq_cmd));

	s6e3hab_gen_write_multi(ctx, vfp_other_gpara, sizeof(vfp_other_gpara));
	s6e3hab_gen_seq_multi(ctx, 0xf2, 0x00, 0x10);
	s6e3hab_gen_write_multi(ctx, vfp_active_gpara, sizeof(vfp_active_gpara));
	s6e3hab_gen_seq_multi(ctx, 0xf2, 0x00, 0x10);

	s6e3hab_gen_seq_multi(ctx, 0xf7, 0x0f);

	s6e3hab_key3_off(ctx);
	s6e3hab_key2_off(ctx);
}

static int s6e3hab_on(struct s6e3hab *priv, const struct s6e3hab_mode *mode)
{
	struct mipi_dsi_device *dsi = priv->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	struct drm_dsc_picture_parameter_set pps;
	unsigned int brightness = S6E3HAB_DEFAULT_BRIGHTNESS;

	if (priv->panel.backlight)
		brightness = priv->panel.backlight->props.brightness;

	/* Init commands run in LP mode per panel specification */
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	/* Enable Lvl1 key, DSC compression, and VESA DSC 1.1 PPS before Sleep Out */
	drm_dsc_pps_payload_pack(&pps, &priv->dsc);
	s6e3hab_key1_on(&ctx);
	s6e3hab_key2_on(&ctx);
	mipi_dsi_compression_mode_multi(&ctx, true);
	mipi_dsi_picture_parameter_set_multi(&ctx, &pps);
	s6e3hab_key2_off(&ctx);

	/* Pre-sleep-out IP setup: MCA, A-sync (Lvl3 stays open until after Sleep Out), DIA */
	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0xa9, 0x96);
	s6e3hab_gen_seq_multi(&ctx, 0x96,
			      0x08, 0xd9, 0x54, 0x00, 0x00, 0x8e, 0x55);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x28, 0x98);
	s6e3hab_gen_seq_multi(&ctx, 0x98,
			      0x00, 0x8f, 0x00, 0xab, 0x55);
	s6e3hab_key2_off(&ctx);

	s6e3hab_key3_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x06, 0xf3);
	s6e3hab_gen_seq_multi(&ctx, 0xf3, 0x00);

	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x73, 0x91);
	s6e3hab_gen_seq_multi(&ctx, 0x91, 0x01, 0xf9);
	s6e3hab_key2_off(&ctx);

	/* Sleep Out */
	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 10);

	/* Post-sleep-out LTPS trim */
	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x25, 0xcb);
	s6e3hab_gen_seq_multi(&ctx, 0xcb, 0xc6);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x27, 0xcb);
	s6e3hab_gen_seq_multi(&ctx, 0xcb, 0xd6);
	s6e3hab_key2_off(&ctx);
	mipi_dsi_msleep(&ctx, 10);

	/*
	 * Do not switch flash select (0xFE = 0x12 for mAFPC) without running
	 * the mAFPC upload and restoring 0xFE = 0x10; leaving flash select at
	 * its default lets the DDI complete POC/OTP load (RDDPM bit 0 = 1)
	 * so REAL DISPON (bit 1) activates on Display On.
	 */

	/* Close Lvl3 opened in A-sync pre-setup and complete 130ms Sleep Out wait */
	s6e3hab_key3_off(&ctx);
	mipi_dsi_msleep(&ctx, 130);

	/* SSD improve for 120Hz High-Speed mode */
	if (mode->is_hs) {
		s6e3hab_key2_on(&ctx);
		s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x0c, 0xef);
		s6e3hab_gen_seq_multi(&ctx, 0xef, 0x46);
		s6e3hab_key2_off(&ctx);
	}

	/* Resolution window (CASET / PASET) and DDI scaler setup */
	{
		const u8 caset_cmd[5] = {
			MIPI_DCS_SET_COLUMN_ADDRESS,
			mode->caset[0], mode->caset[1],
			mode->caset[2], mode->caset[3],
		};
		const u8 paset_cmd[5] = {
			MIPI_DCS_SET_PAGE_ADDRESS,
			mode->paset[0], mode->paset[1],
			mode->paset[2], mode->paset[3],
		};

		s6e3hab_key2_on(&ctx);
		s6e3hab_gen_write_multi(&ctx, caset_cmd, sizeof(caset_cmd));
		s6e3hab_gen_write_multi(&ctx, paset_cmd, sizeof(paset_cmd));
		s6e3hab_gen_write_multi(&ctx, mode->scaler, mode->scaler_len);
		s6e3hab_key2_off(&ctx);
	}

	/* TE Vsync ON */
	s6e3hab_gen_seq_multi(&ctx, MIPI_DCS_SET_TEAR_ON, 0x00);

	/* TE Latency & TSP HSYNC Enable */
	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb9,
			      0x00, 0xc0, 0x81, 0x09, 0x00,
			      0x00, 0x00, 0x11, 0x03);
	s6e3hab_key2_off(&ctx);

	/* ERR_FG (VLIN monitoring on) */
	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xed, 0x06, 0x4c);
	s6e3hab_key2_off(&ctx);

	/* ISC enable */
	s6e3hab_key2_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x08, 0xf6);
	s6e3hab_gen_seq_multi(&ctx, 0xf6, 0x40);
	s6e3hab_key2_off(&ctx);

	/* Base Gamma 2.2 (unity CAh over OTP C8h), AOR, ELVSS, DBV, VINT, ACL, IRC, F7 */
	s6e3hab_key2_on(&ctx);
	s6e3hab_key3_on(&ctx);
	s6e3hab_gen_seq_multi(&ctx, 0xca,
			      0x2a, 0x00, 0x00, 0x00,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x80, 0x80, 0x80,
			      0x99, 0x90, 0x00);
	s6e3hab_gen_seq_multi(&ctx, 0xb1, 0x01, 0xe4);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x06, 0xb1);
	if (mode->is_hs)
		s6e3hab_gen_seq_multi(&ctx, 0xb1, 0x40);
	else
		s6e3hab_gen_seq_multi(&ctx, 0xb1, 0x80);
	s6e3hab_gen_seq_multi(&ctx, 0xb5, 0x19, 0xdc, 0x16);
	s6e3hab_gen_seq_multi(&ctx, 0x6a, 0x07, 0xff, 0x01);
	s6e3hab_gen_seq_multi(&ctx, 0xf4, 0x30, 0x02, 0x2b, 0x6b, 0x23);
	s6e3hab_gen_seq_multi(&ctx, 0xb4,
			      0x00, 0x44, 0x80, 0x65, 0x26, 0x26);
	s6e3hab_gen_seq_multi(&ctx, 0x55, 0x00);
	s6e3hab_gen_seq_multi(&ctx, 0xb0, 0x0a, 0x92);
	s6e3hab_gen_seq_multi(&ctx, 0x92,
			      0x27, 0x65, 0xff, 0x01, 0x00, 0x80, 0x00, 0x00,
			      0x00, 0x00, 0x00, 0x8a, 0x94, 0x06, 0x09, 0x09,
			      0x09, 0x24, 0x24, 0x24, 0x30, 0x30, 0x30, 0x39,
			      0x39, 0x39, 0x3c, 0x3c, 0x3c, 0x92, 0xc7, 0xa4,
			      0x18);
	s6e3hab_gen_seq_multi(&ctx, 0x53, 0x00);
	s6e3hab_gen_seq_multi(&ctx, 0xf7, 0x0f);
	s6e3hab_key3_off(&ctx);
	s6e3hab_key2_off(&ctx);
	s6e3hab_key1_off(&ctx);

	/* Read panel ID and ELVSS OTP once OTP reload has completed */
	if (!ctx.accum_err)
		s6e3hab_read_panel_info(priv);

	/* FFC for 1157 Mbps MIPI link (depends on panel oscillator revision) */
	s6e3hab_key3_on(&ctx);
	if (priv->rev == S6E3HAB_REV_B || priv->rev == S6E3HAB_REV_C)
		s6e3hab_gen_seq_multi(&ctx, 0xc5,
				      0x11, 0x08, 0x50,
				      0x2f, 0xcb, 0x2f, 0xcb);
	else
		s6e3hab_gen_seq_multi(&ctx, 0xc5,
				      0x11, 0x08, 0x50,
				      0x35, 0x61, 0x35, 0x61);
	s6e3hab_key3_off(&ctx);

	/* Program LTPS, VRR refresh/OSC/VFP, brightness, and F7 latch */
	s6e3hab_write_vrr_and_ltps(&ctx, priv, mode, brightness);

	return ctx.accum_err;
}

static int s6e3hab_prepare(struct drm_panel *panel)
{
	struct s6e3hab *priv = to_s6e3hab(panel);
	const struct s6e3hab_mode *mode;
	int ret;

	mutex_lock(&priv->lock);

	ret = regulator_bulk_enable(ARRAY_SIZE(s6e3hab_supplies), priv->supplies);
	if (ret < 0)
		goto out_unlock;

	/* Post-VCI settle time (10ms) before reset sequence */
	usleep_range(10000, 11000);
	s6e3hab_reset(priv);

	priv->cur_mode = s6e3hab_get_active_mode(priv);
	mode = &s6e3hab_modes[priv->cur_mode];

	ret = s6e3hab_on(priv, mode);
	if (ret < 0) {
		gpiod_set_value_cansleep(priv->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(s6e3hab_supplies), priv->supplies);
		goto out_unlock;
	}

	priv->prepared = true;

out_unlock:
	mutex_unlock(&priv->lock);
	return ret;
}

static int s6e3hab_enable(struct drm_panel *panel)
{
	struct s6e3hab *priv = to_s6e3hab(panel);
	struct mipi_dsi_device *dsi = priv->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	mutex_lock(&priv->lock);
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	s6e3hab_key1_on(&ctx);
	mipi_dsi_dcs_set_display_on_multi(&ctx);
	s6e3hab_key1_off(&ctx);
	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	mutex_unlock(&priv->lock);

	return ctx.accum_err;
}

static int s6e3hab_disable(struct drm_panel *panel)
{
	struct s6e3hab *priv = to_s6e3hab(panel);
	struct mipi_dsi_multi_context ctx = { .dsi = priv->dsi };

	mutex_lock(&priv->lock);
	priv->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	s6e3hab_key1_on(&ctx);
	mipi_dsi_dcs_set_display_off_multi(&ctx);
	s6e3hab_key1_off(&ctx);

	s6e3hab_key1_on(&ctx);
	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	s6e3hab_key1_off(&ctx);

	mipi_dsi_msleep(&ctx, 160);
	mutex_unlock(&priv->lock);

	return ctx.accum_err;
}

static int s6e3hab_unprepare(struct drm_panel *panel)
{
	struct s6e3hab *priv = to_s6e3hab(panel);
	int ret;

	mutex_lock(&priv->lock);
	priv->prepared = false;

	gpiod_set_value_cansleep(priv->reset_gpio, 1);
	usleep_range(5000, 6000);

	ret = regulator_bulk_disable(ARRAY_SIZE(s6e3hab_supplies), priv->supplies);
	mutex_unlock(&priv->lock);

	return ret;
}

static int s6e3hab_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	struct s6e3hab *priv = to_s6e3hab(panel);
	unsigned int i;
	int count = 0;

	priv->connector = connector;

	for (i = 0; i < ARRAY_SIZE(s6e3hab_modes); i++) {
		struct drm_display_mode *mode;

		mode = drm_mode_duplicate(connector->dev, &s6e3hab_modes[i].mode);
		if (!mode)
			return -ENOMEM;

		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
		count++;
	}

	connector->display_info.width_mm = s6e3hab_modes[0].mode.width_mm;
	connector->display_info.height_mm = s6e3hab_modes[0].mode.height_mm;

	return count;
}

static const struct drm_panel_funcs s6e3hab_panel_funcs = {
	.prepare = s6e3hab_prepare,
	.enable = s6e3hab_enable,
	.disable = s6e3hab_disable,
	.unprepare = s6e3hab_unprepare,
	.get_modes = s6e3hab_get_modes,
};

static int s6e3hab_bl_update_status(struct backlight_device *bl)
{
	struct s6e3hab *priv = bl_get_data(bl);
	struct mipi_dsi_multi_context ctx = { .dsi = priv->dsi };
	unsigned int brightness = backlight_get_brightness(bl);

	mutex_lock(&priv->lock);
	if (!priv->prepared || backlight_is_blank(bl)) {
		mutex_unlock(&priv->lock);
		return 0;
	}

	priv->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;

	s6e3hab_key2_on(&ctx);
	s6e3hab_key3_on(&ctx);
	s6e3hab_write_brightness_regs(&ctx, priv,
				      &s6e3hab_modes[priv->cur_mode],
				      brightness);
	s6e3hab_gen_seq_multi(&ctx, 0xf7, 0x0f);
	s6e3hab_key3_off(&ctx);
	s6e3hab_key2_off(&ctx);

	mutex_unlock(&priv->lock);

	return ctx.accum_err;
}

static const struct backlight_ops s6e3hab_bl_ops = {
	.update_status = s6e3hab_bl_update_status,
};

static int s6e3hab_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.brightness = S6E3HAB_DEFAULT_BRIGHTNESS,
		.max_brightness = S6E3HAB_MAX_BRIGHTNESS,
	};
	struct s6e3hab *priv;
	int ret;

	priv = devm_drm_panel_alloc(dev, struct s6e3hab, panel,
				    &s6e3hab_panel_funcs,
				    DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(priv))
		return PTR_ERR(priv);

	mutex_init(&priv->lock);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(s6e3hab_supplies),
					    s6e3hab_supplies, &priv->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	/* Keep bootloader reset state intact until prepare() takes over */
	priv->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(priv->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->reset_gpio),
				     "Failed to get reset-gpios\n");

	priv->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, priv);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS;

	priv->panel.backlight = devm_backlight_device_register(dev, dev_name(dev),
							       dev, priv,
							       &s6e3hab_bl_ops,
							       &bl_props);
	if (IS_ERR(priv->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(priv->panel.backlight),
				     "Failed to register backlight\n");

	priv->panel.prepare_prev_first = true;

	ret = devm_drm_panel_add(dev, &priv->panel);
	if (ret < 0)
		return ret;

	/* Default DSC config for preferred WQHD+@60Hz mode; callback updates per mode */
	s6e3hab_fill_dsc(&priv->dsc, &s6e3hab_modes[0]);
	dsi->dsc = &priv->dsc;
	dsi->get_dsc_config = s6e3hab_get_dsc_config;

	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");

	return 0;
}

static const struct of_device_id s6e3hab_of_match[] = {
	{ .compatible = "samsung,s6e3hab-amb677ty01" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s6e3hab_of_match);

static struct mipi_dsi_driver s6e3hab_driver = {
	.probe = s6e3hab_probe,
	.driver = {
		.name = "panel-samsung-s6e3hab",
		.of_match_table = s6e3hab_of_match,
	},
};
module_mipi_dsi_driver(s6e3hab_driver);

MODULE_AUTHOR("y2q mainline contributors");
MODULE_DESCRIPTION("DRM driver for Samsung S6E3HAB AMB677TY01 AMOLED DSI panel");
MODULE_LICENSE("GPL");
