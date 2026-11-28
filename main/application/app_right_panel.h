/**
 * @file    app_right_panel.h
 * @brief   L5 应用层：右侧抽屉的内容（纵向四分：天气 / 时钟 / 卫星 / 预留）
 *
 * 右抽屉 160x272 满高，纵向平分为 4 层、每层 68 像素：
 *   第 1 层 y=0~67    天气（城市 + 温度大字 + 天气/湿度），需 WiFi + 定位
 *   第 2 层 y=68~135  本地日期 + 大字时间
 *   第 3 层 y=136~203 卫星数（参与/可见）+ 最强信噪比
 *   第 4 层 y=204~271 预留
 *
 * 为什么由应用层而不是抽屉自己画内容：
 *   抽屉是通用容器（左/右共用一套逻辑），它的职责只有背景、圆角、边框和
 *   滑动。内容布局属于产品形态，换产品就该换这一层，不该动容器。
 */
#ifndef APP_RIGHT_PANEL_H
#define APP_RIGHT_PANEL_H

#include "gfx.h"
#include "ui_drawer.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 面板层号（从 0 起，自上而下） */
#define PANEL_LAYER_WEATHER   0
#define PANEL_LAYER_CLOCK     1
#define PANEL_LAYER_SATS      2
#define PANEL_LAYER_SPARE     3
#define PANEL_LAYER_COUNT     4

/**
 * @brief 初始化：绑定右抽屉指针
 * @param right 右抽屉（生命周期必须长于本模块，通常是 app_ui 里的静态对象）
 */
void app_right_panel_init(const ui_drawer_t *right);

/**
 * @brief 按裁剪矩形合成面板内容（在抽屉上叠加）
 *
 * 与合成器约定一致：只允许写 [rx,rx+rw) x [ry,ry+rh) 内的像素。
 */
void app_right_panel_compose(int rx, int ry, int rw, int rh);

/**
 * @brief 收集本帧需要重绘的层
 *
 * 三层各自独立的触发条件，互不牵动：
 *   - 第 1 层：天气快照变化（登录状态/城市/温度/天气码/湿度任一改变）
 *   - 第 2 层：跨秒
 *   - 第 3 层：卫星数或信噪比变化（不是每来一条 NMEA 都重绘）
 *
 * 抽屉收起时一律返回 0 —— 数据照样在更新，但屏幕上没有像素需要刷。
 *
 * @param out 输出数组
 * @param max 数组容量
 * @return 实际写入的矩形个数（0 ~ 3）
 */
int app_right_panel_poll(gfx_rect_t *out, int max);

/** @brief 指定层的屏幕矩形（层号越界或抽屉收起时返回零矩形） */
gfx_rect_t app_right_panel_layer_rect(int layer);

/** @brief 第 2 层（时钟）的屏幕矩形，等价于 layer_rect(PANEL_LAYER_CLOCK) */
gfx_rect_t app_right_panel_rect(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_RIGHT_PANEL_H */
