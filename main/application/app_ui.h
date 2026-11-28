/**
 * @file    app_ui.h
 * @brief   L5 应用层：产品态交互循环
 *
 * 职责边界：
 *   - 调度叠加层刷新（时钟 / HUD，可用 UI_SHOW_GNSS_INFO 整体关闭）
 *   - 处理输入事件（画爱心、去重策略、屏蔽叠加层区域）
 *   - 以后的抽屉/按钮等交互策略都加在这一层
 *
 * 不负责：面板初始化、帧缓冲分配、启动判定（那些在 app_boot）。
 */
#ifndef APP_UI_H
#define APP_UI_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 进入产品态主循环（不返回）
 *
 * @param irq_ok 触摸中断是否启用（false 时退化为轮询）
 * @param x_max  GT911 输出坐标上限 X
 * @param y_max  GT911 输出坐标上限 Y
 *
 * 前置条件：lcd_panel 已初始化、fb 已就绪、GT911 已探测成功。
 */
void app_ui_run(bool irq_ok, uint16_t x_max, uint16_t y_max);

#ifdef __cplusplus
}
#endif

#endif /* APP_UI_H */
