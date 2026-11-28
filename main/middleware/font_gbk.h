/**
 * @file    font_gbk.h
 * @brief   GBK 点阵字库读取（flash 独立分区 + mmap，零 RAM 驻留）
 *
 * 字库二进制由 .workbuddy/gen_font_lib.py 生成：
 *   16x16 = 正格点黑16（OFL 1.1，GB2312 全覆盖，缺字用 Noto Sans SC 补）
 *   24x24 = Noto Sans SC 24px 二值化（OFL 1.1，GBK 全覆盖）
 * 两段各自带 FNTB 头，16x16 位于分区偏移 0，24x24 位于偏移 0x100000。
 *
 * 查询 O(1) 页索引 + 页内线性（每页最多 256 码点），映射区直接返回
 * 字形指针，不发生拷贝。初始化失败只降级为无中文，不影响其余功能。
 */
#ifndef FONT_GBK_H
#define FONT_GBK_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 找分区 + 映射 + 校验头。可重复调用（幂等）。
 *  base_offset：字库在 assets 分区内的偏移（A/B 槽位，见 assets_store.h）；
 *  传 0 = 分区头（历史布局）。 */
esp_err_t font_gbk_init_at(uint32_t base_offset);

/** 字库是否已就绪 */
bool font_gbk_ready(void);

/**
 * 取一个字符的点阵。
 *
 * @param code  Unicode 码点（BMP）
 * @param size  16 或 24
 * @param out   成功时指向映射区内的字形位图，行优先，每行 (size+7)/8 字节，
 *              MSB = 第 0 列；指针随映射存活，无需释放
 * @return 找到 true；缺字 / 未初始化 / size 不支持 false
 */
bool font_gbk_glyph(uint32_t code, int size, const uint8_t **out);

#ifdef __cplusplus
}
#endif

#endif /* FONT_GBK_H */
