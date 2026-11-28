/**
 * @file    gnss_clock.c
 * @brief   L3 抽象层组件：GNSS 授时显示实现
 *
 * 绘制流程（每秒一次）：
 *   1. ui_layer_begin：从底图恢复该矩形，擦掉上一帧的字
 *   2. 画时间（2 倍放大）与日期（原尺寸）
 *   3. ui_layer_end：标记并只推送这一块
 *
 * 成本：底图恢复约 0.13ms + 描边绘制约 1.2ms + 推送 1.6ms，合计约 3ms。
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <sys/time.h>
#include "board_pins.h"
#include "framebuffer.h"
#include "lcd_text.h"
#include "ui_layer.h"
#include "assets.h"
#include "gnss_atgm336h.h"
#include "gnss_clock.h"

/* ---- 版面 ---- */
#define CLK_TIME_SCALE 2
#define CLK_TIME_X     ((BOARD_LCD_H_RES - 8 * 8 * CLK_TIME_SCALE) / 2)   /* 176 */
#define CLK_TIME_Y     2

#define CLK_DATE_SCALE 1
#define CLK_DATE_X     ((BOARD_LCD_H_RES - 14 * 8 * CLK_DATE_SCALE) / 2)  /* 184 */
#define CLK_DATE_Y     38

/* 矩形：包住两个描边（2 倍放大时描边也是 2px） */
#define CLK_RECT_X     170
#define CLK_RECT_Y     0
#define CLK_RECT_W     140
#define CLK_RECT_H     58

/* ---- 配色 ---- */
#define COL_OK   0xFFFF             /* 已授时：白 */
#define COL_BAD  0xF800             /* 无时间：红 */

static ui_layer_t s_layer;
static bool       s_first = true;
static bool       s_have_time = false;     /* 一旦拿到过就保持，断信号继续走时 */
static char       s_prev_t[24];
static char       s_prev_d[48];

static void layer_init_once(void)
{
    if (s_layer.base) {
        return;
    }
    const uint16_t *base = assets_base_image(NULL, NULL, NULL);
    ui_layer_setup(&s_layer, CLK_RECT_X, CLK_RECT_Y, CLK_RECT_W, CLK_RECT_H, base);
    s_layer.fill_alpha = 0;                 /* 无底色 */
}

void gnss_clock_tick(void)
{
    gnss_fix_t f;
    gnss_get_fix(&f);

    /* 只要模块报出过有效时间就认为已授时；此后由系统时钟自行走时 */
    if (f.time_valid) {
        s_have_time = true;
    }

    /* 缓冲区留足余量：编译器按 int 极值估算 %04d 最多 11 个字符，否则报格式截断 */
    char t[24], d[48];
    if (s_have_time) {
        struct timeval tv;
        if (gettimeofday(&tv, NULL) == 0 && tv.tv_sec > 1600000000L) {
            time_t    sec = tv.tv_sec;
            struct tm tmv;
            gmtime_r(&sec, &tmv);          /* GNSS 给的是 UTC，直接用 gmtime */
            snprintf(t, sizeof(t), "%02d:%02d:%02d",
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
            snprintf(d, sizeof(d), "%04d-%02d-%02d UTC",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
        } else {
            s_have_time = false;           /* gettimeofday 异常，退回占位符 */
        }
    }
    if (!s_have_time) {
        snprintf(t, sizeof(t), "--:--:--");
        snprintf(d, sizeof(d), "----.--.-- UTC");
    }

    /* 秒数没跳就不重绘，避免每 250ms 白刷一次 */
    if (!s_first && strcmp(t, s_prev_t) == 0 && strcmp(d, s_prev_d) == 0) {
        return;
    }

    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    layer_init_once();
    s_first = false;
    memcpy(s_prev_t, t, sizeof(s_prev_t));
    memcpy(s_prev_d, d, sizeof(s_prev_d));

    ui_layer_begin(&s_layer);

    uint16_t color = s_have_time ? COL_OK : COL_BAD;
    lcd_text_draw(fb, CLK_TIME_X, CLK_TIME_Y, t, color, CLK_TIME_SCALE);
    lcd_text_draw(fb, CLK_DATE_X, CLK_DATE_Y, d, color, CLK_DATE_SCALE);

    ui_layer_end(&s_layer, BOARD_LCD_SPI_FREQ_HZ);
}

bool gnss_clock_hit(int x, int y)
{
    return ui_layer_hit(&s_layer, x, y);
}

void gnss_clock_invalidate(void)
{
    s_first = true;
}
