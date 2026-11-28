/**
 * @file    lv_font_gbk.h
 * @brief   L3 抽象层：把 GBK 点阵字库包装成 LVGL 字体
 *
 * 为什么不用 LVGL 内置的 SOURCE_HAN_SANS_SC_16_CJK：
 *   它只有 1126 个汉字，且是日文/繁体混合子集（含営図塩國圍塊嗎嘛），
 *   简体常用字大量缺失 —— 「蓝」「牙」「设」「开」「关」「网」「态」全没有，
 *   屏上直接显示方块。这不是配置问题，是字集本身不够。
 *
 * 本模块复用工程里已有的 GBK 点阵字库（flash 独立分区 + mmap，零 RAM 驻留）：
 *   16x16 正格点黑 —— GB2312 6763 字全覆盖，另含 ASCII
 *   24x24 Noto Sans SC 二值化 —— GBK 扩展区补充
 * 好处是零新增 flash：字库本来就为旧手写 UI 烧在 assets 分区里。
 *
 * 实现要点：
 *   LVGL 9.3 的软件渲染只接受 A8 draw_buf（A1 原始位图会被当 A8 读而花屏），
 *   所以 get_glyph_bitmap 里把 1bpp 展开成 8bpp 写入调用方提供的 scratch buffer。
 *   单字形 256 像素，开销可忽略。
 */
#ifndef LV_FONT_GBK_H
#define LV_FONT_GBK_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 取一个 GBK 字体实例（按需惰性构造，重复调用返回同一实例）
 * @param size 16 或 24（与字库分区的两段对应）
 * @return 字体指针；size 不支持返回 NULL
 */
const lv_font_t *lv_font_gbk_get(int size);

#ifdef __cplusplus
}
#endif

#endif /* LV_FONT_GBK_H */
