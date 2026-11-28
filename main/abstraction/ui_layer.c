/**
 * @file    ui_layer.c
 * @brief   L3 抽象层：叠加层基类实现
 *
 * 依赖方向：ui_layer -> framebuffer（画布与推送）、gfx（图元）
 * 不依赖任何具体组件（HUD / 时钟 / 抽屉都依赖它，反之不成立）。
 */
#include <string.h>
#include "board_pins.h"
#include "framebuffer.h"
#include "gfx.h"
#include "ui_layer.h"

void ui_layer_setup(ui_layer_t *l, int x, int y, int w, int h, const uint16_t *base)
{
    if (!l) {
        return;
    }
    memset(l, 0, sizeof(*l));
    l->x = x;
    l->y = y;
    l->w = w;
    l->h = h;
    l->base = base;
    l->visible = true;
}

void ui_layer_begin(ui_layer_t *l)
{
    if (!l || !l->visible || l->w <= 0 || l->h <= 0) {
        return;
    }
    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    /* 1. 用底图覆盖：既擦掉上一帧内容，也保证背景与整体画面一致。
     *    底图是整幅图，源坐标必须与目标坐标一致，否则会取到图片左上角。 */
    if (l->base) {
        gfx_copy_from(fb, BOARD_LCD_H_RES, l->x, l->y,
                      l->base, BOARD_LCD_H_RES, l->x, l->y, l->w, l->h);
    }

    /* 2. 半透明底（0 表示不填，纯内容层） */
    if (l->fill_alpha > 0) {
        gfx_fill_round_rect(fb, BOARD_LCD_H_RES, l->x, l->y, l->w, l->h,
                            l->radius, l->fill, l->fill_alpha);
    }

    /* 3. 边框 */
    if (l->border_alpha > 0 && l->border != 0) {
        gfx_stroke_round_rect(fb, BOARD_LCD_H_RES, l->x, l->y, l->w, l->h,
                              l->radius, l->border, l->border_alpha);
    }
}

void ui_layer_begin_band(ui_layer_t *l, int x0, int x1)
{
    if (!l || !l->visible || l->w <= 0 || l->h <= 0) {
        return;
    }

    int a = (x0 > l->x) ? x0 : l->x;
    int b = (x1 < l->x + l->w) ? x1 : (l->x + l->w);
    if (b <= a) {
        return;
    }

    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    if (l->base) {
        gfx_copy_from(fb, BOARD_LCD_H_RES, a, l->y,
                      l->base, BOARD_LCD_H_RES, a, l->y, b - a, l->h);
    }
    if (l->fill_alpha > 0) {
        gfx_fill_round_rect_clip(fb, BOARD_LCD_H_RES, l->x, l->y, l->w, l->h,
                                 l->radius, l->fill, l->fill_alpha,
                                 a, l->y, b - a, l->h);
    }
    if (l->border_alpha > 0 && l->border != 0) {
        gfx_stroke_round_rect_clip(fb, BOARD_LCD_H_RES, l->x, l->y, l->w, l->h,
                                   l->radius, l->border, l->border_alpha,
                                   a, l->y, b - a, l->h);
    }
}

void ui_layer_restore_base_band(const ui_layer_t *l, int x0, int x1)
{
    if (!l || !l->base || l->h <= 0) {
        return;
    }

    int a = (x0 > 0) ? x0 : 0;
    int b = (x1 < BOARD_LCD_H_RES) ? x1 : BOARD_LCD_H_RES;
    if (b <= a) {
        return;
    }

    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    gfx_copy_from(fb, BOARD_LCD_H_RES, a, l->y,
                  l->base, BOARD_LCD_H_RES, a, l->y, b - a, l->h);
}

esp_err_t ui_layer_end(const ui_layer_t *l, uint32_t stream_hz)
{
    if (!l || !l->visible) {
        return ESP_OK;
    }
    fb_mark((uint16_t)l->x, (uint16_t)l->y, (uint16_t)l->w, (uint16_t)l->h);
    return fb_flush(stream_hz);
}

esp_err_t ui_layer_flush_band(const ui_layer_t *l, int band_x, int band_w,
                              uint32_t stream_hz)
{
    if (!l || !l->visible || band_w <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 只允许推层内的条带：与层矩形求交 */
    int x0 = (band_x > l->x) ? band_x : l->x;
    int x1 = (band_x + band_w < l->x + l->w) ? (band_x + band_w) : (l->x + l->w);
    if (x1 <= x0) {
        return ESP_OK;
    }

    return fb_flush_rect((uint16_t)x0, (uint16_t)l->y,
                         (uint16_t)(x1 - x0), (uint16_t)l->h, stream_hz);
}

bool ui_layer_hit(const ui_layer_t *l, int px, int py)
{
    if (!l || !l->visible) {
        return false;
    }
    return (px >= l->x && px < l->x + l->w &&
            py >= l->y && py < l->y + l->h);
}
