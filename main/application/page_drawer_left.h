/**
 * @file    page_drawer_left.h
 * @brief   L5 应用层：左抽屉功能按钮（蓝牙 / WiFi / 布局 / 状态）
 *
 * 几何沿用 app_menu.c：抽屉 160×272，按钮 122×48，居中 x=19，
 * y = 16 / 80 / 144 / 208（4×48 加 5 个 16px 间隙恰好满高）。
 *
 * 本阶段（A2）只做版式与按下反馈，按钮动作在 A4 数据绑定阶段接
 * radio_service / app_settings —— 避免在 LVGL 渲染任务里调用可能阻塞的
 * 射频开关，那会直接掉帧。
 */
#ifndef PAGE_DRAWER_LEFT_H
#define PAGE_DRAWER_LEFT_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 在 parent 上创建左抽屉（初始位置 x = -160，即完全收起） */
void drawer_left_create(lv_obj_t *parent);

/** @brief 回读射频状态刷新按钮标签（由主页 1s 心跳调用） */
void drawer_left_refresh(void);

/** @brief 抽屉根对象（动画与手势用） */
lv_obj_t *drawer_left_obj(void);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_DRAWER_LEFT_H */
