/**
 * @file    page_main.h
 * @brief   L5 应用层：仪表主页（底图 + 时间 + 左右抽屉）
 *
 * 版式沿用旧手写实现：底图铺满，左右各一条 160px 满高抽屉，
 * 边缘有抓取条。手写版的抓取靠拖动，这里 v1 用「点边缘 / 左右滑」触发，
 * 拖动跟手留在下一轮做（避免第一版就把手势状态机和动画抢在一起）。
 */
#ifndef PAGE_MAIN_H
#define PAGE_MAIN_H

#include "lvgl.h"
#include "app_config.h"         /* UI_RENDER_PROBE：决定基准接口是否可见 */

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 构建整个主界面（会清空当前屏幕的现有内容） */
void page_main_build(void);

/**
 * @brief 快速收起当前展开的抽屉（120 ms）
 *
 * 翻页前调用：抽屉停在 x=0 时，4 个圆角半透明按钮要让子页每帧多付约 24 ms
 * 渲染（实测整屏 31→55 ms）。子页滑入后本来就会把它完全盖住，所以先让开
 * 既省渲染、也避免「子页背后藏着一个开着的抽屉」。
 *
 * 用 120 ms 而不是瞬时收起：推入动画 200 ms，前 120 ms 两者重叠，
 * 抽屉缩回的窄条变化被滑入的页面掩盖，不会出现硬切的闪跳。
 */
void page_main_drawer_close_fast(void);

/**
 * @brief 背景层显隐（供 ui_router 的骨架动画回调）
 *
 * @param visible false = 两个抽屉瞬时归位并隐藏（推入转场期间，不参与逐帧重绘）
 *                true  = 复原（子页退场后）
 *
 * 必须瞬时：转场期间再开第二个动画，每帧要 flush 两份脏区，实测块数 5.3→12.3。
 */
void page_main_backdrop_visible(bool visible);

#if UI_RENDER_PROBE
/**
 * @brief 纯渲染基准（诊断）：整屏重绘三次，逐级剥离时间块与底图
 *
 * 临时把 flush 换成空回调，因此只量 LVGL 光栅化、不含 SPI 推屏。
 * 仅在 page_main_build() 之后调用一次，结束会恢复 flush 并重绘。
 */
void page_main_render_bench(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* PAGE_MAIN_H */
