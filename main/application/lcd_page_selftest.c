/**
 * @file    lcd_page_selftest.c
 * @brief   L5 应用层：LVGL 渲染链路自检页实现
 *
 * 只做一件事：让 screen 背景每 1.5s 换一个纯色，并在中央用中文标出
 * 当前步骤与实时 fps。纯色页没有任何底图/图片，因此：
 *   有色块变化 = LVGL 渲染 + draw buffer + flush_cb + 流水线 DMA + 面板 全通
 *   无变化     = 断在 LVGL 到面板 之间
 *
 * 中文能显示出来，说明 Montserrat/CJK fallback 链也正常。
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

#include "lvgl.h"
#include "app_config.h"
#include "lvgl_port.h"
#include "lv_theme_app.h"
#include "lcd_page_selftest.h"

/* 红 / 绿 / 蓝 / 白 / 黑 / 深灰（深灰用于确认"黑屏"不是纯黑无输出） */
static const uint32_t k_colors[] = {
    0xFF0000u, 0x00FF00u, 0x0000FFu, 0xFFFFFFu, 0x000000u, 0x101018u,
};
#define COL_N   ((int)(sizeof(k_colors) / sizeof(k_colors[0])))
#define STEP_MS 1500

static lv_obj_t *s_scr;
static lv_obj_t *s_lbl;
static int       s_idx;

static const char *const k_names[] = {
    "红", "绿", "蓝", "白", "黑", "深灰",
};

static void step_cb(lv_timer_t *t)
{
    (void)t;

    s_idx = (s_idx + 1) % COL_N;
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(k_colors[s_idx]), LV_PART_MAIN);

    char buf[96];
    snprintf(buf, sizeof(buf), "LVGL 自检\n第 %d/%d 步  %s\nfps %u",
             s_idx + 1, COL_N, k_names[s_idx],
             (unsigned)lvgl_port_fps_last());
    lv_label_set_text(s_lbl, buf);

    /* 背景变浅时文字要转深色，否则白字白底看不见 */
    bool bright = (k_colors[s_idx] == 0xFFFFFFu) || (k_colors[s_idx] == 0x00FF00u);
    lv_obj_set_style_text_color(s_lbl,
                               bright ? lv_color_black() : lv_color_white(),
                               LV_PART_MAIN);

    printf("[LCDV] step=%d/%d color=0x%06X fps=%u\n",
           s_idx + 1, COL_N, (unsigned)k_colors[s_idx],
           (unsigned)lvgl_port_fps_last());
}

void lcd_page_selftest_build(void)
{
    theme_init();

    s_scr = lv_screen_active();
    lv_obj_clean(s_scr);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(k_colors[0]), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

    s_lbl = lv_label_create(s_scr);
    lv_label_set_text(s_lbl, "LVGL 自检\n第 1/6 步  红\nfps 0");
    theme_apply_label(s_lbl, theme_font_text, THEME_COL_TEXT);
    lv_obj_set_style_text_align(s_lbl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_center(s_lbl);

    lv_timer_create(step_cb, STEP_MS, NULL);

    printf("[LCDV] 自检页就绪：红/绿/蓝/白/黑/深灰，每 %d ms 一换\n", STEP_MS);
    printf("[LCDV] 屏上应看到整屏换色 + 中央中文步号；不动则断在 LVGL→面板\n");
}
