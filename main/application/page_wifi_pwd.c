/**
 * @file    page_wifi_pwd.c
 * @brief   L5 应用层：WiFi 密码输入页
 *
 * 屏只有 480x272，标题栏占 40，剩 232：输入框与「连接」按钮同排，
 * 键盘吃掉 170，刚好塞满不留白。
 *
 * 键盘用 LVGL 自带 lv_keyboard（LV_USE_KEYBOARD=y，已编译进固件），
 * 按键约 45x42——比自绘紧凑键盘省 500 行代码，先按这个跑通；
 * 若实测指尖难按，再换自绘大键矩阵（只改本文件的 build）。
 *
 * 掩码显示用 '*' 而不是默认的 '•'：主题字体是 GBK 点阵 + Montserrat
 * fallback，U+2022 在两边都未必有字形，ASCII 星号一定安全。
 */
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "lv_theme_app.h"
#include "radio_service.h"
#include "ui_router.h"
#include "wifi_config.h"

#include "page_wifi_pwd.h"

static char       s_target[WIFI_CFG_SSID_MAX];   /* 目标 SSID（由列表页写入） */
static lv_obj_t  *s_ta;                          /* 密码输入框 */
static lv_obj_t  *s_eye_lb;                      /* 「显示/隐藏」按钮上的文字 */
static bool       s_pwd_visible;                 /* 当前是否明文显示 */

/* ---------------- 明文/掩码切换 ----------------
 * 实测踩过的坑：键盘是 TEXT_LOWER 模式，密码里的大写字母和符号需要切档，
 * 漏一个就是 reason=15（四次握手超时），从日志看不出是"输错了"。
 * 给一个就地切换按钮，让用户自己核对。 */
static void eye_cb(lv_event_t *e)
{
    (void)e;
    if (s_ta == NULL) {
        return;
    }
    s_pwd_visible = !s_pwd_visible;
    lv_textarea_set_password_mode(s_ta, !s_pwd_visible);
    if (s_eye_lb != NULL) {
        lv_label_set_text(s_eye_lb, s_pwd_visible ? "隐藏" : "显示");
    }
}

/* ---------------- 提交 ---------------- */

static void do_connect(void)
{
    const char *pwd = (s_ta != NULL) ? lv_textarea_get_text(s_ta) : "";
    esp_err_t err = radio_service_apply_wifi(s_target, (pwd != NULL) ? pwd : "");

    printf("[WIFI] 提交凭证 ssid=\"%s\" pwd_len=%u -> %s\n",
           s_target, (unsigned)strlen(pwd != NULL ? pwd : ""), esp_err_to_name(err));

    ui_router_pop();        /* 回到列表页，状态行会显示连接结果 */
}

static void connect_cb(lv_event_t *e)
{
    (void)e;
    do_connect();
}

/** 键盘上的回车键：等价于点「连接」 */
static void kb_ready_cb(lv_event_t *e)
{
    (void)e;
    do_connect();
}

/** 键盘上的取消键：直接返回，不保存 */
static void kb_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_router_pop();
}

/* ---------------- 页面构建 ---------------- */

static void page_build(lv_obj_t *page)
{
    lv_obj_t *body = ui_router_page_header(page, "输入密码");

    /* 已存过的网络把密码带出来（掩码显示）：省一次输入，
     * 也避免 TEXT_LOWER 键盘漏按大写导致的 reason=15。
     * 用户随时可以改——改完照常覆盖该 SSID 的那条凭证。 */
    char saved_pass[WIFI_CFG_PASS_MAX];
    bool prefilled = wifi_config_password_of(s_target, saved_pass, sizeof(saved_pass))
                     && saved_pass[0] != '\0';

    /* 目标网络名：让用户确认自己连的是哪一个（右侧留出「显示」按钮的位置） */
    char title[WIFI_CFG_SSID_MAX + 16];
    snprintf(title, sizeof(title), "%s%s", s_target, prefilled ? "（已存）" : "");

    lv_obj_t *t = lv_label_create(body);
    lv_label_set_text(t, title);
    theme_apply_label(t, theme_font_text, THEME_COL_TEXT_MUTED);
    lv_obj_set_pos(t, 12, 0);
    lv_obj_set_width(t, BOARD_LCD_H_RES - 24 - 104);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);

    /* 「显示/隐藏」密码：不占键盘空间，贴 SSID 行右侧 */
    lv_obj_t *eye = lv_button_create(body);
    lv_obj_set_size(eye, 96, 20);
    lv_obj_set_pos(eye, BOARD_LCD_H_RES - 108, 0);
    theme_apply_btn(eye);
    lv_obj_add_event_cb(eye, eye_cb, LV_EVENT_CLICKED, NULL);

    s_eye_lb = lv_label_create(eye);
    lv_label_set_text(s_eye_lb, "显示");
    theme_apply_label(s_eye_lb, theme_font_text, THEME_COL_BTN_TEXT);
    lv_obj_center(s_eye_lb);

    /* 每次进页面都从掩码开始，状态不跨次残留 */
    s_pwd_visible = false;

    /* 密码框：掩码 + 单行 + 长度上限按 WPA2 63 字符 */
    s_ta = lv_textarea_create(body);
    lv_obj_set_size(s_ta, 336, 32);
    lv_obj_set_pos(s_ta, 12, 22);
    lv_textarea_set_one_line(s_ta, true);
    lv_textarea_set_password_mode(s_ta, true);
    lv_textarea_set_password_bullet(s_ta, "*");
    lv_textarea_set_max_length(s_ta, WIFI_CFG_PASS_MAX - 1);
    lv_textarea_set_placeholder_text(s_ta, "请输入密码");
    lv_obj_set_style_text_font(s_ta, theme_font_text, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_ta, THEME_COL_TEXT, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ta, lv_color_hex(0x1E2A36), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ta, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_ta, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_ta, THEME_COL_SEP, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ta, THEME_RADIUS_CARD, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ta, 4, LV_PART_MAIN);

    if (prefilled) {
        lv_textarea_set_text(s_ta, saved_pass);
        printf("[WIFI] 已存凭证预填 \"%s\" (pass_len=%u)\n",
               s_target, (unsigned)strlen(saved_pass));
    }

    /* 「连接」按钮与输入框同排，右侧 */
    lv_obj_t *ok = lv_button_create(body);
    lv_obj_set_size(ok, 108, 32);
    lv_obj_set_pos(ok, 360, 22);
    theme_apply_btn(ok);
    lv_obj_add_event_cb(ok, connect_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ol = lv_label_create(ok);
    lv_label_set_text(ol, "连接");
    theme_apply_label(ol, theme_font_text, THEME_COL_BTN_TEXT);
    lv_obj_center(ol);

    /* 键盘：TEXT_LOWER 是 **4 行**
     *   1#  q w e r t y u i o p ⌫
     *   ABC a s d f g h j k l ↵
     *   _ - z x c v b n m . , :
     *   ⌨  ← 空格 → OK
     * 高度按「4 行 × 42px + 3 条 2px 行距 + 上下各 2px」反推 = 172px。
     * ★ 必须用 ALIGN_BOTTOM_MID 贴住内容区底沿，不要给绝对 y：
     *   body 内容区只有 232px，绝对 y 一旦算偏就整行被顶出 272 的屏幕外——
     *   实测用 set_pos(12,56) 时第 4 行（← 空格 → OK）看不见，只剩 3 行；
     *   改成贴底后实测 kb=(12,99)-(467,270) h=172，4 行完整。
     *   贴底对齐把"剩余空间"交给 LVGL 算，不依赖我手算的行高。 */
    lv_obj_t *kb = lv_keyboard_create(body);
    lv_obj_set_size(kb, BOARD_LCD_H_RES - 24, 172);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, -1);
    lv_obj_set_style_pad_all(kb, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_row(kb, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_column(kb, 2, LV_PART_MAIN);
    lv_keyboard_set_textarea(kb, s_ta);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_popovers(kb, true);          /* 按下时浮出字符，弥补小键 */
    lv_obj_add_event_cb(kb, kb_ready_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, kb_cancel_cb, LV_EVENT_CANCEL, NULL);

    printf("[WIFI] pwd page built for \"%s\"\n", s_target);
}

static const ui_page_t k_wifi_pwd = {
    .name   = "wifi_pwd",
    .build  = page_build,
    .update = NULL,                              /* 键盘焦点自带刷新，无需心跳 */
};

const ui_page_t *page_wifi_pwd_desc(void)
{
    return &k_wifi_pwd;
}

bool page_wifi_pwd_open(const char *ssid)
{
    if (ssid == NULL || ssid[0] == '\0') {
        return false;
    }
    strncpy(s_target, ssid, sizeof(s_target) - 1);
    s_target[sizeof(s_target) - 1] = '\0';
    return ui_router_push(&k_wifi_pwd);
}
