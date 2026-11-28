/**
 * @file    lcd_panel.c
 * @brief   L3 抽象层：面板接口的编译期实现选择
 *
 * 本文件是全工程唯一允许出现 `#if LCD_USE_SWSPI` 的地方。
 * 其他地方（启动流程、自检、应用）只调 lcd_panel_*。
 */
#include "app_config.h"
#include "lcd_panel.h"

/* 背光由 LEDC 实现，与 SPI 通路无关，两种模式下都走 lcd_st6201 */
#include "lcd_st6201.h"

#if LCD_USE_SWSPI
#include "lcd_swspi.h"
#endif

const char *lcd_panel_impl_name(void)
{
#if LCD_USE_SWSPI
    return "SOFTWARE SPI (bit-banged, ~500kHz, diagnostic only)";
#else
    return "HARDWARE SPI2 (cmd 1MHz / stream 80MHz)";
#endif
}

esp_err_t lcd_panel_init(void)
{
#if LCD_USE_SWSPI
    esp_err_t err = lcd_sw_init();
    if (err != ESP_OK) {
        return err;
    }
    return lcd_sw_init_panel(NULL);
#else
    return lcd_init();
#endif
}

esp_err_t lcd_panel_reinit(void)
{
#if LCD_USE_SWSPI
    lcd_sw_reset();
    return lcd_sw_init_panel(NULL);
#else
    return lcd_reinit(LCD_SPI_MODE_DEFAULT, LCD_SPI_CLK_HZ_DEFAULT);
#endif
}

uint32_t lcd_panel_cmd_count(void)
{
#if LCD_USE_SWSPI
    return lcd_sw_cmd_count();
#else
    return lcd_init_cmd_count();
#endif
}

esp_err_t lcd_panel_fill_stream(uint16_t color, uint32_t stream_hz)
{
#if LCD_USE_SWSPI
    (void)stream_hz;
    lcd_sw_fill(color);          /* 全屏约 5~6 秒，仅诊断可用 */
    return ESP_OK;
#else
    return lcd_fill_stream(color, stream_hz);
#endif
}

esp_err_t lcd_panel_write_region(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                 const uint16_t *fb, uint16_t fb_width,
                                 uint32_t stream_hz)
{
#if LCD_USE_SWSPI
    (void)x; (void)y; (void)w; (void)h; (void)fb; (void)fb_width; (void)stream_hz;
    /* 软 SPI 是逐位 GPIO 翻转，没有窗口批量写通路，仅能整块填色 */
    return ESP_ERR_NOT_SUPPORTED;
#else
    return lcd_write_region(x, y, w, h, fb, fb_width, stream_hz);
#endif
}

esp_err_t lcd_panel_write_frame(const uint16_t *frame, size_t npix, uint32_t stream_hz)
{
#if LCD_USE_SWSPI
    (void)frame; (void)npix; (void)stream_hz;
    return ESP_ERR_NOT_SUPPORTED;
#else
    return lcd_write_frame_stream(frame, npix, stream_hz);
#endif
}

esp_err_t lcd_panel_backlight_set(uint8_t percent)
{
    return lcd_backlight_set(percent);
}

void lcd_panel_backlight_blink(int cycles)
{
    lcd_backlight_blink(cycles);
}
