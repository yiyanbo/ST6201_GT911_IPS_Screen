/**
 * @file    lcd_page_selftest.h
 * @brief   L5 应用层：LVGL 渲染链路自检页
 *
 * 与 lcd_panel_selftest 的分工：
 *   面板自检  → 绕开 LVGL 直接写 SPI，验「面板 + 背光 + 接线」
 *   本自检    → 走完整 LVGL 渲染 + flush_cb + 流水线 DMA，验「LVGL 到面板」这一段
 *
 * 两者组合即可把「屏不亮」夹到具体一层：
 *   面板自检有图 + 本页黑屏  → 问题在 LVGL 侧（draw buffer / flush / 页面构建）
 *   面板自检也无图           → 问题在面板/背光/接线/供电
 *
 * 由 app_config.h 的 LCD_SELFTEST_LVGL 宏控制，开启后替代仪表主页。
 */
#ifndef LCD_PAGE_SELFTEST_H
#define LCD_PAGE_SELFTEST_H

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 构建纯色循环自检页（红/绿/蓝/白/黑，每 1.5s 一换） */
void lcd_page_selftest_build(void);

#ifdef __cplusplus
}
#endif

#endif /* LCD_PAGE_SELFTEST_H */
