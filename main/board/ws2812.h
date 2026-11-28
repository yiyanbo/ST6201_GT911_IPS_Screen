/**
 * @file    ws2812.h
 * @brief   L1 板级外设层：WS2812B 单线灯珠驱动（RMT）
 *
 * 从 main.c 抽出的原因：这是"板上有颗灯珠"的硬件事实，属于板级外设，
 * 不应和任务创建、应用逻辑放在同一个文件里。
 *
 * 时序：10MHz RMT 分辨率（1 tick = 100ns）
 *   bit0 = 0.4us 高 + 0.8us 低（4 / 8 tick）
 *   bit1 = 0.8us 高 + 0.4us 低（8 / 4 tick）
 * 字节序为 GRB，MSB first；>50us 低电平锁存。
 */
#ifndef WS2812_H
#define WS2812_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 初始化 RMT 通道与字节编码器 */
esp_err_t ws2812_init(void);

/** @brief 设置灯珠颜色（阻塞到发送完成，单颗灯约 30us） */
esp_err_t ws2812_set_rgb(uint8_t r, uint8_t g, uint8_t b);

#ifdef __cplusplus
}
#endif

#endif /* WS2812_H */
