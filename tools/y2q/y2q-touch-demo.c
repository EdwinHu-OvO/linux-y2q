// SPDX-License-Identifier: GPL-2.0-only
/*
 * y2q-touch-demo.c - Samsung engineering-menu (*#0*#) style DRM/KMS + evdev
 * touchscreen diagnostic demo for Samsung Galaxy S20+ (y2q / S6SY791).
 *
 * Features:
 *  - Direct double-buffered DRM/KMS dumb-buffer fullscreen display (60/120 Hz)
 *  - Samsung *#0*#-style edge + X-diagonal touch coverage grid
 *  - Real-time 10-point multi-touch crosshairs, contact ellipses, pressure & trails
 *  - Live engineering HUD: IC/FW/channels/IRQ from s6sy761 sysfs, report rate (Hz),
 *    frame delta (ms), raw vs screen coordinates, major/minor/pressure & velocity
 *  - On-screen touch buttons (CLEAR / RESET / GRID / ROT / EXIT) + physical keys
 *    (Vol+ clear, Vol- toggle grid, Power or Ctrl-C exit)
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#define MAX_SLOTS       10
#define MAX_TRAIL_SEGS  8192
#define MAX_GRID_CELLS  256
#define MAX_KEYS        8
#define MAX_BUTTONS     5

/* Compact 8x8 ASCII bitmap font (32..126), MSB = leftmost pixel */
static const uint8_t font8x8[95][8] = {
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
	{0x18,0x3c,0x3c,0x18,0x18,0x00,0x18,0x00}, /* '!' */
	{0x6c,0x6c,0x24,0x00,0x00,0x00,0x00,0x00}, /* '"' */
	{0x6c,0xfe,0x6c,0x6c,0xfe,0x6c,0x00,0x00}, /* '#' */
	{0x18,0x7e,0xc0,0x7c,0x06,0xfc,0x18,0x00}, /* '$' */
	{0xc6,0xcc,0x18,0x30,0x66,0xc6,0x00,0x00}, /* '%' */
	{0x38,0x6c,0x38,0x76,0xdc,0xcc,0x76,0x00}, /* '&' */
	{0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, /* ''' */
	{0x0c,0x18,0x30,0x30,0x30,0x18,0x0c,0x00}, /* '(' */
	{0x30,0x18,0x0c,0x0c,0x0c,0x18,0x30,0x00}, /* ')' */
	{0x00,0x66,0x3c,0xff,0x3c,0x66,0x00,0x00}, /* '*' */
	{0x00,0x18,0x18,0x7e,0x18,0x18,0x00,0x00}, /* '+' */
	{0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, /* ',' */
	{0x00,0x00,0x00,0x7e,0x00,0x00,0x00,0x00}, /* '-' */
	{0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, /* '.' */
	{0x06,0x0c,0x18,0x30,0x60,0xc0,0x80,0x00}, /* '/' */
	{0x7c,0xc6,0xce,0xd6,0xe6,0xc6,0x7c,0x00}, /* '0' */
	{0x18,0x38,0x18,0x18,0x18,0x18,0x7e,0x00}, /* '1' */
	{0x7c,0xc6,0x06,0x1c,0x30,0x60,0xfe,0x00}, /* '2' */
	{0x7c,0xc6,0x06,0x3c,0x06,0xc6,0x7c,0x00}, /* '3' */
	{0x1c,0x3c,0x6c,0xcc,0xfe,0x0c,0x0c,0x00}, /* '4' */
	{0xfe,0xc0,0xfc,0x06,0x06,0xc6,0x7c,0x00}, /* '5' */
	{0x38,0x60,0xc0,0xfc,0xc6,0xc6,0x7c,0x00}, /* '6' */
	{0xfe,0xc6,0x0c,0x18,0x30,0x30,0x30,0x00}, /* '7' */
	{0x7c,0xc6,0xc6,0x7c,0xc6,0xc6,0x7c,0x00}, /* '8' */
	{0x7c,0xc6,0xc6,0x7e,0x06,0x0c,0x78,0x00}, /* '9' */
	{0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00}, /* ':' */
	{0x00,0x18,0x18,0x00,0x18,0x18,0x30,0x00}, /* ';' */
	{0x06,0x0c,0x18,0x30,0x18,0x0c,0x06,0x00}, /* '<' */
	{0x00,0x00,0x7e,0x00,0x7e,0x00,0x00,0x00}, /* '=' */
	{0x60,0x30,0x18,0x0c,0x18,0x30,0x60,0x00}, /* '>' */
	{0x7c,0xc6,0x0c,0x18,0x18,0x00,0x18,0x00}, /* '?' */
	{0x7c,0xc6,0xde,0xde,0xdc,0xc0,0x7c,0x00}, /* '@' */
	{0x38,0x6c,0xc6,0xc6,0xfe,0xc6,0xc6,0x00}, /* 'A' */
	{0xfc,0xc6,0xc6,0xfc,0xc6,0xc6,0xfc,0x00}, /* 'B' */
	{0x7c,0xc6,0xc0,0xc0,0xc0,0xc6,0x7c,0x00}, /* 'C' */
	{0xf8,0xcc,0xc6,0xc6,0xc6,0xcc,0xf8,0x00}, /* 'D' */
	{0xfe,0xc0,0xc0,0xf8,0xc0,0xc0,0xfe,0x00}, /* 'E' */
	{0xfe,0xc0,0xc0,0xf8,0xc0,0xc0,0xc0,0x00}, /* 'F' */
	{0x7c,0xc6,0xc0,0xce,0xc6,0xc6,0x7e,0x00}, /* 'G' */
	{0xc6,0xc6,0xc6,0xfe,0xc6,0xc6,0xc6,0x00}, /* 'H' */
	{0x7e,0x18,0x18,0x18,0x18,0x18,0x7e,0x00}, /* 'I' */
	{0x1e,0x06,0x06,0x06,0xc6,0xc6,0x7c,0x00}, /* 'J' */
	{0xc6,0xcc,0xd8,0xf0,0xd8,0xcc,0xc6,0x00}, /* 'K' */
	{0xc0,0xc0,0xc0,0xc0,0xc0,0xc0,0xfe,0x00}, /* 'L' */
	{0xc6,0xee,0xfe,0xd6,0xc6,0xc6,0xc6,0x00}, /* 'M' */
	{0xc6,0xe6,0xf6,0xde,0xce,0xc6,0xc6,0x00}, /* 'N' */
	{0x7c,0xc6,0xc6,0xc6,0xc6,0xc6,0x7c,0x00}, /* 'O' */
	{0xfc,0xc6,0xc6,0xfc,0xc0,0xc0,0xc0,0x00}, /* 'P' */
	{0x7c,0xc6,0xc6,0xc6,0xd6,0xde,0x7c,0x06}, /* 'Q' */
	{0xfc,0xc6,0xc6,0xfc,0xd8,0xcc,0xc6,0x00}, /* 'R' */
	{0x7c,0xc6,0xc0,0x7c,0x06,0xc6,0x7c,0x00}, /* 'S' */
	{0xfe,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, /* 'T' */
	{0xc6,0xc6,0xc6,0xc6,0xc6,0xc6,0x7c,0x00}, /* 'U' */
	{0xc6,0xc6,0xc6,0xc6,0x6c,0x38,0x10,0x00}, /* 'V' */
	{0xc6,0xc6,0xc6,0xd6,0xfe,0xee,0xc6,0x00}, /* 'W' */
	{0xc6,0x6c,0x38,0x38,0x6c,0xc6,0xc6,0x00}, /* 'X' */
	{0xc6,0xc6,0x6c,0x38,0x18,0x18,0x18,0x00}, /* 'Y' */
	{0xfe,0x0c,0x18,0x30,0x60,0xc0,0xfe,0x00}, /* 'Z' */
	{0x3c,0x30,0x30,0x30,0x30,0x30,0x3c,0x00}, /* '[' */
	{0xc0,0x60,0x30,0x18,0x0c,0x06,0x02,0x00}, /* '\' */
	{0x3c,0x0c,0x0c,0x0c,0x0c,0x0c,0x3c,0x00}, /* ']' */
	{0x10,0x38,0x6c,0xc6,0x00,0x00,0x00,0x00}, /* '^' */
	{0x00,0x00,0x00,0x00,0x00,0x00,0xfe,0x00}, /* '_' */
	{0x30,0x18,0x0c,0x00,0x00,0x00,0x00,0x00}, /* '`' */
	{0x00,0x00,0x78,0x0c,0x7c,0xcc,0x76,0x00}, /* 'a' */
	{0xc0,0xc0,0xfc,0xc6,0xc6,0xc6,0xfc,0x00}, /* 'b' */
	{0x00,0x00,0x7c,0xc6,0xc0,0xc6,0x7c,0x00}, /* 'c' */
	{0x06,0x06,0x7e,0xc6,0xc6,0xc6,0x7e,0x00}, /* 'd' */
	{0x00,0x00,0x7c,0xc6,0xfe,0xc0,0x7c,0x00}, /* 'e' */
	{0x1c,0x30,0x7c,0x30,0x30,0x30,0x30,0x00}, /* 'f' */
	{0x00,0x00,0x7e,0xc6,0xc6,0x7e,0x06,0x7c}, /* 'g' */
	{0xc0,0xc0,0xfc,0xc6,0xc6,0xc6,0xc6,0x00}, /* 'h' */
	{0x18,0x00,0x38,0x18,0x18,0x18,0x3c,0x00}, /* 'i' */
	{0x0c,0x00,0x1c,0x0c,0x0c,0x0c,0xcc,0x78}, /* 'j' */
	{0xc0,0xc0,0xcc,0xd8,0xf0,0xd8,0xcc,0x00}, /* 'k' */
	{0x38,0x18,0x18,0x18,0x18,0x18,0x3c,0x00}, /* 'l' */
	{0x00,0x00,0xec,0xfe,0xd6,0xc6,0xc6,0x00}, /* 'm' */
	{0x00,0x00,0xfc,0xc6,0xc6,0xc6,0xc6,0x00}, /* 'n' */
	{0x00,0x00,0x7c,0xc6,0xc6,0xc6,0x7c,0x00}, /* 'o' */
	{0x00,0x00,0xfc,0xc6,0xc6,0xfc,0xc0,0xc0}, /* 'p' */
	{0x00,0x00,0x7e,0xc6,0xc6,0x7e,0x06,0x06}, /* 'q' */
	{0x00,0x00,0xdc,0xe6,0xc0,0xc0,0xc0,0x00}, /* 'r' */
	{0x00,0x00,0x7e,0xc0,0x7c,0x06,0xfc,0x00}, /* 's' */
	{0x30,0x30,0x7c,0x30,0x30,0x34,0x18,0x00}, /* 't' */
	{0x00,0x00,0xc6,0xc6,0xc6,0xc6,0x7e,0x00}, /* 'u' */
	{0x00,0x00,0xc6,0xc6,0x6c,0x38,0x10,0x00}, /* 'v' */
	{0x00,0x00,0xc6,0xd6,0xfe,0xee,0x44,0x00}, /* 'w' */
	{0x00,0x00,0xc6,0x6c,0x38,0x6c,0xc6,0x00}, /* 'x' */
	{0x00,0x00,0xc6,0xc6,0xc6,0x7e,0x06,0x7c}, /* 'y' */
	{0x00,0x00,0xfe,0x0c,0x38,0x60,0xfe,0x00}, /* 'z' */
	{0x0e,0x18,0x18,0x70,0x18,0x18,0x0e,0x00}, /* '{' */
	{0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, /* '|' */
	{0x70,0x18,0x18,0x0e,0x18,0x18,0x70,0x00}, /* '}' */
	{0x76,0xdc,0x00,0x00,0x00,0x00,0x00,0x00}, /* '~' */
};

static const uint32_t slot_colors[MAX_SLOTS] = {
	0x0000E5FF, /* S0 Cyan */
	0x00FFD600, /* S1 Yellow */
	0x00FF4081, /* S2 Pink/Magenta */
	0x0076FF03, /* S3 Lime */
	0x00FF9100, /* S4 Orange */
	0x00B388FF, /* S5 Violet */
	0x001DE9B6, /* S6 Teal */
	0x00FF5252, /* S7 Coral Red */
	0x0040C4FF, /* S8 Sky Blue */
	0x00FFFFFF, /* S9 White */
};

struct drm_fb_buf {
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint64_t size;
	uint32_t *map;
};

struct kms_ctx {
	int fd;
	uint32_t conn_id;
	uint32_t crtc_id;
	struct drm_mode_modeinfo mode;
	struct drm_mode_crtc saved_crtc;
	bool has_saved_crtc;
	struct drm_fb_buf bufs[2];
	int front;
	bool flip_pending;
	double flip_ts;
	int width;
	int height;
	int refresh;
};

struct touch_slot {
	bool active;
	int32_t tracking_id;
	int32_t raw_x, raw_y;
	int32_t scr_x, scr_y;
	int32_t prev_x, prev_y;
	bool has_prev;
	int32_t major, minor, pressure;
	double velocity_px_s;
	double last_ts;
};

struct trail_seg {
	int16_t x0, y0, x1, y1;
	uint8_t slot;
};

struct grid_cell {
	int x, y, w, h;
	bool hit;
};

struct ui_button {
	int x, y, w, h;
	const char *label;
	int action; /* 0=clear, 1=reset, 2=grid, 3=rot, 4=exit */
};

struct ic_telemetry {
	char chip[32];
	char devid[16];
	char ic_devid[24];
	char fw_ver[24];
	char para_ver[24];
	char channels[16];
	char boot_status[16];
	char fw_integrity[16];
	long long irq_count;
	long long event_count;
	char sysfs_path[256];
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static double now_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* --- Drawing helpers (32-bit XRGB8888) --- */

static inline void put_px(uint32_t *fb, int stride_px, int w, int h,
			  int x, int y, uint32_t col)
{
	if ((unsigned)x < (unsigned)w && (unsigned)y < (unsigned)h)
		fb[y * stride_px + x] = col;
}

static void fill_rect(uint32_t *fb, int stride_px, int w, int h,
		      int rx, int ry, int rw, int rh, uint32_t col)
{
	int x0 = rx < 0 ? 0 : rx;
	int y0 = ry < 0 ? 0 : ry;
	int x1 = rx + rw > w ? w : rx + rw;
	int y1 = ry + rh > h ? h : ry + rh;

	for (int y = y0; y < y1; y++) {
		uint32_t *row = fb + y * stride_px;
		for (int x = x0; x < x1; x++)
			row[x] = col;
	}
}

static void blend_rect(uint32_t *fb, int stride_px, int w, int h,
		       int rx, int ry, int rw, int rh, uint32_t col, int alpha255)
{
	int x0 = rx < 0 ? 0 : rx;
	int y0 = ry < 0 ? 0 : ry;
	int x1 = rx + rw > w ? w : rx + rw;
	int y1 = ry + rh > h ? h : ry + rh;
	int inv = 255 - alpha255;
	int sr = (col >> 16) & 0xff;
	int sg = (col >> 8) & 0xff;
	int sb = col & 0xff;

	for (int y = y0; y < y1; y++) {
		uint32_t *row = fb + y * stride_px;
		for (int x = x0; x < x1; x++) {
			uint32_t d = row[x];
			int r = (sr * alpha255 + ((d >> 16) & 0xff) * inv) >> 8;
			int g = (sg * alpha255 + ((d >> 8) & 0xff) * inv) >> 8;
			int b = (sb * alpha255 + (d & 0xff) * inv) >> 8;
			row[x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
		}
	}
}

static void draw_rect_outline(uint32_t *fb, int stride_px, int w, int h,
			      int rx, int ry, int rw, int rh, int thick, uint32_t col)
{
	fill_rect(fb, stride_px, w, h, rx, ry, rw, thick, col);
	fill_rect(fb, stride_px, w, h, rx, ry + rh - thick, rw, thick, col);
	fill_rect(fb, stride_px, w, h, rx, ry, thick, rh, col);
	fill_rect(fb, stride_px, w, h, rx + rw - thick, ry, thick, rh, col);
}

static void draw_line(uint32_t *fb, int stride_px, int w, int h,
		      int x0, int y0, int x1, int y1, int radius, uint32_t col)
{
	int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
	int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
	int err = dx + dy;

	for (;;) {
		if (radius <= 0)
			put_px(fb, stride_px, w, h, x0, y0, col);
		else
			fill_rect(fb, stride_px, w, h, x0 - radius, y0 - radius,
				  radius * 2 + 1, radius * 2 + 1, col);
		if (x0 == x1 && y0 == y1)
			break;
		int e2 = 2 * err;
		if (e2 >= dy) { err += dy; x0 += sx; }
		if (e2 <= dx) { err += dx; y0 += sy; }
	}
}

static void draw_circle_outline(uint32_t *fb, int stride_px, int w, int h,
				int cx, int cy, int r, int thick, uint32_t col)
{
	if (r < 2)
		r = 2;
	int r_out2 = (r + thick) * (r + thick);
	int r_in2 = (r - thick > 0) ? (r - thick) * (r - thick) : 0;
	int y0 = cy - r - thick < 0 ? 0 : cy - r - thick;
	int y1 = cy + r + thick >= h ? h - 1 : cy + r + thick;
	int x0 = cx - r - thick < 0 ? 0 : cx - r - thick;
	int x1 = cx + r + thick >= w ? w - 1 : cx + r + thick;

	for (int y = y0; y <= y1; y++) {
		int dy = y - cy;
		int dy2 = dy * dy;
		uint32_t *row = fb + y * stride_px;
		for (int x = x0; x <= x1; x++) {
			int dx = x - cx;
			int d2 = dx * dx + dy2;
			if (d2 <= r_out2 && d2 >= r_in2)
				row[x] = col;
		}
	}
}

static void draw_ellipse_outline(uint32_t *fb, int stride_px, int w, int h,
				 int cx, int cy, int rx, int ry, int thick, uint32_t col)
{
	if (rx < 12) rx = 12;
	if (ry < 12) ry = 12;
	if (rx > 240) rx = 240;
	if (ry > 240) ry = 240;
	int steps = (rx + ry) * 2;
	if (steps < 48) steps = 48;
	if (steps > 360) steps = 360;
	for (int i = 0; i < steps; i++) {
		double a = (2.0 * M_PI * i) / steps;
		int px = cx + (int)(cos(a) * rx);
		int py = cy + (int)(sin(a) * ry);
		fill_rect(fb, stride_px, w, h, px - thick / 2, py - thick / 2,
			  thick, thick, col);
	}
}

static void draw_char(uint32_t *fb, int stride_px, int w, int h,
		      int x, int y, char c, int scale, uint32_t col)
{
	if (c < 32 || c > 126)
		c = '?';
	const uint8_t *glyph = font8x8[c - 32];
	for (int gy = 0; gy < 8; gy++) {
		uint8_t bits = glyph[gy];
		if (!bits)
			continue;
		for (int gx = 0; gx < 8; gx++) {
			if (bits & (0x80u >> gx))
				fill_rect(fb, stride_px, w, h,
					  x + gx * scale, y + gy * scale,
					  scale, scale, col);
		}
	}
}

static void draw_text(uint32_t *fb, int stride_px, int w, int h,
		      int x, int y, const char *s, int scale, uint32_t col)
{
	int cx = x;
	for (; *s; s++) {
		draw_char(fb, stride_px, w, h, cx, y, *s, scale, col);
		cx += 8 * scale;
	}
}

/* --- DRM/KMS helpers (zero external libdrm dependency) --- */

static int drm_create_dumb(struct kms_ctx *ctx, struct drm_fb_buf *b)
{
	struct drm_mode_create_dumb creq = {
		.width = (uint32_t)ctx->width,
		.height = (uint32_t)ctx->height,
		.bpp = 32,
	};
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		return -errno;
	b->handle = creq.handle;
	b->pitch = creq.pitch;
	b->size = creq.size;

	struct drm_mode_fb_cmd fbcmd = {
		.width = (uint32_t)ctx->width,
		.height = (uint32_t)ctx->height,
		.pitch = b->pitch,
		.bpp = 32,
		.depth = 24,
		.handle = b->handle,
	};
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_ADDFB, &fbcmd) < 0)
		return -errno;
	b->fb_id = fbcmd.fb_id;

	struct drm_mode_map_dumb mreq = { .handle = b->handle };
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
		return -errno;
	b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		      ctx->fd, (off_t)mreq.offset);
	if (b->map == MAP_FAILED) {
		b->map = NULL;
		return -errno;
	}
	memset(b->map, 0, b->size);
	return 0;
}

static void drm_destroy_dumb(struct kms_ctx *ctx, struct drm_fb_buf *b)
{
	if (b->map)
		munmap(b->map, b->size);
	if (b->fb_id)
		ioctl(ctx->fd, DRM_IOCTL_MODE_RMFB, &b->fb_id);
	if (b->handle) {
		struct drm_mode_destroy_dumb dreq = { .handle = b->handle };
		ioctl(ctx->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
	memset(b, 0, sizeof(*b));
}

static int drm_init(struct kms_ctx *ctx, const char *dev_path,
		    int req_w, int req_h, int req_hz)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = open(dev_path, O_RDWR | O_CLOEXEC);
	if (ctx->fd < 0) {
		fprintf(stderr, "open(%s) failed: %s\n", dev_path, strerror(errno));
		return -1;
	}

	struct drm_mode_card_res res = {0};
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		fprintf(stderr, "DRM GETRESOURCES failed: %s\n", strerror(errno));
		return -1;
	}

	uint32_t *conns = calloc(res.count_connectors ? res.count_connectors : 1, sizeof(uint32_t));
	uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, sizeof(uint32_t));
	uint32_t *encs  = calloc(res.count_encoders ? res.count_encoders : 1, sizeof(uint32_t));
	uint32_t *fbs   = calloc(res.count_fbs ? res.count_fbs : 1, sizeof(uint32_t));
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.crtc_id_ptr      = (uint64_t)(uintptr_t)crtcs;
	res.encoder_id_ptr   = (uint64_t)(uintptr_t)encs;
	res.fb_id_ptr        = (uint64_t)(uintptr_t)fbs;
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		free(conns); free(crtcs); free(encs); free(fbs);
		return -1;
	}

	bool found = false;
	for (uint32_t i = 0; i < res.count_connectors && !found; i++) {
		struct drm_mode_get_connector conn = { .connector_id = conns[i] };
		if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
			continue;
		if (conn.connection != 1 /* DRM_MODE_CONNECTED */ || conn.count_modes == 0)
			continue;

		struct drm_mode_modeinfo *modes = calloc(conn.count_modes, sizeof(*modes));
		uint32_t *c_encs = calloc(conn.count_encoders ? conn.count_encoders : 1, sizeof(uint32_t));
		uint32_t *props  = calloc(conn.count_props ? conn.count_props : 1, sizeof(uint32_t));
		uint64_t *pvals  = calloc(conn.count_props ? conn.count_props : 1, sizeof(uint64_t));
		conn.modes_ptr    = (uint64_t)(uintptr_t)modes;
		conn.encoders_ptr = (uint64_t)(uintptr_t)c_encs;
		conn.props_ptr    = (uint64_t)(uintptr_t)props;
		conn.prop_values_ptr = (uint64_t)(uintptr_t)pvals;

		if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) == 0 && conn.count_modes > 0) {
			ctx->conn_id = conn.connector_id;
			int pick = 0;
			if (req_w > 0 && req_h > 0) {
				for (uint32_t m = 0; m < conn.count_modes; m++) {
					if ((int)modes[m].hdisplay == req_w &&
					    (int)modes[m].vdisplay == req_h &&
					    (req_hz <= 0 || abs((int)modes[m].vrefresh - req_hz) <= 2)) {
						pick = (int)m;
						break;
					}
				}
			}
			ctx->mode = modes[pick];
			ctx->width = (int)ctx->mode.hdisplay;
			ctx->height = (int)ctx->mode.vdisplay;
			ctx->refresh = (int)ctx->mode.vrefresh;

			uint32_t enc_id = conn.encoder_id ? conn.encoder_id : (conn.count_encoders ? c_encs[0] : 0);
			if (enc_id) {
				struct drm_mode_get_encoder enc = { .encoder_id = enc_id };
				if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0) {
					if (enc.crtc_id) {
						ctx->crtc_id = enc.crtc_id;
					} else {
						for (uint32_t c = 0; c < res.count_crtcs; c++) {
							if (enc.possible_crtcs & (1u << c)) {
								ctx->crtc_id = crtcs[c];
								break;
							}
						}
					}
				}
			}
			if (!ctx->crtc_id && res.count_crtcs > 0)
				ctx->crtc_id = crtcs[0];
			found = (ctx->crtc_id != 0);
		}
		free(modes); free(c_encs); free(props); free(pvals);
	}
	free(conns); free(crtcs); free(encs); free(fbs);

	if (!found) {
		fprintf(stderr, "No connected DRM display/CRTC found\n");
		return -1;
	}

	ctx->saved_crtc.crtc_id = ctx->crtc_id;
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETCRTC, &ctx->saved_crtc) == 0)
		ctx->has_saved_crtc = true;

	if (drm_create_dumb(ctx, &ctx->bufs[0]) < 0 ||
	    drm_create_dumb(ctx, &ctx->bufs[1]) < 0) {
		fprintf(stderr, "Failed to allocate DRM dumb buffers\n");
		return -1;
	}

	struct drm_mode_crtc setc = {
		.crtc_id = ctx->crtc_id,
		.fb_id = ctx->bufs[0].fb_id,
		.set_connectors_ptr = (uint64_t)(uintptr_t)&ctx->conn_id,
		.count_connectors = 1,
		.mode = ctx->mode,
		.mode_valid = 1,
	};
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_SETCRTC, &setc) < 0) {
		fprintf(stderr, "DRM SETCRTC failed: %s\n", strerror(errno));
		return -1;
	}
	ctx->front = 0;
	return 0;
}

static void drm_present(struct kms_ctx *ctx, int back_idx)
{
	struct drm_mode_crtc_page_flip flip = {
		.crtc_id = ctx->crtc_id,
		.fb_id = ctx->bufs[back_idx].fb_id,
		.flags = DRM_MODE_PAGE_FLIP_EVENT,
	};
	if (ioctl(ctx->fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip) == 0) {
		ctx->flip_pending = true;
		ctx->flip_ts = now_sec();
		ctx->front = back_idx;
		return;
	}
	if (errno == EBUSY)
		return;
	struct drm_mode_crtc setc = {
		.crtc_id = ctx->crtc_id,
		.fb_id = ctx->bufs[back_idx].fb_id,
		.set_connectors_ptr = (uint64_t)(uintptr_t)&ctx->conn_id,
		.count_connectors = 1,
		.mode = ctx->mode,
		.mode_valid = 1,
	};
	ioctl(ctx->fd, DRM_IOCTL_MODE_SETCRTC, &setc);
	ctx->front = back_idx;
}

static void drm_drain_events(struct kms_ctx *ctx)
{
	char buf[1024];
	ssize_t len = read(ctx->fd, buf, sizeof(buf));
	if (len <= 0)
		return;
	ssize_t off = 0;
	while (off + (ssize_t)sizeof(struct drm_event) <= len) {
		struct drm_event *ev = (struct drm_event *)(buf + off);
		if (ev->length == 0 || off + (ssize_t)ev->length > len)
			break;
		if (ev->type == DRM_EVENT_FLIP_COMPLETE)
			ctx->flip_pending = false;
		off += (ssize_t)ev->length;
	}
}

static void drm_cleanup(struct kms_ctx *ctx)
{
	if (ctx->fd >= 0) {
		if (ctx->has_saved_crtc && ctx->saved_crtc.mode_valid) {
			ctx->saved_crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&ctx->conn_id;
			ctx->saved_crtc.count_connectors = 1;
			ioctl(ctx->fd, DRM_IOCTL_MODE_SETCRTC, &ctx->saved_crtc);
		}
		drm_destroy_dumb(ctx, &ctx->bufs[0]);
		drm_destroy_dumb(ctx, &ctx->bufs[1]);
		close(ctx->fd);
		ctx->fd = -1;
	}
}

/* --- Sysfs s6sy761/s6sy791 hardware telemetry --- */

static void find_ic_sysfs(struct ic_telemetry *ic)
{
	memset(ic, 0, sizeof(*ic));
	strcpy(ic->chip, "unknown");
	strcpy(ic->devid, "n/a");
	strcpy(ic->fw_ver, "n/a");
	strcpy(ic->para_ver, "n/a");
	strcpy(ic->channels, "n/a");
	strcpy(ic->boot_status, "n/a");
	strcpy(ic->fw_integrity, "n/a");

	DIR *d = opendir("/sys/bus/i2c/drivers/s6sy761");
	if (!d)
		return;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		char path[256];
		snprintf(path, sizeof(path), "/sys/bus/i2c/drivers/s6sy761/%s/ic_info", de->d_name);
		if (access(path, R_OK) == 0) {
			snprintf(ic->sysfs_path, sizeof(ic->sysfs_path), "%s", path);
			break;
		}
	}
	closedir(d);
}

static void refresh_ic_sysfs(struct ic_telemetry *ic)
{
	if (!ic->sysfs_path[0])
		return;
	FILE *f = fopen(ic->sysfs_path, "r");
	if (!f)
		return;
	char line[128];
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n');
		if (nl) *nl = '\0';
		char *eq = strchr(line, '=');
		if (!eq) continue;
		*eq++ = '\0';
		if (strcmp(line, "chip") == 0) snprintf(ic->chip, sizeof(ic->chip), "%s", eq);
		else if (strcmp(line, "devid") == 0) snprintf(ic->devid, sizeof(ic->devid), "%s", eq);
		else if (strcmp(line, "ic_device_id") == 0) snprintf(ic->ic_devid, sizeof(ic->ic_devid), "%s", eq);
		else if (strcmp(line, "fw_version") == 0) snprintf(ic->fw_ver, sizeof(ic->fw_ver), "%s", eq);
		else if (strcmp(line, "para_version") == 0) snprintf(ic->para_ver, sizeof(ic->para_ver), "%s", eq);
		else if (strcmp(line, "channels") == 0) snprintf(ic->channels, sizeof(ic->channels), "%s", eq);
		else if (strcmp(line, "boot_status") == 0) snprintf(ic->boot_status, sizeof(ic->boot_status), "%s", eq);
		else if (strcmp(line, "fw_integrity") == 0) snprintf(ic->fw_integrity, sizeof(ic->fw_integrity), "%s", eq);
		else if (strcmp(line, "irq_count") == 0) ic->irq_count = atoll(eq);
		else if (strcmp(line, "event_count") == 0) ic->event_count = atoll(eq);
	}
	fclose(f);
}

/* --- evdev auto-discovery --- */

static inline bool test_bit(const unsigned long *arr, int bit)
{
	return (arr[bit / (sizeof(unsigned long) * 8)] >>
		(bit % (sizeof(unsigned long) * 8))) & 1UL;
}

static int open_touch_device(const char *override_path, char *out_name, size_t name_sz,
			     int *key_fds, int *n_key_fds)
{
	int touch_fd = -1;
	int best_score = -1;
	*n_key_fds = 0;

	if (override_path) {
		touch_fd = open(override_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (touch_fd >= 0) {
			ioctl(touch_fd, EVIOCGNAME(name_sz), out_name);
			return touch_fd;
		}
		fprintf(stderr, "Failed to open %s: %s\n", override_path, strerror(errno));
		return -1;
	}

	for (int i = 0; i < 32; i++) {
		char path[64];
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;

		unsigned long evbits[4] = {0};
		unsigned long absbits[4] = {0};
		unsigned long keybits[16] = {0};
		char name[128] = "unknown";
		ioctl(fd, EVIOCGNAME(sizeof(name)), name);
		ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits);

		bool is_touch = false;
		if (test_bit(evbits, EV_ABS)) {
			ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);
			if (test_bit(absbits, ABS_MT_POSITION_X) &&
			    test_bit(absbits, ABS_MT_POSITION_Y)) {
				is_touch = true;
				int score = 1;
				if (strstr(name, "s6sy") || strstr(name, "sec_ts") || strstr(name, "touch"))
					score = 10;
				if (score > best_score) {
					if (touch_fd >= 0) close(touch_fd);
					touch_fd = fd;
					best_score = score;
					snprintf(out_name, name_sz, "%s (%s)", name, path);
					continue;
				}
			}
		}

		if (!is_touch && test_bit(evbits, EV_KEY) && *n_key_fds < MAX_KEYS) {
			ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
			if (test_bit(keybits, KEY_VOLUMEUP) ||
			    test_bit(keybits, KEY_VOLUMEDOWN) ||
			    test_bit(keybits, KEY_POWER)) {
				key_fds[(*n_key_fds)++] = fd;
				continue;
			}
		}

		close(fd);
	}
	return touch_fd;
}

/* --- Samsung *#0*# style grid builder --- */

static int build_engineering_grid(struct grid_cell *cells, int max_cells,
				  int w, int h, int cols, int rows)
{
	int n = 0;
	for (int r = 0; r < rows && n < max_cells; r++) {
		int y0 = (r * h) / rows;
		int y1 = ((r + 1) * h) / rows;
		for (int c = 0; c < cols && n < max_cells; c++) {
			int x0 = (c * w) / cols;
			int x1 = ((c + 1) * w) / cols;
			bool border = (r == 0 || r == rows - 1 || c == 0 || c == cols - 1);
			/* X-diagonals mapped proportionally across aspect ratio */
			double nr = (r + 0.5) / (double)rows;
			double nc = (c + 0.5) / (double)cols;
			bool diag1 = fabs(nr - nc) < (0.85 / (double)cols);
			bool diag2 = fabs(nr - (1.0 - nc)) < (0.85 / (double)cols);
			bool mid_cross = (r == rows / 2) || (c == cols / 2);

			if (border || diag1 || diag2 || mid_cross) {
				cells[n].x = x0;
				cells[n].y = y0;
				cells[n].w = x1 - x0;
				cells[n].h = y1 - y0;
				cells[n].hit = false;
				n++;
			}
		}
	}
	return n;
}

static void build_buttons(struct ui_button *btns, int w, int h, int grid_cols, int cell_h)
{
	int margin = (w / grid_cols) + 12;
	int gap = w / 80;
	int bw = (w - margin * 2 - gap * (MAX_BUTTONS - 1)) / MAX_BUTTONS;
	int bh = (cell_h * 7) / 10;
	if (bh < 72) bh = 72;
	int by = h - cell_h - bh - 16;

	const char *labels[MAX_BUTTONS] = { "CLEAR", "RESET", "GRID", "ROT", "EXIT" };
	for (int i = 0; i < MAX_BUTTONS; i++) {
		btns[i].x = margin + i * (bw + gap);
		btns[i].y = by;
		btns[i].w = bw;
		btns[i].h = bh;
		btns[i].label = labels[i];
		btns[i].action = i;
	}
}

static void map_raw_to_logical(int32_t raw_x, int32_t raw_y,
			       int32_t min_x, int32_t max_x,
			       int32_t min_y, int32_t max_y,
			       int pw, int ph, int rot_deg,
			       int32_t *lx, int32_t *ly)
{
	double nx = (max_x > min_x) ? (double)(raw_x - min_x) / (double)(max_x - min_x) : 0.0;
	double ny = (max_y > min_y) ? (double)(raw_y - min_y) / (double)(max_y - min_y) : 0.0;
	if (nx < 0.0) nx = 0.0;
	if (nx > 1.0) nx = 1.0;
	if (ny < 0.0) ny = 0.0;
	if (ny > 1.0) ny = 1.0;

	/* Physical framebuffer coordinates (verified 1:1 at 0 deg) */
	int32_t px = (int32_t)(nx * (double)(pw - 1) + 0.5);
	int32_t py = (int32_t)(ny * (double)(ph - 1) + 0.5);

	/* Exact inverse of blit_rotated() */
	switch (rot_deg) {
	case 90:
		*lx = py;
		*ly = (pw - 1) - px;
		break;
	case 180:
		*lx = (pw - 1) - px;
		*ly = (ph - 1) - py;
		break;
	case 270:
		*lx = (ph - 1) - py;
		*ly = px;
		break;
	default:
		*lx = px;
		*ly = py;
		break;
	}
}

static void blit_rotated(const uint32_t *canvas, int lw, int lh,
			 uint32_t *fb, int stride_px, int pw, int ph, int rot_deg)
{
	if (rot_deg == 0) {
		for (int y = 0; y < lh; y++)
			memcpy(fb + y * stride_px, canvas + y * lw, (size_t)lw * sizeof(uint32_t));
		return;
	}
	if (rot_deg == 180) {
		for (int y = 0; y < lh; y++) {
			const uint32_t *src = canvas + y * lw;
			uint32_t *dst = fb + ((ph - 1) - y) * stride_px;
			for (int x = 0; x < lw; x++)
				dst[(pw - 1) - x] = src[x];
		}
		return;
	}

	/* 32x32 cache-tiled blit for 90 deg CW and 270 deg CW */
	const int T = 32;
	if (rot_deg == 90) {
		for (int by = 0; by < lh; by += T) {
			int y_end = by + T < lh ? by + T : lh;
			for (int bx = 0; bx < lw; bx += T) {
				int x_end = bx + T < lw ? bx + T : lw;
				for (int y = by; y < y_end; y++) {
					const uint32_t *src = canvas + y * lw;
					int px = (pw - 1) - y;
					for (int x = bx; x < x_end; x++)
						fb[x * stride_px + px] = src[x];
				}
			}
		}
	} else {
		/* 270 deg CW (90 deg CCW) */
		for (int by = 0; by < lh; by += T) {
			int y_end = by + T < lh ? by + T : lh;
			for (int bx = 0; bx < lw; bx += T) {
				int x_end = bx + T < lw ? bx + T : lw;
				for (int y = by; y < y_end; y++) {
					const uint32_t *src = canvas + y * lw;
					for (int x = bx; x < x_end; x++)
						fb[((ph - 1) - x) * stride_px + y] = src[x];
				}
			}
		}
	}
}

static void apply_layout(int pw, int ph, int rot_deg,
			 int *lw, int *lh, int *grid_cols, int *grid_rows,
			 int *cell_h, struct grid_cell *grid, int *n_grid,
			 struct ui_button *btns)
{
	if (rot_deg == 90 || rot_deg == 270) {
		*lw = ph;
		*lh = pw;
		*grid_cols = 19;
		*grid_rows = 9;
	} else {
		*lw = pw;
		*lh = ph;
		*grid_cols = 9;
		*grid_rows = 19;
	}
	*cell_h = *lh / *grid_rows;
	*n_grid = build_engineering_grid(grid, MAX_GRID_CELLS,
					 *lw, *lh, *grid_cols, *grid_rows);
	build_buttons(btns, *lw, *lh, *grid_cols, *cell_h);
}

static void usage(const char *prog)
{
	printf("Usage: %s [--drm /dev/dri/card0] [--dev /dev/input/eventX] "
	       "[--mode WxH@R] [--seconds N]\n", prog);
}

int main(int argc, char **argv)
{
	const char *drm_path = "/dev/dri/card0";
	const char *ev_path = NULL;
	int req_w = 0, req_h = 0, req_hz = 0;
	int max_seconds = 0;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--drm") == 0 && i + 1 < argc)
			drm_path = argv[++i];
		else if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc)
			ev_path = argv[++i];
		else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc)
			sscanf(argv[++i], "%dx%d@%d", &req_w, &req_h, &req_hz);
		else if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc)
			max_seconds = atoi(argv[++i]);
		else {
			usage(argv[0]);
			return 1;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	struct kms_ctx drm;
	if (drm_init(&drm, drm_path, req_w, req_h, req_hz) < 0)
		return 1;

	char touch_name[160] = "NOT FOUND";
	int key_fds[MAX_KEYS];
	int n_key_fds = 0;
	int touch_fd = open_touch_device(ev_path, touch_name, sizeof(touch_name),
					 key_fds, &n_key_fds);
	if (touch_fd < 0) {
		fprintf(stderr, "No multi-touch input device found!\n");
		drm_cleanup(&drm);
		return 1;
	}

	int clkid = CLOCK_MONOTONIC;
	ioctl(touch_fd, EVIOCSCLOCKID, &clkid);

	struct input_absinfo abs_x = {0}, abs_y = {0}, abs_p = {0};
	ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
	ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
	ioctl(touch_fd, EVIOCGABS(ABS_MT_PRESSURE), &abs_p);
	if (abs_x.maximum <= abs_x.minimum) { abs_x.minimum = 0; abs_x.maximum = 4095; }
	if (abs_y.maximum <= abs_y.minimum) { abs_y.minimum = 0; abs_y.maximum = 4095; }

	struct ic_telemetry ic;
	find_ic_sysfs(&ic);
	refresh_ic_sysfs(&ic);

	printf("Y2Q_TOUCH_DEMO_START mode=%dx%d@%dHz dev=\"%s\" raw_x=%d..%d raw_y=%d..%d "
	       "ic=%s devid=%s fw=%s ch=%s\n",
	       drm.width, drm.height, drm.refresh, touch_name,
	       abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum,
	       ic.chip, ic.devid, ic.fw_ver, ic.channels);
	fflush(stdout);

	/* Logical canvas + layout (rotates together with touch coords on [ROT]) */
	int rot_deg = 0;
	int lw = drm.width, lh = drm.height;
	int grid_cols = 9, grid_rows = 19, cell_h = 0, n_grid = 0;
	struct grid_cell grid[MAX_GRID_CELLS];
	struct ui_button btns[MAX_BUTTONS];
	apply_layout(drm.width, drm.height, rot_deg,
		     &lw, &lh, &grid_cols, &grid_rows, &cell_h,
		     grid, &n_grid, btns);

	uint32_t *canvas = calloc((size_t)drm.width * (size_t)drm.height, sizeof(uint32_t));
	if (!canvas) {
		fprintf(stderr, "Failed to allocate logical canvas buffer\n");
		close(touch_fd);
		drm_cleanup(&drm);
		return 1;
	}

	int fl = fcntl(drm.fd, F_GETFL, 0);
	if (fl >= 0)
		fcntl(drm.fd, F_SETFL, fl | O_NONBLOCK);

	struct touch_slot slots[MAX_SLOTS];
	memset(slots, 0, sizeof(slots));
	int cur_slot = 0;

	struct trail_seg *trails = calloc(MAX_TRAIL_SEGS, sizeof(*trails));
	int trail_head = 0, trail_count = 0;

	bool grid_enabled = true;
	int peak_fingers = 0;
	int total_syn_frames = 0;
	int32_t seen_min_x = 99999, seen_max_x = -1;
	int32_t seen_min_y = 99999, seen_max_y = -1;

	/* Rolling sampling rate estimator (1-second window of SYN_REPORT timestamps) */
	double syn_ring[512];
	int syn_head = 0, syn_cnt = 0;
	double last_syn_ts = 0.0, last_dt_ms = 0.0;
	double report_hz = 0.0;
	double start_ts = now_sec();
	double last_sysfs_ts = start_ts;
	double last_log_ts = start_ts;
	double last_btn_ts = 0.0;
	bool dirty = true;

	while (!g_stop) {
		double t_now = now_sec();
		if (max_seconds > 0 && (t_now - start_ts) >= (double)max_seconds)
			break;

		struct pollfd pfds[2 + MAX_KEYS];
		pfds[0].fd = touch_fd;
		pfds[0].events = POLLIN;
		pfds[1].fd = drm.fd;
		pfds[1].events = drm.flip_pending ? POLLIN : 0;
		for (int k = 0; k < n_key_fds; k++) {
			pfds[2 + k].fd = key_fds[k];
			pfds[2 + k].events = POLLIN;
		}

		int pr = poll(pfds, (nfds_t)(2 + n_key_fds), 16);
		if (pr > 0) {
			if (pfds[1].revents & POLLIN)
				drm_drain_events(&drm);

			/* Process touch events */
			if (pfds[0].revents & POLLIN) {
				struct input_event evs[128];
				ssize_t rd;
				while ((rd = read(touch_fd, evs, sizeof(evs))) > 0) {
					int n = (int)(rd / (ssize_t)sizeof(evs[0]));
					for (int i = 0; i < n; i++) {
						struct input_event *e = &evs[i];
						if (e->type == EV_ABS) {
							switch (e->code) {
							case ABS_MT_SLOT:
								if (e->value >= 0 && e->value < MAX_SLOTS)
									cur_slot = e->value;
								break;
							case ABS_MT_TRACKING_ID:
								if (e->value < 0) {
									slots[cur_slot].active = false;
									slots[cur_slot].has_prev = false;
									slots[cur_slot].velocity_px_s = 0.0;
								} else {
									slots[cur_slot].active = true;
									slots[cur_slot].tracking_id = e->value;
									slots[cur_slot].has_prev = false;
									slots[cur_slot].last_ts = now_sec();
								}
								break;
							case ABS_MT_POSITION_X:
								slots[cur_slot].raw_x = e->value;
								break;
							case ABS_MT_POSITION_Y:
								slots[cur_slot].raw_y = e->value;
								break;
							case ABS_MT_TOUCH_MAJOR:
								slots[cur_slot].major = e->value;
								break;
							case ABS_MT_TOUCH_MINOR:
								slots[cur_slot].minor = e->value;
								break;
							case ABS_MT_PRESSURE:
								slots[cur_slot].pressure = e->value;
								break;
							}
						} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
							double ts = (double)e->input_event_sec +
								    (double)e->input_event_usec * 1e-6;
							if (ts <= 0.0)
								ts = now_sec();
							if (last_syn_ts > 0.0) {
								double dt = (ts - last_syn_ts) * 1000.0;
								if (dt > 0.1 && dt < 250.0)
									last_dt_ms = dt;
							}
							last_syn_ts = ts;
							syn_ring[syn_head] = ts;
							syn_head = (syn_head + 1) % 512;
							if (syn_cnt < 512) syn_cnt++;
							total_syn_frames++;

							int active_now = 0;
							bool rot_changed = false;
							for (int s = 0; s < MAX_SLOTS; s++) {
								if (!slots[s].active)
									continue;
								active_now++;
								if (slots[s].raw_x < seen_min_x) seen_min_x = slots[s].raw_x;
								if (slots[s].raw_x > seen_max_x) seen_max_x = slots[s].raw_x;
								if (slots[s].raw_y < seen_min_y) seen_min_y = slots[s].raw_y;
								if (slots[s].raw_y > seen_max_y) seen_max_y = slots[s].raw_y;

								int32_t sx, sy;
								map_raw_to_logical(slots[s].raw_x, slots[s].raw_y,
										   abs_x.minimum, abs_x.maximum,
										   abs_y.minimum, abs_y.maximum,
										   drm.width, drm.height, rot_deg,
										   &sx, &sy);
								slots[s].scr_x = sx;
								slots[s].scr_y = sy;

								/* Check on-screen button tap on initial press */
								bool hit_btn = false;
								if (!slots[s].has_prev && (ts - last_btn_ts) > 0.35) {
									for (int b = 0; b < MAX_BUTTONS; b++) {
										if (sx >= btns[b].x && sx < btns[b].x + btns[b].w &&
										    sy >= btns[b].y && sy < btns[b].y + btns[b].h) {
											last_btn_ts = ts;
											hit_btn = true;
											if (btns[b].action == 0) {
												trail_head = trail_count = 0;
											} else if (btns[b].action == 1) {
												trail_head = trail_count = 0;
												for (int g = 0; g < n_grid; g++)
													grid[g].hit = false;
											} else if (btns[b].action == 2) {
												grid_enabled = !grid_enabled;
											} else if (btns[b].action == 3) {
												rot_deg = (rot_deg + 90) % 360;
												trail_head = trail_count = 0;
												apply_layout(drm.width, drm.height, rot_deg,
													     &lw, &lh, &grid_cols, &grid_rows,
													     &cell_h, grid, &n_grid, btns);
												rot_changed = true;
												printf("ROT_CHANGE rot=%d logical=%dx%d grid=%d\n",
												       rot_deg, lw, lh, n_grid);
												fflush(stdout);
											} else if (btns[b].action == 4) {
												g_stop = 1;
											}
										}
									}
								}
								if (hit_btn) {
									if (rot_changed) {
										for (int j = 0; j < MAX_SLOTS; j++)
											slots[j].has_prev = false;
										map_raw_to_logical(slots[s].raw_x, slots[s].raw_y,
												   abs_x.minimum, abs_x.maximum,
												   abs_y.minimum, abs_y.maximum,
												   drm.width, drm.height, rot_deg,
												   &slots[s].scr_x, &slots[s].scr_y);
										slots[s].prev_x = slots[s].scr_x;
										slots[s].prev_y = slots[s].scr_y;
										slots[s].has_prev = true;
										slots[s].last_ts = ts;
										break;
									}
									slots[s].prev_x = sx;
									slots[s].prev_y = sy;
									slots[s].has_prev = true;
									slots[s].last_ts = ts;
									continue;
								}

								/* Mark engineering grid cells hit */
								if (grid_enabled) {
									for (int g = 0; g < n_grid; g++) {
										if (!grid[g].hit &&
										    sx >= grid[g].x && sx < grid[g].x + grid[g].w &&
										    sy >= grid[g].y && sy < grid[g].y + grid[g].h) {
											grid[g].hit = true;
										}
									}
								}

								if (slots[s].has_prev) {
									double dt = ts - slots[s].last_ts;
									double dist = hypot((double)(sx - slots[s].prev_x),
											    (double)(sy - slots[s].prev_y));
									if (dt > 1e-4 && dt < 0.25)
										slots[s].velocity_px_s = dist / dt;
									if (dist >= 1.0 && dist < 400.0) {
										trails[trail_head].x0 = (int16_t)slots[s].prev_x;
										trails[trail_head].y0 = (int16_t)slots[s].prev_y;
										trails[trail_head].x1 = (int16_t)sx;
										trails[trail_head].y1 = (int16_t)sy;
										trails[trail_head].slot = (uint8_t)s;
										trail_head = (trail_head + 1) % MAX_TRAIL_SEGS;
										if (trail_count < MAX_TRAIL_SEGS)
											trail_count++;
									}
								}
								slots[s].prev_x = sx;
								slots[s].prev_y = sy;
								slots[s].has_prev = true;
								slots[s].last_ts = ts;
							}
							if (active_now > peak_fingers)
								peak_fingers = active_now;
							dirty = true;
						}
					}
				}
			}

			/* Process physical keys (Vol+: clear trails, Vol-: toggle grid) */
			for (int k = 0; k < n_key_fds; k++) {
				if (!(pfds[2 + k].revents & POLLIN))
					continue;
				struct input_event ke;
				while (read(key_fds[k], &ke, sizeof(ke)) == sizeof(ke)) {
					if (ke.type == EV_KEY && ke.value == 1) {
						if (ke.code == KEY_VOLUMEUP) {
							trail_head = trail_count = 0;
							dirty = true;
						} else if (ke.code == KEY_VOLUMEDOWN) {
							grid_enabled = !grid_enabled;
							dirty = true;
						}
					}
				}
			}
		}

		/* Compute rolling 1-second touch report rate */
		int recent = 0;
		for (int i = 0; i < syn_cnt; i++) {
			if ((t_now - syn_ring[i]) <= 1.0)
				recent++;
		}
		report_hz = (double)recent;

		if (t_now - last_sysfs_ts >= 0.5) {
			refresh_ic_sysfs(&ic);
			last_sysfs_ts = t_now;
			dirty = true;
		}

		int grid_hits = 0;
		for (int g = 0; g < n_grid; g++)
			if (grid[g].hit) grid_hits++;

		int active_cnt = 0;
		for (int s = 0; s < MAX_SLOTS; s++)
			if (slots[s].active) active_cnt++;

		if ((active_cnt > 0 || total_syn_frames > 0) && (t_now - last_log_ts >= 1.0)) {
			printf("TELEM active=%d peak=%d hz=%.0f dt=%.1fms syn=%d grid=%d/%d irq=%lld\n",
			       active_cnt, peak_fingers, report_hz, last_dt_ms,
			       total_syn_frames, grid_hits, n_grid, ic.irq_count);
			fflush(stdout);
			last_log_ts = t_now;
		}

		if (drm.flip_pending && (t_now - drm.flip_ts) > 0.15)
			drm.flip_pending = false;

		if (!dirty || drm.flip_pending)
			continue;
		dirty = false;

		/* --- Render frame to logical canvas, then blit rotated to back buffer --- */
		int back = 1 - drm.front;
		uint32_t *fb = canvas;
		int stride_px = lw;
		int W = lw, H = lh;

		/* Dark engineering background */
		fill_rect(fb, stride_px, W, H, 0, 0, W, H, 0x000D1117);

		/* Subtle background millimeter/ruler ticks every 100 px */
		for (int x = 100; x < W; x += 100)
			fill_rect(fb, stride_px, W, H, x, 0, 1, H, 0x00161C26);
		for (int y = 100; y < H; y += 100)
			fill_rect(fb, stride_px, W, H, 0, y, W, 1, 0x00161C26);

		/* Samsung *#0*# Engineering Grid */
		if (grid_enabled) {
			for (int g = 0; g < n_grid; g++) {
				if (grid[g].hit) {
					fill_rect(fb, stride_px, W, H,
						  grid[g].x + 2, grid[g].y + 2,
						  grid[g].w - 4, grid[g].h - 4, 0x0018B852);
				} else {
					fill_rect(fb, stride_px, W, H,
						  grid[g].x + 2, grid[g].y + 2,
						  grid[g].w - 4, grid[g].h - 4, 0x0017202E);
				}
				draw_rect_outline(fb, stride_px, W, H,
						  grid[g].x, grid[g].y, grid[g].w, grid[g].h,
						  2, grid[g].hit ? 0x009EFFB8 : 0x0052627A);
			}
		}

		/* Persistent finger trails */
		int start_idx = (trail_count < MAX_TRAIL_SEGS) ? 0 : trail_head;
		for (int i = 0; i < trail_count; i++) {
			struct trail_seg *seg = &trails[(start_idx + i) % MAX_TRAIL_SEGS];
			draw_line(fb, stride_px, W, H, seg->x0, seg->y0, seg->x1, seg->y1,
				  2, slot_colors[seg->slot % MAX_SLOTS]);
		}

		/* Active finger crosshairs, ellipses, pressure discs & coordinate labels */
		for (int s = 0; s < MAX_SLOTS; s++) {
			if (!slots[s].active)
				continue;
			uint32_t col = slot_colors[s];
			int sx = slots[s].scr_x;
			int sy = slots[s].scr_y;

			/* Full-screen crosshair lines */
			fill_rect(fb, stride_px, W, H, sx - 1, 0, 2, H, col);
			fill_rect(fb, stride_px, W, H, 0, sy - 1, W, 2, col);

			/* Contact ellipse from major/minor + pressure circle */
			int rx = slots[s].minor > 0 ? slots[s].minor * 5 : 42;
			int ry = slots[s].major > 0 ? slots[s].major * 5 : 42;
			if (rot_deg == 90 || rot_deg == 270) {
				int tmp = rx; rx = ry; ry = tmp;
			}
			draw_ellipse_outline(fb, stride_px, W, H, sx, sy, rx, ry, 4, col);
			int pr = 14 + (slots[s].pressure * 2) / 3;
			draw_circle_outline(fb, stride_px, W, H, sx, sy, pr, 3, 0x00FFFFFF);

			/* Floating label next to touch point */
			char tag[64];
			snprintf(tag, sizeof(tag), "S%d (%d,%d) P:%d", s, sx, sy, slots[s].pressure);
			int lx = sx + 26;
			int ly = sy - 42;
			if (lx + (int)strlen(tag) * 8 * 2 + 12 > W) lx = sx - (int)strlen(tag) * 8 * 2 - 26;
			if (ly < 8) ly = sy + 26;
			fill_rect(fb, stride_px, W, H, lx - 6, ly - 4,
				  (int)strlen(tag) * 16 + 12, 24, 0x00101620);
			draw_rect_outline(fb, stride_px, W, H, lx - 6, ly - 4,
					  (int)strlen(tag) * 16 + 12, 24, 1, col);
			draw_text(fb, stride_px, W, H, lx, ly, tag, 2, col);
		}

		/* Top Engineering HUD Panel (inset below row 0 border grid) */
		int hud_x = (W / grid_cols) + 12;
		int hud_w = W - 2 * hud_x;
		int hud_y = cell_h + 12;
		int title_scale = (W >= 1300) ? 3 : 2;
		int body_scale = 2;
		int line_h = 8 * body_scale + 12;
		int title_h = 8 * title_scale + 12;
		int hud_lines = 3 + (active_cnt > 0 ? active_cnt : 1);
		int hud_h = title_h + hud_lines * line_h + 24;
		blend_rect(fb, stride_px, W, H, hud_x, hud_y, hud_w, hud_h, 0x000A0F18, 220);
		draw_rect_outline(fb, stride_px, W, H, hud_x, hud_y, hud_w, hud_h, 2,
				  (grid_hits == n_grid && grid_enabled) ? 0x0022FF77 : 0x003B82F6);

		char buf[160];
		int ty = hud_y + 12;
		int tx = hud_x + 14;

		snprintf(buf, sizeof(buf), "Y2Q TOUCH [%s] %dx%d@%d ROT:%d",
			 ic.chip, W, H, drm.refresh, rot_deg);
		int use_tscale = ((int)strlen(buf) * 8 * title_scale <= hud_w - 28) ? title_scale : 2;
		draw_text(fb, stride_px, W, H, tx, ty, buf, use_tscale, 0x0060A5FA);
		ty += title_h;

		snprintf(buf, sizeof(buf), "ID:%s FW:%s CH:%s BS:%s IRQ:%lld",
			 ic.devid, ic.fw_ver, ic.channels, ic.boot_status, ic.irq_count);
		draw_text(fb, stride_px, W, H, tx, ty, buf, body_scale, 0x00CBD5E1);
		ty += line_h;

		snprintf(buf, sizeof(buf), "PTS:%d/%d PEAK:%d RATE:%.0fHz dT:%.1fms SYN:%d",
			 active_cnt, MAX_SLOTS, peak_fingers, report_hz, last_dt_ms, total_syn_frames);
		draw_text(fb, stride_px, W, H, tx, ty, buf, body_scale, 0x00F8FAFC);
		ty += line_h;

		if (grid_enabled && grid_hits == n_grid)
			snprintf(buf, sizeof(buf), "GRID: PASS (%d/%d) RAW %d..%d x %d..%d",
				 grid_hits, n_grid, abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum);
		else
			snprintf(buf, sizeof(buf), "GRID:%s (%d/%d) RAW %d..%d x %d..%d",
				 grid_enabled ? "ON" : "OFF", grid_hits, n_grid,
				 abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum);
		draw_text(fb, stride_px, W, H, tx, ty, buf, body_scale,
			  (grid_enabled && grid_hits == n_grid) ? 0x004ADE80 : 0x00FACC15);
		ty += line_h;

		if (active_cnt == 0) {
			snprintf(buf, sizeof(buf), "Touch to test | Vol+:Clr Vol-:Grid [EXIT]");
			draw_text(fb, stride_px, W, H, tx, ty, buf, body_scale, 0x0094A3B8);
		} else {
			for (int s = 0; s < MAX_SLOTS; s++) {
				if (!slots[s].active)
					continue;
				snprintf(buf, sizeof(buf),
					 "S%d R(%4d,%4d) S(%4d,%4d) M:%2dx%2d P:%2d V:%4.0f",
					 s, slots[s].raw_x, slots[s].raw_y,
					 slots[s].scr_x, slots[s].scr_y,
					 slots[s].major, slots[s].minor,
					 slots[s].pressure, slots[s].velocity_px_s);
				draw_text(fb, stride_px, W, H, tx, ty, buf, body_scale, slot_colors[s]);
				ty += line_h;
			}
		}

		/* Bottom On-Screen Touch Buttons */
		for (int b = 0; b < MAX_BUTTONS; b++) {
			uint32_t bg = (b == 4) ? 0x005C1D24 : 0x001E293B;
			uint32_t bd = (b == 4) ? 0x00F87171 : 0x0064748B;
			blend_rect(fb, stride_px, W, H, btns[b].x, btns[b].y, btns[b].w, btns[b].h, bg, 230);
			draw_rect_outline(fb, stride_px, W, H, btns[b].x, btns[b].y, btns[b].w, btns[b].h, 2, bd);
			int bscale = (drm.width >= 1300) ? 2 : 2;
			int tw = (int)strlen(btns[b].label) * 8 * bscale;
			int th = 8 * bscale;
			draw_text(fb, stride_px, W, H,
				  btns[b].x + (btns[b].w - tw) / 2,
				  btns[b].y + (btns[b].h - th) / 2,
				  btns[b].label, bscale, 0x00F8FAFC);
		}

		blit_rotated(canvas, lw, lh, drm.bufs[back].map,
			     (int)(drm.bufs[back].pitch / 4),
			     drm.width, drm.height, rot_deg);
		drm_present(&drm, back);
	}

	refresh_ic_sysfs(&ic);
	int final_hits = 0;
	for (int g = 0; g < n_grid; g++)
		if (grid[g].hit) final_hits++;
	printf("Y2Q_TOUCH_DEMO_SUMMARY syn_frames=%d peak_fingers=%d grid=%d/%d "
	       "seen_raw_x=%d..%d seen_raw_y=%d..%d irq=%lld events=%lld\n",
	       total_syn_frames, peak_fingers, final_hits, n_grid,
	       seen_min_x, seen_max_x, seen_min_y, seen_max_y,
	       ic.irq_count, ic.event_count);
	fflush(stdout);

	free(canvas);
	free(trails);
	close(touch_fd);
	for (int k = 0; k < n_key_fds; k++)
		close(key_fds[k]);
	drm_cleanup(&drm);
	return 0;
}
