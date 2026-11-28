/**
 * @file    ui_button.h
 * @brief   L3 抽象层：矩形圆角按钮（纯绘制 + 命中测试，不含业务）
 *
 * 与抽屉一样遵守合成器约定：**所有绘制严格裁剪在传入的重绘矩形内**。
 * 按钮自身坐标是"相对父容器原点"的，父容器把当前原点 (ox, oy) 传进来，
 * 于是按钮天然跟着抽屉滑动，不需要为滑动单独写一套逻辑。
 *
 * 三种视觉状态：
 *   常态   —— fill
 *   按下   —— fill_down（更暗一档）
 *   选中   —— 边框换成 border_on 且不透明（开关类按钮用它表示 ON）
 */
#ifndef UI_BUTTON_H
#define UI_BUTTON_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* 几何（相对父容器原点） */
    int x, y, w, h;
    int radius;

    /* 配色 */
    uint16_t fill;          /* 常态填充（不透明，避免与底图二次混合） */
    uint16_t fill_down;     /* 按下填充 */
    uint16_t border;        /* 常态描边 */
    uint16_t border_on;     /* 选中描边 */
    uint16_t text;          /* 文字前景色 */

    /* 内容 */
    const char *label;
    int         label_scale;    /* 1 = 8x16，2 = 16x32 */

    /* 状态 */
    bool pressed;
    bool active;
} ui_button_t;

/**
 * @brief 在 (ox,oy) 为原点的坐标系里把按钮画出来，只写重绘矩形内的像素
 *
 * @param ox,oy 父容器原点（屏幕坐标，一般是抽屉当前的左边 x 与 0）
 * @param rx,ry,rw,rh 本次重绘矩形（屏幕坐标）
 */
void ui_button_draw(const ui_button_t *b, int ox, int oy,
                    int rx, int ry, int rw, int rh);

/** @brief 命中测试（px,py 为屏幕坐标） */
bool ui_button_hit(const ui_button_t *b, int ox, int oy, int px, int py);

#ifdef __cplusplus
}
#endif

#endif /* UI_BUTTON_H */
