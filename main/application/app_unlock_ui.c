/**
 * @file    app_unlock_ui.c
 * @brief   L5 应用层：WiFi 解锁成功提示横幅实现
 *
 * 手法与 app_alarm 一致：事件回调（unlock 任务上下文）只置易失旗标，
 * 200ms lv_timer 在 LVGL 上下文轮询出横幅，3s 后自动隐藏。
 * 横幅挂在 lv_layer_top()，绿色全宽条——与红色告警条视觉区分。
 * 本模块不碰板级驱动，只碰 esp_event 与 LVGL —— 五层纪律。
 */
#include <stdbool.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_event.h"
#include "esp_timer.h"

#include "lvgl.h"
#include "board_pins.h"         /* BOARD_LCD_H_RES */
#include "lv_theme_app.h"       /* theme_font_text（GBK 中文） */
#include "unlock_service.h"
#include "ble_profile.h"        /* BLE 配对码事件（同为中间件层） */
#include "app_unlock_ui.h"

#define UI_POLL_MS      200     /* 呈现延迟上限 */
#define UI_HOLD_MS      3000    /* 解锁横幅停留时长 */
#define UI_PK_HOLD_MS   30000   /* 配对码停留时长（要留够手机输入时间） */

static lv_obj_t   *s_banner;
static lv_obj_t   *s_label;
static lv_timer_t *s_timer;
static volatile bool s_pending_unlock;  /* 解锁成功旗标 */
static volatile uint8_t s_unlock_src;   /* UNLOCK_TR_x */
static volatile bool s_pending_pk;      /* 配对码旗标 */
static volatile uint32_t s_passkey;
static int64_t     s_hide_at_ms;        /* 自动隐藏时刻 */

static void unlock_evt_cb(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    const unlock_ok_data_t *d = data;
    s_unlock_src       = d ? d->transport : UNLOCK_TR_UDP;
    s_pending_unlock   = true;          /* 只置旗标，LVGL 活儿交给 timer */
}

static void passkey_evt_cb(void *arg, esp_event_base_t base,
                           int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    uint32_t *pk = data;
    if (pk) {
        s_passkey     = *pk;
        s_pending_pk  = true;
    }
}

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    int64_t now = esp_timer_get_time() / 1000;

    if (s_pending_unlock) {
        s_pending_unlock = false;
        s_hide_at_ms = now + UI_HOLD_MS;
        lv_label_set_text(s_label, s_unlock_src == UNLOCK_TR_BLE ?
                                   "已解锁 (蓝牙)" : "已解锁 (WiFi)");
        lv_obj_set_style_bg_color(s_banner,
                                  lv_palette_main(LV_PALETTE_GREEN), 0);
        lv_obj_set_hidden(s_banner, false);
        return;
    }
    if (s_pending_pk) {
        s_pending_pk  = false;
        s_hide_at_ms  = now + UI_PK_HOLD_MS;
        char txt[32];
        snprintf(txt, sizeof(txt), "BLE 配对码 %06" PRIu32, s_passkey);
        lv_label_set_text(s_label, txt);
        lv_obj_set_style_bg_color(s_banner,
                                  lv_palette_main(LV_PALETTE_BLUE), 0);
        lv_obj_set_hidden(s_banner, false);
        return;
    }
    if (!lv_obj_is_hidden(s_banner) &&
        now >= s_hide_at_ms) {
        lv_obj_set_hidden(s_banner, true);
    }
}

void app_unlock_ui_init(void)
{
    /* 顶层绿色横条（默认隐藏）。remove_style_all 必须先于
     * set_size/set_pos（2026-11-26 实测根因，见 app_alarm.c 同注）。 */
    s_banner = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_banner);
    lv_obj_set_size(s_banner, BOARD_LCD_H_RES, 36);
    lv_obj_set_pos(s_banner, 0, 0);
    lv_obj_set_style_bg_color(s_banner,
                              lv_palette_main(LV_PALETTE_GREEN), 0);
    lv_obj_set_style_bg_opa(s_banner, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_banner, 0, 0);
    lv_obj_set_style_border_width(s_banner, 0, 0);
    lv_obj_set_style_pad_all(s_banner, 0, 0);
    lv_obj_set_scrollable(s_banner, false);
    lv_obj_set_clickable(s_banner, false);
    lv_obj_set_hidden(s_banner, true);

    s_label = lv_label_create(s_banner);
    lv_label_set_text(s_label, "");
    theme_apply_label(s_label, theme_font_text, THEME_COL_TEXT);
    lv_obj_center(s_label);

    esp_event_handler_register(UNLOCK_EVENTS, UNLOCK_EVT_OK,
                               unlock_evt_cb, NULL);
    esp_event_handler_register(BLE_PROFILE_EVENTS, BLE_PROFILE_EVT_PASSKEY,
                               passkey_evt_cb, NULL);

    s_timer = lv_timer_create(ui_timer_cb, UI_POLL_MS, NULL);
    (void)s_timer;
    printf("[UNLOCK-UI] 提示横幅就绪\n");
}
