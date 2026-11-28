/**
 * @file    gfx.c
 * @brief   L2 中间层：RGB565 基础图元实现
 *
 * 实现要点：
 *   1. alpha 混合用定点近似 (x*257)>>16 代替除以 255，避免每像素三次除法；
 *      65025*257>>16 = 255，误差 <=1，肉眼不可见。
 *   2. 圆角用"按行计算内缩量"实现：圆心在 (x+r, y+r)，该行到圆心的
 *      垂直距离 fy = dy-0.5，半宽 = sqrt(r^2-fy^2)，内缩 = r - 半宽。
 *   3. 描边用"相邻两行跨度之差"补出圆弧台阶，避免逐像素做 4 邻域判断。
 */
#include <string.h>
#include <math.h>
#include "board_pins.h"
#include "gfx.h"

/* ---- 内部：单像素混合 ---- */
static inline uint16_t blend565(uint16_t dst, uint16_t color, uint8_t a)
{
    uint32_t ia = 255u - a;
    uint32_t dr = (dst   >> 11) & 0x1Fu, dg = (dst   >> 5) & 0x3Fu, db = dst   & 0x1Fu;
    uint32_t sr = (color >> 11) & 0x1Fu, sg = (color >> 5) & 0x3Fu, sb = color & 0x1Fu;

    uint32_t r = ((sr * a + dr * ia) * 257u) >> 16;
    uint32_t g = ((sg * a + dg * ia) * 257u) >> 16;
    uint32_t b = ((sb * a + db * ia) * 257u) >> 16;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* ---- 内部：把矩形裁剪到屏幕，返回 false 表示完全不可见 ---- */
static bool clip_rect(int *x, int *y, int *w, int *h, int stride)
{
    if (*w <= 0 || *h <= 0) {
        return false;
    }
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > stride)            { *w = stride - *x; }
    if (*y + *h > BOARD_LCD_V_RES)   { *h = BOARD_LCD_V_RES - *y; }
    return (*w > 0 && *h > 0);
}

bool gfx_rect_clip_screen(gfx_rect_t *r)
{
    if (!r) {
        return false;
    }
    int x = r->x, y = r->y, w = r->w, h = r->h;
    if (!clip_rect(&x, &y, &w, &h, BOARD_LCD_H_RES)) {
        return false;
    }
    r->x = x;
    r->y = y;
    r->w = w;
    r->h = h;
    return true;
}

void gfx_blend_fill(uint16_t *canvas, int stride,
                    int x, int y, int w, int h,
                    uint16_t color, uint8_t alpha)
{
    if (!canvas || alpha == 0 || stride <= 0) {
        return;
    }
    if (!clip_rect(&x, &y, &w, &h, stride)) {
        return;
    }

    for (int r = 0; r < h; r++) {
        uint16_t *p = canvas + (size_t)(y + r) * stride + x;
        if (alpha == 255) {
            for (int c = 0; c < w; c++) {
                p[c] = color;
            }
        } else {
            for (int c = 0; c < w; c++) {
                p[c] = blend565(p[c], color, alpha);
            }
        }
    }
}

/* ---- 内部：第 row 行的左右内缩量（圆角区域） ---- */
static int row_inset(int radius, int row, int h)
{
    int dy;
    if (row < radius) {
        dy = radius - row;
    } else if (row >= h - radius) {
        dy = row - (h - radius) + 1;
    } else {
        return 0;
    }

    float fy = (float)dy - 0.5f;
    float fx = sqrtf((float)(radius * radius) - fy * fy);
    int inset = radius - (int)(fx + 0.5f);
    return (inset < 0) ? 0 : inset;
}

/* ---- 内部：区间求交 ---- */
static inline void isect(int a0, int a1, int b0, int b1, int *o0, int *o1)
{
    *o0 = (a0 > b0) ? a0 : b0;
    *o1 = (a1 < b1) ? a1 : b1;
}

/* ---- 内部：在裁剪框内画实心矩形 ---- */
static void fill_clipped(uint16_t *canvas, int stride,
                         int xa, int xb, int ya, int yb,
                         int x0, int x1, int y0, int y1,
                         uint16_t color, uint8_t alpha)
{
    int ix0, ix1, iy0, iy1;
    isect(xa, xb, x0, x1, &ix0, &ix1);
    isect(ya, yb, y0, y1, &iy0, &iy1);
    if (ix0 < ix1 && iy0 < iy1) {
        gfx_blend_fill(canvas, stride, ix0, iy0, ix1 - ix0, iy1 - iy0, color, alpha);
    }
}

void gfx_fill_round_rect_clip(uint16_t *canvas, int stride,
                              int x, int y, int w, int h, int radius,
                              uint16_t color, uint8_t alpha,
                              int cx, int cy, int cw, int ch)
{
    if (!canvas || alpha == 0 || stride <= 0 || w <= 0 || h <= 0 || cw <= 0 || ch <= 0) {
        return;
    }

    int x0, x1, y0, y1;
    isect(x, x + w, cx, cx + cw, &x0, &x1);
    isect(y, y + h, cy, cy + ch, &y0, &y1);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    if (radius <= 0 || radius * 2 > w || radius * 2 > h) {
        gfx_blend_fill(canvas, stride, x0, y0, x1 - x0, y1 - y0, color, alpha);
        return;
    }

    for (int r = y0 - y; r < y1 - y; r++) {
        int inset = row_inset(radius, r, h);
        int l     = x + inset;
        int rr    = x + w - inset;
        if (l  < x0) { l  = x0; }
        if (rr > x1) { rr = x1; }
        if (rr > l) {
            gfx_blend_fill(canvas, stride, l, y + r, rr - l, 1, color, alpha);
        }
    }
}

void gfx_fill_round_rect(uint16_t *canvas, int stride,
                         int x, int y, int w, int h, int radius,
                         uint16_t color, uint8_t alpha)
{
    gfx_fill_round_rect_clip(canvas, stride, x, y, w, h, radius,
                             color, alpha, 0, 0, stride, BOARD_LCD_V_RES);
}

void gfx_stroke_round_rect_clip(uint16_t *canvas, int stride,
                                int x, int y, int w, int h, int radius,
                                uint16_t color, uint8_t alpha,
                                int cx, int cy, int cw, int ch)
{
    if (!canvas || alpha == 0 || stride <= 0 || w <= 0 || h <= 0 || cw <= 0 || ch <= 0) {
        return;
    }

    int x0, x1, y0, y1;
    isect(x, x + w, cx, cx + cw, &x0, &x1);
    isect(y, y + h, cy, cy + ch, &y0, &y1);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    if (radius <= 0 || radius * 2 > w || radius * 2 > h) {
        fill_clipped(canvas, stride, x, x + w, y,         y + 1,     x0, x1, y0, y1, color, alpha); /* 上 */
        fill_clipped(canvas, stride, x, x + w, y + h - 1, y + h,     x0, x1, y0, y1, color, alpha); /* 下 */
        fill_clipped(canvas, stride, x, x + 1, y,         y + h,     x0, x1, y0, y1, color, alpha); /* 左 */
        fill_clipped(canvas, stride, x + w - 1, x + w, y, y + h,     x0, x1, y0, y1, color, alpha); /* 右 */
        return;
    }

    int prev_inset = row_inset(radius, 0, h);

    for (int r = 0; r < h; r++) {
        int yy = y + r;
        if (yy < y0 || yy >= y1) {
            prev_inset = row_inset(radius, r, h);
            continue;                       /* 行不在裁剪框内，跳过（保持 prev_inset 递推） */
        }

        int inset = row_inset(radius, r, h);
        int l     = x + inset;
        int rr    = x + w - 1 - inset;

        if (r == 0 || r == h - 1) {
            /* 上/下平直边 */
            fill_clipped(canvas, stride, l, rr + 1, yy, yy + 1, x0, x1, y0, y1, color, alpha);
        } else {
            /* 左右两条竖边 */
            fill_clipped(canvas, stride, l,  l + 1,  yy, yy + 1, x0, x1, y0, y1, color, alpha);
            fill_clipped(canvas, stride, rr, rr + 1, yy, yy + 1, x0, x1, y0, y1, color, alpha);
            /* 圆弧台阶：与上一行跨度不同的部分补横线 */
            if (prev_inset > inset) {
                int d = prev_inset - inset;
                fill_clipped(canvas, stride, l, l + d, yy, yy + 1, x0, x1, y0, y1, color, alpha);
                fill_clipped(canvas, stride, rr - d + 1, rr + 1, yy, yy + 1,
                             x0, x1, y0, y1, color, alpha);
            }
        }
        prev_inset = inset;
    }
}

void gfx_stroke_round_rect(uint16_t *canvas, int stride,
                           int x, int y, int w, int h, int radius,
                           uint16_t color, uint8_t alpha)
{
    gfx_stroke_round_rect_clip(canvas, stride, x, y, w, h, radius,
                               color, alpha, 0, 0, stride, BOARD_LCD_V_RES);
}

void gfx_copy_from(uint16_t *canvas, int stride, int x, int y,
                   const uint16_t *src, int src_stride, int src_x, int src_y,
                   int w, int h)
{
    if (!canvas || !src || stride <= 0 || src_stride <= 0 || w <= 0 || h <= 0) {
        return;
    }

    /* 目标裁剪：越界部分裁掉，源坐标同步平移，保持像素对应关系 */
    int dx = 0, dy = 0;
    if (x < 0) { dx = -x; w += x; x = 0; }
    if (y < 0) { dy = -y; h += y; y = 0; }
    if (x + w > stride)          { w = stride - x; }
    if (y + h > BOARD_LCD_V_RES) { h = BOARD_LCD_V_RES - y; }
    if (w <= 0 || h <= 0) {
        return;
    }

    src_x += dx;
    src_y += dy;

    for (int r = 0; r < h; r++) {
        memcpy(canvas + (size_t)(y + r) * stride + x,
               src    + (size_t)(src_y + r) * src_stride + src_x,
               (size_t)w * sizeof(uint16_t));
    }
}

void gfx_blend_sprite(uint16_t *canvas, int stride,
                      int x, int y, const uint16_t *spr, int sw, int sh,
                      uint16_t transparent, uint8_t alpha)
{
    gfx_blend_sprite_clip(canvas, stride, x, y, spr, sw, sh,
                          transparent, alpha, 0, 0, stride, BOARD_LCD_V_RES);
}

void gfx_blend_sprite_clip(uint16_t *canvas, int stride,
                           int x, int y, const uint16_t *spr, int sw, int sh,
                           uint16_t transparent, uint8_t alpha,
                           int cx, int cy, int cw, int ch)
{
    if (!canvas || !spr || stride <= 0 || sw <= 0 || sh <= 0 || alpha == 0 ||
        cw <= 0 || ch <= 0) {
        return;
    }

    /* 逐行裁剪：源行/列偏移与目标同步平移，保持像素对应。
     * 顺序很关键 —— 先与裁剪框求交，再与画布求交，两次平移都要累加到
     * 源偏移上，否则精灵会整体错位。 */
    int sx = 0, sy = 0, w = sw, h = sh;

    if (x < cx) { sx += cx - x; w -= cx - x; x = cx; }
    if (y < cy) { sy += cy - y; h -= cy - y; y = cy; }
    if (x + w > cx + cw) { w = cx + cw - x; }
    if (y + h > cy + ch) { h = cy + ch - y; }
    if (w <= 0 || h <= 0) {
        return;
    }

    if (x < 0) { sx += -x; w -= -x; x = 0; }
    if (y < 0) { sy += -y; h -= -y; y = 0; }
    if (x + w > stride)          { w = stride - x; }
    if (y + h > BOARD_LCD_V_RES) { h = BOARD_LCD_V_RES - y; }
    if (w <= 0 || h <= 0) {
        return;
    }

    for (int r = 0; r < h; r++) {
        const uint16_t *s = spr + (size_t)(sy + r) * sw + sx;
        uint16_t       *d = canvas + (size_t)(y + r) * stride + x;

        if (alpha == 255) {
            for (int c = 0; c < w; c++) {
                if (s[c] != transparent) {
                    d[c] = s[c];
                }
            }
        } else {
            for (int c = 0; c < w; c++) {
                if (s[c] != transparent) {
                    d[c] = blend565(d[c], s[c], alpha);
                }
            }
        }
    }
}
