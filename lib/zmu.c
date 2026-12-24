/*
 * Copyright (c) 2025 Fabian Blatz <fabianblatz@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/display.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include <microui/zmu.h>
#include <microui/font.h>
#include <microui/image.h>

#ifdef CONFIG_MICROUI_ANIMATIONS
#include <microui/animation.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(microui_zmu, LOG_LEVEL_INF);

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923f
#endif

#ifndef M_PI_4
#define M_PI_4 0.78539816339744830962f
#endif

#define DISPLAY_NODE            DT_CHOSEN(zephyr_display)
#define DISPLAY_WIDTH           DT_PROP(DISPLAY_NODE, width)
#define DISPLAY_HEIGHT          DT_PROP(DISPLAY_NODE, height)
#define DISPLAY_BYTES_PER_PIXEL (CONFIG_MICROUI_BITS_PER_PIXEL / 8)
#define DISPLAY_STRIDE_ALIGN    \
	((IS_ENABLED(CONFIG_MICROUI_DIRTY_RECTS) && CONFIG_MICROUI_BITS_PER_PIXEL >= 8) ? 1 : 8)
#define DISPLAY_STRIDE          (ROUND_UP(DISPLAY_WIDTH, DISPLAY_STRIDE_ALIGN) * \
				 DISPLAY_BYTES_PER_PIXEL)
#define DISPLAY_BUFFER_SIZE     ((CONFIG_MICROUI_BITS_PER_PIXEL * \
				  ROUND_UP(DISPLAY_WIDTH, DISPLAY_STRIDE_ALIGN) * DISPLAY_HEIGHT) / 8)

static const mu_Rect screen_rect = {0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT};

static const struct device *display_dev = DEVICE_DT_GET(DISPLAY_NODE);
static uint8_t display_buffer[DISPLAY_BUFFER_SIZE] __aligned(4);
static struct display_capabilities display_caps;

/* Microui Context */
static mu_Context mu_ctx;
static mu_Color bg_color = {90, 95, 100, 255};

/* Clipping rectangle */
static mu_Rect clip_rect = {0, 0, 0, 0};

#ifdef CONFIG_MICROUI_DIRTY_RECTS
/* Bounds currently being rendered (full display or one dirty rectangle) */
static mu_Rect render_bounds = {0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT};

struct dirty_command_state {
	uint32_t hash;
	uint16_t x;
	uint16_t y;
	uint16_t w;
	uint16_t h;
};

static struct dirty_command_state dirty_prev_commands[CONFIG_MICROUI_DIRTY_COMMAND_COUNT];
static int dirty_prev_command_count;
static bool dirty_prev_valid;
static bool dirty_bg_color_pending;
static bool dirty_partial_flush_disabled;
static bool dirty_frame_uses_alpha;
static uint8_t dirty_flush_buffer[CONFIG_MICROUI_DIRTY_FLUSH_BUFFER_SIZE] __aligned(4);
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

/* Text width cache */
#ifdef CONFIG_MICROUI_TEXT_WIDTH_CACHE
struct text_width_cache_entry {
	const void *font;
	uint32_t hash;
	int len;
	int width;
};

static struct text_width_cache_entry text_width_cache[CONFIG_MICROUI_TEXT_WIDTH_CACHE_SIZE];

static inline uint32_t fnv1a_hash(const char *text, int len)
{
	uint32_t hash = 2166136261u;

	for (int i = 0; i < len && text[i]; i++) {
		hash ^= (uint8_t)text[i];
		hash *= 16777619u;
	}
	return hash;
}
#endif /* CONFIG_MICROUI_TEXT_WIDTH_CACHE */

/* Work queue and work queue thread */
#ifdef CONFIG_MICROUI_EVENT_LOOP
#if defined(CONFIG_MICROUI_INPUT) && defined(CONFIG_INPUT_MODE_THREAD)
#if !defined(CONFIG_INPUT_THREAD_PRIORITY_OVERRIDE)
#warning "MicroUI event loop: enable CONFIG_INPUT_THREAD_PRIORITY_OVERRIDE and set CONFIG_INPUT_THREAD_PRIORITY numerically lower than CONFIG_MICROUI_EVENT_LOOP_THREAD_PRIORITY so input can preempt rendering"
#elif CONFIG_INPUT_THREAD_PRIORITY >= CONFIG_MICROUI_EVENT_LOOP_THREAD_PRIORITY
#warning "MicroUI event loop: CONFIG_INPUT_THREAD_PRIORITY must be numerically lower than CONFIG_MICROUI_EVENT_LOOP_THREAD_PRIORITY so input can preempt rendering"
#endif
#endif /* CONFIG_MICROUI_INPUT && CONFIG_INPUT_MODE_THREAD */

static struct k_work_q mu_work_queue;
static K_KERNEL_STACK_DEFINE(mu_work_stack, CONFIG_MICROUI_EVENT_LOOP_STACK_SIZE);
#endif /* CONFIG_MICROUI_EVENT_LOOP */
static volatile mu_process_frame_cb frame_cb;

static __always_inline const struct mu_FontGlyph *find_glyph(const struct mu_FontDescriptor *font,
							     uint32_t codepoint)
{
	const struct mu_FontGlyph *glyphs = font->glyphs;
	uint32_t len = font->glyph_count;

	if (unlikely(len == 0)) {
		return NULL;
	}

	/* Branchless binary search */
	const struct mu_FontGlyph *base = glyphs;

	while (len > 1) {
		uint32_t half = len / 2;
		base = (base[half].codepoint <= codepoint) ? &base[half] : base;
		len -= half;
	}

	return (base->codepoint == codepoint) ? base : NULL;
}

#ifdef CONFIG_MICROUI_FONT_KERNING
static __always_inline int find_kerning_adjustment(const struct mu_FontDescriptor *font,
						   uint32_t left_codepoint,
						   uint32_t right_codepoint)
{
	const struct mu_FontKerningPair *pairs = font->kerning_pairs;
	uint32_t len = font->kerning_count;

	if (unlikely(pairs == NULL || len == 0)) {
		return 0;
	}

	uint64_t target_key = ((uint64_t)left_codepoint << 32) | right_codepoint;
	uint32_t low = 0;
	uint32_t high = len;

	while (low < high) {
		uint32_t mid = low + (high - low) / 2;
		uint64_t pair_key =
			((uint64_t)pairs[mid].left_codepoint << 32) | pairs[mid].right_codepoint;

		if (pair_key < target_key) {
			low = mid + 1;
		} else {
			high = mid;
		}
	}

	if (low < len) {
		uint64_t pair_key =
			((uint64_t)pairs[low].left_codepoint << 32) | pairs[low].right_codepoint;

		if (pair_key == target_key) {
			return pairs[low].adjustment;
		}
	}

	return 0;
}
#endif

static __always_inline int next_utf8_codepoint(const char *str, uint32_t *codepoint)
{
#ifdef CONFIG_MICROUI_TEXT_UTF8
	const uint8_t *bytes = (const uint8_t *)str;

	if (!bytes[0]) {
		*codepoint = 0;
		return 0;
	}

	if (likely(bytes[0] < 0x80)) {
		// ASCII character (0xxxxxxx)
		*codepoint = bytes[0];
		return 1;
	} else if ((bytes[0] & 0xE0) == 0xC0) {
		// 2-byte sequence (110xxxxx 10xxxxxx)
		if (!bytes[1] || (bytes[1] & 0xC0) != 0x80) {
			*codepoint = 0xFFFD; // replacement character
			return 1;
		}
		*codepoint = ((bytes[0] & 0x1F) << 6) | (bytes[1] & 0x3F);
		return 2;
	} else if ((bytes[0] & 0xF0) == 0xE0) {
		// 3-byte sequence (1110xxxx 10xxxxxx 10xxxxxx)
		if (!bytes[1] || !bytes[2] || (bytes[1] & 0xC0) != 0x80 ||
		    (bytes[2] & 0xC0) != 0x80) {
			*codepoint = 0xFFFD; // replacement character
			return 1;
		}
		*codepoint =
			((bytes[0] & 0x0F) << 12) | ((bytes[1] & 0x3F) << 6) | (bytes[2] & 0x3F);
		return 3;
	} else if ((bytes[0] & 0xF8) == 0xF0) {
		// 4-byte sequence (11110xxx 10xxxxxx 10xxxxxx 10xxxxxx)
		if (!bytes[1] || !bytes[2] || !bytes[3] || (bytes[1] & 0xC0) != 0x80 ||
		    (bytes[2] & 0xC0) != 0x80 || (bytes[3] & 0xC0) != 0x80) {
			*codepoint = 0xFFFD; // replacement character
			return 1;
		}
		*codepoint = ((bytes[0] & 0x07) << 18) | ((bytes[1] & 0x3F) << 12) |
			     ((bytes[2] & 0x3F) << 6) | (bytes[3] & 0x3F);
		return 4;
	} else {
		// Invalid UTF-8 start byte
		*codepoint = 0xFFFD; // replacement character
		return 1;
	}
#else
	// ASCII fallback
	*codepoint = (uint8_t)*str;
	return *str ? 1 : 0;
#endif
}

static __always_inline uint8_t luminance(mu_Color color)
{
	return (299 * color.r + 587 * color.g + 114 * color.b) / 1000;
}

static __always_inline mu_Rect intersect_rects(mu_Rect r1, mu_Rect r2)
{
	int x1 = mu_max(r1.x, r2.x);
	int y1 = mu_max(r1.y, r2.y);
	int x2 = mu_min(r1.x + r1.w, r2.x + r2.w);
	int y2 = mu_min(r1.y + r1.h, r2.y + r2.h);

	if (x2 < x1) {
		x2 = x1;
	}
	if (y2 < y1) {
		y2 = y1;
	}
	return mu_rect(x1, y1, x2 - x1, y2 - y1);
}

static __always_inline int arc_atan_ratio(int x, int y)
{
#ifdef CONFIG_MICROUI_ARC_ATAN_APPROXIMATION
	/* Fast integer approximation of atan(x/y) scaled to 0-32 range */
	int val = x * 255 / y; /* 0 - 255 */
	return val * (770195 - (val - 255) * (val + 941)) / 6137491; /* 0 - 32 */
#else
	/* Use math library atan2f for accurate calculation */
	return (int)((M_PI_2 - atan2f((float)y, (float)x)) * 32.0f / M_PI_4);
#endif
}

#define ENABLED_CF_COUNT                                                                           \
	IS_ENABLED(CONFIG_MICROUI_RENDER_RGB_888) + IS_ENABLED(CONFIG_MICROUI_RENDER_ARGB_8888) +  \
		IS_ENABLED(CONFIG_MICROUI_RENDER_RGB_565) +                                        \
		IS_ENABLED(CONFIG_MICROUI_RENDER_RGB_565X) +                                        \
		IS_ENABLED(CONFIG_MICROUI_RENDER_MONO) + IS_ENABLED(CONFIG_MICROUI_RENDER_L_8) +   \
		IS_ENABLED(CONFIG_MICROUI_RENDER_AL_88)

#ifdef CONFIG_MICROUI_RENDER_RGB_888
static __always_inline uint32_t color_to_pixel_rgb888(mu_Color color)
{
	return ((uint32_t)color.r << 16) | ((uint32_t)color.g << 8) | (uint32_t)color.b;
}

static __always_inline void set_pixel_rgb888(int x, int y, uint32_t pixel)
{
	int index = (y * DISPLAY_WIDTH + x) * 3;
	display_buffer[index + 0] = (pixel >> 16) & 0xFF; // R
	display_buffer[index + 1] = (pixel >> 8) & 0xFF;  // G
	display_buffer[index + 2] = pixel & 0xFF;         // B
}
#endif

#ifdef CONFIG_MICROUI_RENDER_ARGB_8888
static __always_inline uint32_t color_to_pixel_argb8888(mu_Color color)
{
	return ((uint32_t)color.a << 24) | ((uint32_t)color.r << 16) | ((uint32_t)color.g << 8) |
	       (uint32_t)color.b;
}

static __always_inline void set_pixel_argb8888(int x, int y, uint32_t pixel)
{
	int index = (y * DISPLAY_WIDTH + x) * 4;
	uint32_t *p = (uint32_t *)(display_buffer + index);
#ifdef CONFIG_MICROUI_ALPHA_BLENDING
	uint8_t src_a = (pixel >> 24) & 0xFF;

	if (src_a == 255) {
		*p = pixel;
	} else if (src_a > 0) {
		uint32_t dst = *p;
		uint8_t dst_a = (dst >> 24) & 0xFF;
		uint8_t dst_r = (dst >> 16) & 0xFF;
		uint8_t dst_g = (dst >> 8) & 0xFF;
		uint8_t dst_b = dst & 0xFF;

		uint8_t src_r = (pixel >> 16) & 0xFF;
		uint8_t src_g = (pixel >> 8) & 0xFF;
		uint8_t src_b = pixel & 0xFF;

		uint16_t inv_a = 255 - src_a;
		uint16_t out_a = src_a + (dst_a * inv_a) / 255;

		if (out_a > 0) {
			uint8_t out_r = (src_r * src_a + dst_r * dst_a * inv_a / 255) / out_a;
			uint8_t out_g = (src_g * src_a + dst_g * dst_a * inv_a / 255) / out_a;
			uint8_t out_b = (src_b * src_a + dst_b * dst_a * inv_a / 255) / out_a;
			*p = ((uint32_t)out_a << 24) | ((uint32_t)out_r << 16) |
			     ((uint32_t)out_g << 8) | out_b;
		}
	}
#else
	*p = pixel;
#endif
}
#endif

#ifdef CONFIG_MICROUI_RENDER_RGB_565
static __always_inline uint32_t color_to_pixel_rgb565(mu_Color color)
{
	uint16_t rgb565 = ((uint32_t)(color.r & 0xF8) << 8) | ((uint32_t)(color.g & 0xFC) << 3) |
			  (uint32_t)(color.b >> 3);
	return rgb565;
}

static __always_inline void set_pixel_rgb565(int x, int y, uint32_t pixel)
{
	int index = (y * DISPLAY_WIDTH + x) * 2;
	uint16_t *p = (uint16_t *)(display_buffer + index);
	*p = (uint16_t)pixel;
}
#endif

#ifdef CONFIG_MICROUI_RENDER_RGB_565X
static __always_inline uint32_t color_to_pixel_bgr565(mu_Color color)
{
	return ((uint32_t)(color.b & 0xF8) << 8) | ((uint32_t)(color.g & 0xFC) << 3) |
	       (uint32_t)(color.r >> 3);
}

static __always_inline void set_pixel_bgr565(int x, int y, uint32_t pixel)
{
	int index = (y * DISPLAY_WIDTH + x) * 2;
	uint16_t *p = (uint16_t *)(display_buffer + index);
	*p = (uint16_t)pixel;
}
#endif

#if IS_ENABLED(CONFIG_MICROUI_RENDER_MONO)
static __always_inline uint32_t color_to_pixel_mono(mu_Color color)
{
	uint8_t luma = luminance(color);
	return (luma > 127) ? 0xFF : 0;
}

static __always_inline void set_pixel_mono(int x, int y, uint32_t pixel)
{
	uint8_t *buf;
	uint8_t bit;

	if (display_caps.screen_info & SCREEN_INFO_MONO_VTILED) {
		buf = display_buffer + x + (y >> 3) * DISPLAY_WIDTH;
		bit = (display_caps.screen_info & SCREEN_INFO_MONO_MSB_FIRST) ? (7 - (y & 7))
									      : (y & 7);
	} else {
		buf = display_buffer + (x >> 3) + y * (DISPLAY_WIDTH >> 3);
		bit = (display_caps.screen_info & SCREEN_INFO_MONO_MSB_FIRST) ? (7 - (x & 7))
									      : (x & 7);
	}

	if (pixel) {
		*buf |= BIT(bit);
	} else {
		*buf &= ~BIT(bit);
	}
}
#endif

#if IS_ENABLED(CONFIG_MICROUI_RENDER_L_8)
static __always_inline uint32_t color_to_pixel_l8(mu_Color color)
{
	return luminance(color);
}

static __always_inline void set_pixel_l8(int x, int y, uint32_t pixel)
{
	display_buffer[y * DISPLAY_WIDTH + x] = pixel;
}
#endif

#if IS_ENABLED(CONFIG_MICROUI_RENDER_AL_88)
static __always_inline uint32_t color_to_pixel_al88(mu_Color color)
{
	return ((uint32_t)color.a << 8) | luminance(color);
}

static __always_inline void set_pixel_al88(int x, int y, uint32_t pixel)
{
	int index = (y * DISPLAY_WIDTH + x) * 2;
	uint16_t *p = (uint16_t *)(display_buffer + index);
#ifdef CONFIG_MICROUI_ALPHA_BLENDING
	uint8_t src_a = (pixel >> 8) & 0xFF;

	if (src_a == 255) {
		*p = (uint16_t)pixel;
	} else if (src_a > 0) {
		uint16_t dst = *p;
		uint8_t dst_a = (dst >> 8) & 0xFF;
		uint8_t dst_l = dst & 0xFF;
		uint8_t src_l = pixel & 0xFF;

		uint16_t inv_a = 255 - src_a;
		uint16_t out_a = src_a + (dst_a * inv_a) / 255;

		if (out_a > 0) {
			uint8_t out_l = (src_l * src_a + dst_l * dst_a * inv_a / 255) / out_a;
			*p = ((uint16_t)out_a << 8) | out_l;
		}
	}
#else
	*p = (uint16_t)pixel;
#endif
}
#endif

static __always_inline uint32_t color_to_pixel(mu_Color color)
{
#if ENABLED_CF_COUNT == 1
#if defined(CONFIG_MICROUI_RENDER_RGB_888)
	return color_to_pixel_rgb888(color);
#elif defined(CONFIG_MICROUI_RENDER_ARGB_8888)
	return color_to_pixel_argb8888(color);
#elif defined(CONFIG_MICROUI_RENDER_RGB_565)
	return color_to_pixel_rgb565(color);
#elif defined(CONFIG_MICROUI_RENDER_RGB_565X)
	return color_to_pixel_bgr565(color);
#elif defined(CONFIG_MICROUI_RENDER_MONO)
	return color_to_pixel_mono(color);
#elif defined(CONFIG_MICROUI_RENDER_L_8)
	return color_to_pixel_l8(color);
#elif defined(CONFIG_MICROUI_RENDER_AL_88)
	return color_to_pixel_al88(color);
#endif
#else
#ifdef CONFIG_MICROUI_RENDER_RGB_888
	if (display_caps.current_pixel_format == PIXEL_FORMAT_RGB_888) {
		return color_to_pixel_rgb888(color);
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_ARGB_8888
	if (display_caps.current_pixel_format == PIXEL_FORMAT_ARGB_8888) {
		return color_to_pixel_argb8888(color);
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_RGB_565
	if (display_caps.current_pixel_format == PIXEL_FORMAT_RGB_565) {
		return color_to_pixel_rgb565(color);
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_RGB_565X
	if (display_caps.current_pixel_format == PIXEL_FORMAT_RGB_565X) {
		return color_to_pixel_bgr565(color);
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_MONO
	if (display_caps.current_pixel_format == PIXEL_FORMAT_MONO01 ||
	    display_caps.current_pixel_format == PIXEL_FORMAT_MONO10) {
		return color_to_pixel_mono(color);
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_L_8
	if (display_caps.current_pixel_format == PIXEL_FORMAT_L_8) {
		return color_to_pixel_l8(color);
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_AL_88
	if (display_caps.current_pixel_format == PIXEL_FORMAT_AL_88) {
		return color_to_pixel_al88(color);
	}
#endif
	return 0;
#endif
}

static __always_inline void set_pixel_unchecked(int x, int y, uint32_t pixel)
{
#if ENABLED_CF_COUNT == 1
#if defined(CONFIG_MICROUI_RENDER_RGB_888)
	set_pixel_rgb888(x, y, pixel);
#elif defined(CONFIG_MICROUI_RENDER_ARGB_8888)
	set_pixel_argb8888(x, y, pixel);
#elif defined(CONFIG_MICROUI_RENDER_RGB_565)
	set_pixel_rgb565(x, y, pixel);
#elif defined(CONFIG_MICROUI_RENDER_RGB_565X)
	set_pixel_bgr565(x, y, pixel);
#elif defined(CONFIG_MICROUI_RENDER_MONO)
	set_pixel_mono(x, y, pixel);
#elif defined(CONFIG_MICROUI_RENDER_L_8)
	set_pixel_l8(x, y, pixel);
#elif defined(CONFIG_MICROUI_RENDER_AL_88)
	set_pixel_al88(x, y, pixel);
#endif
#else
#ifdef CONFIG_MICROUI_RENDER_RGB_888
	if (display_caps.current_pixel_format == PIXEL_FORMAT_RGB_888) {
		set_pixel_rgb888(x, y, pixel);
		return;
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_ARGB_8888
	if (display_caps.current_pixel_format == PIXEL_FORMAT_ARGB_8888) {
		set_pixel_argb8888(x, y, pixel);
		return;
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_RGB_565
	if (display_caps.current_pixel_format == PIXEL_FORMAT_RGB_565) {
		set_pixel_rgb565(x, y, pixel);
		return;
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_RGB_565X
	if (display_caps.current_pixel_format == PIXEL_FORMAT_RGB_565X) {
		set_pixel_bgr565(x, y, pixel);
		return;
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_MONO
	if (display_caps.current_pixel_format == PIXEL_FORMAT_MONO01 ||
	    display_caps.current_pixel_format == PIXEL_FORMAT_MONO10) {
		set_pixel_mono(x, y, pixel);
		return;
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_L_8
	if (display_caps.current_pixel_format == PIXEL_FORMAT_L_8) {
		set_pixel_l8(x, y, pixel);
		return;
	}
#endif
#ifdef CONFIG_MICROUI_RENDER_AL_88
	if (display_caps.current_pixel_format == PIXEL_FORMAT_AL_88) {
		set_pixel_al88(x, y, pixel);
		return;
	}
#endif
#endif
}

static __always_inline bool renderer_is_mono_format(void)
{
#ifdef CONFIG_MICROUI_RENDER_MONO
	return display_caps.current_pixel_format == PIXEL_FORMAT_MONO01 ||
	       display_caps.current_pixel_format == PIXEL_FORMAT_MONO10;
#else
	return false;
#endif
}

static __always_inline bool renderer_alpha_blending_active(void)
{
#ifdef CONFIG_MICROUI_ALPHA_BLENDING
	return display_caps.current_pixel_format == PIXEL_FORMAT_ARGB_8888 ||
	       display_caps.current_pixel_format == PIXEL_FORMAT_AL_88;
#else
	return false;
#endif
}

static __always_inline void set_pixel(int x, int y, uint32_t pixel)
{
	if (x < clip_rect.x || y < clip_rect.y || x >= clip_rect.x + clip_rect.w ||
	    y >= clip_rect.y + clip_rect.h) {
		return;
	}

	set_pixel_unchecked(x, y, pixel);
}

static void renderer_draw_line(mu_Vec2 p0, mu_Vec2 p1, uint8_t thickness, mu_Color color)
{
	int dx = abs(p1.x - p0.x);
	int dy = abs(p1.y - p0.y);
	int sx = (p0.x < p1.x) ? 1 : -1;
	int sy = (p0.y < p1.y) ? 1 : -1;
	int err = dx - dy;
	uint32_t pixel = color_to_pixel(color);

	while (true) {
		for (int ty = -thickness / 2; ty <= thickness / 2; ty++) {
			for (int tx = -thickness / 2; tx <= thickness / 2; tx++) {
				set_pixel(p0.x + tx, p0.y + ty, pixel);
			}
		}

		if (p0.x == p1.x && p0.y == p1.y) {
			break;
		}
		int err2 = err * 2;
		if (err2 > -dy) {
			err -= dy;
			p0.x += sx;
		}
		if (err2 < dx) {
			err += dx;
			p0.y += sy;
		}
	}
}

static __always_inline void draw_glyph(const struct mu_FontGlyph *glyph, int x, int y,
				       const struct mu_FontDescriptor *font, mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);

	/* Compute visible bounds by intersecting glyph rect with display and clip rect */
	mu_Rect glyph_rect = mu_rect(x, y, glyph->width, font->height);
	mu_Rect visible = intersect_rects(glyph_rect, screen_rect);

	visible = intersect_rects(visible, clip_rect);

	/* Early exit if completely clipped */
	if (visible.w == 0 || visible.h == 0) {
		return;
	}

	/* Convert visible bounds to glyph-local coordinates */
	int start_col = visible.x - x;
	int end_col = visible.x + visible.w - x;
	int start_row = visible.y - y;
	int end_row = visible.y + visible.h - y;

	if (font->bitmap_width <= 8) {
		uint8_t visible_mask = (0xFF >> start_col) & (0xFF << (8 - end_col));

		for (int row = start_row; row < end_row; row++) {
			int screen_y = y + row;
			uint8_t row_data = glyph->bitmap[row] & visible_mask;

			while (row_data) {
				int col = __builtin_clz((uint32_t)row_data) - 24;
				set_pixel_unchecked(x + col, screen_y, pixel);
				row_data &= ~(0x80 >> col);
			}
		}
	} else if (font->bitmap_width <= 16) {
		uint16_t visible_mask = (0xFFFF >> start_col) & (0xFFFF << (16 - end_col));

		for (int row = start_row; row < end_row; row++) {
			int screen_y = y + row;
			uint16_t row_data = sys_get_be16(&glyph->bitmap[row * 2]) & visible_mask;

			while (row_data) {
				int col = __builtin_clz((uint32_t)row_data) - 16;
				set_pixel_unchecked(x + col, screen_y, pixel);
				row_data &= ~(0x8000 >> col);
			}
		}
	} else if (font->bitmap_width <= 32) {
		uint32_t visible_mask = (0xFFFFFFFFu >> start_col) & (0xFFFFFFFFu << (32 - end_col));

		for (int row = start_row; row < end_row; row++) {
			int screen_y = y + row;
			uint32_t row_data = sys_get_be32(&glyph->bitmap[row * 4]) & visible_mask;

			while (row_data) {
				int col = __builtin_clz(row_data);
				set_pixel_unchecked(x + col, screen_y, pixel);
				row_data &= ~(0x80000000u >> col);
			}
		}
	} else {
		/* bitmap_width <= 64 */
		uint64_t visible_mask =
			(0xFFFFFFFFFFFFFFFFull >> start_col) & (0xFFFFFFFFFFFFFFFFull << (64 - end_col));

		for (int row = start_row; row < end_row; row++) {
			int screen_y = y + row;
			uint64_t row_data = sys_get_be64(&glyph->bitmap[row * 8]) & visible_mask;

			while (row_data) {
				int col = __builtin_clzll(row_data);
				set_pixel_unchecked(x + col, screen_y, pixel);
				row_data &= ~(0x8000000000000000ull >> col);
			}
		}
	}
}

static void renderer_init(void)
{
	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display device is not ready");
		return;
	}

	display_get_capabilities(display_dev, &display_caps);
	display_blanking_off(display_dev);

	clip_rect.x = 0;
	clip_rect.y = 0;
	clip_rect.w = DISPLAY_WIDTH;
	clip_rect.h = DISPLAY_HEIGHT;
#ifdef CONFIG_MICROUI_DIRTY_RECTS
	render_bounds = clip_rect;
	dirty_prev_command_count = 0;
	dirty_prev_valid = false;
	dirty_bg_color_pending = false;
	dirty_partial_flush_disabled = false;
	dirty_frame_uses_alpha = false;
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

	memset(display_buffer, 0, DISPLAY_BUFFER_SIZE);

	LOG_INF("MicroUI renderer initialized for %dx%d display", DISPLAY_WIDTH, DISPLAY_HEIGHT);
}

static void renderer_draw_rect(mu_Rect rect, mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);

	/* Clamp to display bounds */
	rect = intersect_rects(rect, screen_rect);
#ifdef CONFIG_MICROUI_DIRTY_RECTS
	/* Dirty rendering must not modify pixels outside the active clip rectangle. */
	rect = intersect_rects(rect, clip_rect);
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

	if (rect.w == 0 || rect.h == 0) {
		return;
	}

	if (renderer_is_mono_format()) {
		for (int y = rect.y; y < rect.y + rect.h; y++) {
			for (int x = rect.x; x < rect.x + rect.w; x++) {
				set_pixel_unchecked(x, y, pixel);
			}
		}
		return;
	}

#ifdef CONFIG_MICROUI_ALPHA_BLENDING
	/* When alpha blending with non-opaque color, must blend each pixel individually */
	if (color.a < 255) {
		for (int y = rect.y; y < rect.y + rect.h; y++) {
			for (int x = rect.x; x < rect.x + rect.w; x++) {
				set_pixel_unchecked(x, y, pixel);
			}
		}
		return;
	}
#endif /* CONFIG_MICROUI_ALPHA_BLENDING */

	for (int x = rect.x; x < rect.x + rect.w; x++) {
		set_pixel_unchecked(x, rect.y, pixel);
	}
	if (rect.h == 1) {
		return;
	}

	/* Calculate source and destination pointers for memcpy */
	uint8_t *src_row =
		display_buffer + (rect.y * DISPLAY_STRIDE) + (rect.x * DISPLAY_BYTES_PER_PIXEL);
	int row_bytes = rect.w * DISPLAY_BYTES_PER_PIXEL;

	/* Copy first row to subsequent rows */
	for (int y = 1; y < rect.h; y++) {
		uint8_t *dst_row = src_row + (y * DISPLAY_STRIDE);
		memcpy(dst_row, src_row, row_bytes);
	}
}

static void renderer_draw_text(mu_Font f, const char *text, mu_Vec2 pos, mu_Color color)
{
	int x = pos.x;
	const struct mu_FontDescriptor *font = (struct mu_FontDescriptor *)f;
#ifdef CONFIG_MICROUI_FONT_KERNING
	bool has_prev_codepoint = false;
	uint32_t prev_codepoint = 0;
#endif /* CONFIG_MICROUI_FONT_KERNING */

	if (!font) {
		LOG_WRN_ONCE("Font is NULL, cannot draw text");
		return;
	}

	const char *current = text;
	while (*current) {
		uint32_t codepoint;
		int bytes_consumed = next_utf8_codepoint(current, &codepoint);

		if (unlikely(bytes_consumed == 0)) {
			break;
		}

#ifdef CONFIG_MICROUI_FONT_KERNING
		if (has_prev_codepoint) {
			x += find_kerning_adjustment(font, prev_codepoint, codepoint);;
		}
		has_prev_codepoint = true;
		prev_codepoint = codepoint;
#endif /* CONFIG_MICROUI_FONT_KERNING */

		const struct mu_FontGlyph *glyph = find_glyph(font, codepoint);
		if (likely(glyph)) {
			draw_glyph(glyph, x, pos.y, font, color);
			x += glyph->width;
		} else {
			x += font->default_width;
		}

		current += bytes_consumed;
	}
}

static void renderer_draw_icon(int id, mu_Rect rect, mu_Color color)
{
	int min_side = mu_min(rect.w, rect.h);
	int inset = mu_max(1, (min_side * 24) / 100);
	int left = rect.x + inset;
	int right = rect.x + rect.w - inset - 1;
	int top = rect.y + inset;
	int bottom = rect.y + rect.h - inset - 1;
	int icon_w = right - left;
	int icon_h = bottom - top;

	switch (id) {
	case MU_ICON_CLOSE:
		renderer_draw_line((mu_Vec2){left, top}, (mu_Vec2){right, bottom}, 1, color);
		renderer_draw_line((mu_Vec2){right, top}, (mu_Vec2){left, bottom}, 1, color);
		break;
	case MU_ICON_COLLAPSED:
		renderer_draw_line((mu_Vec2){rect.x + rect.w / 3, rect.y + rect.h / 3},
				   (mu_Vec2){rect.x + rect.w - rect.w / 3, rect.y + rect.h / 2}, 1,
				   color);
		renderer_draw_line((mu_Vec2){rect.x + rect.w - rect.w / 3, rect.y + rect.h / 2},
				   (mu_Vec2){rect.x + rect.w / 3, rect.y + rect.h - rect.h / 3}, 1,
				   color);
		renderer_draw_line((mu_Vec2){rect.x + rect.w / 3, rect.y + rect.h - rect.h / 3},
				   (mu_Vec2){rect.x + rect.w / 3, rect.y + rect.h / 3}, 1, color);
		break;
	case MU_ICON_EXPANDED:
		renderer_draw_line((mu_Vec2){rect.x + rect.w / 3, rect.y + rect.h / 3},
				   (mu_Vec2){rect.x + rect.w - rect.w / 3, rect.y + rect.h / 3}, 1,
				   color);
		renderer_draw_line((mu_Vec2){rect.x + rect.w - rect.w / 3, rect.y + rect.h / 3},
				   (mu_Vec2){rect.x + rect.w / 2, rect.y + rect.h - rect.h / 3}, 1,
				   color);
		renderer_draw_line((mu_Vec2){rect.x + rect.w / 2, rect.y + rect.h - rect.h / 3},
				   (mu_Vec2){rect.x + rect.w / 3, rect.y + rect.h / 3}, 1, color);
		break;
	case MU_ICON_CHECK:
		renderer_draw_line((mu_Vec2){left, top + (icon_h * 62) / 100},
				   (mu_Vec2){left + (icon_w * 35) / 100, top + (icon_h * 96) / 100},
				   1, color);
		renderer_draw_line((mu_Vec2){left + (icon_w * 35) / 100, top + (icon_h * 96) / 100},
				   (mu_Vec2){right, top + (icon_h * 17) / 100}, 1, color);
		break;
	}
}

static int renderer_get_text_width(mu_Font f, const char *text, int len)
{
	int width = 0;
	int byte_count = 0;
	const struct mu_FontDescriptor *font = (const struct mu_FontDescriptor *)f;
#ifdef CONFIG_MICROUI_FONT_KERNING
	bool has_prev_codepoint = false;
	uint32_t prev_codepoint = 0;
#endif /* CONFIG_MICROUI_FONT_KERNING */

	if (!font) {
		LOG_WRN_ONCE("Font is NULL, returning width 0");
		return 0;
	}

	if (len == -1) {
		len = strlen(text);
	}

#ifdef CONFIG_MICROUI_TEXT_WIDTH_CACHE
	uint32_t hash = fnv1a_hash(text, len);
	uint32_t cache_idx = hash % CONFIG_MICROUI_TEXT_WIDTH_CACHE_SIZE;
	struct text_width_cache_entry *entry = &text_width_cache[cache_idx];

	if (entry->font == font && entry->hash == hash && entry->len == len) {
		return entry->width;
	}
#endif /* CONFIG_MICROUI_TEXT_WIDTH_CACHE */

	const char *current = text;
	while (byte_count < len && *current) {
		uint32_t codepoint;
		int bytes_consumed = next_utf8_codepoint(current, &codepoint);

		if (bytes_consumed == 0 || byte_count + bytes_consumed > len) {
			break;
		}

		const struct mu_FontGlyph *glyph = find_glyph(font, codepoint);
		if (likely(glyph)) {
			width += glyph->width;
#ifdef CONFIG_MICROUI_FONT_KERNING
			if (has_prev_codepoint) {
				width += find_kerning_adjustment(font, prev_codepoint, codepoint);
			}
			has_prev_codepoint = true;
			prev_codepoint = codepoint;
#endif  /* CONFIG_MICROUI_TEXT_WIDTH_CACHE */
		} else {
			width += font->default_width;
		}

#ifdef CONFIG_MICROUI_FONT_KERNING
		has_prev_codepoint = true;
		prev_codepoint = codepoint;
#endif  /* CONFIG_MICROUI_TEXT_WIDTH_CACHE */

		byte_count += bytes_consumed;
		current += bytes_consumed;
	}

#ifdef CONFIG_MICROUI_TEXT_WIDTH_CACHE
	entry->font = font;
	entry->hash = hash;
	entry->len = len;
	entry->width = width;
#endif /* CONFIG_MICROUI_TEXT_WIDTH_CACHE */

	return width;
}

static int renderer_get_text_height(mu_Font f)
{
	const struct mu_FontDescriptor *font = (const struct mu_FontDescriptor *)f;
	if (!font) {
		LOG_WRN_ONCE("Font is NULL, returning height 0");
		return 0;
	}
	return font->height;
}

static void renderer_set_clip_rect(mu_Rect rect)
{
	clip_rect = intersect_rects(rect, screen_rect);
#ifdef CONFIG_MICROUI_DIRTY_RECTS
	clip_rect = intersect_rects(clip_rect, render_bounds);
#endif /* CONFIG_MICROUI_DIRTY_RECTS */
}

#ifdef CONFIG_MICROUI_DIRTY_RECTS
static void renderer_reset_clip(void)
{
	render_bounds = screen_rect;
	clip_rect = screen_rect;
}
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
#ifdef CONFIG_MICROUI_DIRTY_RECTS
static void renderer_clear_rect(mu_Rect rect, mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);

	rect = intersect_rects(rect, screen_rect);
	if (rect.w <= 0 || rect.h <= 0) {
		return;
	}

	if (renderer_is_mono_format()) {
		for (int y = rect.y; y < rect.y + rect.h; y++) {
			for (int x = rect.x; x < rect.x + rect.w; x++) {
				set_pixel_unchecked(x, y, pixel);
			}
		}
		return;
	}

	for (int x = rect.x; x < rect.x + rect.w; x++) {
		set_pixel_unchecked(x, rect.y, pixel);
	}

	if (rect.h == 1) {
		return;
	}

	uint8_t *src_row = display_buffer + (rect.y * DISPLAY_STRIDE) +
			   (rect.x * DISPLAY_BYTES_PER_PIXEL);
	int row_bytes = rect.w * DISPLAY_BYTES_PER_PIXEL;
	for (int y = 1; y < rect.h; y++) {
		uint8_t *dst_row = src_row + (y * DISPLAY_STRIDE);
		memcpy(dst_row, src_row, row_bytes);
	}
}

static void renderer_clear(mu_Color color)
{
	if (DISPLAY_BYTES_PER_PIXEL > 0 && !renderer_is_mono_format()) {
		renderer_clear_rect(mu_rect(0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT), color);
		return;
	}

	/* Keep the existing full-clear path for formats that cannot be partially flushed. */
	uint32_t pixel = color_to_pixel(color);
	for (int x = 0; x < DISPLAY_WIDTH; x++) {
		set_pixel_unchecked(x, 0, pixel);
	}
	uint8_t *src_row = display_buffer;
	int row_bytes = DISPLAY_WIDTH * DISPLAY_BYTES_PER_PIXEL;
	for (int y = 1; y < DISPLAY_HEIGHT; y++) {
		uint8_t *dst_row = src_row + (y * DISPLAY_STRIDE);
		memcpy(dst_row, src_row, row_bytes);
	}
}
#else
static void renderer_clear(mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);
	for (int x = 0; x < DISPLAY_WIDTH; x++) {
		set_pixel_unchecked(x, 0, pixel);
	}
	uint8_t *src_row = display_buffer;
	int row_bytes = DISPLAY_WIDTH * DISPLAY_BYTES_PER_PIXEL;
	for (int y = 1; y < DISPLAY_HEIGHT; y++) {
		uint8_t *dst_row = src_row + (y * DISPLAY_STRIDE);
		memcpy(dst_row, src_row, row_bytes);
	}
}
#endif /* CONFIG_MICROUI_DIRTY_RECTS */
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */

static void renderer_present(void)
{
	static struct display_buffer_descriptor desc = {
		.buf_size = DISPLAY_BUFFER_SIZE,
		.width = DISPLAY_WIDTH,
		.height = DISPLAY_HEIGHT,
		.pitch = DISPLAY_WIDTH,
		.frame_incomplete = false,
	};
	display_write(display_dev, 0, 0, &desc, display_buffer);
}

#ifdef CONFIG_MICROUI_DRAW_EXTENSIONS

static __always_inline mu_Color pixel_to_color(const uint8_t *src, int offset,
					       pixel_format_t format)
{
	mu_Color color = {0, 0, 0, 255};

	switch (format) {
	case PIXEL_FORMAT_RGB_888:
		color.r = src[offset * 3 + 0];
		color.g = src[offset * 3 + 1];
		color.b = src[offset * 3 + 2];
		break;
	case PIXEL_FORMAT_ARGB_8888:
		color.b = src[offset * 4 + 0];
		color.g = src[offset * 4 + 1];
		color.r = src[offset * 4 + 2];
		color.a = src[offset * 4 + 3];
		break;
	case PIXEL_FORMAT_RGB_565: {
		uint16_t rgb565 = src[offset * 2] | (src[offset * 2 + 1] << 8);
		color.r = ((rgb565 >> 11) & 0x1F) << 3;
		color.g = ((rgb565 >> 5) & 0x3F) << 2;
		color.b = (rgb565 & 0x1F) << 3;
		break;
	}
	case PIXEL_FORMAT_RGB_565X: {
		uint16_t bgr565 = src[offset * 2] | (src[offset * 2 + 1] << 8);
		color.b = ((bgr565 >> 11) & 0x1F) << 3;
		color.g = ((bgr565 >> 5) & 0x3F) << 2;
		color.r = (bgr565 & 0x1F) << 3;
		break;
	}
	case PIXEL_FORMAT_L_8:
		color.r = color.g = color.b = src[offset];
		break;
	case PIXEL_FORMAT_AL_88:
		color.a = src[offset * 2 + 0];
		color.r = color.g = color.b = src[offset * 2 + 1];
		break;
	default:
		break;
	}

	return color;
}

static void renderer_draw_arc(mu_Vec2 center, int radius, int thickness, mu_Real start_angle,
			      mu_Real end_angle, mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);
	int cx = center.x;
	int cy = center.y;

	/* Convert angles from degrees to 0-255 range (256 = 360 degrees)
	 * 0° is at 3 o'clock, angles increase clockwise.
	 */
	int a_start = (int)(start_angle * 256 / 360) & 0xFF;
	int a_end = (int)(end_angle * 256 / 360) & 0xFF;

	/* Calculate inner and outer radius from center radius and thickness */
	int inner_radius = radius - thickness / 2;
	int outer_radius = radius + (thickness - 1) / 2;

	if (inner_radius < 0) {
		inner_radius = 0;
	}

	/* Manage angle inputs */
	bool inverted = (a_start > a_end);
	bool full = (a_start == a_end);

	if (inverted) {
		int tmp = a_start;
		a_start = a_end;
		a_end = tmp;
	}

	/* Trace each arc radius with the Andres circle algorithm */
	for (int r = inner_radius; r <= outer_radius; r++) {
		int x = 0;
		int y = r;
		int d = r - 1;

		/* Process each pixel of a 1/8th circle of radius r */
		while (y >= x) {
			/* Get the ratio (0-32) representing angle as fraction of 1/8th circle */
			int ratio = arc_atan_ratio(x, y);

			/* Fill the pixels of the 8 sections of the circle,
			 * but only on the arc defined by the angles (start and end).
			 * Pixel positions are arranged so 0° is at 3 o'clock and
			 * angles increase clockwise.
			 */
			/* Octant 1: 0° - 45° (3 o'clock going down-right) */
			if (full || ((ratio >= a_start && ratio < a_end) ^ inverted)) {
				set_pixel(cx + y, cy + x, pixel);
			}
			/* Octant 2: 45° - 90° */
			if (full || ((ratio > (63 - a_end) && ratio <= (63 - a_start)) ^ inverted)) {
				set_pixel(cx + x, cy + y, pixel);
			}
			/* Octant 3: 90° - 135° */
			if (full || ((ratio >= (a_start - 64) && ratio < (a_end - 64)) ^ inverted)) {
				set_pixel(cx - x, cy + y, pixel);
			}
			/* Octant 4: 135° - 180° */
			if (full || ((ratio > (127 - a_end) && ratio <= (127 - a_start)) ^ inverted)) {
				set_pixel(cx - y, cy + x, pixel);
			}
			/* Octant 5: 180° - 225° */
			if (full || ((ratio >= (a_start - 128) && ratio < (a_end - 128)) ^ inverted)) {
				set_pixel(cx - y, cy - x, pixel);
			}
			/* Octant 6: 225° - 270° */
			if (full || ((ratio > (191 - a_end) && ratio <= (191 - a_start)) ^ inverted)) {
				set_pixel(cx - x, cy - y, pixel);
			}
			/* Octant 7: 270° - 315° */
			if (full || ((ratio >= (a_start - 192) && ratio < (a_end - 192)) ^ inverted)) {
				set_pixel(cx + x, cy - y, pixel);
			}
			/* Octant 8: 315° - 360° */
			if (full || ((ratio > (255 - a_end) && ratio <= (255 - a_start)) ^ inverted)) {
				set_pixel(cx + y, cy - x, pixel);
			}

			/* Run Andres circle algorithm to get to the next pixel */
			if (d >= 2 * x) {
				d = d - 2 * x - 1;
				x = x + 1;
			} else if (d < 2 * (r - y)) {
				d = d + 2 * y - 1;
				y = y - 1;
			} else {
				d = d + 2 * (y - x - 1);
				y = y - 1;
				x = x + 1;
			}
		}
	}
}

static void renderer_draw_circle(mu_Vec2 center, int radius, mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);
	int cx = center.x;
	int cy = center.y;

	int x = radius;
	int y = 0;
	int err = 1 - x;

	while (x >= y) {
		// For each "row band" of y, draw horizontal spans across the circle
		for (int i = cx - x; i <= cx + x; i++) {
			set_pixel(i, cy + y, pixel);
			set_pixel(i, cy - y, pixel);
		}
		for (int i = cx - y; i <= cx + y; i++) {
			set_pixel(i, cy + x, pixel);
			set_pixel(i, cy - x, pixel);
		}

		y++;
		if (err < 0) {
			err += 2 * y + 1;
		} else {
			x--;
			err += 2 * (y - x + 1);
		}
	}
}

static void renderer_draw_image(mu_Vec2 pos, mu_Image image)
{
	if (image == NULL) {
		return;
	}

	const struct mu_ImageDescriptor *img_desc = (const struct mu_ImageDescriptor *)image;

	/* Validate image descriptor */
	if (img_desc->data == NULL || img_desc->width == 0 || img_desc->height == 0) {
		return;
	}

	/* Calculate visible region by intersecting image rect with display bounds */
	mu_Rect img_rect = mu_rect(pos.x, pos.y, img_desc->width, img_desc->height);
	mu_Rect visible = intersect_rects(img_rect, screen_rect);

	visible = intersect_rects(visible, clip_rect);

	/* Early exit if completely clipped */
	if (visible.w == 0 || visible.h == 0) {
		return;
	}

	/* Calculate source offsets (image-local coordinates) */
	int src_x_start = visible.x - pos.x;
	int src_y_start = visible.y - pos.y;

	/* Handle monochrome formats separately (need to use set_pixel) */
	if (img_desc->pixel_format == PIXEL_FORMAT_MONO01 ||
	    img_desc->pixel_format == PIXEL_FORMAT_MONO10) {
		bool invert = (img_desc->pixel_format == PIXEL_FORMAT_MONO10);

		for (int row = 0; row < visible.h; row++) {
			int src_y = src_y_start + row;
			int dst_y = visible.y + row;

			for (int col = 0; col < visible.w; col++) {
				int src_x = src_x_start + col;
				int dst_x = visible.x + col;

				/* Calculate bit position in source data */
				int byte_idx = src_y * img_desc->stride + (src_x / 8);
				int bit_idx = 7 - (src_x % 8);

				/* Extract bit value */
				uint8_t bit_val = (img_desc->data[byte_idx] >> bit_idx) & 0x01;

				/* Apply inversion if MONO10 */
				if (invert) {
					bit_val = !bit_val;
				}

				/* Convert to pixel value (white or black) with full alpha */
				uint32_t pixel = bit_val ? 0xFFFFFFFF : 0xFF000000;
				set_pixel_unchecked(dst_x, dst_y, pixel);
			}
		}
		return;
	}

	/* For non-mono formats, check if pixel formats match for fast path */
	bool format_matches = (img_desc->pixel_format == display_caps.current_pixel_format);

#ifdef CONFIG_MICROUI_ALPHA_BLENDING
	/* When alpha blending is enabled, formats with alpha channel cannot use fast path */
	bool has_alpha = (img_desc->pixel_format == PIXEL_FORMAT_ARGB_8888 ||
			  img_desc->pixel_format == PIXEL_FORMAT_AL_88);
	if (has_alpha) {
		format_matches = false;
	}
#endif

	if (format_matches) {
		/* Fast path: direct memcpy when formats match */
		for (int row = 0; row < visible.h; row++) {
			int src_y = src_y_start + row;
			int dst_y = visible.y + row;

			/* Calculate source and destination offsets */
			const uint8_t *src = img_desc->data +
					     (src_y * img_desc->stride) +
					     (src_x_start * DISPLAY_BYTES_PER_PIXEL);
			uint8_t *dst = display_buffer +
				       (dst_y * DISPLAY_STRIDE) +
				       (visible.x * DISPLAY_BYTES_PER_PIXEL);

			/* Copy row data */
			int bytes_to_copy = visible.w * DISPLAY_BYTES_PER_PIXEL;
			memcpy(dst, src, bytes_to_copy);
		}
	} else {
		/* Slow path: format conversion needed - use set_pixel for each pixel */
		for (int row = 0; row < visible.h; row++) {
			int src_y = src_y_start + row;
			int dst_y = visible.y + row;
			const uint8_t *src_row = img_desc->data + (src_y * img_desc->stride);

			for (int col = 0; col < visible.w; col++) {
				int src_x = src_x_start + col;
				int dst_x = visible.x + col;

				mu_Color color = pixel_to_color(src_row, src_x, img_desc->pixel_format);
				uint32_t pixel = color_to_pixel(color);
				set_pixel_unchecked(dst_x, dst_y, pixel);
			}
		}
	}
}

static void renderer_draw_triangle(mu_Vec2 p0, mu_Vec2 p1, mu_Vec2 p2, mu_Color color)
{
	uint32_t pixel = color_to_pixel(color);

	/* Sort vertices by y-coordinate (p0.y <= p1.y <= p2.y) */
	if (p0.y > p1.y) {
		mu_Vec2 tmp = p0;
		p0 = p1;
		p1 = tmp;
	}
	if (p1.y > p2.y) {
		mu_Vec2 tmp = p1;
		p1 = p2;
		p2 = tmp;
	}
	if (p0.y > p1.y) {
		mu_Vec2 tmp = p0;
		p0 = p1;
		p1 = tmp;
	}

	/* Calculate clipping bounds */
	int clip_x_min, clip_x_max, clip_y_min, clip_y_max;

	clip_x_min = clip_rect.x;
	clip_x_max = clip_rect.x + clip_rect.w - 1;
	clip_y_min = clip_rect.y;
	clip_y_max = clip_rect.y + clip_rect.h - 1;

	/* Early exit if triangle is completely outside clip bounds */
	int tri_y_min = p0.y;
	int tri_y_max = p2.y;
	int tri_x_min = mu_min(p0.x, mu_min(p1.x, p2.x));
	int tri_x_max = mu_max(p0.x, mu_max(p1.x, p2.x));

	if (tri_y_max < clip_y_min || tri_y_min > clip_y_max ||
	    tri_x_max < clip_x_min || tri_x_min > clip_x_max) {
		return;
	}

	/* Handle degenerate triangle (all points on same horizontal line) */
	if (p0.y == p2.y) {
		if (p0.y < clip_y_min || p0.y > clip_y_max) {
			return;
		}
		int min_x = mu_max(tri_x_min, clip_x_min);
		int max_x = mu_min(tri_x_max, clip_x_max);
		for (int x = min_x; x <= max_x; x++) {
			set_pixel_unchecked(x, p0.y, pixel);
		}
		return;
	}

	/* Clamp y-range to clip bounds */
	int y_start = mu_max(p0.y, clip_y_min);
	int y_end = mu_min(p2.y, clip_y_max);

	/* Rasterize using scanline algorithm */
	int total_height = p2.y - p0.y;

	for (int y = y_start; y <= y_end; y++) {
		bool second_half = (y > p1.y) || (p1.y == p0.y);
		int segment_height = second_half ? (p2.y - p1.y) : (p1.y - p0.y);

		if (segment_height == 0) {
			segment_height = 1;
		}

		/* Calculate interpolation factors using fixed-point arithmetic */
		int alpha = (y - p0.y) * 256 / total_height;
		int beta = second_half ? ((y - p1.y) * 256 / segment_height)
				       : ((y - p0.y) * 256 / segment_height);

		/* Calculate x coordinates on edge p0-p2 and on edge p0-p1 or p1-p2 */
		int x_a = p0.x + ((p2.x - p0.x) * alpha) / 256;
		int x_b = second_half ? (p1.x + ((p2.x - p1.x) * beta) / 256)
				      : (p0.x + ((p1.x - p0.x) * beta) / 256);

		/* Ensure x_a <= x_b */
		if (x_a > x_b) {
			int tmp = x_a;
			x_a = x_b;
			x_b = tmp;
		}

		/* Clamp x-range to clip bounds */
		x_a = mu_max(x_a, clip_x_min);
		x_b = mu_min(x_b, clip_x_max);

		/* Draw horizontal line from x_a to x_b */
		for (int x = x_a; x <= x_b; x++) {
			set_pixel_unchecked(x, y, pixel);
		}
	}
}

#endif

#ifdef CONFIG_MICROUI_DIRTY_RECTS
static bool dirty_rects_intersect(mu_Rect r1, mu_Rect r2)
{
	return r1.x < r2.x + r2.w && r1.x + r1.w > r2.x && r1.y < r2.y + r2.h &&
	       r1.y + r1.h > r2.y;
}

static bool dirty_rects_touch(mu_Rect r1, mu_Rect r2)
{
	return r1.x <= r2.x + r2.w && r1.x + r1.w >= r2.x && r1.y <= r2.y + r2.h &&
	       r1.y + r1.h >= r2.y;
}

static mu_Rect dirty_rect_union(mu_Rect r1, mu_Rect r2)
{
	int x1 = mu_min(r1.x, r2.x);
	int y1 = mu_min(r1.y, r2.y);
	int x2 = mu_max(r1.x + r1.w, r2.x + r2.w);
	int y2 = mu_max(r1.y + r1.h, r2.y + r2.h);

	return mu_rect(x1, y1, x2 - x1, y2 - y1);
}

static bool dirty_rects_add(mu_Rect *rects, int *count, mu_Rect rect)
{
	bool merged;

	rect = intersect_rects(rect, screen_rect);
	if (rect.w <= 0 || rect.h <= 0) {
		return true;
	}

	do {
		merged = false;
		for (int i = 0; i < *count; i++) {
			if (dirty_rects_touch(rects[i], rect)) {
				rect = dirty_rect_union(rects[i], rect);
				rects[i] = rects[*count - 1];
				(*count)--;
				merged = true;
				break;
			}
		}
	} while (merged);

	if (rect.x == 0 && rect.y == 0 && rect.w == DISPLAY_WIDTH &&
	    rect.h == DISPLAY_HEIGHT) {
		return false;
	}

	if (*count >= CONFIG_MICROUI_DIRTY_RECT_COUNT) {
		return false;
	}

	rects[*count] = rect;
	(*count)++;

	return true;
}

static bool dirty_rects_expand_full_width(mu_Rect *rects, int *count)
{
	mu_Rect merged_rects[CONFIG_MICROUI_DIRTY_RECT_COUNT];
	int merged_count = 0;

	for (int i = 0; i < *count; i++) {
		mu_Rect rect = mu_rect(0, rects[i].y, DISPLAY_WIDTH, rects[i].h);
		bool merged;

		do {
			merged = false;
			for (int j = 0; j < merged_count; j++) {
				if (dirty_rects_touch(merged_rects[j], rect)) {
					rect = dirty_rect_union(merged_rects[j], rect);
					merged_rects[j] = merged_rects[merged_count - 1];
					merged_count--;
					merged = true;
					break;
				}
			}
		} while (merged);

		rect = intersect_rects(rect, screen_rect);
		if (rect.w <= 0 || rect.h <= 0) {
			continue;
		}
		if (rect.h == DISPLAY_HEIGHT) {
			return false;
		}
		if (merged_count >= CONFIG_MICROUI_DIRTY_RECT_COUNT) {
			return false;
		}
		merged_rects[merged_count++] = rect;
	}

	memcpy(rects, merged_rects, merged_count * sizeof(merged_rects[0]));
	*count = merged_count;
	return true;
}

static inline uint32_t dirty_hash_bytes(uint32_t hash, const void *data, size_t len)
{
	const uint8_t *bytes = data;

	for (size_t i = 0; i < len; i++) {
		hash ^= bytes[i];
		hash *= 16777619u;
	}

	return hash;
}

static inline uint32_t dirty_hash_u32(uint32_t hash, uint32_t value)
{
	return dirty_hash_bytes(hash, &value, sizeof(value));
}

static inline uint32_t dirty_hash_int(uint32_t hash, int value)
{
	return dirty_hash_u32(hash, (uint32_t)value);
}

static inline uint32_t dirty_hash_ptr(uint32_t hash, const void *ptr)
{
	uintptr_t value = (uintptr_t)ptr;

	return dirty_hash_bytes(hash, &value, sizeof(value));
}

static inline uint32_t dirty_hash_rect(uint32_t hash, mu_Rect rect)
{
	hash = dirty_hash_int(hash, rect.x);
	hash = dirty_hash_int(hash, rect.y);
	hash = dirty_hash_int(hash, rect.w);
	hash = dirty_hash_int(hash, rect.h);
	return hash;
}

static inline uint32_t dirty_hash_color(uint32_t hash, mu_Color color)
{
	hash = dirty_hash_u32(hash, color.r);
	hash = dirty_hash_u32(hash, color.g);
	hash = dirty_hash_u32(hash, color.b);
	hash = dirty_hash_u32(hash, color.a);
	return hash;
}

static uint32_t dirty_hash_command(const mu_Command *cmd, mu_Rect clip)
{
	uint32_t hash = 2166136261u;

	hash = dirty_hash_int(hash, cmd->type);
	hash = dirty_hash_rect(hash, clip);

	switch (cmd->type) {
	case MU_COMMAND_TEXT: {
		const char *str = cmd->text.str;
		size_t len = strlen(str);

		hash = dirty_hash_ptr(hash, cmd->text.font);
		hash = dirty_hash_int(hash, cmd->text.pos.x);
		hash = dirty_hash_int(hash, cmd->text.pos.y);
		hash = dirty_hash_color(hash, cmd->text.color);
		hash = dirty_hash_u32(hash, (uint32_t)len);
		hash = dirty_hash_bytes(hash, str, len);
		break;
	}
	case MU_COMMAND_RECT:
		hash = dirty_hash_rect(hash, cmd->rect.rect);
		hash = dirty_hash_color(hash, cmd->rect.color);
		break;
	case MU_COMMAND_ICON:
		hash = dirty_hash_rect(hash, cmd->icon.rect);
		hash = dirty_hash_int(hash, cmd->icon.id);
		hash = dirty_hash_color(hash, cmd->icon.color);
		break;
#ifdef CONFIG_MICROUI_DRAW_EXTENSIONS
	case MU_COMMAND_ARC:
		hash = dirty_hash_int(hash, cmd->arc.center.x);
		hash = dirty_hash_int(hash, cmd->arc.center.y);
		hash = dirty_hash_int(hash, cmd->arc.radius);
		hash = dirty_hash_int(hash, cmd->arc.thickness);
		hash = dirty_hash_bytes(hash, &cmd->arc.start_angle,
					sizeof(cmd->arc.start_angle));
		hash = dirty_hash_bytes(hash, &cmd->arc.end_angle,
					sizeof(cmd->arc.end_angle));
		hash = dirty_hash_color(hash, cmd->arc.color);
		break;
	case MU_COMMAND_CIRCLE:
		hash = dirty_hash_int(hash, cmd->circle.center.x);
		hash = dirty_hash_int(hash, cmd->circle.center.y);
		hash = dirty_hash_int(hash, cmd->circle.radius);
		hash = dirty_hash_color(hash, cmd->circle.color);
		break;
	case MU_COMMAND_LINE:
		hash = dirty_hash_int(hash, cmd->line.p0.x);
		hash = dirty_hash_int(hash, cmd->line.p0.y);
		hash = dirty_hash_int(hash, cmd->line.p1.x);
		hash = dirty_hash_int(hash, cmd->line.p1.y);
		hash = dirty_hash_int(hash, cmd->line.thickness);
		hash = dirty_hash_color(hash, cmd->line.color);
		break;
	case MU_COMMAND_IMAGE:
		hash = dirty_hash_int(hash, cmd->image.pos.x);
		hash = dirty_hash_int(hash, cmd->image.pos.y);
		hash = dirty_hash_ptr(hash, cmd->image.image);
		if (cmd->image.image != NULL) {
			const struct mu_ImageDescriptor *img_desc = cmd->image.image;

			hash = dirty_hash_u32(hash, img_desc->width);
			hash = dirty_hash_u32(hash, img_desc->height);
			hash = dirty_hash_u32(hash, img_desc->stride);
			hash = dirty_hash_u32(hash, img_desc->data_size);
			hash = dirty_hash_ptr(hash, img_desc->data);
			hash = dirty_hash_u32(hash, (uint32_t)img_desc->pixel_format);
			hash = dirty_hash_u32(hash, (uint32_t)img_desc->compression);
		}
		break;
	case MU_COMMAND_TRIANGLE:
		hash = dirty_hash_int(hash, cmd->triangle.p0.x);
		hash = dirty_hash_int(hash, cmd->triangle.p0.y);
		hash = dirty_hash_int(hash, cmd->triangle.p1.x);
		hash = dirty_hash_int(hash, cmd->triangle.p1.y);
		hash = dirty_hash_int(hash, cmd->triangle.p2.x);
		hash = dirty_hash_int(hash, cmd->triangle.p2.y);
		hash = dirty_hash_color(hash, cmd->triangle.color);
		break;
#endif /* CONFIG_MICROUI_DRAW_EXTENSIONS */
	default:
		break;
	}

	return hash;
}

static bool renderer_get_text_bounds(mu_Font f, const char *text, mu_Vec2 pos, mu_Rect *rect)
{
	const struct mu_FontDescriptor *font = (const struct mu_FontDescriptor *)f;
	int x = pos.x;
	int min_x = x;
	int max_x = x;
#ifdef CONFIG_MICROUI_FONT_KERNING
	bool has_prev_codepoint = false;
	uint32_t prev_codepoint = 0;
#endif /* CONFIG_MICROUI_FONT_KERNING */
	const char *current = text;

	if (!font || !text) {
		return false;
	}

	while (*current) {
		uint32_t codepoint;
		int bytes_consumed = next_utf8_codepoint(current, &codepoint);

		if (unlikely(bytes_consumed == 0)) {
			break;
		}

#ifdef CONFIG_MICROUI_FONT_KERNING
		if (has_prev_codepoint) {
			x += find_kerning_adjustment(font, prev_codepoint, codepoint);
		}
		has_prev_codepoint = true;
		prev_codepoint = codepoint;
#endif /* CONFIG_MICROUI_FONT_KERNING */

		const struct mu_FontGlyph *glyph = find_glyph(font, codepoint);
		if (likely(glyph)) {
			if (glyph->width > 0) {
				min_x = mu_min(min_x, x);
				max_x = mu_max(max_x, x + glyph->width);
			}
			x += glyph->width;
		} else {
			x += font->default_width;
		}

		current += bytes_consumed;
	}

	if (max_x <= min_x) {
		return false;
	}

	*rect = mu_rect(min_x, pos.y, max_x - min_x, font->height);
	return rect->w > 0 && rect->h > 0;
}

static bool command_get_bounds(const mu_Command *cmd, mu_Rect *rect)
{
	switch (cmd->type) {
	case MU_COMMAND_TEXT:
		if (!renderer_get_text_bounds(cmd->text.font, cmd->text.str, cmd->text.pos,
					      rect)) {
			return false;
		}
		break;
	case MU_COMMAND_RECT:
		*rect = cmd->rect.rect;
		break;
	case MU_COMMAND_ICON:
		*rect = cmd->icon.rect;
		/* Icon strokes are computed from the rect and can extend by an inset for
		 * very small rects.
		 */
		*rect = mu_rect(rect->x - 2, rect->y - 2, rect->w + 4, rect->h + 4);
		break;
#ifdef CONFIG_MICROUI_DRAW_EXTENSIONS
	case MU_COMMAND_ARC: {
		int extent = cmd->arc.radius + (cmd->arc.thickness + 1) / 2 + 1;

		*rect = mu_rect(cmd->arc.center.x - extent, cmd->arc.center.y - extent,
				extent * 2 + 1, extent * 2 + 1);
		break;
	}
	case MU_COMMAND_CIRCLE: {
		int extent = cmd->circle.radius + 1;

		*rect = mu_rect(cmd->circle.center.x - extent, cmd->circle.center.y - extent,
				extent * 2 + 1, extent * 2 + 1);
		break;
	}
	case MU_COMMAND_LINE: {
		uint8_t thickness = (uint8_t)cmd->line.thickness;
		int half = thickness / 2;
		int min_x = mu_min(cmd->line.p0.x, cmd->line.p1.x) - half;
		int min_y = mu_min(cmd->line.p0.y, cmd->line.p1.y) - half;
		int max_x = mu_max(cmd->line.p0.x, cmd->line.p1.x) + half;
		int max_y = mu_max(cmd->line.p0.y, cmd->line.p1.y) + half;

		*rect = mu_rect(min_x, min_y, max_x - min_x + 1, max_y - min_y + 1);
		break;
	}
	case MU_COMMAND_IMAGE: {
		int width = 0;
		int height = 0;
		const struct mu_ImageDescriptor *img_desc = cmd->image.image;

		if (img_desc == NULL || img_desc->data == NULL) {
			return false;
		}
		mu_get_img_dimensions(cmd->image.image, &width, &height);
		if (width <= 0 || height <= 0) {
			return false;
		}
		*rect = mu_rect(cmd->image.pos.x, cmd->image.pos.y, width, height);
		break;
	}
	case MU_COMMAND_TRIANGLE: {
		int min_x =
			mu_min(cmd->triangle.p0.x, mu_min(cmd->triangle.p1.x, cmd->triangle.p2.x));
		int min_y =
			mu_min(cmd->triangle.p0.y, mu_min(cmd->triangle.p1.y, cmd->triangle.p2.y));
		int max_x =
			mu_max(cmd->triangle.p0.x, mu_max(cmd->triangle.p1.x, cmd->triangle.p2.x));
		int max_y =
			mu_max(cmd->triangle.p0.y, mu_max(cmd->triangle.p1.y, cmd->triangle.p2.y));

		*rect = mu_rect(min_x, min_y, max_x - min_x + 2, max_y - min_y + 2);
		break;
	}
#endif /* CONFIG_MICROUI_DRAW_EXTENSIONS */
	default:
		return false;
	}

	*rect = intersect_rects(*rect, screen_rect);
	return rect->w > 0 && rect->h > 0;
}

static mu_Rect dirty_state_to_rect(const struct dirty_command_state *state)
{
	return mu_rect(state->x, state->y, state->w, state->h);
}

static bool dirty_command_uses_alpha(const mu_Command *cmd)
{
	if (!renderer_alpha_blending_active()) {
		return false;
	}

	switch (cmd->type) {
	case MU_COMMAND_TEXT:
		return cmd->text.color.a < 255;
	case MU_COMMAND_RECT:
		return cmd->rect.color.a < 255;
	case MU_COMMAND_ICON:
		return cmd->icon.color.a < 255;
#ifdef CONFIG_MICROUI_DRAW_EXTENSIONS
	case MU_COMMAND_ARC:
		return cmd->arc.color.a < 255;
	case MU_COMMAND_CIRCLE:
		return cmd->circle.color.a < 255;
	case MU_COMMAND_LINE:
		return cmd->line.color.a < 255;
	case MU_COMMAND_IMAGE:
		if (cmd->image.image != NULL) {
			const struct mu_ImageDescriptor *img_desc = cmd->image.image;

			return img_desc->pixel_format == PIXEL_FORMAT_ARGB_8888 ||
			       img_desc->pixel_format == PIXEL_FORMAT_AL_88;
		}
		return false;
	case MU_COMMAND_TRIANGLE:
		return cmd->triangle.color.a < 255;
#endif /* CONFIG_MICROUI_DRAW_EXTENSIONS */
	default:
		return false;
	}
}

static bool dirty_collect_rectangles(mu_Rect *rects, int *rect_count)
{
	bool force_full = !dirty_prev_valid;
	bool overflow = false;
	int count = 0;
	int i = 0;
	mu_Rect active_clip = screen_rect;
	mu_Command *cmd = NULL;

	dirty_frame_uses_alpha = false;

	while (mu_next_command(&mu_ctx, &cmd)) {
		if (cmd->type == MU_COMMAND_CLIP) {
			active_clip = intersect_rects(cmd->clip.rect, screen_rect);
			continue;
		}

		if (i >= CONFIG_MICROUI_DIRTY_COMMAND_COUNT) {
			overflow = true;
			break;
		}

		mu_Rect bounds = {0};
		bool has_bounds = command_get_bounds(cmd, &bounds);

		if (has_bounds) {
			bounds = intersect_rects(bounds, active_clip);
			has_bounds = bounds.w > 0 && bounds.h > 0;
		}

		if (dirty_command_uses_alpha(cmd)) {
			dirty_frame_uses_alpha = true;
		}

		struct dirty_command_state current = {
			.hash = dirty_hash_command(cmd, active_clip),
		};

		if (has_bounds) {
			current.x = (uint16_t)bounds.x;
			current.y = (uint16_t)bounds.y;
			current.w = (uint16_t)bounds.w;
			current.h = (uint16_t)bounds.h;
		}

		if (!force_full) {
			if (i < dirty_prev_command_count) {
				if (dirty_prev_commands[i].hash != current.hash) {
					if (!dirty_rects_add(
						    rects, &count,
						    dirty_state_to_rect(&dirty_prev_commands[i]))) {
						force_full = true;
					}
					if (!force_full && has_bounds &&
					    !dirty_rects_add(rects, &count, bounds)) {
						force_full = true;
					}
				}
			} else if (has_bounds) {
				if (!dirty_rects_add(rects, &count, bounds)) {
					force_full = true;
				}
			}
		}

		dirty_prev_commands[i] = current;
		i++;
	}

	if (!overflow && !force_full) {
		for (int j = i; j < dirty_prev_command_count; j++) {
			if (!dirty_rects_add(rects, &count,
					    dirty_state_to_rect(&dirty_prev_commands[j]))) {
				force_full = true;
				break;
			}
		}
	}

	if (overflow) {
		dirty_prev_valid = false;
		dirty_prev_command_count = 0;
		*rect_count = 0;
		LOG_WRN_ONCE("MicroUI dirty region: more than %d draw commands, using full redraws",
			     CONFIG_MICROUI_DIRTY_COMMAND_COUNT);
		return true;
	}

	dirty_prev_valid = true;
	dirty_prev_command_count = i;
	*rect_count = count;

	return force_full;
}

static bool renderer_can_flush_rect(const mu_Rect *rect)
{
	if (DISPLAY_BYTES_PER_PIXEL == 0 || renderer_is_mono_format()) {
		return false;
	}

	if (rect->x == 0 && rect->w == DISPLAY_WIDTH &&
	    DISPLAY_STRIDE == DISPLAY_WIDTH * DISPLAY_BYTES_PER_PIXEL) {
		return true;
	}

	size_t total_bytes = (size_t)rect->w * (size_t)rect->h * DISPLAY_BYTES_PER_PIXEL;

	return total_bytes > 0 && total_bytes <= CONFIG_MICROUI_DIRTY_FLUSH_BUFFER_SIZE;
}

static int renderer_present_rect(const mu_Rect *rect, bool is_last)
{
	struct display_buffer_descriptor desc = {
		.width = rect->w,
		.height = rect->h,
		.pitch = rect->w,
		.frame_incomplete = !is_last,
	};

	if (DISPLAY_BYTES_PER_PIXEL > 0 && rect->x == 0 && rect->w == DISPLAY_WIDTH &&
	    DISPLAY_STRIDE == DISPLAY_WIDTH * DISPLAY_BYTES_PER_PIXEL) {
		desc.pitch = DISPLAY_WIDTH;
		desc.buf_size = DISPLAY_STRIDE * rect->h;
		return display_write(display_dev, 0, rect->y, &desc,
				     display_buffer + rect->y * DISPLAY_STRIDE);
	}

	uint32_t row_bytes = rect->w * DISPLAY_BYTES_PER_PIXEL;
	uint32_t total_bytes = row_bytes * rect->h;

	if (total_bytes > CONFIG_MICROUI_DIRTY_FLUSH_BUFFER_SIZE) {
		return -EINVAL;
	}

	for (int row = 0; row < rect->h; row++) {
		const uint8_t *src = display_buffer + (rect->y + row) * DISPLAY_STRIDE +
				     rect->x * DISPLAY_BYTES_PER_PIXEL;

		memcpy(dirty_flush_buffer + row * row_bytes, src, row_bytes);
	}

	desc.buf_size = total_bytes;
	return display_write(display_dev, rect->x, rect->y, &desc, dirty_flush_buffer);
}
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

static void renderer_draw_commands(bool partial_update)
{
	mu_Command *cmd = NULL;

#ifndef CONFIG_MICROUI_DIRTY_RECTS
	(void)partial_update;
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

	while (mu_next_command(&mu_ctx, &cmd)) {
		if (cmd->type == MU_COMMAND_CLIP) {
			renderer_set_clip_rect(cmd->clip.rect);
			continue;
		}

#ifdef CONFIG_MICROUI_DIRTY_RECTS
		if (partial_update) {
			mu_Rect bounds;

			if (command_get_bounds(cmd, &bounds) &&
			    !dirty_rects_intersect(bounds, render_bounds)) {
				continue;
			}
		}
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

		switch (cmd->type) {
		case MU_COMMAND_TEXT:
			renderer_draw_text(cmd->text.font, cmd->text.str, cmd->text.pos,
					   cmd->text.color);
			break;
		case MU_COMMAND_RECT:
			renderer_draw_rect(cmd->rect.rect, cmd->rect.color);
			break;
		case MU_COMMAND_ICON:
			renderer_draw_icon(cmd->icon.id, cmd->icon.rect, cmd->icon.color);
			break;
#ifdef CONFIG_MICROUI_DRAW_EXTENSIONS
		case MU_COMMAND_ARC:
			renderer_draw_arc(cmd->arc.center, cmd->arc.radius, cmd->arc.thickness,
					  cmd->arc.start_angle, cmd->arc.end_angle, cmd->arc.color);
			break;
		case MU_COMMAND_CIRCLE:
			renderer_draw_circle(cmd->circle.center, cmd->circle.radius,
					     cmd->circle.color);
			break;
		case MU_COMMAND_LINE:
			renderer_draw_line(cmd->line.p0, cmd->line.p1, cmd->line.thickness,
					   cmd->line.color);
			break;
		case MU_COMMAND_IMAGE:
			renderer_draw_image(cmd->image.pos, cmd->image.image);
			break;
		case MU_COMMAND_TRIANGLE:
			renderer_draw_triangle(cmd->triangle.p0, cmd->triangle.p1,
					       cmd->triangle.p2, cmd->triangle.color);
			break;
#endif
		}
	}
}

void mu_set_bg_color(mu_Color color)
{
#ifdef CONFIG_MICROUI_DIRTY_RECTS
#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
	if (memcmp(&bg_color, &color, sizeof(color)) != 0) {
		dirty_bg_color_pending = true;
	}
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */
#endif /* CONFIG_MICROUI_DIRTY_RECTS */
	bg_color = color;
}

mu_Context *mu_get_context(void)
{
	return &mu_ctx;
}

void mu_render(void)
{
#ifdef CONFIG_MICROUI_DIRTY_RECTS
	if (DISPLAY_BYTES_PER_PIXEL == 0 || renderer_is_mono_format()) {
		dirty_bg_color_pending = false;
#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
		renderer_clear(bg_color);
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */
		renderer_draw_commands(false);
		renderer_present();
		return;
	}

	mu_Rect dirty_rects[CONFIG_MICROUI_DIRTY_RECT_COUNT];
	int dirty_count = 0;
	bool full_redraw = dirty_collect_rectangles(dirty_rects, &dirty_count);

#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
	if (dirty_bg_color_pending) {
		dirty_bg_color_pending = false;
		full_redraw = true;
	}

	/*
	 * Full-clear replicates the first row across the display, so translucent
	 * background colors cannot be reproduced by clearing only dirty rectangles.
	 */
	if (renderer_alpha_blending_active() && bg_color.a < 255) {
		full_redraw = true;
	}
#else
	/*
	 * Without clearing, full redraws composite translucent commands over the
	 * previous frame. Partial updates cannot reproduce that outside dirty
	 * rectangles, so use full redraws for frames that composite alpha.
	 */
	if (dirty_frame_uses_alpha) {
		full_redraw = true;
	}
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */

	if (!full_redraw && dirty_count == 0) {
#ifdef CONFIG_MICROUI_LAZY_REDRAW
		return;
#else
		full_redraw = true;
#endif /* CONFIG_MICROUI_LAZY_REDRAW */
	}

	if (!full_redraw) {
		if (dirty_partial_flush_disabled) {
			full_redraw = true;
		} else if ((display_caps.screen_info & SCREEN_INFO_X_ALIGNMENT_WIDTH) != 0 &&
			   !dirty_rects_expand_full_width(dirty_rects, &dirty_count)) {
			full_redraw = true;
		}
	}

	if (!full_redraw) {
		const uint64_t screen_area = (uint64_t)DISPLAY_WIDTH * DISPLAY_HEIGHT;
		uint64_t dirty_area = 0;

		for (int i = 0; i < dirty_count; i++) {
			if (!renderer_can_flush_rect(&dirty_rects[i])) {
				full_redraw = true;
				break;
			}
			dirty_area += (uint64_t)dirty_rects[i].w * dirty_rects[i].h;
		}

		if (!full_redraw && dirty_area >= screen_area) {
			full_redraw = true;
		}
	}

	if (!full_redraw) {
		bool flush_failed = false;

		for (int i = 0; i < dirty_count; i++) {
			mu_Rect rect = dirty_rects[i];

			render_bounds = rect;
			clip_rect = rect;

#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
			renderer_clear_rect(rect, bg_color);
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */
			renderer_draw_commands(true);

			if (renderer_present_rect(&rect, i == dirty_count - 1) != 0) {
				dirty_partial_flush_disabled = true;
				flush_failed = true;
				break;
			}
		}

		renderer_reset_clip();

		if (!flush_failed) {
			return;
		}

		LOG_WRN_ONCE("MicroUI dirty region: partial display update failed, "
			     "falling back to full redraws");
	}

	renderer_reset_clip();
#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
	renderer_clear(bg_color);
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */
	renderer_draw_commands(false);
	renderer_present();
#else
#ifdef CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW
	renderer_clear(bg_color);
#endif /* CONFIG_MICROUI_RENDER_CLEAR_BEFORE_DRAW */
	renderer_draw_commands(false);
	renderer_present();
#endif /* CONFIG_MICROUI_DIRTY_RECTS */
}

bool mu_needs_redraw(void)
{
	static mu_Id previous_command_hash;
	mu_Id current_command_hash =
		mu_get_id(&mu_ctx, &mu_ctx.command_list.items, mu_ctx.command_list.idx);

#ifdef CONFIG_MICROUI_DIRTY_RECTS
	if (dirty_bg_color_pending) {
		previous_command_hash = current_command_hash;
		return true;
	}
#endif /* CONFIG_MICROUI_DIRTY_RECTS */

	if (current_command_hash == previous_command_hash) {
		return false;
	}
	previous_command_hash = current_command_hash;

	return true;
}

bool mu_handle_tick(void)
{
#ifdef CONFIG_MICROUI_INPUT
	mu_handle_input_events();
#endif /* CONFIG_MICROUI_INPUT */

	if (frame_cb) {
		frame_cb(&mu_ctx);
	}

#ifdef CONFIG_MICROUI_LAZY_REDRAW
	if (!mu_needs_redraw()) {
		return false;
	}
#endif /* CONFIG_MICROUI_LAZY_REDRAW */

	mu_render();

	return true;
}

#ifdef CONFIG_MICROUI_EVENT_LOOP

static int64_t refresh_period_ticks(void)
{
	int64_t ticks = (int64_t)k_ms_to_ticks_ceil64(CONFIG_MICROUI_DISPLAY_REFRESH_PERIOD);

	return ticks > 0 ? ticks : 1;
}

static int64_t next_refresh_slot;

static void microui_loop_work(struct k_work *work)
{
	int64_t period = refresh_period_ticks();
	int64_t now;
	int64_t delay_ticks;

	mu_handle_tick();

	now = k_uptime_ticks();
	next_refresh_slot += period;

	if (next_refresh_slot <= now) {
#ifdef CONFIG_MICROUI_EVENT_LOOP_OVERRUN_SKIP
		/* Advance to the next refresh slot that has not passed yet. */
		do {
			next_refresh_slot += period;
		} while (next_refresh_slot <= now);
#else
		/* Run the next frame immediately, then resume from its start time. */
		next_refresh_slot = now;
#endif
	}

	delay_ticks = next_refresh_slot - now;
	k_work_schedule_for_queue(&mu_work_queue, k_work_delayable_from_work(work),
				  delay_ticks == 0 ? K_NO_WAIT : K_TICKS(delay_ticks));
}

static K_WORK_DELAYABLE_DEFINE(mu_loop_work, microui_loop_work);

int mu_event_loop_start(void)
{
	__ASSERT(frame_cb, "Process frame callback not set!");
	next_refresh_slot = k_uptime_ticks();
	k_work_queue_start(&mu_work_queue, mu_work_stack, K_KERNEL_STACK_SIZEOF(mu_work_stack),
			   CONFIG_MICROUI_EVENT_LOOP_THREAD_PRIORITY, NULL);
	k_work_submit_to_queue(&mu_work_queue, &mu_loop_work.work);
	return 0;
}

int mu_event_loop_stop(void)
{
	return k_work_queue_stop(&mu_work_queue, K_FOREVER);
}

#endif /* CONFIG_MICROUI_EVENT_LOOP */

int mu_setup(mu_process_frame_cb cb)
{
	if (!cb) {
		return -EINVAL;
	}

	frame_cb = cb;
	renderer_init();

	mu_init(&mu_ctx);
	mu_ctx.text_width = renderer_get_text_width;
	mu_ctx.text_height = renderer_get_text_height;
	mu_ctx.img_dimensions = mu_get_img_dimensions;
	mu_ctx.get_time_ms = k_uptime_get_32;

#ifdef CONFIG_MICROUI_EVENT_LOOP
	k_work_queue_init(&mu_work_queue);
#endif /* CONFIG_MICROUI_EVENT_LOOP */

	return 0;
}
