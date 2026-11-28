/**
 * @file    lcd_swspi.c
 * @brief   ST6201 屏 —— 软件模拟 SPI 驱动（逐位复刻 STM32 例程）
 *
 * 对照来源：example/STM32F103C8T6_SPI/HARDWARE/LCD/lcd_init.c
 *
 *   void LCD_Writ_Bus(u8 dat) {
 *       LCD_CS_Clr();
 *       for (i = 0; i < 8; i++) {
 *           LCD_SCLK_Clr();
 *           if (dat & 0x80) LCD_MOSI_Set(); else LCD_MOSI_Clr();
 *           LCD_SCLK_Set();
 *           dat <<= 1;
 *       }
 *       LCD_CS_Set();
 *   }
 *
 * 关键结论（与硬件 SPI 方案对照时必须注意）：
 *   1. 数据在 SCLK 低电平期间建立，上升沿被屏采样 => CPOL=0, CPHA=0 => Mode 0。
 *      例程字节末尾把 SCLK 留在高电平，只是下一字节开始前会重新拉低，
 *      并不构成 SPI 的"空闲电平"，不能据此判定为 Mode 3。
 *   2. 每个字节都有独立的 CS 下降沿/上升沿，不是整段连续拉低。
 *   3. MSB first。
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "lcd_st6201_init_table.h"
#include "lcd_swspi.h"

static const char *TAG = "SWSPI";

/* 每半个 SCLK 周期的延时。
 * 例程用 STM32F103 @72MHz 直接翻转 GPIO，实测约 1.5MHz；
 * ESP32-S3 @240MHz 的 gpio_set_level 只要几十 ns，不延时会跑到 5MHz 以上，
 * 超过屏在长杜邦线上的可靠范围。1us 半周期 => 约 400~500kHz，最稳。 */
#define SW_HALF_PERIOD_US   1

static uint32_t s_cmd_count;

#define CS      BOARD_LCD_CS_GPIO
#define SCLK    BOARD_LCD_SCLK_GPIO
#define MOSI    BOARD_LCD_MOSI_GPIO
#define DCX     BOARD_LCD_DC_GPIO
#define RST     BOARD_LCD_RST_GPIO

/* 单次 GPIO 写比 esp_rom_delay_us(1) 更精确也更快，但 1us 的粒度对
 * 这里足够：只要不低于屏的 SCL 最小周期（约 100ns）就安全。 */
static inline void pin_hi(int gpio) { gpio_set_level((gpio_num_t)gpio, 1); }
static inline void pin_lo(int gpio) { gpio_set_level((gpio_num_t)gpio, 0); }

/** 逐位复刻例程 LCD_Writ_Bus() */
static void sw_write_byte(uint8_t dat)
{
    pin_lo(CS);
    for (int i = 0; i < 8; i++) {
        pin_lo(SCLK);
        if (dat & 0x80) {
            pin_hi(MOSI);
        } else {
            pin_lo(MOSI);
        }
        esp_rom_delay_us(SW_HALF_PERIOD_US);
        pin_hi(SCLK);
        esp_rom_delay_us(SW_HALF_PERIOD_US);
        dat <<= 1;
    }
    pin_hi(CS);
}

/** 例程 LCD_WR_REG()：DC 低写命令，写完立刻拉高 */
static void sw_wr_reg(uint8_t cmd)
{
    pin_lo(DCX);
    sw_write_byte(cmd);
    pin_hi(DCX);
    s_cmd_count++;
}

/** 例程 LCD_WR_DATA(u16)：高字节先发，即使 8 位寄存器也发满 2 字节 */
static void sw_wr_data16(uint16_t param)
{
    sw_write_byte((uint8_t)(param >> 8));
    sw_write_byte((uint8_t)(param & 0xFF));
}

esp_err_t lcd_sw_init(void)
{
    /* 若硬件 SPI 总线已初始化，先释放，否则 GPIO 矩阵仍被外设占用，
     * gpio_set_level 不会真正改变引脚电平。未初始化时返回错误，忽略即可。 */
    esp_err_t err = spi_bus_free(BOARD_LCD_SPI_HOST);
    if (err == ESP_OK) {
        ESP_LOGW(TAG, "硬件 SPI%d 已释放，改用软件 SPI", BOARD_LCD_SPI_HOST);
    }

    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << CS) | (1ULL << SCLK) | (1ULL << MOSI) |
                        (1ULL << DCX) | (1ULL << RST),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config 失败: %s", esp_err_to_name(err));
        return err;
    }

    /* 与例程 LCD_GPIO_Init() 的 GPIO_SetBits 一致：全高，SCLK 空闲高 */
    pin_hi(SCLK);
    pin_hi(MOSI);
    pin_hi(CS);
    pin_hi(DCX);
    pin_hi(RST);

    ESP_LOGI(TAG, "软 SPI 就绪: CS=%d SDA=%d WRX=%d DCX=%d RST=%d 半周期=%dus",
             CS, MOSI, SCLK, DCX, RST, SW_HALF_PERIOD_US);
    return ESP_OK;
}

void lcd_sw_reset(void)
{
    pin_lo(RST);
    vTaskDelay(pdMS_TO_TICKS(100));
    pin_hi(RST);
    vTaskDelay(pdMS_TO_TICKS(100));
}

esp_err_t lcd_sw_init_panel(uint32_t *out_ms)
{
    int64_t t0 = esp_timer_get_time();

    lcd_sw_reset();
    s_cmd_count = 0;

    for (size_t i = 0; i < LCD_INIT_TABLE_LEN; i++) {
        const lcd_init_cmd_t *e = &k_lcd_init_table[i];
        sw_wr_reg(e->cmd);
        if (e->param != LCD_INIT_PARAM_NONE) {
            sw_wr_data16(e->param);
        }
        if (e->delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(e->delay_ms));
        }
    }

    uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    if (out_ms) {
        *out_ms = ms;
    }
    ESP_LOGI(TAG, "初始化完成: %u 条命令, 耗时 %u ms", (unsigned)s_cmd_count, (unsigned)ms);
    return ESP_OK;
}

void lcd_sw_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color)
{
    if (w == 0 || h == 0) {
        return;
    }
    sw_wr_reg(0x2A);                    /* 列地址 */
    sw_wr_data16(x);
    sw_wr_data16((uint16_t)(x + w - 1));

    sw_wr_reg(0x2B);                    /* 行地址 */
    sw_wr_data16(y);
    sw_wr_data16((uint16_t)(y + h - 1));

    sw_wr_reg(0x2C);                    /* 写显存，地址自增 */

    uint8_t hi = (uint8_t)(color >> 8);
    uint8_t lo = (uint8_t)(color & 0xFF);
    uint32_t n = (uint32_t)w * h;
    for (uint32_t i = 0; i < n; i++) {
        sw_write_byte(hi);
        sw_write_byte(lo);
        /* 软 SPI 每像素约 16us，4096 像素约 65ms 连续占用，定期让出喂狗 */
        if ((i & 0x0FFF) == 0x0FFF) {
            vTaskDelay(1);
        }
    }
}

void lcd_sw_fill(uint16_t color)
{
    lcd_sw_fill_rect(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, color);
}

uint32_t lcd_sw_cmd_count(void)
{
    return s_cmd_count;
}
