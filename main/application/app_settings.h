/**
 * @file    app_settings.h
 * @brief   L5 应用层：WiFi 设置界面（AP 列表 + 屏幕键盘）
 *
 * 为什么要有这一层：凭证存在 NVS 里，但总得有个入口把它录进去。
 * 用串口命令也行，但设备一旦装进外壳就只剩一块触摸屏，所以键盘必须做在屏上。
 *
 * 界面结构（480x272，全屏覆盖，不透明）：
 *
 *   ┌────────────────────────────────────────────┐
 *   │ WIFI SETUP                    [ SCAN ] [X] │  顶栏 26px
 *   ├────────────────────────────────────────────┤
 *   │  TP-LINK_5G                        -52dBm  │  AP 列表 3 条 x 26px
 *   │  HUAWEI-B123                       -67dBm  │
 *   │  CMCC-Home                          open   │
 *   │  <状态行：scanning / saved: xxx>            │
 *   ├────────────────────────────────────────────┤
 *   │  1 2 3 4 5 6 7 8 9 0                       │  键盘 4 行 x 32px
 *   │  q w e r t y u i o p                       │
 *   │  a s d f g h j k l  DEL                    │
 *   │  abc z x c v b n m  OK                     │
 *   └────────────────────────────────────────────┘
 *
 * 三态字母层：abc -> ABC -> sym（符号），由左下角键循环切换。
 * 点 AP 后进入编辑态，信息区改为显示 SSID 与密码大字，键盘继续可用。
 *
 * 渲染约定：本模块只负责"在给定矩形内把界面画对"，不 flush。
 * 界面激活时合成器会跳过底图/爱心/抽屉，直接调本模块，省掉整屏无用绘制。
 */
#ifndef APP_SETTINGS_H
#define APP_SETTINGS_H

#include <stdbool.h>
#include "gfx.h"
#include "touch_input.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 初始化（只清状态，不绘制） */
void app_settings_init(void);

/** @brief 设置界面是否处于打开状态（合成器与输入路由据此分流） */
bool app_settings_active(void);

/** @brief 打开设置界面并自动发起一次扫描 */
void app_settings_open(void);

/** @brief 关闭设置界面 */
void app_settings_close(void);

/** @brief 在给定矩形内绘制界面（自动裁剪到该矩形） */
void app_settings_compose(int rx, int ry, int rw, int rh);

/**
 * @brief 处理触摸事件
 *
 * 按键类控件只在 UP 且抬起点仍在原目标上时才触发动作。
 * @param ev  DOWN / MOVE / UP
 * @param out 输出：本次需要重绘的矩形
 * @param max 容量（建议 >= 3）
 * @return 写入的矩形个数
 */
int app_settings_touch(touch_ev_type_t ev, int x, int y, gfx_rect_t *out, int max);

/**
 * @brief 轮询异步状态（扫描完成 / 拿到 IP），返回需要重绘的矩形
 */
int app_settings_poll(gfx_rect_t *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* APP_SETTINGS_H */
