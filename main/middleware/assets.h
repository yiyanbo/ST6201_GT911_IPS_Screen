/**
 * @file    assets.h
 * @brief   L2 中间层：静态资源访问器（底图 / 精灵）
 *
 * 为什么需要这一层：
 *   gen_image_asset.py / gen_sprite_heart.py 生成的头文件里是
 *   `static const uint16_t arr[]`，**每个包含它的 .c 都会生成一份独立副本**。
 *   底图是 255KB，一旦两个源文件包含它，flash 里就有两份。
 *
 *   所以全工程只有 assets.c 允许包含生成头，其他模块一律通过本接口取指针。
 *   将来接 LVGL 时，把这里换成 lv_img_dsc_t 即可，上层不动。
 */
#ifndef ASSETS_H
#define ASSETS_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 底图（480x272，主机字节序 RGB565，存放于 flash rodata） */
const uint16_t *assets_base_image(int *w, int *h, int *stride);

/** @brief 底图分区资产校验是否通过（OTA TRIAL 自检「assets CRC」硬项判据；
 *         首次调用会触发懒加载校验。false = 降级纯色兜底在用） */
bool assets_base_ok(void);

/** 16x16 爱心精灵（0x0000 为透明色，精灵内无纯黑像素） */
const uint16_t *assets_heart(int *w, int *h);

#ifdef __cplusplus
}
#endif

#endif /* ASSETS_H */
