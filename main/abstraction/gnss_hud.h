/**
 * @file    gnss_hud.h
 * @brief   L3 抽象层组件：GNSS 定位信息叠加层（屏幕右上角，无底色描边字）
 *
 * 三行内容（右对齐）：
 *   FIX 8/21        <- 定位状态 + 已用/可见卫星数
 *   31.23045N       <- 纬度
 *   121.47370E      <- 经度
 *
 * 视觉：不画背景块，文字用 1px 黑描边浮在原图上，避免遮挡图片。
 * 颜色规则（用户指定）：可定位=绿色，不可定位=红色。
 *
 * 实现：矩形、底图恢复、区域推送全部交给 ui_layer，本文件只负责
 * 数据格式化与排版。因此不再持有任何背景副本，也不需要"画面变了要
 * 重新采样"的补丁。
 */
#ifndef GNSS_HUD_H
#define GNSS_HUD_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 检查并刷新 HUD（需在 screen 任务上下文、lcd/fb 初始化之后调用）
 *
 * 内部节流：GNSS 快照未更新时立即返回，不做任何绘制与 SPI 传输。
 */
void gnss_hud_tick(void);

/** @brief 判断屏幕坐标是否落在 HUD 区域内（该区域不响应触摸绘制） */
bool gnss_hud_hit(int x, int y);

/**
 * @brief 强制下一轮重绘
 *
 * 仅在被其它图层覆盖后需要立刻恢复时使用（例如抽屉划过 HUD）。
 */
void gnss_hud_invalidate(void);

#ifdef __cplusplus
}
#endif

#endif /* GNSS_HUD_H */
