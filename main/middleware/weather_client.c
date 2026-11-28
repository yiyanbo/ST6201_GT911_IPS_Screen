/**
 * @file    weather_client.c
 * @brief   L2 中间层：定位天气拉取（Open-Meteo + Nominatim 反向地理编码）
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"

#include "radio_service.h"
#include "gnss_atgm336h.h"
#include "time_service.h"
#include "weather_client.h"

/* ---------------- 策略参数 ---------------- */
#define WX_REFRESH_US     (30LL * 60 * 1000000)  /* 天气刷新周期 30 分钟 */
#define WX_RETRY_US       (60LL * 1000000)       /* 失败后 60 秒再试，避免打爆服务器 */
#define WX_MOVE_WX_DEG    0.05                   /* 移动超过 0.05°(≈5.5km) 立即重拉天气 */
#define WX_MOVE_CITY_DEG  0.20                   /* 移动超过 0.20°(≈22km) 才重查城市名 */

#define WX_BUF_SIZE       1536                   /* Nominatim 的 display_name 可能较长 */
#define WX_TIMEOUT_PRIMARY  15000                /* 主源：境外主机建连慢，给足 15s */
#define WX_TIMEOUT_FALLBACK 10000                /* 备源 */
#define WX_TASK_STACK     10240                  /* TLS 握手与 HTTP 客户端都在本任务栈上跑 */
#define WX_TASK_PRIO      1                      /* 低于 GNSS(2)，避免抢走 NMEA 接收 */

#define WX_USER_AGENT     "ESP32S3-WeatherPanel/1.0"

static portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;
static weather_snapshot_t s_snap;
static bool               s_started;

/* ---- 任务私有状态：只有 weather_task 访问 ---- */
static bool    s_have_weather;
static int64_t s_last_ok_us;
static int64_t s_last_try_us;
static double  s_wx_lat, s_wx_lon;      /* 上次成功拉天气时的坐标 */
static bool    s_have_city;
static double  s_city_lat, s_city_lon;  /* 上次成功查城市名时的坐标 */
static char    s_city[20];

/* ---------------- 快照读写 ---------------- */

static void snap_set_loading(bool on, int status)
{
    portENTER_CRITICAL(&s_mux);
    s_snap.loading     = on;
    s_snap.http_status = status;
    portEXIT_CRITICAL(&s_mux);
}

void weather_client_get(weather_snapshot_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    *out = s_snap;
    portEXIT_CRITICAL(&s_mux);
}

/* ---------------- HTTP ---------------- */

/**
 * @brief 发一次 GET 并把响应体读进 buf
 * @param timeout_ms 建连+读取的总超时
 * @return 读到的字节数；<0 表示失败
 */
static int http_get(const char *url, const char *ua,
                    char *buf, size_t cap, int timeout_ms, int *status_out)
{
    *status_out = 0;

    esp_http_client_config_t cfg = {
        .url               = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = timeout_ms,
        .buffer_size       = 512,
        .buffer_size_tx    = 256,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        return -1;
    }
    if (ua) {
        esp_http_client_set_header(cli, "User-Agent", ua);
    }

    if (esp_http_client_open(cli, 0) != ESP_OK) {
        esp_http_client_cleanup(cli);
        return -1;
    }

    esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    *status_out = status;

    int total = 0;
    while (total < (int)cap - 1) {
        int n = esp_http_client_read(cli, buf + total, (int)cap - 1 - total);
        if (n <= 0) {
            break;
        }
        total += n;
    }
    buf[total] = '\0';

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    if (status != 200) {
        return -1;
    }
    return total;
}

/* ---------------- 极简 JSON 取值 ----------------
 * 响应格式固定，只需 3 个数字 + 1 个字符串。用 anchor 缩小搜索区间，
 * 避免命中 current_units 里的同名键（那里的值是 "°C" 这种字符串）。
 */

static const char *seek_value(const char *js, const char *anchor, const char *key)
{
    const char *p = anchor ? strstr(js, anchor) : js;
    if (!p) {
        return NULL;
    }
    p = strstr(p, key);
    if (!p) {
        return NULL;
    }
    p += strlen(key);
    while (*p == ' ' || *p == '\t' || *p == ':') {
        p++;
    }
    return p;
}

static bool json_num(const char *js, const char *anchor, const char *key, double *out)
{
    const char *p = seek_value(js, anchor, key);
    if (!p) {
        return false;
    }
    if (*p == '"') {
        p++;                        /* wttr.in 把数值也写成字符串："22" */
    }
    char  *end = NULL;
    double v   = strtod(p, &end);
    if (!end || end == p) {
        return false;
    }
    *out = v;
    return true;
}

static bool json_str(const char *js, const char *anchor, const char *key,
                     char *out, size_t cap)
{
    const char *p = seek_value(js, anchor, key);
    if (!p || *p != '"') {
        return false;
    }
    p++;
    size_t n = 0;
    while (*p && *p != '"' && n < cap - 1) {
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n > 0;
}

/**
 * @brief 只保留可打印 ASCII
 *
 * 点阵字库只有 0x20~0x7E，中文城市名（UTF-8 多字节）过滤后会变空，
 * 此时上层用 has_city=false 决定不显示城市行。
 */
static void ascii_only(char *s)
{
    char *w = s;
    for (const char *r = s; *r; r++) {
        unsigned char c = (unsigned char)*r;
        if (c >= 0x20 && c <= 0x7E) {
            *w++ = (char)c;
        }
    }
    *w = '\0';

    /* 去首尾空白 */
    char *b = s;
    while (*b == ' ') {
        b++;
    }
    if (b != s) {
        memmove(s, b, strlen(b) + 1);
    }
    size_t n = strlen(s);
    while (n > 0 && s[n - 1] == ' ') {
        s[--n] = '\0';
    }
}

/* ---------------- 城市名 ----------------
 * 两路独立源，任一成功即可：
 *   1) BigDataCloud —— 响应小(~600B)、顶层就是 "city"，无嵌套
 *   2) Nominatim   —— 覆盖更全，但响应大(~1.5KB)且地址嵌在 address 对象里
 * 单一源一旦被墙或限流，整行城市名就永远显示 "----"，所以留了备胎。
 */

/** 源 1：BigDataCloud 反向地理编码 */
static bool city_bdc(double lat, double lon, char *buf, size_t cap,
                     char *out, size_t outcap)
{
    char url[192];
    snprintf(url, sizeof(url),
             "https://api.bigdatacloud.net/data/reverse-geocode-client"
             "?latitude=%.4f&longitude=%.4f&localityLanguage=en",
             lat, lon);

    int st = 0;
    int n  = http_get(url, WX_USER_AGENT, buf, cap, WX_TIMEOUT_FALLBACK, &st);
    if (n <= 0) {
        printf("[WX] 城市源1(BigDataCloud) 失败 HTTP %d\n", st);
        return false;
    }
    return json_str(buf, NULL, "\"city\"", out, outcap)
        || json_str(buf, NULL, "\"locality\"", out, outcap);
}

/** 源 2：Nominatim 反向地理编码 */
static bool city_nominatim(double lat, double lon, char *buf, size_t cap,
                           char *out, size_t outcap)
{
    char url[224];
    snprintf(url, sizeof(url),
             "https://nominatim.openstreetmap.org/reverse?format=jsonv2"
             "&lat=%.4f&lon=%.4f&zoom=10&accept-language=en",
             lat, lon);

    int st = 0;
    int n  = http_get(url, WX_USER_AGENT, buf, cap, WX_TIMEOUT_FALLBACK, &st);
    if (n <= 0) {
        printf("[WX] 城市源2(Nominatim) 失败 HTTP %d\n", st);
        return false;
    }

    /* Nominatim 的行政区字段因地区而异，按常见程度依次尝试 */
    static const char *keys[] = {
        "\"city\"", "\"town\"", "\"village\"", "\"county\"", "\"state\""
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (json_str(buf, "\"address\"", keys[i], out, outcap)) {
            return true;
        }
    }
    return false;
}

static bool fetch_city(double lat, double lon, char *buf, size_t cap)
{
    char name[24] = {0};

    if (!city_bdc(lat, lon, buf, cap, name, sizeof(name))
        && !city_nominatim(lat, lon, buf, cap, name, sizeof(name))) {
        return false;
    }

    ascii_only(name);
    if (name[0] == '\0') {
        return false;               /* 中文名被过滤光了，保持"无城市"状态 */
    }
    strncpy(s_city, name, sizeof(s_city) - 1);
    s_city[sizeof(s_city) - 1] = '\0';
    return true;
}

/* ---------------- 天气源 ----------------
 * 两个源按顺序尝试，任一成功即用。为什么要两个：
 * 实测在移动网络下 api.open-meteo.com 的 TCP 建连会直接超时
 * （esp-tls: select() timeout），而同一时刻 api.bigdatacloud.net 正常，
 * 说明不是 TLS/证书问题，而是链路到特定境外主机的可达性问题。
 * 只做一个源，第一格会永远停在 LOADING / WAIT DATA。
 */

/** 主源：Open-Meteo，返回 WMO 天气码 */
static bool fetch_openmeteo(double lat, double lon, char *buf, size_t cap,
                            double *temp, double *hum, double *wmo)
{
    char url[256];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,weather_code&timezone=auto",
             lat, lon);

    int st = 0;
    int n  = http_get(url, NULL, buf, cap, WX_TIMEOUT_PRIMARY, &st);
    if (n <= 0) {
        printf("[WX] open-meteo 失败 HTTP %d\n", st);
        return false;
    }

    /* anchor 用 "current"（带引号）：响应里还有 "current_units"，但它后面跟的是
     * 下划线而不是引号，所以不会误命中；同时不假设冒号后没有空格。 */
    if (!json_num(buf, "\"current\"", "\"temperature_2m\"", temp) ||
        !json_num(buf, "\"current\"", "\"weather_code\"", wmo)) {
        printf("[WX] open-meteo 解析失败\n");
        return false;
    }
    if (!json_num(buf, "\"current\"", "\"relative_humidity_2m\"", hum)) {
        *hum = -1;                  /* 湿度可选，缺了不致命 */
    }
    return true;
}

/** WorldWeatherOnline 天气码 → WMO 天气码（wttr.in 用的就是 WWO 体系） */
static int wwo_to_wmo(int wwo)
{
    switch (wwo) {
    case 113:                       /* Sunny / Clear */
        return 0;
    case 116:                       /* Partly cloudy */
        return 2;
    case 119: case 122:             /* Cloudy / Overcast */
        return 3;
    case 143: case 248: case 260:   /* Mist / Fog */
        return 45;
    case 200: case 386: case 389:
    case 392: case 395:             /* Thundery */
        return 95;
    case 179: case 182: case 185:
    case 227: case 230: case 320:
    case 323: case 326: case 329:
    case 332: case 335: case 338:
    case 350: case 368: case 371:
    case 374: case 377:             /* 各类雪/雨夹雪 */
        return 73;
    case 176: case 263: case 266:
    case 281: case 284: case 293:
    case 296: case 299: case 302:
    case 305: case 308: case 311:
    case 314: case 353: case 356:
    case 359:                       /* 各类雨/毛毛雨 */
        return 61;
    default:
        return 3;                   /* 未知按阴处理，至少不误导成"晴" */
    }
}

/** 备源：wttr.in。响应较大（含 3 天预报），但 current_condition 在最前面，
 *  只读前 1.5KB 就够取到温度/湿度/天气码。 */
static bool fetch_wttr(double lat, double lon, char *buf, size_t cap,
                       double *temp, double *hum, double *wmo)
{
    char url[192];
    snprintf(url, sizeof(url), "https://wttr.in/%.4f,%.4f?format=j1", lat, lon);

    int st = 0;
    int n  = http_get(url, WX_USER_AGENT, buf, cap, WX_TIMEOUT_FALLBACK, &st);
    if (n <= 0) {
        printf("[WX] wttr.in 失败 HTTP %d\n", st);
        return false;
    }

    double t = 0, h = -1, c = 0;
    if (!json_num(buf, "\"current_condition\"", "\"temp_C\"", &t) ||
        !json_num(buf, "\"current_condition\"", "\"weatherCode\"", &c)) {
        printf("[WX] wttr.in 解析失败\n");
        return false;
    }
    if (!json_num(buf, "\"current_condition\"", "\"humidity\"", &h)) {
        h = -1;
    }
    *temp = t;
    *hum  = h;
    *wmo  = (double)wwo_to_wmo((int)c);
    printf("[WX] 备源 wttr.in code=%d→wmo=%d\n", (int)c, (int)*wmo);
    return true;
}

/* 主源连续失败后先跳过一段时间，避免每轮都白等 15 秒建连超时 */
static int     s_om_fail;
static int64_t s_om_skip_until;

static bool fetch_weather(double lat, double lon, char *buf, size_t cap,
                          double *temp, double *hum, double *code)
{
    int64_t now = esp_timer_get_time();

    if (now >= s_om_skip_until) {
        if (fetch_openmeteo(lat, lon, buf, cap, temp, hum, code)) {
            s_om_fail = 0;
            return true;
        }
        if (++s_om_fail >= 2) {
            s_om_skip_until = now + 30LL * 60 * 1000000;
            printf("[WX] open-meteo 连续失败，30 分钟内只走备用源\n");
        }
    }
    return fetch_wttr(lat, lon, buf, cap, temp, hum, code);
}

/* ---------------- WMO 天气代码 → 英文短描述 ---------------- */

const char *weather_client_desc(int code)
{
    if (code == 0) {
        return "CLEAR";
    }
    if (code == 1) {
        return "MOSTLY CLR";        /* 10 字符 = 80px @scale=1 */
    }
    if (code == 2) {
        return "PARTLY CLD";
    }
    if (code == 3) {
        return "OVERCAST";
    }
    if (code == 45 || code == 48) {
        return "FOG";
    }
    if (code >= 51 && code <= 57) {
        return "DRIZZLE";
    }
    if (code >= 61 && code <= 67) {
        return "RAIN";
    }
    if (code >= 71 && code <= 77) {
        return "SNOW";
    }
    if (code >= 80 && code <= 82) {
        return "SHOWERS";
    }
    if (code == 85 || code == 86) {
        return "SNOW SHWR";
    }
    if (code >= 95) {
        return "THUNDER";
    }
    return "?";
}

/* ---------------- 任务 ---------------- */

static void weather_task(void *arg)
{
    (void)arg;

    char *buf = malloc(WX_BUF_SIZE);
    if (!buf) {
        printf("[WX] 缓冲区分配失败，任务退出\n");
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));

        /* 前提一：WiFi 真的拿到了 IP（不是"射频已开"） */
        if (!radio_service_wifi_connected()) {
            continue;
        }

        /* 前提二：有 3D 定位，否则不知道查哪里 */
        gnss_fix_t fix;
        gnss_get_fix(&fix);
        if (!fix.fix_valid) {
            continue;
        }

        int64_t now = esp_timer_get_time();

        bool need = !s_have_weather
                 || (now - s_last_ok_us) > WX_REFRESH_US
                 || fabs(fix.lat - s_wx_lat) > WX_MOVE_WX_DEG
                 || fabs(fix.lon - s_wx_lon) > WX_MOVE_WX_DEG;
        if (!need) {
            continue;
        }
        if (s_last_try_us != 0 && (now - s_last_try_us) < WX_RETRY_US) {
            continue;
        }
        s_last_try_us = now;

        snap_set_loading(true, s_snap.http_status);

        int64_t t0 = esp_timer_get_time();

        /* ---- 城市名：按更宽的坐标阈值缓存，省掉大部分请求 ---- */
        if (!s_have_city
            || fabs(fix.lat - s_city_lat) > WX_MOVE_CITY_DEG
            || fabs(fix.lon - s_city_lon) > WX_MOVE_CITY_DEG) {
            if (fetch_city(fix.lat, fix.lon, buf, WX_BUF_SIZE)) {
                s_have_city = true;
                s_city_lat  = fix.lat;
                s_city_lon  = fix.lon;
                printf("[WX] 城市 = \"%s\"\n", s_city);
            }
        }

        /* ---- 天气 ---- */
        double temp = 0, hum = -1, code = 0;
        bool   ok   = fetch_weather(fix.lat, fix.lon, buf, WX_BUF_SIZE,
                                    &temp, &hum, &code);

        int64_t ms = (esp_timer_get_time() - t0) / 1000;

        if (ok) {
            s_have_weather = true;
            s_last_ok_us   = now;
            s_wx_lat       = fix.lat;
            s_wx_lon       = fix.lon;

            int64_t wsec = 0;
            time_service_now(&wsec, NULL);

            portENTER_CRITICAL(&s_mux);
            s_snap.valid       = true;
            s_snap.loading     = false;
            s_snap.has_city    = s_have_city;
            memcpy(s_snap.city, s_city, sizeof(s_city));
            s_snap.temp_c      = (float)temp;
            s_snap.humidity    = (hum >= 0) ? (int)(hum + 0.5) : -1;
            s_snap.code        = (int)code;
            s_snap.update_unix = wsec;
            portEXIT_CRITICAL(&s_mux);

            printf("[WX] %.1fC H%d%% %s (code=%d) %lldms\n",
                   temp, (hum >= 0) ? (int)(hum + 0.5) : -1,
                   weather_client_desc((int)code), (int)code, (long long)ms);
        } else {
            /* 保留上一次成功的数据，只把 loading 关掉，避免界面闪成空白 */
            portENTER_CRITICAL(&s_mux);
            s_snap.loading = false;
            portEXIT_CRITICAL(&s_mux);
        }
    }
}

esp_err_t weather_client_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_started = true;

    /* 初始状态：无数据、无城市 */
    portENTER_CRITICAL(&s_mux);
    memset(&s_snap, 0, sizeof(s_snap));
    s_snap.humidity = -1;
    portEXIT_CRITICAL(&s_mux);

    BaseType_t r = xTaskCreatePinnedToCore(weather_task, "weather",
                                           WX_TASK_STACK, NULL,
                                           WX_TASK_PRIO, NULL, 0);
    if (r != pdPASS) {
        s_started = false;
        return ESP_FAIL;
    }
    printf("[WX] 天气任务已启动（Open-Meteo + Nominatim，30 分钟刷新）\n");
    return ESP_OK;
}
