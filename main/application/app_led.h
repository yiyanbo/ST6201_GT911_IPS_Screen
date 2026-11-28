/**
 * @file    app_led.h
 * @brief   L5 应用层：板载 WS2812 的颜色策略（循环变色 / 熄灭）
 *
 * 为什么从 main.c 抽出来：main.c 的职责是"打印横幅、初始化外设、创建任务"，
 * 而"每 500ms 换一个颜色"是产品行为，不是启动流程。抽出来之后 UI 才能像
 * 控制其它服务一样控制它（按钮 -> app_led_set_cycle）。
 *
 * 状态收敛在一个 bool 上：on = 继续循环，off = 立即熄灭并停在此状态。
 * 熄灭动作由 LED 任务自己做（不跨任务碰 RMT 外设），因此最坏延迟一个周期。
 */
#ifndef APP_LED_H
#define APP_LED_H

#include <stdbool.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 LED 任务
 *
 * @param out_q 输出：每次换色会向该队列投递一个颜色序号（供日志任务消费）
 */
esp_err_t app_led_start(QueueHandle_t *out_q);

/** @brief 颜色序号对应的名字（越界返回 "?"） */
const char *app_led_color_name(unsigned idx);

/** @brief 颜色总数 */
int app_led_color_count(void);

/** @brief 开启/停止循环变色（off 会立即熄灭灯珠） */
void app_led_set_cycle(bool on);

/** @brief 当前是否在循环变色 */
bool app_led_cycle_on(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_LED_H */
