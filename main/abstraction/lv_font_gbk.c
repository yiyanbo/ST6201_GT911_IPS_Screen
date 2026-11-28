/**
 * @file    lv_font_gbk.c
 * @brief   L3 抽象层：GBK 点阵字库 -> LVGL 字体适配
 *
 * ★ 单位陷阱（踩过一次）：LVGL 9 的 glyph_dsc.adv_w / box_w 是**整数像素**，
 *   LVGL 8 才是 1/16 像素。写错时不会报错，只会把整行字推出屏外。
 */
#include <stdint.h>
#include <stddef.h>

#include "lvgl.h"
#include "font_gbk.h"
#include "lv_font_gbk.h"

#define TAG_LINE_H_16   20
#define TAG_BASE_16     5
#define TAG_LINE_H_24   30
#define TAG_BASE_24     7

typedef struct {
    int size;           /* 16 / 24 */
    int line_h;
    int base_line;
} gbk_ctx_t;

static gbk_ctx_t s_ctx16 = { 16, TAG_LINE_H_16, TAG_BASE_16 };
static gbk_ctx_t s_ctx24 = { 24, TAG_LINE_H_24, TAG_BASE_24 };

static bool gbk_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                              uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;

    const gbk_ctx_t *ctx = (const gbk_ctx_t *)font->dsc;
    if (ctx == NULL) {
        return false;
    }

    const uint8_t *bmp = NULL;
    if (!font_gbk_glyph(letter, ctx->size, &bmp) || bmp == NULL) {
        return false;                   /* 交给 fallback */
    }

    /* gid 是 union{index, src}：我们不使用 LVGL 的字形索引，
     * 借 src 把位图指针带到 get_glyph_bitmap（该回调拿不到 letter）。 */
    dsc_out->gid.src        = bmp;
    dsc_out->format         = LV_FONT_GLYPH_FORMAT_A1;
    dsc_out->req_raw_bitmap = 0;        /* 要求我们自己解码到 draw_buf */

    /* ★ adv_w / box_w 单位是「整数像素」，不是 LVGL 8 的 1/16 像素。
     *   v9 的 lv_font_fmt_txt.c:256 内部做 `adv_w = (adv_w + 8) >> 4` 把 1/16
     *   转成像素后才写进 dsc，所以回调里必须直接给像素。
     *   早期写成 size*16=256，等于每字前进 256px，整行字被推到屏外，
     *   只有恰巧落在屏内那一个字符可见（现象：每个按钮只剩一个汉字）。
     *
     *   ASCII 占左半格：字库里 16x16 段的 ASCII 是 8 宽（右半 8 列全空），
     *   所以盒宽/步进都取半格，否则字符之间会空出一格。 */
    const bool half = (letter < 0x80) && (ctx->size == 16);
    dsc_out->adv_w          = (uint16_t)(half ? ctx->size / 2 : ctx->size);
    dsc_out->box_w          = (uint16_t)(half ? ctx->size / 2 : ctx->size);
    dsc_out->box_h          = (uint16_t)ctx->size;
    dsc_out->ofs_x          = 0;
    /* ofs_y = 字形底边相对基线的偏移（向上为正）。-1 表示底边下探 1px，
     * 顶边正好落在基线上方 15px = 20px 行高的顶端，与内置 CJK 字体同档。 */
    dsc_out->ofs_y          = -1;
    dsc_out->stride         = (uint16_t)((ctx->size + 7) / 8);
    dsc_out->is_placeholder = 0;
    return true;
}

static const void *gbk_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    if (g_dsc == NULL || g_dsc->gid.src == NULL || draw_buf == NULL) {
        return NULL;
    }
    if (draw_buf->data == NULL) {
        return NULL;
    }

    const lv_font_t *font = g_dsc->resolved_font;
    const gbk_ctx_t *ctx = (font != NULL) ? (const gbk_ctx_t *)font->dsc : NULL;
    if (ctx == NULL) {
        return NULL;
    }

    const uint8_t *src    = (const uint8_t *)g_dsc->gid.src;
    const uint32_t src_bpr = (uint32_t)((ctx->size + 7) / 8);   /* 字库自身每行字节 */
    const uint32_t dst_stride = draw_buf->header.stride;
    uint8_t *dst = draw_buf->data;

    /* 按 dsc 里的盒宽/盒高解码：ASCII 盒宽 8（取左半格），汉字 16。
     * draw_buf 由 LVGL 按 box_w/box_h 分配，所以 dst_stride 可能是 8 也可能是 16，
     * 必须用 draw_buf 的 stride 而不是字库的 bpr，否则 ASCII 会串行。 */
    int w = (int)g_dsc->box_w;
    int h = (int)g_dsc->box_h;
    if (w > ctx->size) w = ctx->size;
    if (h > ctx->size) h = ctx->size;

    /* 1bpp -> A8。字库位图行优先、MSB 为第 0 列。 */
    for (int y = 0; y < h; y++) {
        const uint8_t *srow = src + (uint32_t)y * src_bpr;
        uint8_t       *drow = dst + (uint32_t)y * dst_stride;
        for (int x = 0; x < w; x++) {
            drow[x] = (srow[x >> 3] & (0x80u >> (x & 7))) ? 0xFF : 0x00;
        }
    }

    g_dsc->stride = (uint16_t)dst_stride;
    return draw_buf;
}

static lv_font_t s_font16 = {
    .dsc                     = &s_ctx16,
    .fallback                = NULL,
    .user_data               = NULL,
    .get_glyph_dsc           = gbk_get_glyph_dsc,
    .get_glyph_bitmap        = gbk_get_glyph_bitmap,
    .release_glyph           = NULL,
    .line_height             = TAG_LINE_H_16,
    .base_line               = TAG_BASE_16,
    .cap_height              = 12,
    .x_height                = 9,
    .subpx                   = LV_FONT_SUBPX_NONE,
    .kerning                 = LV_FONT_KERNING_NONE,
    .static_bitmap           = 0,       /* 返回 scratch buffer，不是常驻位图 */
    .underline_position      = -2,
    .underline_thickness     = 1,
};

static lv_font_t s_font24 = {
    .dsc                     = &s_ctx24,
    .fallback                = NULL,
    .user_data               = NULL,
    .get_glyph_dsc           = gbk_get_glyph_dsc,
    .get_glyph_bitmap        = gbk_get_glyph_bitmap,
    .release_glyph           = NULL,
    .line_height             = TAG_LINE_H_24,
    .base_line               = TAG_BASE_24,
    .cap_height              = 18,
    .x_height                = 13,
    .subpx                   = LV_FONT_SUBPX_NONE,
    .kerning                 = LV_FONT_KERNING_NONE,
    .static_bitmap           = 0,
    .underline_position      = -3,
    .underline_thickness     = 2,
};

const lv_font_t *lv_font_gbk_get(int size)
{
    switch (size) {
    case 16:
        return &s_font16;
    case 24:
        return &s_font24;
    default:
        return NULL;
    }
}
