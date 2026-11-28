/**
 * @file    assets_store.h
 * @brief   L3 中间件：assets 分区 A/B 槽位管理与远程资源更新写入器（P4-B）
 *
 * 资源换代策略（断电安全）：
 *   - 字库 / 底图各 A/B 双槽，新资源写入「非活动槽」→ SHA 全文校验通过后
 *     才切换 NVS 槽位指针（commit）→ 下次启动生效（mmap 常驻指针不换页）。
 *   - 任意时刻断电：槽位指针未切 = 旧资源完好；已切但新槽坏 = 读侧自愈回退
 *     （font_gbk / assets 的头校验失败时由 assets_store 复位指针重试）。
 *   - 版本单调：manifest 资产 ver 只增不减（NVS 持久化），防重放降级。
 *
 * 分区内布局（与 assets.c / font_gbk.c 约定一致）：
 *   0x000000  字库槽 A（0x290000）      0x2D0000  字库槽 B（0x290000）
 *   0x290000  底图槽 A（0x040000）      0x560000  底图槽 B（0x040000）
 *
 * 分层：仅允许 L3/L4/L5 调用；L2 一律经 assets_store_font_init_with_slot()
 * 间接使用（L2 不反向依赖 L3）。
 */
#ifndef ASSETS_STORE_H
#define ASSETS_STORE_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ASSET_KIND_FONT = 0,        /* 字库（font_gbk.bin，FNTB 段流） */
    ASSET_KIND_PETTA = 1,       /* 底图（petta 资产 bin，ASST 头 + RGB565） */
} asset_kind_t;

/* 当前生效槽的分区内偏移（NVS 槽位指针；NVS 无记录 = 槽 A，兼容历史布局） */
uint32_t assets_store_font_offset(void);
uint32_t assets_store_petta_offset(void);

/* 已生效资产版本（NVS 持久化，单调推进；无记录 = 0） */
uint32_t assets_store_version(asset_kind_t kind);

/* L5/L4 字库初始化统一入口：按槽位偏移初始化字库；坏槽自愈回 A 槽重试一次 */
esp_err_t assets_store_font_init_with_slot(void);

/* 远程更新流水线（单飞：OTA 任务串行调用，begin 后必须 feed→commit 或 abort）
 *   begin(kind, size)  选非活动槽、校验容量（不擦除）
 *   feed(data, len)    流式写入 + 4KB 懒擦除（顺序写，不可乱序）
 *   commit(kind, ver)  写完尾部页 → NVS 切槽位指针 + 记录版本（调用方已验 SHA）
 *   abort()            丢弃本次写入（旧槽不受影响） */
esp_err_t assets_store_update_begin(asset_kind_t kind, uint32_t size);
esp_err_t assets_store_update_feed(const uint8_t *data, size_t len);
esp_err_t assets_store_update_commit(asset_kind_t kind, uint32_t ver);
void assets_store_update_abort(void);

/* P4-B 断点续传（会话内）：
 *   pause()            传输类失败时保留现场：丢弃 <4KB 半页 RAM 缓冲，
 *                      job 保持 active、写入点回退到页界（续传从页界起）
 *   in_progress()      查询是否有 kind+size 匹配的保留现场；*flash_off 出写入点
 *   readback(off, ...) 回读已写区（OTA 侧重建 SHA-256 用） */
esp_err_t assets_store_update_pause(void);
bool assets_store_update_in_progress(asset_kind_t kind, uint32_t size,
                                     uint32_t *flash_off);
esp_err_t assets_store_update_readback(uint32_t off, uint8_t *buf, size_t len);

/* 读侧自愈：槽位指针回默认（A 槽）；由 font_gbk/assets 头校验失败时经
 * assets_store_font_init_with_slot() / petta 初始化路径间接调用 */
void assets_store_slot_reset(asset_kind_t kind);

#ifdef __cplusplus
}
#endif
#endif /* ASSETS_STORE_H */
