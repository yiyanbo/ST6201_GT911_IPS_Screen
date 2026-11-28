/**
 * @file    page_drawer_left.c
 * @brief   L5 应用层：左抽屉功能按钮实现
 *
 * 四个按钮分成两类：
 *   蓝牙 / WiFi —— 直接切射频。走 radio_service 的异步接口（只入队立即返回），
 *                  所以点完不会卡住抽屉动画；真实状态由 refresh() 每秒回读。
 *   设置 / 状态 —— 推入子页面，由 ui_router 负责转场与返回。
 */
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "app_config.h"         /* UI_ROUTER_SKELETON */
#include "lv_theme_app.h"
#include "radio_service.h"
#include "ui_router.h"

#include "page_settings.h"
#include "page_status.h"
#include "page_imu.h"
#include "page_main.h"          /* page_main_drawer_close_fast() */
#include "page_drawer_left.h"

#define BTN_W      122
#define BTN_H      44
#define BTN_X      19
#define BTN_Y0     10
#define BTN_STEP   52                        /* 44 + 8 间隙；5 键底部 10+4*52+44=262 < 272 */

static lv_obj_t *s_drawer;
static lv_obj_t *s_label[5];

static const char *const BTN_NAME[] = { "蓝牙", "WiFi", "设置", "状态", "姿态" };

static void refresh_radio_label(int idx)
{
    if (s_label[idx] == NULL) {
        return;
    }
    radio_id_t id = (idx == 0) ? RADIO_BT : RADIO_WIFI;
    const char *st;

    if (radio_service_is_busy(id)) {
        st = "…";
    } else {
        st = radio_service_is_on(id) ? "开" : "关";
    }

    char buf[24];
    snprintf(buf, sizeof(buf), "%s %s", BTN_NAME[idx], st);
    const char *cur = lv_label_get_text(s_label[idx]);
    if (cur != NULL && strcmp(cur, buf) == 0) {
        return;                     /* 射频状态没变，不触发重排与重绘 */
    }
    lv_label_set_text(s_label[idx], buf);
}

static void btn_clicked_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    switch (idx) {
    case 0:
        radio_service_toggle(RADIO_BT);
        break;
    case 1:
        radio_service_toggle(RADIO_WIFI);
        break;
    case 2:
        /* 骨架模式：抽屉由路由层的背景钩子瞬时让开并隐藏（不开第二个动画）；
         * 非骨架模式：退回 120ms 快速收起。 */
#if !UI_ROUTER_SKELETON
        page_main_drawer_close_fast();
#endif
        ui_router_push(page_settings_desc());
        break;
    case 3:
#if !UI_ROUTER_SKELETON
        page_main_drawer_close_fast();
#endif
        ui_router_push(page_status_desc());
        break;
    case 4:
#if !UI_ROUTER_SKELETON
        page_main_drawer_close_fast();
#endif
        ui_router_push(page_imu_desc());
        break;
    default:
        break;
    }
    printf("[PAGE] drawer_left btn %d (%s) clicked\n", idx, BTN_NAME[idx]);
}

void drawer_left_create(lv_obj_t *parent)
{
    s_drawer = lv_obj_create(parent);
    lv_obj_set_size(s_drawer, THEME_DRAWER_W, BOARD_LCD_V_RES);
    lv_obj_set_pos(s_drawer, -THEME_DRAWER_W, 0);        /* 完全收起：紧贴左边界外 */
    theme_apply_panel(s_drawer);

    for (int i = 0; i < 5; i++) {
        lv_obj_t *btn = lv_button_create(s_drawer);
        lv_obj_set_size(btn, BTN_W, BTN_H);
        lv_obj_set_pos(btn, BTN_X, BTN_Y0 + i * BTN_STEP);
        theme_apply_btn(btn);
        lv_obj_add_event_cb(btn, btn_clicked_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *label = lv_label_create(btn);
        lv_label_set_text(label, BTN_NAME[i]);
        theme_apply_label(label, theme_font_text, THEME_COL_BTN_TEXT);
        lv_obj_center(label);
        s_label[i] = label;
    }

    refresh_radio_label(0);
    refresh_radio_label(1);
}

void drawer_left_refresh(void)
{
    refresh_radio_label(0);
    refresh_radio_label(1);
}

lv_obj_t *drawer_left_obj(void)
{
    return s_drawer;
}
