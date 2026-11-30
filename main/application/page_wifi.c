/**
 * @file    page_wifi.c
 * @brief   L5 应用层：WiFi 网络列表页
 *
 * 为什么扫描不放在页面里：扫描要阻塞 1.5~3 s，放在 UI 任务里会把转场动画
 * 和触摸一起冻住。radio_service 用独立任务做扫描，本页只在 1 s 心跳里轮询
 * 状态并填表，UI 永远不卡。
 *
 * 数据流：radio_service_scan_copy() -> 最多 5 行（屏高只够这么多）
 *        -> 点加密网络进密码页；开放网络直接 apply
 *        -> radio_service 写 NVS、连接、拿到 IP 后自己启 SNTP
 */
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "lv_theme_app.h"
#include "radio_service.h"
#include "ui_router.h"
#include "wifi_config.h"

#include "page_wifi.h"
#include "page_wifi_pwd.h"

#define ROW_N       5                               /* 272 屏高最多放 5 行还有余量 */
#define ROW_X       12
#define ROW_W       (BOARD_LCD_H_RES - 24)
#define ROW_H       28
#define ROW_Y0      22
#define ROW_STEP    29
#define RESCAN_Y    196
#define RESCAN_H    32

static lv_obj_t  *s_status;                 /* 顶部状态行 */
static lv_obj_t  *s_row[ROW_N];             /* 行按钮 */
static lv_obj_t  *s_name[ROW_N];            /* 行内 SSID 标签 */
static lv_obj_t  *s_meta[ROW_N];            /* 行内「锁 / 信号」标签 */
static radio_ap_t s_aps[ROW_N];
static int        s_ap_n;
static bool       s_filled;                 /* 页面重建后要重新填一次 */

/** 只在文本变化时写标签：lv_label_set_text 会无条件重排并标脏 */
static void set_text_if_changed(lv_obj_t *lb, const char *txt)
{
    if (lb == NULL || txt == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(lb);
    if (cur != NULL && strcmp(cur, txt) == 0) {
        return;
    }
    lv_label_set_text(lb, txt);
}

/* ---------------- 列表填充 ---------------- */

static void fill_rows(void)
{
    s_ap_n = radio_service_scan_copy(s_aps, ROW_N);

    for (int i = 0; i < ROW_N; i++) {
        if (i < s_ap_n) {
            /* 已存过密码的网络直接标「已存」（比「锁」更有用：
             * 点进去密码会自动填好，只需再确认一次「连接」） */
            bool saved = wifi_config_has(s_aps[i].ssid);
            char meta[24];
            snprintf(meta, sizeof(meta), "%s %d",
                     saved ? "已存" : (s_aps[i].secure ? "锁" : "开"),
                     (int)s_aps[i].rssi);
            set_text_if_changed(s_name[i], s_aps[i].ssid);
            set_text_if_changed(s_meta[i], meta);
            lv_obj_set_hidden(s_row[i], false);
        } else {
            lv_obj_set_hidden(s_row[i], true);
        }
    }
    s_filled = true;
}

/* ---------------- 事件 ---------------- */

static void row_clicked_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_ap_n) {
        return;
    }

    printf("[WIFI] 选中 AP \"%s\" secure=%d rssi=%d\n",
           s_aps[idx].ssid, (int)s_aps[idx].secure, (int)s_aps[idx].rssi);

    if (s_aps[idx].secure) {
        page_wifi_pwd_open(s_aps[idx].ssid);        /* 加密：先去输密码 */
    } else {
        (void)radio_service_apply_wifi(s_aps[idx].ssid, "");   /* 开放：直接连 */
        set_text_if_changed(s_status, "正在连接…");
    }
}

static void rescan_cb(lv_event_t *e)
{
    (void)e;
    s_filled = false;
    s_ap_n = 0;
    for (int i = 0; i < ROW_N; i++) {
        lv_obj_set_hidden(s_row[i], true);
    }
    radio_service_scan_start();
    set_text_if_changed(s_status, "正在扫描…");
}

/* ---------------- 页面构建 ---------------- */

static void page_build(lv_obj_t *page)
{
    lv_obj_t *body = ui_router_page_header(page, "WiFi 网络");

    s_status = lv_label_create(body);
    lv_label_set_text(s_status, "正在扫描…");
    theme_apply_label(s_status, theme_font_text, THEME_COL_TEXT_MUTED);
    lv_obj_set_pos(s_status, 16, 0);

    for (int i = 0; i < ROW_N; i++) {
        lv_obj_t *btn = lv_obj_create(body);
        lv_obj_set_size(btn, ROW_W, ROW_H);
        lv_obj_set_pos(btn, ROW_X, ROW_Y0 + i * ROW_STEP);
        lv_obj_set_style_bg_color(btn, lv_color_hex(0x1E2A36), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(btn, LV_OPA_60, LV_PART_MAIN);
        lv_obj_set_style_bg_color(btn, THEME_COL_ACCENT, LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn, 0, LV_PART_MAIN);
        lv_obj_set_style_radius(btn, THEME_RADIUS_CARD, LV_PART_MAIN);
        lv_obj_set_style_pad_all(btn, 0, LV_PART_MAIN);
        lv_obj_set_scrollable(btn, false);
        lv_obj_set_hidden(btn, true);               /* 填表前不显示 */
        lv_obj_add_event_cb(btn, row_clicked_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *name = lv_label_create(btn);
        lv_label_set_text(name, "");
        lv_obj_set_style_text_font(name, theme_font_text, LV_PART_MAIN);
        lv_obj_set_style_text_color(name, THEME_COL_TEXT, LV_PART_MAIN);
        lv_obj_set_style_pad_all(name, 0, LV_PART_MAIN);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 8, 0);
        /* 长 SSID 截断，避免盖住右侧「已存 / 锁 / 开 + 信号」标签 */
        lv_obj_set_width(name, ROW_W - 130);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);

        lv_obj_t *meta = lv_label_create(btn);
        lv_label_set_text(meta, "");
        lv_obj_set_style_text_font(meta, theme_font_text, LV_PART_MAIN);
        lv_obj_set_style_text_color(meta, THEME_COL_TEXT_MUTED, LV_PART_MAIN);
        lv_obj_set_style_pad_all(meta, 0, LV_PART_MAIN);
        lv_obj_align(meta, LV_ALIGN_RIGHT_MID, -8, 0);

        s_row[i]  = btn;
        s_name[i] = name;
        s_meta[i] = meta;
    }

    lv_obj_t *btn = lv_button_create(body);
    lv_obj_set_size(btn, 152, RESCAN_H);
    lv_obj_set_pos(btn, (BOARD_LCD_H_RES - 152) / 2, RESCAN_Y);
    theme_apply_btn(btn);
    lv_obj_add_event_cb(btn, rescan_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, "重新扫描");
    theme_apply_label(bl, theme_font_text, THEME_COL_BTN_TEXT);
    lv_obj_center(bl);

    s_filled = false;
    s_ap_n = 0;

    /* 首次进入才自动扫；从密码页返回时扫描结果还在缓存里，直接用 */
    radio_scan_state_t st = radio_service_scan_state();
    if (st == RADIO_SCAN_IDLE || st == RADIO_SCAN_ERROR) {
        radio_service_scan_start();
    } else if (st == RADIO_SCAN_DONE) {
        fill_rows();
    }

    printf("[WIFI] network page built (scan_state=%d)\n", (int)st);
}

/* ---------------- 心跳刷新 ---------------- */

static void page_update(void)
{
    if (s_status == NULL) {
        return;
    }

    /* ★ 列表填充与"是否连着 WiFi"解耦：扫描完成就填一次。
     * 不能放在下面"已连接 return"之后——设备连着热点时 wifi_connected()
     * 恒真会提前 return，跳过填表；点"重新扫描"清屏后列表就一直空，
     * 只能重进页面（page_build 里 fill_rows）才恢复。 */
    if (radio_service_scan_state() == RADIO_SCAN_DONE && !s_filled) {
        fill_rows();
    }

    char ssid[WIFI_CFG_SSID_MAX];
    if (radio_service_wifi_connected() &&
        radio_service_saved_ssid(ssid, sizeof(ssid))) {
        char buf[64];
        snprintf(buf, sizeof(buf), "已连接 %s", ssid);
        set_text_if_changed(s_status, buf);
        return;
    }

    switch (radio_service_scan_state()) {
    case RADIO_SCAN_RUNNING:
        set_text_if_changed(s_status, "正在扫描…");
        break;
    case RADIO_SCAN_DONE:
        set_text_if_changed(s_status,
                            (s_ap_n > 0) ? "点网络名连接" : "未发现网络，请重扫");
        break;
    case RADIO_SCAN_ERROR:
        set_text_if_changed(s_status, "扫描失败，请重扫");
        break;
    case RADIO_SCAN_IDLE:
    default:
        set_text_if_changed(s_status, "点下方「重新扫描」");
        break;
    }
}

static const ui_page_t k_wifi = {
    .name   = "wifi",
    .build  = page_build,
    .update = page_update,
};

const ui_page_t *page_wifi_desc(void)
{
    return &k_wifi;
}
