/**
 * @file    page_drawer_right.c
 * @brief   L5 应用层：右抽屉四分格实现
 */
#include <stdio.h>
#include <string.h>
#include "board_pins.h"
#include "esp_app_desc.h"
#include "lv_theme_app.h"
#include "page_drawer_right.h"
#include "ota_service.h"

#define ROW_H      68                        /* 272 / 4，与 PANEL_LAYER_H 同值 */
#define PAD_L      10
#define MAIN_Y     6                         /* 主文案相对格顶 */
#define SUB_Y      34                        /* 副文案相对格顶 */

static lv_obj_t *s_drawer;
static lv_obj_t *s_main[4];
static lv_obj_t *s_sub[4];

/* 一行 = 两个标签，绝对定位在格内 */
static void row_create(lv_obj_t *parent, int idx, const char *main, const char *sub)
{
    s_main[idx] = lv_label_create(parent);
    lv_label_set_text(s_main[idx], main);
    theme_apply_label(s_main[idx], theme_font_num_mid, THEME_COL_TEXT);
    lv_obj_set_pos(s_main[idx], PAD_L, idx * ROW_H + MAIN_Y);

    s_sub[idx] = lv_label_create(parent);
    lv_label_set_text(s_sub[idx], sub);
    theme_apply_label(s_sub[idx], theme_font_text, THEME_COL_TEXT_MUTED);
    lv_obj_set_pos(s_sub[idx], PAD_L, idx * ROW_H + SUB_Y);
}

/* 文本未变时不碰 LVGL：lv_label_set_text 每次都会重排 + 标记失效重绘。
 * 本函数由 1s 心跳调用，而时钟秒/卫星数等大多不变，无变化时纯属白刷
 * （实测空闲帧有一半来自这类调用）。 */
static void set_text(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (cur != NULL && strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

void drawer_right_create(lv_obj_t *parent)
{
    s_drawer = lv_obj_create(parent);
    lv_obj_set_size(s_drawer, THEME_DRAWER_W, BOARD_LCD_V_RES);
    lv_obj_set_pos(s_drawer, BOARD_LCD_H_RES, 0);       /* 完全收起：紧贴右边界外 */
    theme_apply_panel(s_drawer);

    row_create(s_drawer, 0, "--", "等待天气");
    row_create(s_drawer, 1, "--:--:--", "---- -- --");
    row_create(s_drawer, 2, "卫星 --/--", "信噪 --");
    /* 格 4：版本号 + OTA 失败次数（创建时填一次，心跳经 set_version 刷新） */
    row_create(s_drawer, 3, esp_app_get_description()->version, "OTA 失败 -");
    drawer_right_set_version(NULL);     /* 立即填充失败计数 */

    /* 格间分隔线：1px，低对比，不切断视觉 */
    for (int i = 1; i < 4; i++) {
        lv_obj_t *line = lv_obj_create(s_drawer);
        lv_obj_set_size(line, THEME_DRAWER_W, 1);
        lv_obj_set_pos(line, 0, i * ROW_H);
        lv_obj_set_style_bg_color(line, THEME_COL_SEP, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(line, LV_OPA_60, LV_PART_MAIN);
        lv_obj_set_style_border_width(line, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(line, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(line, 0, LV_PART_MAIN);
        lv_obj_set_scrollable(line, false);
        lv_obj_set_clickable(line, false);
    }
}

lv_obj_t *drawer_right_obj(void)
{
    return s_drawer;
}

void drawer_right_set_weather(const char *main, const char *sub)
{
    set_text(s_main[0], main);
    set_text(s_sub[0], sub);
}

void drawer_right_set_clock(const char *main, const char *sub)
{
    set_text(s_main[1], main);
    set_text(s_sub[1], sub);
}

void drawer_right_set_sats(const char *main, const char *sub)
{
    set_text(s_main[2], main);
    set_text(s_sub[2], sub);
}

void drawer_right_set_attitude(const char *main, const char *sub)
{
    set_text(s_main[3], main);
    set_text(s_sub[3], sub);
}

/* 格 4：主文案=版本（不变），副文案=OTA 连续失败次数。
 * main 传 NULL 时只刷新失败计数（心跳 1s 调用，文本去重零开销）。 */
void drawer_right_set_version(const char *main)
{
    if (main != NULL) {
        set_text(s_main[3], main);
    }
    char sub[32];
    uint8_t fail = ota_service_fail_count();
    snprintf(sub, sizeof(sub), "OTA 失败 %u%s",
             (unsigned)fail, fail >= 3 ? "（已锁定）" : "");
    set_text(s_sub[3], sub);
}
