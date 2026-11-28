/**
 * @file    app_menu.h
 * @brief   L5 应用层：左侧抽屉里的 4 个功能按钮
 *
 * 分工：ui_button 只管"把一个圆角按钮画对"，本模块决定"有哪些按钮、
 * 多宽多高、写什么字、按下去做什么"。所有业务动作都在这里分发，
 * app_ui 只负责把本模块回传的矩形交给合成器。
 *
 * 坐标：按钮坐标相对抽屉左边界。抽屉滑动时把当前的 x 当原点传进来，
 * 按钮就跟着面板一起移动，不需要额外维护一套动画状态。
 */
#ifndef APP_MENU_H
#define APP_MENU_H

#include <stdbool.h>
#include "gfx.h"
#include "ui_drawer.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_MENU_COUNT  4

/** @brief 绑定左侧抽屉（只绑定，不绘制） */
void app_menu_init(const ui_drawer_t *left);

/** @brief 在重绘矩形内画出所有按钮（坐标随抽屉当前位置） */
void app_menu_compose(int rx, int ry, int rw, int rh);

/** @brief 按下：命中返回按钮序号并进入按下态，未命中返回 -1 */
int app_menu_down(int px, int py);

/** @brief 移动：若离开按下时的按钮则取消按下态，返回需要重绘的序号 */
int app_menu_move(int px, int py);

/** @brief 抬起：在同一按钮内抬起则触发动作，返回该序号 */
int app_menu_up(int px, int py);

/** @brief 撤销按下态（触摸丢失时兜底），返回需要重绘的序号 */
int app_menu_cancel(void);

/**
 * @brief 轮询外部状态（LED/射频异步切换完成），返回标签变化需重绘的矩形
 * @param out 输出数组
 * @param max 容量
 * @return 写入的矩形个数
 */
int app_menu_poll(gfx_rect_t *out, int max);

/** @brief 第 idx 个按钮当前的屏幕矩形 */
gfx_rect_t app_menu_rect(int idx);

#ifdef __cplusplus
}
#endif

#endif /* APP_MENU_H */
