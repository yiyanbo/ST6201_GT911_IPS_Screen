/**
 * @file    ui_drawer.h
 * @brief   L3 抽象层组件：侧边抽屉面板（半透明黑色圆角窗口，左/右镜像）
 *
 * 几何：160x272，高度等于屏幕高度（y = 0），即一条满高侧边栏。
 *   左侧：左边界 x 从 -160（完全收起）到 0（完全拉出）
 *   右侧：左边界 x 从  480（完全收起）到 320（完全拉出）
 * 两端是完全对称的：同一个结构体，靠 side 决定 open_x / closed_x 与抓取边。
 *
 * 职责边界（与上一版的关键区别）：
 *   本模块**不再自己恢复底图、不再自己 flush**，只做两件事：
 *     1. 维护位置与吸附动画，把"这次移动导致哪些条带变了"回传给调用方
 *     2. 在给定矩形内把自己画出来（ui_drawer_compose）
 *   于是"底图 → 爱心 → 面板"的合成顺序由应用层统一决定，面板滑动时
 *   不会把爱心擦掉，也不会出现两个模块争相 flush 同一块画面的问题。
 *
 * 绘制：滑动时不整块重绘。面板内部是"统一底色 + 统一 alpha 叠在不变的
 *   底图上"，结果与位置无关，所以只有两端会变：
 *     左端 lo..hi+pad（新露出/新盖住 + 新左边缘与圆角）
 *     右端 lo+w-pad..hi+w（同理）
 *   每帧成本与移动距离成正比，静止时完全不绘制。
 */
#ifndef UI_DRAWER_H
#define UI_DRAWER_H

#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_DRAWER_LEFT  = 0,
    UI_DRAWER_RIGHT = 1,
} ui_drawer_side_t;

typedef struct {
    ui_drawer_side_t side;

    int open_x;         /* 完全拉出时的左边界 */
    int closed_x;       /* 完全收起时的左边界 */

    int x;              /* 当前左边界 */
    int y, w, h;        /* 面板矩形（当前 x 之外的部分由 x 决定） */
    int radius;

    uint16_t fill;      uint8_t fill_alpha;
    uint16_t border;    uint8_t border_alpha;

    /* ---- 内部状态，调用方不要直接改 ---- */
    bool    anim;
    int     target;
    int     frames;
    int64_t t0;
    bool    drawn_valid;
    int     drawn_x;
} ui_drawer_t;

/** @brief 初始化一个抽屉（各自需一个独立结构体），初始为完全收起 */
void ui_drawer_init(ui_drawer_t *d, ui_drawer_side_t side);

/** @brief 该点是否应触发拖动：边缘抓取带，或已露出的面板内部（可推回） */
bool ui_drawer_can_grab(const ui_drawer_t *d, int px, int py);

/** @brief 当前左边界（用于拖动时记录起点） */
int ui_drawer_pos(const ui_drawer_t *d);

/**
 * @brief 拖动：直接把位置设为 x（自动夹到 [open_x, closed_x] 之间）
 *
 * @param bands  输出：本次移动导致的变化条带（最多 2 条）
 * @param n      输出：条带数量（0 表示画面无变化）
 * @return true 表示有条带需要重绘
 */
bool ui_drawer_drag_to(ui_drawer_t *d, int x, gfx_rect_t *bands, int *n);

/** @brief 抬手：按是否越过中点决定吸附到"全开"或"全收"，并启动动画 */
void ui_drawer_release(ui_drawer_t *d);

/**
 * @brief 推进吸附动画一帧
 * @param bands/n 输出：本帧变化条带
 * @return true 表示本帧有条带需要重绘
 */
bool ui_drawer_tick(ui_drawer_t *d, gfx_rect_t *bands, int *n);

/** @brief 是否有动画在跑（应用层据此把主循环节拍降到 16ms） */
bool ui_drawer_busy(const ui_drawer_t *d);

/** @brief 该点是否落在**可见**面板内（用于屏蔽画爱心） */
bool ui_drawer_hit(const ui_drawer_t *d, int px, int py);

/**
 * @brief 在指定矩形内绘制面板（裁剪到该矩形，不 flush、不铺底图）
 *
 * 由合成器在铺完底图、画完下层内容之后调用。
 */
void ui_drawer_compose(const ui_drawer_t *d, int rx, int ry, int rw, int rh);

#ifdef __cplusplus
}
#endif

#endif /* UI_DRAWER_H */
