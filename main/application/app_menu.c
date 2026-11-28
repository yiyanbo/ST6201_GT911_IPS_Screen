/**
 * @file    app_menu.c
 * @brief   L5 应用层：左侧抽屉的功能按钮（布局 / 状态 / 动作分发）
 *
 * 布局：抽屉 160x272，按钮 122x48（原 152x60 的 80%），居中 x=(160-122)/2=19。
 *   4 x 48 = 192，剩余 80 平分给 5 个间隙 = 16，
 *   上/中/下间隙一致，视觉均匀且上下都不贴边。
 *
 * 状态：标签由"实际状态"推导（不是点击意图），所以蓝牙/WiFi 这类要几百
 *   毫秒才生效的开关，按钮会稍晚一点才翻字 —— 这是刻意的：显示的是事实。
 */
#include <stdio.h>
#include "board_pins.h"
#include "ui_button.h"
#include "app_led.h"
#include "radio_service.h"
#include "app_settings.h"
#include "app_menu.h"

/* ---- 配色：淡蓝灰 ---- */
#define MENU_FILL        0xBE3A     /* #B8C4D0 淡蓝灰 */
#define MENU_FILL_DOWN   0x8CD5     /* #8A98A8 按下时暗一档 */
#define MENU_BORDER      0x7C53     /* 常态描边（偏暗蓝灰） */
#define MENU_BORDER_ON   0x3B74     /* 选中描边（饱和蓝） */
#define MENU_TEXT        0x1926     /* 深墨蓝文字 */

#define MENU_BTN_W       122
#define MENU_BTN_H       48
#define MENU_BTN_X       19
#define MENU_BTN_R       6

typedef enum {
    ITEM_LED = 0,
    ITEM_BT,
    ITEM_WIFI,
    ITEM_SETTINGS
} menu_item_t;

static const int k_y[APP_MENU_COUNT] = { 16, 80, 144, 208 };

static ui_button_t     s_btn[APP_MENU_COUNT];
static const ui_drawer_t *s_left;
static int             s_press = -1;

/* 缓存"上次画出来的状态"，用来判断标签是否需要重绘 */
static bool            s_cached_on[APP_MENU_COUNT];

static void refresh_item(int idx)
{
    ui_button_t *b = &s_btn[idx];
    bool on = false;

    switch (idx) {
    case ITEM_LED:
        on = app_led_cycle_on();
        b->label = on ? "灯效 开" : "灯效 关";
        break;
    case ITEM_BT:
        on = radio_service_is_on(RADIO_BT);
        b->label = on ? "蓝牙 开" : "蓝牙 关";
        break;
    case ITEM_WIFI:
        on = radio_service_is_on(RADIO_WIFI);
        b->label = on ? "网络 开" : "网络 关";
        break;
    default:
        on = false;
        b->label = "设置";
        break;
    }
    b->active = on;
}

void app_menu_init(const ui_drawer_t *left)
{
    s_left  = left;
    s_press = -1;

    for (int i = 0; i < APP_MENU_COUNT; i++) {
        ui_button_t *b = &s_btn[i];
        b->x = MENU_BTN_X;
        b->y = k_y[i];
        b->w = MENU_BTN_W;
        b->h = MENU_BTN_H;
        b->radius      = MENU_BTN_R;
        b->fill        = MENU_FILL;
        b->fill_down   = MENU_FILL_DOWN;
        b->border      = MENU_BORDER;
        b->border_on   = MENU_BORDER_ON;
        b->text        = MENU_TEXT;
        b->label_scale = 1;
        b->pressed     = false;
        b->active      = false;
        b->label       = "";
        refresh_item(i);
        s_cached_on[i] = b->active;
    }
}

static int origin_x(void)
{
    return s_left ? s_left->x : 0;
}

void app_menu_compose(int rx, int ry, int rw, int rh)
{
    if (!s_left || s_left->x + s_left->w <= 0) {
        return;                    /* 面板完全收起：无需绘制 */
    }
    int ox = origin_x();
    for (int i = 0; i < APP_MENU_COUNT; i++) {
        ui_button_draw(&s_btn[i], ox, 0, rx, ry, rw, rh);
    }
}

static int hit_any(int px, int py)
{
    if (!s_left) {
        return -1;
    }
    int ox = origin_x();
    for (int i = 0; i < APP_MENU_COUNT; i++) {
        if (ui_button_hit(&s_btn[i], ox, 0, px, py)) {
            return i;
        }
    }
    return -1;
}

int app_menu_down(int px, int py)
{
    int idx = hit_any(px, py);
    if (idx < 0) {
        return -1;
    }
    s_btn[idx].pressed = true;
    s_press = idx;
    return idx;
}

int app_menu_move(int px, int py)
{
    if (s_press < 0) {
        return -1;
    }
    if (hit_any(px, py) == s_press) {
        return -1;                 /* 还在按钮内，保持按下态 */
    }
    s_btn[s_press].pressed = false;
    int idx = s_press;
    s_press = -1;
    return idx;                    /* 滑出去了：恢复常态 */
}

int app_menu_up(int px, int py)
{
    if (s_press < 0) {
        return -1;
    }

    int idx = s_press;
    s_press = -1;
    s_btn[idx].pressed = false;

    if (hit_any(px, py) != idx) {
        return -1;                 /* 抬起位置不在原按钮上：不触发 */
    }

    switch (idx) {
    case ITEM_LED:
        app_led_set_cycle(!app_led_cycle_on());
        printf("[MENU] LED cycle -> %s\n", app_led_cycle_on() ? "ON" : "OFF");
        refresh_item(idx);         /* LED 立即生效，标签马上更新 */
        break;
    case ITEM_BT:
        radio_service_toggle(RADIO_BT);
        printf("[MENU] BT toggle requested\n");
        break;
    case ITEM_WIFI:
        radio_service_toggle(RADIO_WIFI);
        printf("[MENU] WIFI toggle requested\n");
        break;
    default:
        /* 设置界面：全屏接管，WI-FI 凭证在这里录入 */
        printf("[MENU] open settings page\n");
        app_settings_open();
        break;
    }
    return idx;
}

int app_menu_cancel(void)
{
    if (s_press < 0) {
        return -1;
    }
    int idx = s_press;
    s_press = -1;
    s_btn[idx].pressed = false;
    return idx;
}

int app_menu_poll(gfx_rect_t *out, int max)
{
    int n = 0;
    if (!out || max <= 0) {
        return 0;
    }

    for (int i = 0; i < APP_MENU_COUNT && n < max; i++) {
        refresh_item(i);
        if (s_btn[i].active == s_cached_on[i]) {
            continue;
        }
        s_cached_on[i] = s_btn[i].active;
        out[n++] = app_menu_rect(i);
    }
    return n;
}

gfx_rect_t app_menu_rect(int idx)
{
    gfx_rect_t r = { 0, 0, 0, 0 };
    if (idx < 0 || idx >= APP_MENU_COUNT) {
        return r;
    }
    r.x = origin_x() + s_btn[idx].x;
    r.y = s_btn[idx].y;
    r.w = s_btn[idx].w;
    r.h = s_btn[idx].h;
    return r;
}
