/**
 * @file    ui_layer.h
 * @brief   L3 抽象层：叠加层基类（底图恢复 + 半透明 + 圆角 + 边框）
 *
 * 解决的问题：
 *   屏幕上的每一个信息块（时钟、定位 HUD、抽屉窗口）都要做同样四件事——
 *   先用"底图"把上一帧擦掉，再叠自己的内容，再只推这块区域。
 *   以前每个组件各写一份（含各自的 PSRAM 副本），改一处要改三处。
 *
 * 用法（典型三步）：
 *   ui_layer_setup(&lay, x, y, w, h, assets_base_image(&w,&h,&stride));
 *   lay.fill = GFX_BLACK; lay.fill_alpha = 140; lay.radius = 16;   // 半透明圆角面板
 *   ui_layer_begin(&lay);            // 恢复底图 + 填充 + 边框
 *   ... 在 fb 上画文字/图形（坐标用 fb 绝对坐标）...
 *   ui_layer_end(&lay, BOARD_LCD_SPI_FREQ_HZ);
 *
 * 关键设计：底图是**显式指针**，不是"第一次绘制时的 fb 快照"。
 * 因此画面整体更换（启动重试、自检）后不需要任何 reset 通知。
 */
#ifndef UI_LAYER_H
#define UI_LAYER_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int             x, y, w, h;      /* 屏幕坐标与尺寸 */
    const uint16_t *base;            /* 底图（行跨度 = 屏宽），NULL 表示不恢复 */
    uint16_t        fill;            /* 背景填充色 */
    uint8_t         fill_alpha;      /* 0 = 不填充（纯内容层） */
    int             radius;          /* 圆角半径，0 = 直角 */
    uint16_t        border;          /* 边框色 */
    uint8_t         border_alpha;    /* 0 = 无边框 */
    bool            visible;         /* false 时 begin 不做任何事 */
} ui_layer_t;

/** @brief 初始化描述符（填充/边框/圆角默认关闭，需显式设置） */
void ui_layer_setup(ui_layer_t *l, int x, int y, int w, int h, const uint16_t *base);

/** @brief 渲染背景层：从底图恢复该矩形，再叠加半透明填充与边框 */
void ui_layer_begin(ui_layer_t *l);

/**
 * @brief 只渲染层内的一个竖条（滑动面板用）：恢复底图 + 填充 + 边框都裁剪到该条
 *
 * 条带会被裁剪到层矩形内，因此不会画到层外。
 */
void ui_layer_begin_band(ui_layer_t *l, int x0, int x1);

/**
 * @brief 只用底图恢复一个横条（**不限于**层矩形内）
 *
 * 面板滑走时，原先被它盖住的区域已经不在层矩形里了，必须按"旧位置"擦除，
 * 所以这里只裁剪到屏幕，不裁剪到层矩形。纵向固定用层的 y 与 h。
 */
void ui_layer_restore_base_band(const ui_layer_t *l, int x0, int x1);

/** @brief 标记整块区域为脏并推送到屏幕 */
esp_err_t ui_layer_end(const ui_layer_t *l, uint32_t stream_hz);

/**
 * @brief 只推送层内的一个竖条（抽屉滑动时用），不影响脏区状态
 * @param band_x 条带左边界（屏幕坐标）
 * @param band_w 条带宽度
 */
esp_err_t ui_layer_flush_band(const ui_layer_t *l, int band_x, int band_w,
                              uint32_t stream_hz);

/** @brief 命中测试：面板坐标是否落在层内 */
bool ui_layer_hit(const ui_layer_t *l, int px, int py);

#ifdef __cplusplus
}
#endif

#endif /* UI_LAYER_H */
