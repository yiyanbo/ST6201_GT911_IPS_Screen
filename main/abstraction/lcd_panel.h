/**
 * @file    lcd_panel.h
 * @brief   L3 抽象层：面板操作统一接口（屏蔽硬件 SPI / 软件 SPI 两种实现）
 *
 * 存在理由：
 *   板上有两个面板实现——硬件 SPI2（产品路径）与软件模拟 SPI（点亮诊断）。
 *   以前调用方到处写 `#if LCD_USE_SWSPI`，一个启动流程里出现 7 处，
 *   加一个新调用点就得再抄一遍条件编译。
 *
 * 本层用**编译期选择**而不是函数指针表：只有 2 个实现、且软 SPI 仅用于
 * 诊断，虚表带来的间接跳转与 RAM 占用都不划算。
 *
 * 分层说明：
 *   应用层只通过本接口操作面板。帧缓冲（中间层）仍直接调用 lcd_st6201
 *   ——中间层 -> 板级外设层是允许的向下依赖；本层只负责"给应用一个
 *   与实现无关的面板接口"。
 */
#ifndef LCD_PANEL_H
#define LCD_PANEL_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 当前实现的名字（用于启动横幅） */
const char *lcd_panel_impl_name(void);

/**
 * @brief 首次初始化：建立总线/引脚 + 完整跑一遍初始化表
 *
 * 硬件 SPI 下等价于 lcd_init()；软 SPI 下等价于 lcd_sw_init()+刷表。
 */
esp_err_t lcd_panel_init(void);

/**
 * @brief 重新初始化：硬复位 + 重跑整张初始化表（用于启动重试/自检）
 *
 * 必须每次都真正重发命令表，否则重试会"秒回 OK 但面板状态未知"。
 * SPI 模式与命令阶段时钟由实现内部决定（调用方不需要知道）。
 */
esp_err_t lcd_panel_reinit(void);

/** @brief 本次初始化实际发送的寄存器条数（自检用） */
uint32_t lcd_panel_cmd_count(void);

/** @brief 全屏填充单一颜色（像素流可提速，软 SPI 下忽略 stream_hz） */
esp_err_t lcd_panel_fill_stream(uint16_t color, uint32_t stream_hz);

/** @brief 发送任意矩形区域（软 SPI 不支持）
 *
 * fb 指向「区域数据」：h 行 × fb_width 列、行连续，
 * fb[i*fb_width + j] 对应屏幕像素 (y+i, x+j)。
 * LVGL flush 直接传 px_map（fb_width=区域宽）；
 * 整帧缓冲切片需传 fb + y*fb_width + x。 */
esp_err_t lcd_panel_write_region(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                 const uint16_t *fb, uint16_t fb_width,
                                 uint32_t stream_hz);

/** @brief 整帧一次性发送（软 SPI 不支持） */
esp_err_t lcd_panel_write_frame(const uint16_t *frame, size_t npix, uint32_t stream_hz);

/** @brief 背光亮度（0=灭） */
esp_err_t lcd_panel_backlight_set(uint8_t percent);

/** @brief 背光闪烁自检（必须在面板初始化之前调用才可见） */
void lcd_panel_backlight_blink(int cycles);

#ifdef __cplusplus
}
#endif

#endif /* LCD_PANEL_H */
