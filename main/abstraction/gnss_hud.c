/**
 * @file    gnss_hud.c
 * @brief   L3 抽象层组件：GNSS 定位信息叠加层实现
 *
 * 分层：只依赖 ui_layer（抽象层）+ lcd_text（中间层图元）+ gnss 快照。
 * 矩形、底图恢复、区域推送都由 ui_layer 负责，这里只排三行字。
 *
 * 成本：描边绘制约 1.2 万次像素写 + 推送 14KB DMA（约 1.4ms），
 *       单次合计约 2.5ms，每秒最多 2 次（GGA、RMC 各一次）。
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include "board_pins.h"
#include "framebuffer.h"
#include "lcd_text.h"
#include "ui_layer.h"
#include "assets.h"
#include "gnss_atgm336h.h"
#include "gnss_hud.h"

/* ---- 版面（右上角，右对齐） ----
 * 矩形同时是「底图恢复范围」与「触摸屏蔽范围」，二者由同一个 ui_layer 提供，
 * 天然一致。右侧固定贴边，所以改宽只会向左扩张，文字位置不变。 */
#define HUD_W     104
#define HUD_H     68
#define HUD_X     (BOARD_LCD_H_RES - HUD_W - 2)
#define HUD_Y     2
#define HUD_RIGHT (HUD_X + HUD_W - 4)   /* 文字右边缘 */
#define HUD_TOP   (HUD_Y + 2)
#define HUD_LH    18                    /* 行高：16px 字 + 2px 间距 */

/* ---- 配色 ---- */
#define COL_FIX     0x07E0              /* 可定位：绿 */
#define COL_NOFIX   0xF800              /* 不可定位：红 */

static ui_layer_t s_layer;
static uint32_t   s_last_seq;
static bool       s_first = true;

static void layer_init_once(void)
{
    if (s_layer.base) {
        return;
    }
    int w = 0, h = 0, stride = 0;
    const uint16_t *base = assets_base_image(&w, &h, &stride);

    ui_layer_setup(&s_layer, HUD_X, HUD_Y, HUD_W, HUD_H, base);
    s_layer.fill_alpha = 0;             /* 无底色：纯描边字浮在图上 */
}

/* 右对齐绘制一行 */
static void draw_line_right(uint16_t *fb, int y, const char *s, uint16_t color)
{
    int x = HUD_RIGHT - lcd_text_width(s, 1);
    if (x < HUD_X) {
        x = HUD_X;
    }
    lcd_text_draw(fb, x, y, s, color, 1);
}

static void hud_render(const gnss_fix_t *f)
{
    char l1[16], l2[16], l3[16];

    if (f->fix_valid) {
        snprintf(l1, sizeof(l1), "FIX %d/%d", f->sats_used, f->sats_in_view);
        snprintf(l2, sizeof(l2), "%.5f%c", fabs(f->lat), f->lat >= 0 ? 'N' : 'S');
        snprintf(l3, sizeof(l3), "%.5f%c", fabs(f->lon), f->lon >= 0 ? 'E' : 'W');
    } else {
        snprintf(l1, sizeof(l1), "NOFIX %d/%d", f->sats_used, f->sats_in_view);
        snprintf(l2, sizeof(l2), "---.-----N");
        snprintf(l3, sizeof(l3), "----.----E");
    }

    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    ui_layer_begin(&s_layer);           /* 恢复底图，擦掉上一帧 */

    uint16_t color = f->fix_valid ? COL_FIX : COL_NOFIX;
    draw_line_right(fb, HUD_TOP,              l1, color);
    draw_line_right(fb, HUD_TOP + HUD_LH,     l2, color);
    draw_line_right(fb, HUD_TOP + HUD_LH * 2, l3, color);

    ui_layer_end(&s_layer, BOARD_LCD_SPI_FREQ_HZ);
}

void gnss_hud_tick(void)
{
    gnss_fix_t f;
    gnss_get_fix(&f);

    if (!s_first && f.update_seq == s_last_seq) {
        return;                     /* 无新数据，什么都不做 */
    }

    layer_init_once();
    s_first    = false;
    s_last_seq = f.update_seq;

    hud_render(&f);
}

bool gnss_hud_hit(int x, int y)
{
    return ui_layer_hit(&s_layer, x, y);
}

void gnss_hud_invalidate(void)
{
    s_first = true;
}
