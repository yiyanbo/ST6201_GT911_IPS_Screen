/**
 * @file    app_right_panel.c
 * @brief   L5 应用层：右抽屉四分格（天气 / 时钟 / 卫星 / 预留）
 *
 * 显示规则：
 *   - 时区固定 UTC+8（显示本地时间，与 GNSS 的 UTC 原始值区分开）
 *   - 从未授时显示 "--:--:--"，而不是 1970-01-01 这种假时间
 *   - 天气层在 WiFi 未连 / 无定位 / 尚无数据时各有明确占位，不留空白
 *   - 三层独立刷新：天气只在快照变化时、时钟每秒、卫星只在数字变化时
 *
 * 中文显示走 font_gbk 字库（flash 分区 mmap），字符串一律 UTF-8；
 * 16 号行内 ASCII 走 8x16 字模，24 号行全部字符走字库。城市名来自
 * 反向地理编码（英文），保持原样不做翻译。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "board_pins.h"
#include "framebuffer.h"
#include "lcd_text.h"
#include "time_service.h"
#include "gnss_atgm336h.h"
#include "radio_service.h"
#include "weather_client.h"
#include "app_right_panel.h"

/* ---- 四分格几何 ---- */
#define PANEL_LAYER_H    (BOARD_LCD_V_RES / PANEL_LAYER_COUNT)   /* 272/4 = 68 */

/* ---- 外观 ---- */
#define PANEL_TIME_COLOR  0xFFFF        /* 白：时间、温度 */
#define PANEL_LABEL_COLOR 0xC618        /* 浅灰：日期、城市、描述 */
#define PANEL_SEP_COLOR   0x4208        /* 深灰：层间分隔线 */

#define TZ_OFFSET_SEC     (8 * 3600)    /* UTC+8 */

static const ui_drawer_t *s_right;

/* 各层上次的"内容指纹"。抽屉收起时不更新，重新拉开会自动触发一次全刷。 */
static int64_t s_last_sec      = -1;
static int64_t s_last_wx_key   = INT64_MIN;
static int64_t s_last_gnss_key = INT64_MIN;

/* 公历反算：1970 起的**天数** → 年月日（Howard Hinnant civil_from_days）
 * 时间服务存的是 Unix 秒，显示必须还原成人类可读日期，这一步绕不过去。 */
static void civil_from_days(int64_t z, int *y, int *mo, int *d)
{
    z += 719468;
    const int64_t  era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = (uint32_t)(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t  yr  = (int64_t)yoe + era * 400;
    const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint32_t mp  = (5 * doy + 2) / 153;
    const uint32_t dd  = doy - (153 * mp + 2) / 5 + 1;
    const uint32_t mm  = mp + (mp < 10 ? 3 : -9);

    *y  = (int)(yr + (mm <= 2));
    *mo = (int)mm;
    *d  = (int)dd;
}

/** 把本地 Unix 秒拆成日期与时分秒字符串；星期写入 wd（0=周日..6=周六） */
static void format_local(int64_t utc_sec, char *date, size_t dn,
                         char *clock, size_t cn, int *wd)
{
    int64_t local = utc_sec + TZ_OFFSET_SEC;

    int64_t days = local / 86400;
    int32_t sod  = (int32_t)(local % 86400);
    if (sod < 0) {                    /* 防御：负时间戳理论上不会出现 */
        sod  += 86400;
        days -= 1;
    }

    int y, mo, d;
    civil_from_days(days, &y, &mo, &d);

    /* 钳位到日历合法范围。两个作用：
     *  1) 防御极端时间戳让 civil_from_days 溢出，写出 "0000-99-99" 这类值；
     *  2) -O2 下 -Wformat-truncation 按 int 的最坏情况（%04d 可能 10 位）
     *     估算长度，会误判 16 字节缓冲区会截断并升级为 error。钳位后上界
     *     变成 4+1+2+1+2=10，告警消失且不做无意义的抑制。
     *     （-Og 不做这项值域分析，所以换优化等级后才暴露） */
    if (y  < 0)    { y  = 0; }
    if (y  > 9999) { y  = 9999; }
    if (mo < 1)    { mo = 1; }
    if (mo > 12)   { mo = 12; }
    if (d  < 1)    { d  = 1; }
    if (d  > 31)   { d  = 31; }

    snprintf(date, dn, "%04d-%02d-%02d", y, mo, d);
    /* 1970-01-01 是周四：days=0 → wd=4 */
    if (wd) {
        *wd = (int)((days + 4) % 7);
        if (*wd < 0) {
            *wd += 7;
        }
    }
    /* 显式转 int：本工具链把 int32_t 定义成 long int，直接传给 %d 会触发
     * -Werror=format（类型宽度相同，但 varargs 的类型标签不同） */
    snprintf(clock, cn, "%02d:%02d:%02d",
             (int)(sod / 3600), (int)((sod % 3600) / 60), (int)(sod % 60));
}

void app_right_panel_init(const ui_drawer_t *right)
{
    s_right        = right;
    s_last_sec     = -1;
    s_last_wx_key  = INT64_MIN;
    s_last_gnss_key = INT64_MIN;
}

static bool panel_visible(void)
{
    return s_right && s_right->x < BOARD_LCD_H_RES;
}

/* 在裁剪框内画一条 1px 横线 */
static void draw_hline(uint16_t *fb, int x0, int x1, int y,
                       uint16_t color, int cx, int cy, int cw, int ch)
{
    if (y < cy || y >= cy + ch) {
        return;
    }
    if (x0 < cx) { x0 = cx; }
    if (x1 > cx + cw) { x1 = cx + cw; }
    if (x1 <= x0) {
        return;
    }
    uint16_t *row = fb + (size_t)y * BOARD_LCD_H_RES;
    for (int x = x0; x < x1; x++) {
        row[x] = color;
    }
}

/** 以抽屉整宽居中绘制一行文本 */
static void draw_center(uint16_t *fb, int ox, int pw, int y, const char *s,
                        uint16_t color, int scale,
                        int rx, int ry, int rw, int rh)
{
    int tw = lcd_text_width(s, scale);
    int x  = ox + (pw - tw) / 2;
    lcd_text_draw_clip(fb, x, y, s, color, scale, rx, ry, rw, rh);
}

/** 以抽屉整宽居中绘制一行 UTF-8 混排文本（size=16/24 点阵字号） */
static void draw_center_cjk(uint16_t *fb, int ox, int pw, int y, const char *s,
                            uint16_t color, int size,
                            int rx, int ry, int rw, int rh)
{
    int tw = lcd_text_width_cjk(s, size, 1);
    int x  = ox + (pw - tw) / 2;
    lcd_text_draw_cjk_clip(fb, x, y, s, color, size, 1, rx, ry, rw, rh);
}

/* WMO 天气代码 → 中文短描述（open-meteo / wttr.in 共用的代码域） */
static const char *wmo_cn(uint32_t code)
{
    switch (code) {
    case 0:  return "晴";
    case 1:  return "多云转晴";
    case 2:  return "多云";
    case 3:  return "阴";
    case 45: case 48: return "雾";
    case 51: return "轻毛毛雨";
    case 53: return "毛毛雨";
    case 55: return "浓毛毛雨";
    case 56: case 57: return "冻毛毛雨";
    case 61: return "小雨";
    case 63: return "中雨";
    case 65: return "大雨";
    case 66: case 67: return "冻雨";
    case 71: return "小雪";
    case 73: return "中雪";
    case 75: return "大雪";
    case 77: return "霰";
    case 80: return "阵雨";
    case 81: return "强阵雨";
    case 82: return "暴雨";
    case 85: case 86: return "阵雪";
    case 95: return "雷阵雨";
    case 96: case 99: return "雷雨冰雹";
    default: return "未知";
    }
}

/* ---------------- 第 1 层：天气 ---------------- */

static void compose_weather(uint16_t *fb, int ox, int pw, int oy,
                            int rx, int ry, int rw, int rh)
{
    const char *l1;                 /* 城市 / 状态 */
    char l2[16];                    /* 温度（24px 原生） */
    char l3[40];                    /* 天气中文 + 湿度 */

    weather_snapshot_t w;
    weather_client_get(&w);
    bool net = radio_service_wifi_connected();

    gnss_fix_t fx;
    gnss_get_fix(&fx);

    if (!net) {
        l1 = "NO NET";
        snprintf(l2, sizeof(l2), "--");
        l3[0] = '\0';
    } else if (!w.valid) {
        /* 联网但没定位时天气无从查起（接口按经纬度取数），必须说清楚是缺坐标，
         * 否则用户会以为网络或接口坏了 */
        if (!fx.fix_valid) {
            l1 = "NO FIX";
        } else {
            l1 = w.loading ? "LOADING" : "WAIT DATA";
        }
        snprintf(l2, sizeof(l2), "--");
        l3[0] = '\0';
    } else {
        l1 = w.has_city ? w.city : "----";
        snprintf(l2, sizeof(l2), "%.1f°C", (double)w.temp_c);
        if (w.humidity >= 0) {
            snprintf(l3, sizeof(l3), "%s 湿度%d%%", wmo_cn(w.code), w.humidity);
        } else {
            snprintf(l3, sizeof(l3), "%s", wmo_cn(w.code));
        }
    }

    /* 三段排布：16 + 24 + 16 = 56，68px 内留 12px 余量 */
    draw_center_cjk(fb, ox, pw, oy + 2,  l1, PANEL_LABEL_COLOR, 16, rx, ry, rw, rh);
    draw_center_cjk(fb, ox, pw, oy + 21, l2, PANEL_TIME_COLOR,  24, rx, ry, rw, rh);
    if (l3[0]) {
        draw_center_cjk(fb, ox, pw, oy + 49, l3, PANEL_LABEL_COLOR, 16, rx, ry, rw, rh);
    }
}

/* ---------------- 第 2 层：时钟 ---------------- */

static const char WEEK_CN[7][4] = {
    "日", "一", "二", "三", "四", "五", "六"
};

static void compose_clock(uint16_t *fb, int ox, int pw, int oy,
                          int rx, int ry, int rw, int rh)
{
    char date_s[16];
    char clock_s[16];
    char line[32];
    int wd = -1;

    int64_t sec;
    if (time_service_now(&sec, NULL)) {
        format_local(sec, date_s, sizeof(date_s), clock_s, sizeof(clock_s), &wd);
        if (wd >= 0) {
            snprintf(line, sizeof(line), "%s 周%s", date_s, WEEK_CN[wd]);
        } else {
            snprintf(line, sizeof(line), "%s", date_s);
        }
    } else {
        snprintf(line, sizeof(line), "---- -- --");
        snprintf(clock_s, sizeof(clock_s), "--:--:--");
    }

    draw_center_cjk(fb, ox, pw, oy + 8,  line,    PANEL_LABEL_COLOR, 16, rx, ry, rw, rh);
    draw_center(fb, ox, pw, oy + 28, clock_s, PANEL_TIME_COLOR,  2, rx, ry, rw, rh);
}

/* ---------------- 第 3 层：卫星 ---------------- */

static void compose_sats(uint16_t *fb, int ox, int pw, int oy,
                         int rx, int ry, int rw, int rh)
{
    gnss_fix_t fx;
    gnss_get_fix(&fx);

    char l1[32];
    char l2[32];

    if (fx.fix_valid || fx.sats_in_view > 0 || fx.sats_used > 0) {
        snprintf(l1, sizeof(l1), "卫星 %d/%d", fx.sats_used, fx.sats_in_view);
        snprintf(l2, sizeof(l2), "信噪 %d dB", fx.snr);
    } else {
        snprintf(l1, sizeof(l1), "卫星 --/--");
        snprintf(l2, sizeof(l2), "信噪 --");
    }

    /* 两行共 40px，在 68px 内垂直居中 */
    draw_center_cjk(fb, ox, pw, oy + 14, l1, PANEL_TIME_COLOR, 16, rx, ry, rw, rh);
    draw_center_cjk(fb, ox, pw, oy + 38, l2, PANEL_LABEL_COLOR, 16, rx, ry, rw, rh);
}

/* ---------------- 合成入口 ---------------- */

void app_right_panel_compose(int rx, int ry, int rw, int rh)
{
    if (!panel_visible()) {
        return;
    }
    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    const int ox = s_right->x;        /* 抽屉当前左边界（屏幕坐标） */
    const int pw = s_right->w;
    const int x0 = ox + 2;
    const int x1 = ox + pw - 2;

    /* ---- 四分格分隔线：让"四层"这件事在视觉上成立 ---- */
    for (int i = 1; i < PANEL_LAYER_COUNT; i++) {
        draw_hline(fb, x0, x1, s_right->y + PANEL_LAYER_H * i,
                   PANEL_SEP_COLOR, rx, ry, rw, rh);
    }

    compose_weather(fb, ox, pw, s_right->y + PANEL_LAYER_H * PANEL_LAYER_WEATHER,
                    rx, ry, rw, rh);
    compose_clock(fb, ox, pw, s_right->y + PANEL_LAYER_H * PANEL_LAYER_CLOCK,
                  rx, ry, rw, rh);
    compose_sats(fb, ox, pw, s_right->y + PANEL_LAYER_H * PANEL_LAYER_SATS,
                 rx, ry, rw, rh);
}

/* ---------------- 脏区 ---------------- */

gfx_rect_t app_right_panel_layer_rect(int layer)
{
    gfx_rect_t r = { 0, 0, 0, 0 };
    if (!panel_visible() || layer < 0 || layer >= PANEL_LAYER_COUNT) {
        return r;
    }

    int x = s_right->x;
    if (x < 0) {
        x = 0;
    }
    int right = s_right->x + s_right->w;
    if (right > BOARD_LCD_H_RES) {
        right = BOARD_LCD_H_RES;
    }
    if (right <= x) {
        return r;
    }

    r.x = x;
    r.y = s_right->y + PANEL_LAYER_H * layer;
    r.w = right - x;
    r.h = PANEL_LAYER_H;
    return r;
}

gfx_rect_t app_right_panel_rect(void)
{
    return app_right_panel_layer_rect(PANEL_LAYER_CLOCK);
}

/** 天气层的内容指纹：任一可见要素变化都会改变它 */
static int64_t weather_key(const weather_snapshot_t *w, bool net, bool fix)
{
    if (!net) {
        return -1;
    }
    if (!w->valid && !w->loading) {
        return fix ? -2 : -3;          /* -3 = NO FIX，-2 = WAIT DATA */
    }

    int64_t k = (w->valid ? 1 : 0)
              | ((int64_t)(w->loading ? 1 : 0) << 1)
              | ((int64_t)(w->code & 0xFF) << 8)
              | ((int64_t)(w->humidity & 0xFF) << 16);

    k ^= (int64_t)(int)(w->temp_c * 10.0f) << 24;

    /* 城市名参与指纹，换城市后即使温湿度巧合相同也会重绘 */
    uint32_t h = 0;
    for (const char *p = w->city; *p; p++) {
        h = h * 31u + (unsigned char)*p;
    }
    k ^= (int64_t)h << 40;
    return k;
}

/** 卫星层的内容指纹：只跟数字有关，避免每个 NMEA 都重绘 */
static int64_t gnss_key(const gnss_fix_t *fx)
{
    return (fx->fix_valid ? 1 : 0)
         | ((int64_t)(fx->sats_used   & 0x3F) << 4)
         | ((int64_t)(fx->sats_in_view & 0x7F) << 12)
         | ((int64_t)(fx->snr          & 0xFF) << 20);
}

int app_right_panel_poll(gfx_rect_t *out, int max)
{
    if (!out || max <= 0 || !panel_visible()) {
        return 0;
    }

    int n = 0;

    gnss_fix_t fx;
    gnss_get_fix(&fx);

    /* ---- 第 1 层：天气 ---- */
    weather_snapshot_t w;
    weather_client_get(&w);
    int64_t wk = weather_key(&w, radio_service_wifi_connected(), fx.fix_valid);
    if (wk != s_last_wx_key) {
        s_last_wx_key = wk;
        gfx_rect_t r = app_right_panel_layer_rect(PANEL_LAYER_WEATHER);
        if (r.w > 0 && n < max) {
            out[n++] = r;
        }
    }

    /* ---- 第 2 层：时钟（跨秒） ---- */
    int64_t sec;
    int64_t sk = time_service_now(&sec, NULL) ? sec : -1;
    if (sk != s_last_sec) {
        s_last_sec = sk;
        gfx_rect_t r = app_right_panel_layer_rect(PANEL_LAYER_CLOCK);
        if (r.w > 0 && n < max) {
            out[n++] = r;
        }
    }

    /* ---- 第 3 层：卫星 ---- */
    int64_t gk = gnss_key(&fx);
    if (gk != s_last_gnss_key) {
        s_last_gnss_key = gk;
        gfx_rect_t r = app_right_panel_layer_rect(PANEL_LAYER_SATS);
        if (r.w > 0 && n < max) {
            out[n++] = r;
        }
    }

    return n;
}
