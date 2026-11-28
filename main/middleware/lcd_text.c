/**
 * @file    lcd_text.c
 * @brief   点阵文字绘制（1px 黑描边 + 整数倍放大）
 *
 * 两条路径：
 *   - ASCII（lcd_text_draw*）：内置 8x16 字模，宽 8 高 16
 *   - CJK   （lcd_text_draw_cjk*）：font_gbk 字库，16 或 24 见方；
 *     16 号行内的 ASCII 仍走 8x16 字模以保持紧凑排布
 *
 * 描边实现：对每个点阵像素，向 8 邻域写 scale x scale 的黑色方块。
 * 若邻域像素本身也属于同一字符的笔画，则跳过 —— 那块随后会被前景覆盖，
 * 跳过可省掉一半写入量。
 *
 * 裁剪：所有写入都先过 clip 框求交。整块落在框内才画，跨界的块整块跳过
 * （块边长 = scale，即 scale=1 时是精确的像素级裁剪）。
 */
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include "board_pins.h"
#include "lcd_font_8x16.h"
#include "font_gbk.h"
#include "lcd_text.h"

#define COL_OUTLINE 0x0000      /* 描边黑 */

typedef struct {
    int x0, y0, x1, y1;         /* 半开区间 [x0,x1) x [y0,y1) */
} clip_t;

/* 写一个 scale x scale 的实心方块；整块不在裁剪框内则跳过 */
static void put_block(uint16_t *fb, int x, int y, int scale, uint16_t color,
                      const clip_t *cl)
{
    if (x < 0 || y < 0 ||
        x + scale > BOARD_LCD_H_RES || y + scale > BOARD_LCD_V_RES) {
        return;
    }
    if (x < cl->x0 || y < cl->y0 || x + scale > cl->x1 || y + scale > cl->y1) {
        return;
    }
    for (int r = 0; r < scale; r++) {
        uint16_t *p = fb + (size_t)(y + r) * BOARD_LCD_H_RES + x;
        for (int c = 0; c < scale; c++) {
            p[c] = color;
        }
    }
}

/* 通用位图取点：行优先，每行 bpr 字节，MSB = 第 0 列，越界视为空 */
static inline bool bmp_bit(const uint8_t *g, int bpr, int gw, int gh,
                           int row, int col)
{
    if (row < 0 || row >= gh || col < 0 || col >= gw) {
        return false;
    }
    return (g[row * bpr + (col >> 3)] & (0x80 >> (col & 7))) != 0;
}

/* 位图描边（8 邻域） */
static void bmp_outline(uint16_t *fb, int x, int y, const uint8_t *g,
                        int gw, int gh, int bpr, int scale, const clip_t *cl)
{
    for (int row = 0; row < gh; row++) {
        for (int col = 0; col < gw; col++) {
            if (!bmp_bit(g, bpr, gw, gh, row, col)) {
                continue;
            }
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (dx == 0 && dy == 0) {
                        continue;                       /* 中心是前景 */
                    }
                    if (bmp_bit(g, bpr, gw, gh, row + dy, col + dx)) {
                        continue;                       /* 同字内部笔画 */
                    }
                    put_block(fb, x + (col + dx) * scale,
                                  y + (row + dy) * scale, scale, COL_OUTLINE, cl);
                }
            }
        }
    }
}

/* 位图前景 */
static void bmp_fill(uint16_t *fb, int x, int y, const uint8_t *g,
                     int gw, int gh, int bpr, int scale, uint16_t color,
                     const clip_t *cl)
{
    for (int row = 0; row < gh; row++) {
        for (int col = 0; col < gw; col++) {
            if (!bmp_bit(g, bpr, gw, gh, row, col)) {
                continue;
            }
            put_block(fb, x + col * scale, y + row * scale, scale, color, cl);
        }
    }
}

/* ---------------- UTF-8 解码 ---------------- */

/** 取下一个码点。返回消耗的字节数；串尾返回 0；非法序列按 '?' 消耗 1 字节 */
static int utf8_next(const char *s, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] == 0) {
        *cp = 0;
        return 0;
    }
    if (p[0] < 0x80) {
        *cp = p[0];
        return 1;
    }

    int n;
    uint32_t v;
    if ((p[0] & 0xE0) == 0xC0)      { n = 2; v = p[0] & 0x1Fu; }
    else if ((p[0] & 0xF0) == 0xE0) { n = 3; v = p[0] & 0x0Fu; }
    else if ((p[0] & 0xF8) == 0xF0) { n = 4; v = p[0] & 0x07u; }
    else {
        *cp = '?';
        return 1;
    }
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *cp = '?';
            return 1;
        }
        v = (v << 6) | (p[i] & 0x3Fu);
    }
    *cp = v;
    return n;
}

/* ---------------- CJK 字形获取 ---------------- */

/** 单字符宽度（不含 scale）：16 号行 ASCII 用 8 宽，其余一律 size 见方 */
static int glyph_adv(uint32_t cp, int size)
{
    return (size == 16 && cp < 0x80) ? 8 : size;
}

/** 取字形位图，返回 NULL 时该字符按 '?' 兜底 */
static const uint8_t *fetch_glyph(uint32_t cp, int size,
                                  int *gw, int *gh, int *bpr)
{
    if (size == 16 && cp < 0x80) {
        if (cp < 0x20 || cp > 0x7E) {
            cp = '?';
        }
        *gw = LCD_FONT_W;
        *gh = LCD_FONT_H;
        *bpr = 1;
        return k_font8x16[cp - LCD_FONT_FIRST];
    }

    const uint8_t *g = NULL;
    if (font_gbk_glyph(cp, size, &g)) {
        *gw = size;
        *gh = size;
        *bpr = (size + 7) / 8;
        return g;
    }

    /* 缺字兜底：8x16 的 '?'（24 号行也用它，宁窄勿空） */
    *gw = LCD_FONT_W;
    *gh = LCD_FONT_H;
    *bpr = 1;
    return k_font8x16['?' - LCD_FONT_FIRST];
}

/* ---------------- ASCII 8x16 接口（原有行为不变） ---------------- */

void lcd_text_draw(uint16_t *fb, int x, int y, const char *s,
                   uint16_t color, int scale)
{
    lcd_text_draw_clip(fb, x, y, s, color, scale, 0, 0,
                       BOARD_LCD_H_RES, BOARD_LCD_V_RES);
}

void lcd_text_draw_clip(uint16_t *fb, int x, int y, const char *s,
                        uint16_t color, int scale,
                        int cx, int cy, int cw, int ch)
{
    if (!fb || !s || scale < 1 || cw <= 0 || ch <= 0) {
        return;
    }

    clip_t cl = { cx, cy, cx + cw, cy + ch };
    if (cl.x0 < 0) {
        cl.x0 = 0;
    }
    if (cl.y0 < 0) {
        cl.y0 = 0;
    }
    if (cl.x1 > BOARD_LCD_H_RES) {
        cl.x1 = BOARD_LCD_H_RES;
    }
    if (cl.y1 > BOARD_LCD_V_RES) {
        cl.y1 = BOARD_LCD_V_RES;
    }
    if (cl.x0 >= cl.x1 || cl.y0 >= cl.y1) {
        return;
    }

    /* 整串先描边、再统一填前景：否则后一个字符的描边会盖掉前一个的笔画 */
    int x0 = x;
    for (const char *p = s; *p; p++, x += LCD_FONT_W * scale) {
        unsigned char c = (unsigned char)*p;
        if (c < LCD_FONT_FIRST || c > LCD_FONT_LAST) {
            c = '?';
        }
        bmp_outline(fb, x, y, k_font8x16[c - LCD_FONT_FIRST],
                    LCD_FONT_W, LCD_FONT_H, 1, scale, &cl);
    }

    x = x0;
    for (const char *p = s; *p; p++, x += LCD_FONT_W * scale) {
        unsigned char c = (unsigned char)*p;
        if (c < LCD_FONT_FIRST || c > LCD_FONT_LAST) {
            c = '?';
        }
        bmp_fill(fb, x, y, k_font8x16[c - LCD_FONT_FIRST],
                 LCD_FONT_W, LCD_FONT_H, 1, scale, color, &cl);
    }
}

int lcd_text_width(const char *s, int scale)
{
    return s ? (int)strlen(s) * LCD_FONT_W * scale : 0;
}

/* ---------------- CJK 接口 ---------------- */

static void clip_fix(clip_t *cl, int cx, int cy, int cw, int ch)
{
    cl->x0 = cx < 0 ? 0 : cx;
    cl->y0 = cy < 0 ? 0 : cy;
    cl->x1 = cx + cw > BOARD_LCD_H_RES ? BOARD_LCD_H_RES : cx + cw;
    cl->y1 = cy + ch > BOARD_LCD_V_RES ? BOARD_LCD_V_RES : cy + ch;
}

void lcd_text_draw_cjk_clip(uint16_t *fb, int x, int y, const char *utf8,
                            uint16_t color, int size, int scale,
                            int cx, int cy, int cw, int ch)
{
    if (!fb || !utf8 || scale < 1 || cw <= 0 || ch <= 0 ||
        (size != 16 && size != 24)) {
        return;
    }

    clip_t cl;
    clip_fix(&cl, cx, cy, cw, ch);
    if (cl.x0 >= cl.x1 || cl.y0 >= cl.y1) {
        return;
    }

    /* 整串先描边、再统一填前景 */
    int x0 = x;
    const char *p = utf8;
    while (*p) {
        uint32_t cp;
        p += utf8_next(p, &cp);
        int gw, gh, bpr;
        const uint8_t *g = fetch_glyph(cp, size, &gw, &gh, &bpr);
        bmp_outline(fb, x, y, g, gw, gh, bpr, scale, &cl);
        x += glyph_adv(cp, size) * scale;
    }

    x = x0;
    p = utf8;
    while (*p) {
        uint32_t cp;
        p += utf8_next(p, &cp);
        int gw, gh, bpr;
        const uint8_t *g = fetch_glyph(cp, size, &gw, &gh, &bpr);
        bmp_fill(fb, x, y, g, gw, gh, bpr, scale, color, &cl);
        x += glyph_adv(cp, size) * scale;
    }
}

void lcd_text_draw_cjk(uint16_t *fb, int x, int y, const char *utf8,
                       uint16_t color, int size, int scale)
{
    lcd_text_draw_cjk_clip(fb, x, y, utf8, color, size, scale,
                           0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
}

int lcd_text_width_cjk(const char *utf8, int size, int scale)
{
    if (!utf8 || scale < 1) {
        return 0;
    }
    int w = 0;
    const char *p = utf8;
    while (*p) {
        uint32_t cp;
        p += utf8_next(p, &cp);
        w += glyph_adv(cp, size) * scale;
    }
    return w;
}
