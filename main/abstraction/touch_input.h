/**
 * @file    touch_input.h
 * @brief   L4 输入抽象层：把原始触点转成 DOWN / MOVE / UP 事件
 *
 * 为什么要这一层：
 *   以前应用层直接调 gt911_wait_touch() + gt911_poll_touch()，于是
 *   "等中断、读坐标、缩放、判断抬起、去重"全部堆在主循环里。
 *   一旦要加拖动手势，就会和"位移 <=3px 丢弃"的去重逻辑打架。
 *
 *   本层只负责时序与状态（按下/移动/抬起 + 起点 + 原始坐标），
 *   **不做任何业务策略**——"多小算没动""要不要画"由应用层决定。
 *
 * 坐标：x/y 已按面板分辨率换算；rx/ry 是 GT911 原始坐标（便于对日志）。
 */
#ifndef TOUCH_INPUT_H
#define TOUCH_INPUT_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TOUCH_EV_NONE = 0,
    TOUCH_EV_DOWN,      /* 首次接触 */
    TOUCH_EV_MOVE,      /* 坐标变化（同点重复上报会被吞掉） */
    TOUCH_EV_UP,        /* 抬起 */
} touch_ev_type_t;

typedef struct {
    touch_ev_type_t type;
    int x, y;           /* 面板坐标 */
    int x0, y0;         /* 本次按下的起点（面板坐标） */
    int rx, ry;         /* GT911 原始坐标 */
} touch_event_t;

typedef struct {
    uint32_t irq;       /* 累计中断次数 */
    uint32_t wake;      /* 被中断唤醒的次数 */
    uint32_t timeout;   /* 超时兜底次数 */
    uint32_t down;
    uint32_t move;
    uint32_t up;
} touch_stats_t;

/**
 * @brief 启动输入层
 * @param x_max / y_max GT911 输出坐标范围（0 时按面板分辨率兜底）
 * @param irq_enabled   是否已启用 INT 中断（false 时用 15ms 轮询）
 */
esp_err_t touch_input_start(uint16_t x_max, uint16_t y_max, bool irq_enabled);

/**
 * @brief 阻塞取一个事件
 * @param timeout_ms 无事件时的最长等待（有中断时会被立即唤醒）
 * @return true = 取到事件；false = 超时或本次只有"无变化的重复上报"
 *
 * 注意：返回 false 不代表出错，调用方直接进入下一轮即可。
 */
bool touch_input_wait(touch_event_t *ev, uint32_t timeout_ms);

/** @brief 读取统计（调试日志用） */
void touch_input_stats(touch_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* TOUCH_INPUT_H */
