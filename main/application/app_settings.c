/**
 * @file    app_settings.c
 * @brief   L5 应用层：WiFi 设置界面（AP 列表 + 屏幕键盘）实现
 *
 * 渲染原则与其他叠加层一致：只写传入矩形内的像素，绝不越界。
 * 因此所有绘制都经过 fill_r / round_r / text_at 三个带裁剪的包装。
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "framebuffer.h"
#include "board_pins.h"
#include "gfx.h"
#include "lcd_text.h"
#include "radio_service.h"
#include "wifi_config.h"
#include "app_settings.h"

/* ---------------- 配色 ---------------- */
#define C_BG        0x10A2      /* 深蓝灰背景 */
#define C_BAR       0x2104      /* 顶栏 */
#define C_KEY       0x4A6C      /* 普通键 */
#define C_KEY_DOWN  0x2965      /* 键按下 */
#define C_KEY_FN    0x2C4A      /* 功能键（SHF / DEL） */
#define C_KEY_OK    0x3B74      /* OK / 强调蓝 */
#define C_TXT       0xFFFF
#define C_TXT_DIM   0x8C71
#define C_AP_ROW    0x2945      /* AP 行底色 */
#define C_AP_SEL    0x3B74      /* AP 行按下 */

/* ---------------- 布局 ---------------- */
#define HDR_H       26
#define BTN_Y       2
#define BTN_H       22
#define SCAN_X      386
#define SCAN_W      60
#define EXIT_X      450
#define EXIT_W      28

#define LIST_Y      28
#define ROW_H       26
#define ROW_GAP     4
#define LIST_N      3           /* 一屏能放下的 AP 条数 */
#define STATUS_Y    116

#define KB_Y0       132
#define KB_KW       46
#define KB_KH       32
#define KB_GX       48          /* 列间距（含 2px 间隙） */
#define KB_GY       34
#define KB_ROWS     4
#define KB_COLS     10

/* ---------------- 触摸目标编码 ---------------- */
#define T_NONE      0
#define T_EXIT      1
#define T_SCAN      2
#define T_AP        10          /* T_AP + i */
#define T_KEY       100         /* T_KEY + row*10 + col */

#define PASS_BAND_Y 60          /* 密码行局部重绘矩形（含大字与光标） */
#define PASS_BAND_H 44

typedef enum {
    ST_HIDDEN = 0,
    ST_LIST,                    /* 显示 AP 列表 */
    ST_EDIT,                    /* 输入密码 */
} settings_state_t;

static settings_state_t   s_state;
static int                s_layer;          /* 0=abc 1=ABC 2=sym */
static char               s_sel[WIFI_CFG_SSID_MAX];
static bool               s_sel_secure;
static char               s_pass[WIFI_CFG_PASS_MAX];
static int                s_pass_len;
static int                s_press;
static char               s_msg[72];
static radio_scan_state_t s_last_scan;
static bool               s_last_conn;

/* compose 期间的绘制上下文（UI 单线程，静态足够） */
static uint16_t  *s_fb;
static gfx_rect_t s_clip;

/* ---------------- 字符表 ---------------- */

static const char *const k_r0 = "1234567890";

/* 三层：小写 / 大写 / 符号。行 1 有 10 个字符，行 2 有 9 个（第 10 键是 DEL），
 * 行 3 有 8 个（左右两端分别是 SHF 与 OK）。 */
static const char *const k_r1[3] = { "qwertyuiop", "QWERTYUIOP", "!@#$%^&*()" };
static const char *const k_r2[3] = { "asdfghjkl",  "ASDFGHJKL",  "-_=+{}[]/" };
static const char *const k_r3[3] = { "zxcvbnm,",   "ZXCVBNM<",   "zxcvbnm." };

static char key_char(int row, int col)
{
    if (row == 0) {
        return k_r0[col];
    }
    if (row == 1) {
        return k_r1[s_layer][col];
    }
    if (row == 2) {
        return (col < 9) ? k_r2[s_layer][col] : 0;   /* col 9 = DEL */
    }
    if (col == 0 || col == 9) {
        return 0;                                    /* SHF / OK */
    }
    return k_r3[s_layer][col - 1];
}

static const char *key_label(int row, int col, char *buf)
{
    if (row == 2 && col == 9) {
        return "DEL";
    }
    if (row == 3 && col == 0) {
        return (s_layer == 0) ? "abc" : (s_layer == 1) ? "ABC" : "sym";
    }
    if (row == 3 && col == 9) {
        return "OK";
    }
    char c = key_char(row, col);
    if (c == 0) {
        return "";
    }
    buf[0] = c;
    buf[1] = '\0';
    return buf;
}

/* ---------------- 绘制辅助（全部裁剪到 s_clip） ---------------- */

static inline int imin(int a, int b) { return (a < b) ? a : b; }
static inline int imax(int a, int b) { return (a > b) ? a : b; }

static void fill_r(int x, int y, int w, int h, uint16_t c)
{
    int x0 = imax(x, s_clip.x);
    int y0 = imax(y, s_clip.y);
    int x1 = imin(x + w, s_clip.x + s_clip.w);
    int y1 = imin(y + h, s_clip.y + s_clip.h);
    if (x1 > x0 && y1 > y0) {
        gfx_blend_fill(s_fb, BOARD_LCD_H_RES, x0, y0, x1 - x0, y1 - y0, c, 255);
    }
}

static void round_r(int x, int y, int w, int h, int rad, uint16_t c)
{
    gfx_fill_round_rect_clip(s_fb, BOARD_LCD_H_RES, x, y, w, h, rad, c, 255,
                             s_clip.x, s_clip.y, s_clip.w, s_clip.h);
}

static void text_at(int x, int y, const char *s, uint16_t c, int scale)
{
    lcd_text_draw_clip(s_fb, x, y, s, c, scale,
                       s_clip.x, s_clip.y, s_clip.w, s_clip.h);
}

static void text_center(int cx, int cy, const char *s, uint16_t c, int scale)
{
    int w = lcd_text_width(s, scale);
    text_at(cx - w / 2, cy - 8 * scale, s, c, scale);
}

/* ---------------- 各区块绘制 ---------------- */

static void draw_header(void)
{
    fill_r(0, 0, BOARD_LCD_H_RES, HDR_H, C_BAR);
    text_at(6, BTN_Y + 3, "WIFI SETUP", C_TXT, 1);

    round_r(SCAN_X, BTN_Y, SCAN_W, BTN_H, 4,
            (s_press == T_SCAN) ? C_KEY_DOWN : C_KEY_FN);
    text_center(SCAN_X + SCAN_W / 2, BTN_Y + BTN_H / 2, "SCAN", C_TXT, 1);

    round_r(EXIT_X, BTN_Y, EXIT_W, BTN_H, 4,
            (s_press == T_EXIT) ? C_KEY_DOWN : C_KEY_FN);
    text_center(EXIT_X + EXIT_W / 2, BTN_Y + BTN_H / 2, "X", C_TXT, 1);
}

static void draw_list(void)
{
    radio_ap_t aps[RADIO_AP_MAX];
    int        n = radio_service_scan_copy(aps, RADIO_AP_MAX);

    for (int i = 0; i < LIST_N; i++) {
        int y = LIST_Y + i * (ROW_H + ROW_GAP);
        fill_r(0, y, BOARD_LCD_H_RES, ROW_H, C_AP_ROW);

        if (i >= n) {
            if (i == 0) {
                const char *hint = (radio_service_scan_state() == RADIO_SCAN_RUNNING)
                                   ? "scanning..." : "no network found";
                text_at(10, y + 5, hint, C_TXT_DIM, 1);
            }
            continue;
        }

        if (s_press == T_AP + i) {
            fill_r(0, y, BOARD_LCD_H_RES, ROW_H, C_AP_SEL);
        }
        text_at(10, y + 5, aps[i].ssid, C_TXT, 1);

        char rssi[10];
        snprintf(rssi, sizeof(rssi), "%ddB", aps[i].rssi);
        int w = lcd_text_width(rssi, 1);
        text_at(BOARD_LCD_H_RES - 10 - w, y + 5, rssi, C_TXT_DIM, 1);
        if (aps[i].secure) {
            text_at(BOARD_LCD_H_RES - 10 - w - 14, y + 5, "*", C_TXT_DIM, 1);
        }
    }
}

static void draw_edit(void)
{
    fill_r(0, LIST_Y, BOARD_LCD_H_RES, STATUS_Y - LIST_Y, C_BG);

    char line[64];
    snprintf(line, sizeof(line), "SSID  %s", s_sel);
    text_at(8, 32, line, C_TXT, 1);
    text_at(8, 52, "PASS", C_TXT_DIM, 1);

    /* 密码用 16x32 大字；超过 28 字符时只显示末尾，避免被右边界截断 */
    const char *p = s_pass;
    if (s_pass_len > 28) {
        p = s_pass + (s_pass_len - 28);
    }
    text_at(8, 68, p, C_TXT, 2);

    int w = lcd_text_width(p, 2);
    text_at(8 + w + 2, 68, "_", C_KEY_OK, 2);

    text_at(8, 104, "tap OK to save & connect", C_TXT_DIM, 1);
}

static void draw_keyboard(void)
{
    for (int row = 0; row < KB_ROWS; row++) {
        for (int col = 0; col < KB_COLS; col++) {
            int x = col * KB_GX;
            int y = KB_Y0 + row * KB_GY;

            uint16_t fill = C_KEY;
            if ((row == 2 && col == 9) || (row == 3 && col == 0)) {
                fill = C_KEY_FN;
            }
            if (row == 3 && col == 9) {
                fill = C_KEY_OK;
            }
            if (s_press == T_KEY + row * 10 + col) {
                fill = C_KEY_DOWN;
            }
            round_r(x, y, KB_KW, KB_KH, 4, fill);

            char        buf[2] = { 0, 0 };
            const char *lb = key_label(row, col, buf);
            if (lb[0]) {
                text_center(x + KB_KW / 2, y + KB_KH / 2, lb, C_TXT, 1);
            }
        }
    }
}

/* ---------------- 命中与矩形 ---------------- */

static void key_rect(int row, int col, gfx_rect_t *r)
{
    r->x = col * KB_GX;
    r->y = KB_Y0 + row * KB_GY;
    r->w = KB_KW;
    r->h = KB_KH;
}

static bool target_rect(int t, gfx_rect_t *r)
{
    if (t == T_EXIT) {
        r->x = EXIT_X; r->y = BTN_Y; r->w = EXIT_W; r->h = BTN_H;
        return true;
    }
    if (t == T_SCAN) {
        r->x = SCAN_X; r->y = BTN_Y; r->w = SCAN_W; r->h = BTN_H;
        return true;
    }
    if (t >= T_AP && t < T_AP + LIST_N) {
        int i = t - T_AP;
        r->x = 0;
        r->y = LIST_Y + i * (ROW_H + ROW_GAP);
        r->w = BOARD_LCD_H_RES;
        r->h = ROW_H;
        return true;
    }
    if (t >= T_KEY) {
        int k = t - T_KEY;
        key_rect(k / 10, k % 10, r);
        return true;
    }
    return false;
}

static int hit_test(int x, int y)
{
    if (y < HDR_H) {
        if (x >= EXIT_X && x < EXIT_X + EXIT_W && y >= BTN_Y && y < BTN_Y + BTN_H) {
            return T_EXIT;
        }
        if (x >= SCAN_X && x < SCAN_X + SCAN_W && y >= BTN_Y && y < BTN_Y + BTN_H) {
            return T_SCAN;
        }
        return T_NONE;
    }

    if (s_state == ST_LIST) {
        if (y >= LIST_Y && y < LIST_Y + LIST_N * (ROW_H + ROW_GAP)) {
            int i  = (y - LIST_Y) / (ROW_H + ROW_GAP);
            int yy = (y - LIST_Y) % (ROW_H + ROW_GAP);
            if (i < LIST_N && yy < ROW_H) {
                radio_ap_t aps[RADIO_AP_MAX];
                int        n = radio_service_scan_copy(aps, RADIO_AP_MAX);
                return (i < n) ? (T_AP + i) : T_NONE;
            }
        }
        return T_NONE;
    }

    if (y >= KB_Y0) {
        int row = (y - KB_Y0) / KB_GY;
        int yy  = (y - KB_Y0) % KB_GY;
        int col = x / KB_GX;
        int xx  = x % KB_GX;
        if (row < KB_ROWS && col < KB_COLS && yy < KB_KH && xx < KB_KW) {
            return T_KEY + row * 10 + col;
        }
    }
    return T_NONE;
}

/* ---------------- 动作 ---------------- */

static int do_action(int t, gfx_rect_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }

    if (t == T_EXIT) {
        app_settings_close();
        out[0] = (gfx_rect_t){ 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES };
        return 1;
    }

    if (t == T_SCAN) {
        radio_service_scan_start();
        snprintf(s_msg, sizeof(s_msg), "scanning...");
        out[0] = (gfx_rect_t){ 0, LIST_Y, BOARD_LCD_H_RES,
                               BOARD_LCD_V_RES - LIST_Y };
        return 1;
    }

    if (t >= T_AP && t < T_AP + LIST_N) {
        radio_ap_t aps[RADIO_AP_MAX];
        int        n = radio_service_scan_copy(aps, RADIO_AP_MAX);
        int        i = t - T_AP;
        if (i >= n) {
            return 0;
        }
        strncpy(s_sel, aps[i].ssid, sizeof(s_sel) - 1);
        s_sel[sizeof(s_sel) - 1] = '\0';
        s_sel_secure = aps[i].secure;

        if (!s_sel_secure) {
            radio_service_apply_wifi(s_sel, "");
            snprintf(s_msg, sizeof(s_msg), "open net: %s", s_sel);
            printf("[SET] 选中开放网络 \"%s\"，直接连接\n", s_sel);
            out[0] = (gfx_rect_t){ 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES };
            return 1;
        }

        s_pass_len = 0;
        s_pass[0]  = '\0';
        s_state    = ST_EDIT;
        snprintf(s_msg, sizeof(s_msg), "enter password");
        printf("[SET] 选中 \"%s\"，等待输入密码\n", s_sel);
        out[0] = (gfx_rect_t){ 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES };
        return 1;
    }

    if (t >= T_KEY) {
        int k   = t - T_KEY;
        int row = k / 10;
        int col = k % 10;

        if (row == 3 && col == 0) {                 /* 字母层切换 */
            s_layer = (s_layer + 1) % 3;
            out[0] = (gfx_rect_t){ 0, KB_Y0, BOARD_LCD_H_RES,
                                   BOARD_LCD_V_RES - KB_Y0 };
            return 1;
        }
        if (row == 2 && col == 9) {                 /* 退格 */
            if (s_pass_len > 0) {
                s_pass[--s_pass_len] = '\0';
            }
            out[0] = (gfx_rect_t){ 0, PASS_BAND_Y, BOARD_LCD_H_RES, PASS_BAND_H };
            return 1;
        }
        if (row == 3 && col == 9) {                 /* 确定 */
            if (s_sel[0] == '\0') {
                return 0;
            }
            printf("[SET] 保存并连接 ssid=\"%s\" pass_len=%d\n", s_sel, s_pass_len);
            radio_service_apply_wifi(s_sel, s_pass);
            snprintf(s_msg, sizeof(s_msg), "connecting to %s ...", s_sel);
            s_state = ST_LIST;
            out[0]  = (gfx_rect_t){ 0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES };
            return 1;
        }

        char c = key_char(row, col);
        if (c && s_pass_len < WIFI_CFG_PASS_MAX - 1) {
            s_pass[s_pass_len++] = c;
            s_pass[s_pass_len]   = '\0';
            out[0] = (gfx_rect_t){ 0, PASS_BAND_Y, BOARD_LCD_H_RES, PASS_BAND_H };
            return 1;
        }
    }
    return 0;
}

/* ---------------- 对外接口 ---------------- */

void app_settings_init(void)
{
    s_state     = ST_HIDDEN;
    s_press     = T_NONE;
    s_layer     = 0;
    s_pass_len  = 0;
    s_pass[0]   = '\0';
    s_sel[0]    = '\0';
    s_msg[0]    = '\0';
    s_last_scan = RADIO_SCAN_IDLE;
    s_last_conn = false;
}

bool app_settings_active(void)
{
    return s_state != ST_HIDDEN;
}

void app_settings_open(void)
{
    if (s_state != ST_HIDDEN) {
        return;
    }
    s_state     = ST_LIST;
    s_press     = T_NONE;
    s_layer     = 0;
    s_pass_len  = 0;
    s_pass[0]   = '\0';
    s_sel[0]    = '\0';
    s_last_scan = radio_service_scan_state();
    s_last_conn = radio_service_wifi_connected();

    char saved[WIFI_CFG_SSID_MAX];
    if (radio_service_saved_ssid(saved, sizeof(saved))) {
        snprintf(s_msg, sizeof(s_msg), "saved: %s", saved);
    } else {
        snprintf(s_msg, sizeof(s_msg), "no saved network");
    }

    printf("[SET] 打开设置界面（当前凭证: %s）\n", s_msg);
    radio_service_scan_start();
}

void app_settings_close(void)
{
    if (s_state == ST_HIDDEN) {
        return;
    }
    s_state = ST_HIDDEN;
    s_press = T_NONE;
    printf("[SET] 关闭设置界面\n");
}

void app_settings_compose(int rx, int ry, int rw, int rh)
{
    if (s_state == ST_HIDDEN) {
        return;
    }
    s_fb = fb_get();
    if (!s_fb) {
        return;
    }
    s_clip = (gfx_rect_t){ rx, ry, rw, rh };

    fill_r(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, C_BG);
    draw_header();

    if (s_state == ST_EDIT) {
        draw_edit();
        draw_keyboard();
    } else {
        draw_list();
        /* 列表态不显示键盘，底部给一句提示 */
        fill_r(0, KB_Y0, BOARD_LCD_H_RES, BOARD_LCD_V_RES - KB_Y0, C_BG);
        text_center(BOARD_LCD_H_RES / 2, KB_Y0 + 60,
                    "tap a network above", C_TXT_DIM, 1);
    }

    /* 状态行统一画在列表与键盘之间的窄条上 */
    fill_r(0, STATUS_Y, BOARD_LCD_H_RES, KB_Y0 - STATUS_Y, C_BG);
    if (s_msg[0]) {
        text_at(8, STATUS_Y, s_msg, C_TXT_DIM, 1);
    }
}

int app_settings_touch(touch_ev_type_t ev, int x, int y, gfx_rect_t *out, int max)
{
    if (s_state == ST_HIDDEN || !out || max <= 0) {
        return 0;
    }

    if (ev == TOUCH_EV_DOWN) {
        int       t = hit_test(x, y);
        gfx_rect_t r;
        s_press = t;
        if (t != T_NONE && target_rect(t, &r)) {
            out[0] = r;
            return 1;
        }
        return 0;
    }

    if (ev == TOUCH_EV_MOVE) {
        return 0;                   /* 键盘与列表不做拖动跟随 */
    }

    /* UP */
    int t = s_press;
    s_press = T_NONE;
    if (t == T_NONE) {
        return 0;
    }

    if (hit_test(x, y) == t) {
        return do_action(t, out, max);
    }

    gfx_rect_t r;
    if (target_rect(t, &r)) {
        out[0] = r;                 /* 抬起点跑掉了：只恢复按下态 */
        return 1;
    }
    return 0;
}

int app_settings_poll(gfx_rect_t *out, int max)
{
    if (s_state == ST_HIDDEN || !out || max <= 0) {
        return 0;
    }
    int n = 0;

    radio_scan_state_t st = radio_service_scan_state();
    if (st != s_last_scan) {
        s_last_scan = st;
        if (st == RADIO_SCAN_DONE) {
            snprintf(s_msg, sizeof(s_msg), "select a network");
        } else if (st == RADIO_SCAN_ERROR) {
            snprintf(s_msg, sizeof(s_msg), "scan failed, tap SCAN to retry");
        } else if (st == RADIO_SCAN_RUNNING) {
            snprintf(s_msg, sizeof(s_msg), "scanning...");
        }
        out[n++] = (gfx_rect_t){ 0, LIST_Y, BOARD_LCD_H_RES,
                                 BOARD_LCD_V_RES - LIST_Y };
    }

    bool conn = radio_service_wifi_connected();
    if (conn != s_last_conn) {
        s_last_conn = conn;
        snprintf(s_msg, sizeof(s_msg), conn ? "connected, time synced"
                                            : "disconnected");
        if (n < max) {
            out[n++] = (gfx_rect_t){ 0, LIST_Y, BOARD_LCD_H_RES,
                                     BOARD_LCD_V_RES - LIST_Y };
        }
    }
    return n;
}
