/**
 * @file    lcd_swspi.h
 * @brief   ST6201 屏 —— 软件模拟 SPI 驱动（逐位复刻 STM32 例程）
 *
 * 存在理由：
 *   硬件 SPI2 方案已确认信号电气上全部到位（MOSI 有 1.7V 平均电压 =
 *   正在按数据翻转），但面板始终无图。此时"硬件 SPI 参数配错"与
 *   "屏/接线本身有问题"两个假设无法用万用表区分。
 *
 *   本驱动把 example 例程的 LCD_Writ_Bus 逐行照搬成 GPIO 翻转：
 *       CS 低 -> 8 x { SCLK 低; 设 MOSI; SCLK 高; } -> CS 高
 *   数据在 SCLK 上升沿被屏采样，MSB first，每个字节一个独立的 CS 周期。
 *
 *   若软 SPI 能点亮 => 问题在硬件 SPI2 的参数（模式/CS 时序/频率）；
 *   若软 SPI 也不亮 => 问题在屏模块、供电或接线，与固件无关。
 *
 * 注意：软 SPI 极慢，全屏一次约 5~6 秒，仅用于诊断，不可用于产品。
 */
#ifndef LCD_SWSPI_H
#define LCD_SWSPI_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/**
 * @brief 把 5 根控制/数据脚切成普通推挽输出，并释放可能占用的硬件 SPI 总线
 *
 * 上电初始电平与例程 LCD_GPIO_Init() 一致：SCLK/MOSI/CS/DC/RST 全为高。
 */
esp_err_t lcd_sw_init(void);

/** @brief 硬复位：RES 低 100ms -> 高 100ms（例程要求，不可缩短） */
void lcd_sw_reset(void);

/**
 * @brief 复位 + 完整跑一遍 99 条初始化表
 *
 * 内部按例程 LCD_WR_REG/LCD_WR_DATA 的字节节奏发送：
 *   命令 = DC 低 + 1 字节；参数 = DC 高 + 2 字节（高字节先发）。
 *
 * @param out_ms 非空时回传本次初始化耗时（毫秒），用于评估软 SPI 速度
 */
esp_err_t lcd_sw_init_panel(uint32_t *out_ms);

/** @brief 全屏填充单一颜色（RGB565）；耗时约 5~6 秒 */
void lcd_sw_fill(uint16_t color);

/** @brief 只填充一个矩形区域，便于快速出图判断（比全屏快得多） */
void lcd_sw_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);

/** @brief 已发送的寄存器条数（自检） */
uint32_t lcd_sw_cmd_count(void);

#endif /* LCD_SWSPI_H */
