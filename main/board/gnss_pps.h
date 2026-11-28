/**
 * @file    gnss_pps.h
 * @brief   L4 板级外设层：GNSS 秒脉冲（PPS）输入
 *
 * 只负责"把引脚上的上升沿变成一次回调"，不含任何计时逻辑 ——
 * 计时归 time_service 管，这里保持纯粹的信号层。
 */
#ifndef GNSS_PPS_H
#define GNSS_PPS_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 PPS 输入：GPIO38 上升沿中断
 *
 * 内部启用下拉，未接线时保持低电平，不会因浮空产生假脉冲
 * （假脉冲会让 PPS 统计看起来"有信号"，掩盖真实故障）。
 *
 * @return ESP_OK 成功；其余为 GPIO/中断服务安装失败
 */
esp_err_t gnss_pps_init(void);

/**
 * @brief 诊断用：读取并清零上一周期的引脚电平采样统计
 *
 * 采样任务每 5ms 读一次 GPIO38 电平。据此可以判断引脚的真实状态：
 *   高电平占比   0%   → 常低：模块未输出或线没接
 *                ~10%  → 正常（1Hz、脉宽 100ms）
 *                100%  → 常高：接错到 3V3 或短路
 *                随机   → 悬空（但已启用下拉，正常不会出现）
 *
 * @param samples [out] 本轮采样总次数，可为 NULL
 * @param high    [out] 其中高电平次数，可为 NULL
 * @param level   [out] 调用瞬间的电平 0/1，可为 NULL
 */
void gnss_pps_diag(uint32_t *samples, uint32_t *high, int *level);

#ifdef __cplusplus
}
#endif

#endif /* GNSS_PPS_H */
