/**
 * @file    page_drawer_right.h
 * @brief   L5 应用层：右抽屉四分格（天气 / 时钟 / 卫星 / 姿态）
 *
 * 几何与旧手写版完全一致：160×272 满高，四格各 68px。
 * 与手写版的差别只在实现手段（LVGL 对象 + 样式），内容布局不变。
 *
 * 第四格由「预留」改为「姿态」：ICM-42670-P 接入后即有数据，
 * 倾倒状态是该产品对外最核心的一条信息，不该只出现在告警时。
 */
#ifndef PAGE_DRAWER_RIGHT_H
#define PAGE_DRAWER_RIGHT_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 在 parent 上创建右抽屉（初始位置 x = 屏宽，即完全收起） */
void drawer_right_create(lv_obj_t *parent);

/** @brief 抽屉根对象（动画与手势用） */
lv_obj_t *drawer_right_obj(void);

/** 四个格的文案设置：main 为主文案（大号），sub 为副文案（小号）。
 *  调用方传 NULL 表示保持当前值不变。 */
void drawer_right_set_weather(const char *main, const char *sub);
void drawer_right_set_clock(const char *main, const char *sub);
void drawer_right_set_sats(const char *main, const char *sub);
void drawer_right_set_attitude(const char *main, const char *sub);

/** 格 4（版本/OTA）：main 传 NULL 只刷新 OTA 失败计数（心跳调用，去重零开销）。
 *  本格取代原「姿态」格（姿态从未有数据源，预留位长期闲置）。 */
void drawer_right_set_version(const char *main);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_DRAWER_RIGHT_H */
