/**
 * @file    framebuffer.c
 * @brief   PSRAM 帧缓冲 + 脏矩形局部刷新实现（见 framebuffer.h）
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "board_pins.h"
#include "lcd_st6201.h"
#include "framebuffer.h"

static const char *TAG = "FB";

static uint16_t *s_fb;                 /* PSRAM，H_RES*V_RES 像素 */

/* 脏矩形（闭区间）。merge 策略：多次小改动累积成一个外包矩形，
 * 避免碎片区域多次 set_window 开销；全屏覆盖类操作直接标记全屏。 */
static bool     s_dirty;
static uint16_t s_dx1, s_dy1, s_dx2, s_dy2;

esp_err_t fb_init(void)
{
    if (s_fb != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t bytes = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES * sizeof(uint16_t);
    s_fb = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_fb == NULL) {
        ESP_LOGE(TAG, "PSRAM 帧缓冲分配失败（需 %u 字节）", (unsigned)bytes);
        return ESP_ERR_NO_MEM;
    }
    memset(s_fb, 0, bytes);
    s_dirty = false;
    ESP_LOGI(TAG, "framebuffer %ux%u RGB565 in PSRAM (%u KB)",
             BOARD_LCD_H_RES, BOARD_LCD_V_RES, (unsigned)(bytes / 1024));
    return ESP_OK;
}

uint16_t *fb_get(void)
{
    return s_fb;
}

void fb_clear(uint16_t color)
{
    if (s_fb == NULL) {
        return;
    }
    const size_t n = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES;
    for (size_t i = 0; i < n; i++) {
        s_fb[i] = color;
    }
    /* 不标记脏区：调用方通常在屏幕可见前准备画面 */
}

void fb_draw_pixel(uint16_t x, uint16_t y, uint16_t color)
{
    if (s_fb == NULL || x >= BOARD_LCD_H_RES || y >= BOARD_LCD_V_RES) {
        return;
    }
    s_fb[(size_t)y * BOARD_LCD_H_RES + x] = color;
    fb_mark(x, y, 1, 1);
}

void fb_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    if (s_fb == NULL || w == 0 || h == 0) {
        return;
    }
    if (x >= BOARD_LCD_H_RES || y >= BOARD_LCD_V_RES) {
        return;
    }
    if (x + w > BOARD_LCD_H_RES) { w = BOARD_LCD_H_RES - x; }
    if (y + h > BOARD_LCD_V_RES) { h = BOARD_LCD_V_RES - y; }

    for (uint16_t row = y; row < y + h; row++) {
        uint16_t *line = s_fb + (size_t)row * BOARD_LCD_H_RES + x;
        for (uint16_t i = 0; i < w; i++) {
            line[i] = color;
        }
    }
    fb_mark(x, y, w, h);
}

void fb_blit_image(const uint16_t *img, size_t npix)
{
    if (s_fb == NULL || img == NULL) {
        return;
    }
    const size_t n = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES;
    if (npix < n) {
        return;
    }
    memcpy(s_fb, img, n * sizeof(uint16_t));
    fb_mark(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
}

void fb_draw_sprite(const uint16_t *spr, int w, int h,
                    int x0, int y0, uint16_t transparent)
{
    if (s_fb == NULL || spr == NULL) {
        return;
    }
    /* 计算实际写入范围（裁剪 + 跳过透明像素的行列范围），精确标记脏区 */
    int min_x = -1, min_y = -1, max_x = -1, max_y = -1;

    for (int row = 0; row < h; row++) {
        int sy = y0 + row;
        if (sy < 0 || sy >= BOARD_LCD_V_RES) {
            continue;
        }
        uint16_t *dst = s_fb + (size_t)sy * BOARD_LCD_H_RES;
        for (int col = 0; col < w; col++) {
            int sx = x0 + col;
            if (sx < 0 || sx >= BOARD_LCD_H_RES) {
                continue;
            }
            uint16_t c = spr[row * w + col];
            if (c == transparent) {
                continue;
            }
            dst[sx] = c;
            if (min_x < 0 || sx < min_x) { min_x = sx; }
            if (sx > max_x)              { max_x = sx; }
            if (min_y < 0)               { min_y = sy; }
            max_y = sy;
        }
    }
    if (min_x >= 0) {
        fb_mark((uint16_t)min_x, (uint16_t)min_y,
                (uint16_t)(max_x - min_x + 1), (uint16_t)(max_y - min_y + 1));
    }
}

void fb_mark(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (w == 0 || h == 0) {
        return;
    }
    if (x >= BOARD_LCD_H_RES || y >= BOARD_LCD_V_RES) {
        return;
    }
    if (x + w > BOARD_LCD_H_RES) { w = BOARD_LCD_H_RES - x; }
    if (y + h > BOARD_LCD_V_RES) { h = BOARD_LCD_V_RES - y; }

    uint16_t nx2 = (uint16_t)(x + w - 1);
    uint16_t ny2 = (uint16_t)(y + h - 1);
    if (!s_dirty) {
        s_dx1 = x;  s_dy1 = y;  s_dx2 = nx2;  s_dy2 = ny2;
        s_dirty = true;
    } else {
        if (x   < s_dx1) { s_dx1 = x; }
        if (y   < s_dy1) { s_dy1 = y; }
        if (nx2 > s_dx2) { s_dx2 = nx2; }
        if (ny2 > s_dy2) { s_dy2 = ny2; }
    }
}

esp_err_t fb_flush(uint32_t stream_hz)
{
    if (s_fb == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_dirty) {
        return ESP_OK;                        /* 无变化，不发 */
    }
    /* write_region 契约（2026-11-19 起）：fb 传「区域数据」指针，
     * 即整帧缓冲中脏区首像素的地址 */
    esp_err_t err = lcd_write_region(s_dx1, s_dy1,
                                     (uint16_t)(s_dx2 - s_dx1 + 1),
                                     (uint16_t)(s_dy2 - s_dy1 + 1),
                                     s_fb + (size_t)s_dy1 * BOARD_LCD_H_RES + s_dx1,
                                     BOARD_LCD_H_RES, stream_hz);
    if (err == ESP_OK) {
        s_dirty = false;
    }
    return err;
}

esp_err_t fb_flush_full(uint32_t stream_hz)
{
    if (s_fb == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = lcd_write_frame_stream(s_fb,
                                           (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES,
                                           stream_hz);
    if (err == ESP_OK) {
        s_dirty = false;
    }
    return err;
}

esp_err_t fb_flush_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                        uint32_t stream_hz)
{
    if (s_fb == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (w == 0 || h == 0 || x >= BOARD_LCD_H_RES || y >= BOARD_LCD_V_RES) {
        return ESP_ERR_INVALID_ARG;
    }
    if (x + w > BOARD_LCD_H_RES) { w = BOARD_LCD_H_RES - x; }
    if (y + h > BOARD_LCD_V_RES) { h = BOARD_LCD_V_RES - y; }

    return lcd_write_region(x, y, w, h,
                            s_fb + (size_t)y * BOARD_LCD_H_RES + x,
                            BOARD_LCD_H_RES, stream_hz);
}

void fb_dirty_discard(void)
{
    s_dirty = false;
}

void fb_get_dirty(uint16_t *x1, uint16_t *y1, uint16_t *x2, uint16_t *y2,
                  bool *has_dirty)
{
    if (x1) { *x1 = s_dx1; }
    if (y1) { *y1 = s_dy1; }
    if (x2) { *x2 = s_dx2; }
    if (y2) { *y2 = s_dy2; }
    if (has_dirty) { *has_dirty = s_dirty; }
}
