/**
 * @file    tasks_boot.h
 * @brief   L5 应用层：五任务骨架启动（设计包 06§1.1/1.6）
 *
 * P0 阶段任务体均为最小实现：骨架就位 + watermark 自检，
 * 各任务的真实职责随阶段填充（P1 显示 / P2 姿态 / P3 定位 / P4 服务）。
 */
#ifndef TASKS_BOOT_H
#define TASKS_BOOT_H

#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- UI 冻结自诊断（2026-11-27） ----
 * 三次整机"冻死"实测：屏幕与触摸死、core0（MON/GNSS/日志）仍活着打印
 * ——死的是 core1 UI 链路（tskDisp/tskTouchUI/tskAtt 之一卡死）。
 * 各任务主循环自增心跳，MON（core0，冻结时幸存）巡检增量；
 * 连续两轮零增量即转储任务状态并重启（见 main.c monitor_task）。 */
extern volatile uint32_t g_hb_disp;      /* tskDisp  主循环自增 */
extern volatile uint32_t g_hb_touchui;   /* tskTouchUI 主循环自增 */
extern volatile uint32_t g_hb_att;       /* tskAtt   主循环自增 */

/* 任务句柄（MON 转储 eTaskState / 栈水位用） */
extern TaskHandle_t g_task_disp;
extern TaskHandle_t g_task_touchui;
extern TaskHandle_t g_task_att;
extern TaskHandle_t g_task_gnss;
extern TaskHandle_t g_task_comm;

/**
 * @brief 创建设计五任务（幂等）
 *
 * 前置条件：ipc_bus_init() 已成功。
 * 创建失败（NO_MEM）时返回错误，已建任务保持运行（调用方决定是否重启）。
 */
esp_err_t tasks_boot_start(void);

#ifdef __cplusplus
}
#endif

#endif /* TASKS_BOOT_H */
