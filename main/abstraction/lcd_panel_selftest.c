/**
 * @file    lcd_panel_selftest.c
 * @brief   L3 抽象层：面板硬件自检实现
 *
 * 全部图案在 PSRAM 里合成整帧后一次 write_frame 送出——这样自检本身
 * 也顺带验证了「整帧 DMA 通路」，而不是只验 fill_stream 单色路径。
 *
 * 注意：本模块必须在 LVGL 未启动时调用。LVGL 一旦开始 flush，两边
 * 会同时写 SPI，输出会互相截断。
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_err.h"

#include "app_config.h"
#include "board_pins.h"
#include "lcd_panel.h"
#include "lcd_panel_selftest.h"

#define STREAM_HZ   (40u * 1000u * 1000u)   /* 与 lvgl_port 产品路径一致 */
#define HOLD_MS     650

static uint16_t *s_fb;
static int       s_w;
static int       s_h;

/* ---------------- 工具 ---------------- */

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static void fill_all(uint16_t c)
{
    const size_t n = (size_t)s_w * (size_t)s_h;
    for (size_t i = 0; i < n; i++) {
        s_fb[i] = c;
    }
}

static void hold(void)
{
    vTaskDelay(pdMS_TO_TICKS(HOLD_MS));
}

/** 整帧推屏 + 打印耗时，返回是否成功 */
static void push(const char *name)
{
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = lcd_panel_write_frame(s_fb, (size_t)s_w * (size_t)s_h, STREAM_HZ);
    int64_t t1 = esp_timer_get_time();
    printf("[LCDT]   %-18s %-18s %6lld us\n", name, esp_err_to_name(e),
           (long long)(t1 - t0));
    hold();
}

/** 单色走 fill_stream 快速路径（另一条代码分支，单独验一次） */
static void solid_fast(const char *name, uint16_t c)
{
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = lcd_panel_fill_stream(c, STREAM_HZ);
    int64_t t1 = esp_timer_get_time();
    printf("[LCDT]   %-18s %-18s %6lld us\n", name, esp_err_to_name(e),
           (long long)(t1 - t0));
    hold();
}

/* ---------------- 图案 ---------------- */

static void pat_quadrant(void)
{
    const uint16_t cols[4] = {
        rgb565(255, 0, 0),      /* 左上 红 */
        rgb565(0, 255, 0),      /* 右上 绿 */
        rgb565(0, 0, 255),      /* 左下 蓝 */
        rgb565(255, 255, 255),  /* 右下 白 */
    };
    for (int y = 0; y < s_h; y++) {
        for (int x = 0; x < s_w; x++) {
            int q = ((y >= s_h / 2) ? 2 : 0) + ((x >= s_w / 2) ? 1 : 0);
            s_fb[y * s_w + x] = cols[q];
        }
    }
}

static void pat_vbars(int n)
{
    static const uint16_t pal[8] = {
        0xF800, 0x07E0, 0x001F, 0xFFE0, 0x07FF, 0xF81F, 0xFFFF, 0x0000,
    };
    for (int y = 0; y < s_h; y++) {
        for (int x = 0; x < s_w; x++) {
            s_fb[y * s_w + x] = pal[(x * n / s_w) % 8];
        }
    }
}

static void pat_hbars(int n)
{
    static const uint16_t pal[8] = {
        0xF800, 0x07E0, 0x001F, 0xFFE0, 0x07FF, 0xF81F, 0xFFFF, 0x0000,
    };
    for (int y = 0; y < s_h; y++) {
        for (int x = 0; x < s_w; x++) {
            s_fb[y * s_w + x] = pal[(y * n / s_h) % 8];
        }
    }
}

static void pat_frame_cross(void)
{
    const uint16_t bg = rgb565(0, 0, 64);
    const uint16_t fg = rgb565(255, 255, 255);
    fill_all(bg);
    for (int x = 0; x < s_w; x++) {
        s_fb[x] = fg;                                 /* 上边框 */
        s_fb[(s_h - 1) * s_w + x] = fg;                /* 下边框 */
    }
    for (int y = 0; y < s_h; y++) {
        s_fb[y * s_w] = fg;                            /* 左边框 */
        s_fb[y * s_w + (s_w - 1)] = fg;                /* 右边框 */
    }
    for (int x = 0; x < s_w; x++) {
        s_fb[(s_h / 2) * s_w + x] = fg;                /* 水平中线 */
    }
    for (int y = 0; y < s_h; y++) {
        s_fb[y * s_w + s_w / 2] = fg;                  /* 垂直中线 */
    }
}

static void pat_gray(void)
{
    for (int y = 0; y < s_h; y++) {
        for (int x = 0; x < s_w; x++) {
            uint8_t v = (uint8_t)((x * 16 / s_w) * 17);   /* 16 级，0..255 */
            s_fb[y * s_w + x] = rgb565(v, v, v);
        }
    }
}

/* ---------------- 主流程 ---------------- */

void lcd_panel_selftest(void)
{
    printf("\n[LCDT] ===== 面板硬件自检开始（LVGL 未启动）=====\n");
    printf("[LCDT] 面板 %dx%d，帧缓冲走 PSRAM，像素流 %u Hz\n",
           BOARD_LCD_H_RES, BOARD_LCD_V_RES, (unsigned)STREAM_HZ);

    s_w = BOARD_LCD_H_RES;
    s_h = BOARD_LCD_V_RES;

    /* ---- 步骤 0：背光 ---- */
    printf("[LCDT] step0 背光 3 次明暗 —— 观察屏是否跟着打印亮/灭\n");
    for (int i = 0; i < 3; i++) {
        lcd_panel_backlight_set(0);
        printf("[LCDT]   背光 OFF\n");
        vTaskDelay(pdMS_TO_TICKS(420));
        lcd_panel_backlight_set(100);
        printf("[LCDT]   背光 ON 100%%\n");
        vTaskDelay(pdMS_TO_TICKS(420));
    }

    /* ---- 分配整帧缓冲 ---- */
    s_fb = (uint16_t *)heap_caps_malloc((size_t)s_w * s_h * 2,
                                        MALLOC_CAP_SPIRAM);
    if (s_fb == NULL) {
        printf("[LCDT] !! 帧缓冲分配失败（PSRAM %u B），跳过图案步骤\n",
               (unsigned)(s_w * s_h * 2));
        return;
    }
    printf("[LCDT] 帧缓冲 %u B @ %p\n", (unsigned)(s_w * s_h * 2), (void *)s_fb);

    /* ---- 步骤 1：纯色（走 fill_stream 快速路径）---- */
    printf("[LCDT] step1 纯色满屏（期望：整屏均匀，无色块/无水纹）\n");
    solid_fast("白 WHITE",   rgb565(255, 255, 255));
    solid_fast("红 RED",     rgb565(255, 0, 0));
    solid_fast("绿 GREEN",   rgb565(0, 255, 0));
    solid_fast("蓝 BLUE",    rgb565(0, 0, 255));
    solid_fast("黑 BLACK",   rgb565(0, 0, 0));

    /* ---- 步骤 2：四象限（走 write_frame 整帧路径）---- */
    printf("[LCDT] step2 四象限（左上红 右上绿 左下蓝 右下白）\n");
    pat_quadrant();
    push("quadrant");

    /* ---- 步骤 3：彩带 ---- */
    printf("[LCDT] step3 彩带（查逐行寻址有无回绕）\n");
    pat_vbars(8);
    push("8 vertical bars");
    pat_hbars(8);
    push("8 horizontal bars");

    /* ---- 步骤 4：边框 + 十字 ---- */
    printf("[LCDT] step4 1px 白框 + 中心十字（查首末行列与单像素）\n");
    pat_frame_cross();
    push("frame + cross");

    /* ---- 步骤 5：灰阶 ---- */
    printf("[LCDT] step5 16 级灰阶（查灰度线性与色序）\n");
    pat_gray();
    push("16-step gray");

    /* ---- 收尾：黑屏 + 背光交给上层 ---- */
    fill_all(0x0000);
    (void)lcd_panel_write_frame(s_fb, (size_t)s_w * s_h, STREAM_HZ);
    heap_caps_free(s_fb);
    s_fb = NULL;
    lcd_panel_backlight_set(70);

    printf("[LCDT] ===== 面板自检结束，已置黑屏并恢复背光 70%% =====\n\n");
}
