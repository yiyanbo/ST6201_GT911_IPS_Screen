/**
 * @file    ui_button.c
 * @brief   L3 抽象层：矩形圆角按钮实现
 *
 * 绘制顺序：底色（圆角、裁剪）→ 描边（裁剪）→ 文字（裁剪）。
 * 底色用 alpha=255 直接覆盖，不走混合 —— 合成器已经把这块从底图恢复过，
 * 覆盖与混合在这里视觉等价，但覆盖省一半运算，也不会因重复绘制而累积。
 */
#include <stdio.h>
#include "board_pins.h"
#include "framebuffer.h"
#include "gfx.h"
#include "lcd_font_8x16.h"
#include "lcd_text.h"
#include "ui_button.h"

#define BTN_TEXT_TOP(b) (((b)->h - LCD_FONT_H * (b)->label_scale) / 2)

void ui_button_draw(const ui_button_t *b, int ox, int oy,
                    int rx, int ry, int rw, int rh)
{
    if (!b || b->w <= 0 || b->h <= 0) {
        return;
    }
    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    int x = ox + b->x;
    int y = oy + b->y;

    /* 1) 底色：按下时暗一档，视觉反馈不依赖任何动画 */
    gfx_fill_round_rect_clip(fb, BOARD_LCD_H_RES, x, y, b->w, b->h, b->radius,
                             b->pressed ? b->fill_down : b->fill, 255,
                             rx, ry, rw, rh);

    /* 2) 描边：选中态换色并拉满不透明 */
    gfx_stroke_round_rect_clip(fb, BOARD_LCD_H_RES, x, y, b->w, b->h, b->radius,
                               b->active ? b->border_on : b->border,
                               b->active ? 255 : 110,
                               rx, ry, rw, rh);

    /* 3) 文字：居中，且必须裁剪 —— 抽屉半开时按钮会被截断
     * 走 16 号混排接口：ASCII 仍用 8x16 字模（宽 8），中文从 GBK 字库取形 */
    if (b->label) {
        int tw = lcd_text_width_cjk(b->label, 16, b->label_scale);
        int tx = x + (b->w - tw) / 2;
        int ty = y + BTN_TEXT_TOP(b);
        lcd_text_draw_cjk_clip(fb, tx, ty, b->label, b->text, 16,
                               b->label_scale, rx, ry, rw, rh);
    }
}

bool ui_button_hit(const ui_button_t *b, int ox, int oy, int px, int py)
{
    if (!b) {
        return false;
    }
    int x = ox + b->x;
    int y = oy + b->y;
    return (px >= x && px < x + b->w && py >= y && py < y + b->h);
}
