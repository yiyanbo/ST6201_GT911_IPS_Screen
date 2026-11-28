/**
 * @file    app_boot.h
 * @brief   L5 应用层：启动策略（产品态优先，失败回退自检）
 *
 * 结构：
 *   产品态：面板初始化 -> 帧缓冲 -> 首帧图片 -> 开背光 -> GT911 -> 交给 app_ui
 *   失败时：自检态（背光闪 + STAGE1~7 全链路）-> 输出 [TEST] 报告 -> 自动重试
 *
 * 本层只负责"先跑什么、失败怎么办"，不负责产品态的交互循环（那是 app_ui）。
 */
#ifndef APP_BOOT_H
#define APP_BOOT_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 启动失败点：用于自检报告定位是哪一级坏了 */
typedef enum {
    BOOT_OK = 0,
    BOOT_ERR_PANEL,         /* 面板初始化返回错误 */
    BOOT_ERR_PANEL_CMDS,    /* 初始化表一条都没执行 */
    BOOT_ERR_FB,            /* 帧缓冲分配失败 */
    BOOT_ERR_FLUSH,         /* 首帧推送失败 */
    BOOT_ERR_TOUCH,         /* GT911 探测失败 */
} boot_stage_t;

/** @brief 失败点的可读名称（自检报告用） */
const char *boot_stage_name(boot_stage_t st);

/**
 * @brief 执行启动流程，成功后才返回
 *
 * 内部最多尝试 2 次产品态；每次失败都会跑一遍完整自检并打印报告。
 * 两次都失败则永久挂起（报告留在串口里供排查）。
 *
 * @param irq_ok 输出：触摸中断是否启用成功
 * @param x_max  输出：GT911 输出坐标上限 X
 * @param y_max  输出：GT911 输出坐标上限 Y
 */
void app_boot_run(bool *irq_ok, uint16_t *x_max, uint16_t *y_max);

#ifdef __cplusplus
}
#endif

#endif /* APP_BOOT_H */
