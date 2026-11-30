/**
 * @file    app_ota_ui.c
 * @brief   L5 应用层：OTA 进度 UI 实现
 *
 * 手法与 app_unlock_ui 同款（remove_style_all 先于 set_size/set_pos，
 * 2026-11-26 实测根因）；轮询 qOtaState 而非事件（OTA 状态是持续量）。
 */
#include <stdio.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "esp_timer.h"
#include "lvgl.h"
#include "board_pins.h"
#include "ipc_bus.h"
#include "ota_service.h"
#include "lv_theme_app.h"
#include "app_ota_ui.h"

#define UI_POLL_MS      300
#define BANNER_HOLD_MS  6000

static lv_obj_t    *s_page;         /* 全屏升级页（纯色，吸收触摸） */
static lv_obj_t    *s_title;
static lv_obj_t    *s_bar;
static lv_obj_t    *s_pct;
static lv_obj_t    *s_banner;       /* 结果横幅（失败/BLOCKED） */
static lv_obj_t    *s_banner_lb;
static lv_timer_t  *s_timer;

static ota_state_t  s_last_state = OTA_ST_IDLE;
static int64_t      s_banner_hide_at_ms;

static const char *stage_text(ota_state_t st, uint32_t permil, char *pct, size_t n)
{
    switch (st) {
    case OTA_ST_DOWNLOADING:
        snprintf(pct, n, "%" PRIu32 "%%", permil / 10);
        return "下载升级包";
    case OTA_ST_VERIFYING:
        snprintf(pct, n, "100%%");
        return "校验中";
    case OTA_ST_PENDING_REBOOT:
        snprintf(pct, n, "100%%");
        return "即将重启";
    default:
        pct[0] = '\0';
        return "";
    }
}

static void page_show(bool on)
{
    if (lv_obj_is_hidden(s_page) == !on) {
        return;                     /* 状态未变 */
    }
    lv_obj_set_hidden(s_page, !on);
}

static void banner_show(const char *txt, lv_palette_t color)
{
    lv_obj_set_style_bg_color(s_banner, lv_palette_main(color), 0);
    lv_label_set_text(s_banner_lb, txt);
    lv_obj_set_hidden(s_banner, false);
    s_banner_hide_at_ms = (esp_timer_get_time() / 1000) + BANNER_HOLD_MS;
}

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    ipc_bus_t *ipc = ipc_bus();
    if (ipc == NULL || ipc->q_ota_state == NULL) {
        return;
    }

    /* 取最新（深度 1 覆盖写，一次收完即可） */
    ipc_ota_state_t m;
    if (xQueueReceive(ipc->q_ota_state, &m, 0) != pdTRUE) {
        /* 无新状态：仅处理横幅到期 */
    } else {
        ota_state_t st = (ota_state_t)m.state;

        switch (st) {
        case OTA_ST_CHECK:
            page_show(false);
            break;
        case OTA_ST_DOWNLOADING:
        case OTA_ST_VERIFYING:
        case OTA_ST_PENDING_REBOOT: {
            char pct[16];
            const char *title = stage_text(st, m.progress_permil, pct, sizeof(pct));
            lv_label_set_text(s_title, title);
            lv_label_set_text(s_pct, pct);
            lv_bar_set_value(s_bar, (int32_t)m.progress_permil, LV_ANIM_OFF);
            page_show(true);
            break;
        }
        case OTA_ST_TRIAL:
            page_show(false);
            break;
        case OTA_ST_IDLE:
            page_show(false);
            break;
        case OTA_ST_UPTODATE:
            /* 手动检查完无更新：服务端专用状态，单条消息自带语义，
             * 不依赖 UI 抓到瞬态 CHECK（深度1覆盖写会丢） */
            page_show(false);
            banner_show("已是最新版本", LV_PALETTE_GREEN);
            break;
        case OTA_ST_VALID:
            page_show(false);
            if (s_last_state == OTA_ST_TRIAL ||
                s_last_state == OTA_ST_PENDING_REBOOT) {
                banner_show("升级完成", LV_PALETTE_GREEN);
            }
            break;
        case OTA_ST_FAILED:
            page_show(false);
            {
                char txt[48];
                snprintf(txt, sizeof(txt), "升级失败 (err=%u)，稍后自动重试",
                         (unsigned)m.error);
                banner_show(txt, LV_PALETTE_ORANGE);
            }
            break;
        case OTA_ST_NOWIFI:
            page_show(false);
            banner_show("WiFi 未连接，无法检查升级", LV_PALETTE_ORANGE);
            break;
        case OTA_ST_BLOCKED:
            page_show(false);
            banner_show("升级已锁定：连续失败 3 次，USB 刷新版本解锁",
                        LV_PALETTE_RED);
            break;
        default:
            page_show(false);
            break;
        }
        s_last_state = st;
    }

    if (!lv_obj_is_hidden(s_banner) &&
        (esp_timer_get_time() / 1000) >= s_banner_hide_at_ms &&
        s_last_state != OTA_ST_BLOCKED) {
        lv_obj_set_hidden(s_banner, true);
    }
}

void app_ota_ui_init(void)
{
    static bool s_done;
    if (s_done) {
        return;
    }
    s_done = true;

    /* 全屏升级页：纯色深灰（#38：升级中页不用 petta 背景），可点击吸收触摸 */
    s_page = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_page);
    lv_obj_set_size(s_page, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    lv_obj_set_pos(s_page, 0, 0);
    lv_obj_set_style_bg_color(s_page, lv_color_hex(0x1A1E24), 0);
    lv_obj_set_style_bg_opa(s_page, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_page, 0, 0);
    lv_obj_set_style_border_width(s_page, 0, 0);
    lv_obj_set_scrollable(s_page, false);
    lv_obj_set_clickable(s_page, true);        /* 吸收触摸 = 停输入（#38） */
    lv_obj_set_hidden(s_page, true);

    s_title = lv_label_create(s_page);
    lv_label_set_text(s_title, "");
    theme_apply_label(s_title, theme_font_num_mid, THEME_COL_TEXT);
    lv_obj_align(s_title, LV_ALIGN_TOP_MID, 0, 92);

    s_bar = lv_bar_create(s_page);
    lv_obj_set_size(s_bar, 360, 14);
    lv_obj_align(s_bar, LV_ALIGN_TOP_MID, 0, 136);
    lv_bar_set_range(s_bar, 0, 1000);

    s_pct = lv_label_create(s_page);
    lv_label_set_text(s_pct, "");
    theme_apply_label(s_pct, theme_font_text, THEME_COL_TEXT);
    lv_obj_align(s_pct, LV_ALIGN_TOP_MID, 0, 162);

    /* 结果横幅（与解锁横幅同位同风格，颜色区分） */
    s_banner = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_banner);
    lv_obj_set_size(s_banner, BOARD_LCD_H_RES, 36);
    lv_obj_set_pos(s_banner, 0, 0);
    lv_obj_set_style_bg_opa(s_banner, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_banner, 0, 0);
    lv_obj_set_style_border_width(s_banner, 0, 0);
    lv_obj_set_style_pad_all(s_banner, 0, 0);
    lv_obj_set_scrollable(s_banner, false);
    lv_obj_set_clickable(s_banner, false);
    lv_obj_set_hidden(s_banner, true);

    s_banner_lb = lv_label_create(s_banner);
    lv_label_set_text(s_banner_lb, "");
    theme_apply_label(s_banner_lb, theme_font_text, THEME_COL_TEXT);
    lv_obj_center(s_banner_lb);

    s_timer = lv_timer_create(ui_timer_cb, UI_POLL_MS, NULL);
    (void)s_timer;
    printf("[OTA-UI] 进度页 + 结果横幅就绪\n");
}
