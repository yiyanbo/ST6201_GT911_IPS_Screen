/**
 * @file    gnss_clock.h
 * @brief   L3 抽象层组件：GNSS 授时显示（屏幕顶部正中，UTC 时间 + 日期）
 *
 * 版面（480 宽居中）：
 *          12:34:56          <- 16x32 放大 2 倍
 *        2026-11-07 UTC      <- 8x16 原尺寸
 *
 * 时间来源：GNSS 模块的 UTC 时间会校准系统时钟（settimeofday），
 * 这里直接读 gettimeofday 走本地计时器 —— 所以秒数会自己跳，
 * 不依赖每秒一句的 NMEA；信号丢失后时钟仍继续走。
 *
 * 颜色：已获得有效时间 = 白色；从未获得过 = 红色占位符。
 *
 * 与 gnss_hud 一样基于 ui_layer：矩形、底图恢复、区域推送由它统一处理，
 * 本文件只负责时间格式化与排版。
 */
#ifndef GNSS_CLOCK_H
#define GNSS_CLOCK_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 检查并刷新时钟（需在 screen 任务上下文、fb 初始化之后调用）
 *
 * 内部按「格式化后的字符串是否变化」节流，未变化时不做任何绘制与传输，
 * 所以可以每轮循环调用（250ms 一次即可让秒数及时跳变）。
 */
void gnss_clock_tick(void);

/** @brief 判断屏幕坐标是否落在时钟区域内（该区域不响应触摸绘制） */
bool gnss_clock_hit(int x, int y);

/** @brief 强制下一轮重绘（被其它图层覆盖后需要立刻恢复时使用） */
void gnss_clock_invalidate(void);

#ifdef __cplusplus
}
#endif

#endif /* GNSS_CLOCK_H */
