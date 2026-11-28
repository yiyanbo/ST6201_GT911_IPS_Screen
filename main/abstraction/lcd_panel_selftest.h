/**
 * @file    lcd_panel_selftest.h
 * @brief   L3 抽象层：面板硬件自检（不依赖 LVGL）
 *
 * 用途：屏幕"不亮"时做二分定位。本模块只调用 lcd_panel 抽象接口，
 * 把若干已知图案直接刷到面板上，每步打印耗时与返回值，不经过 LVGL。
 *
 * 判定依据（自上而下逐级排除）：
 *   步骤 0  背光 3 次明暗    屏随打印亮/灭 → 背光回路正常
 *   步骤 1  纯色满屏          白屏发亮      → 面板初始化 / SPI 基本通路正常
 *   步骤 2  四象限四色        四块位置正确   → 窗口寻址与行列方向正确
 *   步骤 3  竖彩带 / 横彩带   条带数量对     → 逐行寻址无回绕（历史坑）
 *   步骤 4  1px 外框 + 十字   边框可见       → 单像素精度与首末行列
 *   步骤 5  16 级灰阶         过渡均匀       → 灰度线性、无色序错位
 *
 * 调用时机：lcd_panel_init() 成功之后、lv_init() 之前。
 * 由 app_config.h 的 LCD_SELFTEST 宏控制是否调用。
 */
#ifndef LCD_PANEL_SELFTEST_H
#define LCD_PANEL_SELFTEST_H

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 跑完整套图案自检（阻塞，约 12~15 秒），结束后留下黑屏 + 背光 70% */
void lcd_panel_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* LCD_PANEL_SELFTEST_H */
