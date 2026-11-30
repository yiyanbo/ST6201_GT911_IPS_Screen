/**
 * @file    page_settings.c
 * @brief   L5 应用层：设置页实现
 *
 * 交互取舍：整行可点（480×272 屏上 32px 高的行比小开关好按得多）。
 * 射频开关走 radio_service 的异步接口，只入队不阻塞，所以点完立刻返回，
 * 抽屉/转场动画不受影响；真实状态由 update() 每秒回读。
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

#include "esp_timer.h"

#include "board_pins.h"
#include "lv_theme_app.h"
#include "lcd_panel.h"
#include "radio_service.h"
#include "wifi_config.h"
#include "ota_service.h"
#include "geo_fence.h"
#include "ui_router.h"
#include "page_settings.h"
#include "page_wifi.h"

#define ROW_H       32

/* 行位（body 高 = 272-40 = 232）：可点行的按钮高 32，
 * 只读行只有 20 高的 label，所以两类行不能用同一套等距步长，
 * 否则只读行会压到上一个可点行的按钮上。 */
#define Y_BT        4
#define Y_WIFI      36
#define Y_SSID      74
#define Y_BL        104
#define Y_GEO       134
#define Y_SEP       170
#define Y_VER       176
#define Y_UP        208

typedef enum {
    R_BT = 0,
    R_WIFI,
    R_SSID,
    R_BL,
    R_GEO,
    R_VER,
    R_UP,
    R_COUNT
} row_id_t;

static lv_obj_t *s_val[R_COUNT];
static bool      s_bl_on = true;

static void page_update(void);              /* build 末尾先刷一次，避免出现 "--" */

/** 只在文本变化时写标签：lv_label_set_text 无条件重排并标脏 */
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

/* ---------------- 行构造 ---------------- */

/** 建一行可点击的开关行：左侧标题、右侧状态。返回状态标签 */
static lv_obj_t *switch_row(lv_obj_t *body, const char *title, int y,
                            int idx, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_button_create(body);
    lv_obj_set_size(btn, BOARD_LCD_H_RES - 24, ROW_H);
    lv_obj_set_pos(btn, 12, y);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(btn, THEME_RADIUS_CARD, LV_PART_MAIN);
    lv_obj_set_style_pad_all(btn, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(btn, false);
    lv_obj_set_user_data(btn, (void *)(intptr_t)idx);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    lv_obj_t *t = lv_label_create(btn);
    lv_label_set_text(t, title);
    theme_apply_label(t, theme_font_text, THEME_COL_TEXT);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 6, 0);

    lv_obj_t *v = lv_label_create(btn);
    lv_label_set_text(v, "--");
    theme_apply_label(v, theme_font_text, THEME_COL_TEXT_MUTED);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, -6, 0);

    return v;
}

static void switch_clicked_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_current_target(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(btn);

    switch (idx) {
    case R_BT:
        radio_service_toggle(RADIO_BT);
        break;
    case R_WIFI:
        radio_service_toggle(RADIO_WIFI);
        break;
    case R_SSID:
        ui_router_push(page_wifi_desc());       /* 网络：点进 AP 列表录入凭证 */
        break;
    case R_BL:
        s_bl_on = !s_bl_on;
        lcd_panel_backlight_set(s_bl_on ? 70 : 0);
        break;
    case R_GEO: {
        /* 防丢：DISARMED → 设防，其余（ARMED/ALARMING）→ 撤防 */
        bool to_arm = (geo_fence_get_state() == GEO_STATE_DISARMED);
        esp_err_t err = to_arm ? geo_fence_arm() : geo_fence_disarm();
        printf("[SET ] 防丢%s: %s\n", to_arm ? "设防" : "撤防",
               esp_err_to_name(err));
        break;
    }
    default:
        break;
    }
    printf("[SET ] 点击第 %d 行\n", idx);
}

/* 头栏右侧「升级」按钮：手动触发一次 OTA 检查（OTA_AUTO_POLL=0 手动模式主入口）。
 * 进行中重复点击忽略；结果反馈走 app_ota_ui 的进度页/横幅（已是最新/失败/BLOCKED）。 */
static void ota_check_clicked_cb(lv_event_t *e)
{
    (void)e;
    ota_state_t st = ota_service_state();
    if (st == OTA_ST_CHECK || st == OTA_ST_DOWNLOADING ||
        st == OTA_ST_VERIFYING || st == OTA_ST_PENDING_REBOOT) {
        printf("[SET ] OTA 进行中（state=%d），忽略重复触发\n", (int)st);
        return;
    }
    ota_service_kick();
    printf("[SET ] 手动触发 OTA 检查\n");
}

/* ---------------- 页面构建 ---------------- */

static const char *onoff(bool on)
{
    return on ? "开" : "关";
}

static void page_build(lv_obj_t *page)
{
    lv_obj_t *body = ui_router_page_header(page, "设置");

    /* 头栏右上角：手动检查升级按钮（40px 头栏内垂直居中；避免用绝对定位
     * 被顶出屏外的老坑，这里 TOP_RIGHT 锚定 + 小偏移） */
    lv_obj_t *up_btn = lv_button_create(page);
    lv_obj_set_size(up_btn, 64, 28);
    lv_obj_align(up_btn, LV_ALIGN_TOP_RIGHT, -8, 5);    /* 与返回键同 y（(40-1-28)/2=5） */
    theme_apply_btn(up_btn);
    lv_obj_set_style_radius(up_btn, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(up_btn, ota_check_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *up_lb = lv_label_create(up_btn);
    lv_label_set_text(up_lb, "升级");
    theme_apply_label(up_lb, theme_font_text, THEME_COL_BTN_TEXT);
    lv_obj_center(up_lb);

    /* 蓝牙 / WiFi / 背光：整行可点 */
    s_val[R_BT]   = switch_row(body, "蓝牙", Y_BT,   R_BT,   switch_clicked_cb);
    s_val[R_WIFI] = switch_row(body, "WiFi", Y_WIFI, R_WIFI, switch_clicked_cb);

    /* 网络：点进 AP 列表（WiFi 凭证的唯一录入入口） */
    s_val[R_SSID] = switch_row(body, "网络", Y_SSID, R_SSID, switch_clicked_cb);
    /* SSID 可能很长，限宽截断，别压到左侧「网络」标题 */
    lv_obj_set_width(s_val[R_SSID], BOARD_LCD_H_RES - 24 - 100);
    lv_label_set_long_mode(s_val[R_SSID], LV_LABEL_LONG_MODE_DOTS);

    s_val[R_BL] = switch_row(body, "背光", Y_BL, R_BL, switch_clicked_cb);

    /* 防丢：整行可点切换设防/撤防，右侧显示状态机状态（NVS 持久化意图） */
    s_val[R_GEO] = switch_row(body, "防丢", Y_GEO, R_GEO, switch_clicked_cb);

    ui_router_sep(body, Y_SEP);

    /* 系统信息：只读 */
    ui_router_row(body, "版本", "A3 / 1,993,168 B", Y_VER);
    s_val[R_UP] = ui_router_row(body, "运行时长", "00:00:00", Y_UP);

    page_update();              /* 先刷一次：进页面即可看到真实状态，不是 "--" */
    printf("[SET ] settings page built\n");
}

static void page_update(void)
{
    if (s_val[R_BT] == NULL) {
        return;
    }

    bool bt = radio_service_is_on(RADIO_BT);
    bool wf = radio_service_is_on(RADIO_WIFI);
    bool busy_bt = radio_service_is_busy(RADIO_BT);
    bool busy_wf = radio_service_is_busy(RADIO_WIFI);

    set_text_if_changed(s_val[R_BT], busy_bt ? "切换中" : onoff(bt));
    set_text_if_changed(s_val[R_WIFI], busy_wf ? "切换中" : onoff(wf));

    /* 网络行：显示最近使用的那个，"+N" 表示还存着几组（最多 4 组） */
    char ssid[WIFI_CFG_SSID_MAX];
    char netbuf[WIFI_CFG_SSID_MAX + 12];
    const char *net_txt = "未配置";
    int n_saved = wifi_config_count();
    if (n_saved > 0 && radio_service_saved_ssid(ssid, sizeof(ssid))) {
        if (n_saved > 1) {
            snprintf(netbuf, sizeof(netbuf), "%s +%d", ssid, n_saved - 1);
        } else {
            snprintf(netbuf, sizeof(netbuf), "%s", ssid);
        }
        net_txt = netbuf;
    }
    set_text_if_changed(s_val[R_SSID], net_txt);

    /* 防丢行：状态机三态 + ARMED 子状态（待定位/定位丢失） */
    geo_status_t gs;
    geo_fence_get_status(&gs);
    const char *geo_txt = "撤防";
    switch (gs.state) {
    case GEO_STATE_ARMED:
        if (gs.pos_lost) {
            geo_txt = "定位丢失";
        } else if (!gs.armed_valid) {
            geo_txt = "待定位";
        } else {
            geo_txt = "设防中";
        }
        break;
    case GEO_STATE_ALARMING:
        geo_txt = "越界!";
        break;
    default:
        break;
    }
    set_text_if_changed(s_val[R_GEO], geo_txt);

    int64_t up = esp_timer_get_time() / 1000000;
    char buf[32];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
             (int)(up / 3600), (int)((up / 60) % 60), (int)(up % 60));
    set_text_if_changed(s_val[R_UP], buf);
}

static const ui_page_t k_settings = {
    .name   = "settings",
    .build  = page_build,
    .update = page_update,
};

const ui_page_t *page_settings_desc(void)
{
    return &k_settings;
}
