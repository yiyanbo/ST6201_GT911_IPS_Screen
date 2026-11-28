/**
 * @file    page_imu.h
 * @brief   L5 应用层：姿态页（IMU roll/pitch 实时显示）
 *
 * 链路：tskAtt 100Hz 读 ICM-42670 → 10Hz 推 q_imu_sample
 *       → 本页内部 200ms lv_timer 收队列 → arc/label 刷新 → LVGL 推屏。
 */
#ifndef PAGE_IMU_H
#define PAGE_IMU_H

#include "abstraction/ui_router.h"

#ifdef __cplusplus
extern "C" {
#endif

const ui_page_t *page_imu_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_IMU_H */
