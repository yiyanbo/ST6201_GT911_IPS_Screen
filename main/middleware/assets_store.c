/**
 * @file    assets_store.c
 * @brief   L3 中间件：assets 分区 A/B 槽位管理与远程资源更新写入器实现（P4-B）
 *
 * 设计要点见 assets_store.h。写入采用 4KB 懒擦除：下载流式到达时逐页
 * 擦+写，把 2.7MB 级整体擦除（约 40~70s 独占）摊平到下载时段，同时天然
 * 形成喂狗节拍。全程只碰非活动槽，活动槽 mmap 指针自始至终不被扰动。
 */
#include "assets_store.h"
#include "font_gbk.h"

#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_partition.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* ---------------- 槽位布局（分区内偏移，与 assets.c/font_gbk.c 约定） -------- */

#define FONT_SLOT_SZ    0x290000u   /* 字库槽（现役字库 0x28C1EC，留增长余量） */
#define PETTA_SLOT_SZ   0x40000u    /* 底图槽（petta 资产 0x3FC10） */
#define FONT_A          0x000000u
#define FONT_B          0x2D0000u
#define PETTA_A         0x290000u
#define PETTA_B         0x560000u

#define AST_PAGE        4096u       /* 懒擦除粒度（flash 扇区） */

#define AST_NS          "veh"       /* 与 OTA/设计包 11 同命名空间 */
#define AST_KEY_FONT_SL "ast_font_sl"   /* u8 活动字库槽（0=A 1=B） */
#define AST_KEY_PETTA_SL    "ast_petta_sl"  /* u8 活动底图槽 */
#define AST_KEY_FONT_VER    "ast_font_ver"  /* u32 已生效字库版本 */
#define AST_KEY_PETTA_VER   "ast_petta_ver" /* u32 已生效底图版本 */

typedef struct {
    bool        active;             /* begin 成功后 true */
    asset_kind_t kind;
    uint32_t    base;               /* 目标槽分区内绝对偏移 */
    uint32_t    slot_sz;
    uint32_t    total;              /* begin 约定大小 */
    uint32_t    off;                /* 已收字节（槽内相对偏移） */
    uint32_t    erased_to;          /* 已擦除到的槽内相对偏移（页对齐） */
    const esp_partition_t *part;
    uint8_t     page[AST_PAGE];     /* 尾页缓冲 */
} ast_job_t;

static ast_job_t s_job;

/* ---------------- NVS 小助手（u8/u32） ---------------- */

static esp_err_t ast_nvs_u8(const char *key, uint8_t *val, bool wr)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(AST_NS, wr ? NVS_READWRITE : NVS_READONLY, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = wr ? nvs_set_u8(h, key, *val) : nvs_get_u8(h, key, val);
    if (wr && e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

static esp_err_t ast_nvs_u32(const char *key, uint32_t *val, bool wr)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(AST_NS, wr ? NVS_READWRITE : NVS_READONLY, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = wr ? nvs_set_u32(h, key, *val) : nvs_get_u32(h, key, val);
    if (wr && e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

/* ---------------- 槽位指针（NVS 缺省 = 槽 A，兼容历史布局） ---------------- */

static uint8_t active_slot(asset_kind_t kind)
{
    uint8_t sl = 0;
    const char *key = (kind == ASSET_KIND_FONT) ? AST_KEY_FONT_SL : AST_KEY_PETTA_SL;
    if (ast_nvs_u8(key, &sl, false) != ESP_OK) {
        sl = 0;
    }
    return (sl == 1) ? 1u : 0u;     /* 只认 0/1，其余按 0 兜底 */
}

static uint32_t slot_base(asset_kind_t kind, uint8_t slot)
{
    if (kind == ASSET_KIND_FONT) {
        return slot ? FONT_B : FONT_A;
    }
    return slot ? PETTA_B : PETTA_A;
}

static uint32_t slot_size(asset_kind_t kind)
{
    return (kind == ASSET_KIND_FONT) ? FONT_SLOT_SZ : PETTA_SLOT_SZ;
}

uint32_t assets_store_font_offset(void)
{
    return slot_base(ASSET_KIND_FONT, active_slot(ASSET_KIND_FONT));
}

uint32_t assets_store_petta_offset(void)
{
    return slot_base(ASSET_KIND_PETTA, active_slot(ASSET_KIND_PETTA));
}

uint32_t assets_store_version(asset_kind_t kind)
{
    uint32_t v = 0;
    const char *key = (kind == ASSET_KIND_FONT) ? AST_KEY_FONT_VER : AST_KEY_PETTA_VER;
    if (ast_nvs_u32(key, &v, false) != ESP_OK) {
        return 0;
    }
    return v;
}

void assets_store_slot_reset(asset_kind_t kind)
{
    uint8_t zero = 0;
    const char *key = (kind == ASSET_KIND_FONT) ? AST_KEY_FONT_SL : AST_KEY_PETTA_SL;
    if (ast_nvs_u8(key, &zero, true) == ESP_OK) {
        printf("[AST ] %s 槽位指针复位 -> A\n",
               kind == ASSET_KIND_FONT ? "字库" : "底图");
    }
}

/* ---------------- 字库按槽位初始化 + 坏槽自愈 ---------------- */

esp_err_t assets_store_font_init_with_slot(void)
{
    uint8_t sl = active_slot(ASSET_KIND_FONT);
    esp_err_t e = font_gbk_init_at(slot_base(ASSET_KIND_FONT, sl));
    if (e == ESP_OK) {
        return ESP_OK;
    }
    if (sl == 0) {
        return e;                   /* A 槽就是坏的，没有可退的 */
    }
    printf("[AST ] 字库 B 槽校验失败（%s），自愈回 A 槽\n", esp_err_to_name(e));
    assets_store_slot_reset(ASSET_KIND_FONT);
    return font_gbk_init_at(FONT_A);
}

/* ---------------- 远程更新流水线 ---------------- */

static const esp_partition_t *assets_partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                    ESP_PARTITION_SUBTYPE_ANY, "assets");
}

esp_err_t assets_store_update_begin(asset_kind_t kind, uint32_t size)
{
    if (s_job.active) {
        return ESP_ERR_INVALID_STATE;       /* 上一次未收尾 */
    }
    if (size == 0 || size > slot_size(kind)) {
        printf("[AST ] 资产 %u B 超槽 %u B\n",
               (unsigned)size, (unsigned)slot_size(kind));
        return ESP_ERR_INVALID_SIZE;
    }
    const esp_partition_t *part = assets_partition();
    if (!part) {
        printf("[AST ] assets 分区不存在\n");
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t cur = active_slot(kind);
    uint8_t tgt = (uint8_t)(cur ^ 1u);
    memset(&s_job, 0, sizeof(s_job));
    s_job.active  = true;
    s_job.kind    = kind;
    s_job.base    = slot_base(kind, tgt);
    s_job.slot_sz = slot_size(kind);
    s_job.total   = size;
    s_job.part    = part;
    printf("[AST ] %s 更新开始：写 %c 槽 @0x%06x（%u B，现役 %c 槽不动）\n",
           kind == ASSET_KIND_FONT ? "字库" : "底图",
           tgt ? 'B' : 'A', (unsigned)(part->address + s_job.base),
           (unsigned)size, cur ? 'B' : 'A');
    return ESP_OK;
}

/* 擦除覆盖 [from, to) 的页并推进 erased_to（槽内相对偏移，页对齐入参） */
static esp_err_t ast_ensure_erased(uint32_t to)
{
    while (s_job.erased_to < to) {
        esp_err_t e = esp_partition_erase_range(s_job.part,
                                                s_job.base + s_job.erased_to,
                                                AST_PAGE);
        if (e != ESP_OK) {
            printf("[AST ] 擦除 FAIL @0x%06x: %s\n",
                   (unsigned)(s_job.base + s_job.erased_to),
                   esp_err_to_name(e));
            return e;
        }
        s_job.erased_to += AST_PAGE;
        vTaskDelay(1);                  /* 4KB 擦 ~60ms，逐页让出 CPU */
    }
    return ESP_OK;
}

/* 写满一个页（erase → write） */
static esp_err_t ast_write_page(const uint8_t *src, uint32_t rel_off)
{
    esp_err_t e = ast_ensure_erased(rel_off + AST_PAGE);
    if (e != ESP_OK) {
        return e;
    }
    e = esp_partition_write(s_job.part, s_job.base + rel_off, src, AST_PAGE);
    if (e != ESP_OK) {
        printf("[AST ] 写入 FAIL @0x%06x: %s\n",
               (unsigned)(s_job.base + rel_off), esp_err_to_name(e));
    }
    return e;
}

esp_err_t assets_store_update_feed(const uint8_t *data, size_t len)
{
    if (!s_job.active) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t off = s_job.off;
    while (len > 0) {
        uint32_t in_page = off % AST_PAGE;
        if (in_page == 0) {
            if (len >= AST_PAGE) {              /* 整页直写 */
                esp_err_t e = ast_write_page(data, off);
                if (e != ESP_OK) {
                    return e;
                }
                data += AST_PAGE;
                len  -= AST_PAGE;
                off  += AST_PAGE;
            } else {                            /* 尾页暂存 */
                memcpy(s_job.page, data, len);
                off += (uint32_t)len;
                len  = 0;
            }
        } else {
            size_t need  = AST_PAGE - in_page;  /* 补齐当前半页 */
            size_t take  = (len < need) ? len : need;
            memcpy(s_job.page + in_page, data, take);
            data += take;
            len  -= take;
            off  += (uint32_t)take;
            if (off % AST_PAGE == 0) {          /* 半页凑满 → 落盘 */
                esp_err_t e = ast_write_page(s_job.page, off - AST_PAGE);
                if (e != ESP_OK) {
                    return e;
                }
            }
        }
        if (off > s_job.total) {
            printf("[AST ] 超收（%u > 约定 %u B）\n",
                   (unsigned)off, (unsigned)s_job.total);
            return ESP_ERR_INVALID_SIZE;
        }
    }
    s_job.off = off;
    return ESP_OK;
}

esp_err_t assets_store_update_commit(asset_kind_t kind, uint32_t ver)
{
    if (!s_job.active || s_job.kind != kind) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t e = ESP_OK;
    if (s_job.off % AST_PAGE != 0) {            /* 落尾页 */
        e = ast_write_page(s_job.page, s_job.off - (s_job.off % AST_PAGE));
    }
    if (e == ESP_OK && s_job.off != s_job.total) {
        printf("[AST ] 收到 %u B != 约定 %u B\n",
               (unsigned)s_job.off, (unsigned)s_job.total);
        e = ESP_ERR_INVALID_SIZE;
    }
    if (e != ESP_OK) {
        return e;
    }
    /* 指针与版本一起提交（NVS 各自 commit，先槽位后版本；读侧有自愈兜底） */
    uint8_t tgt = (uint8_t)(active_slot(kind) ^ 1u);
    uint8_t sl  = tgt;
    const char *k_sl  = (kind == ASSET_KIND_FONT) ? AST_KEY_FONT_SL : AST_KEY_PETTA_SL;
    const char *k_ver = (kind == ASSET_KIND_FONT) ? AST_KEY_FONT_VER : AST_KEY_PETTA_VER;
    e = ast_nvs_u8(k_sl, &sl, true);
    if (e == ESP_OK) {
        uint32_t v = ver;
        e = ast_nvs_u32(k_ver, &v, true);
    }
    if (e != ESP_OK) {
        printf("[AST ] NVS 提交 FAIL: %s（新槽已写好，重启后可重试 commit）\n",
               esp_err_to_name(e));
        return e;
    }
    printf("[AST ] %s commit：槽 %c 生效，版本 -> %u（下次启动加载）\n",
           kind == ASSET_KIND_FONT ? "字库" : "底图",
           tgt ? 'B' : 'A', (unsigned)ver);
    s_job.active = false;
    return ESP_OK;
}

void assets_store_update_abort(void)
{
    if (s_job.active) {
        printf("[AST ] 更新中止（%c 槽半成品弃用，现役槽不受影响）\n",
               active_slot(s_job.kind) ? 'A' : 'B');
        memset(&s_job, 0, sizeof(s_job));
    }
}

/* P4-B 断点续传：传输类失败保留现场。只丢 <4KB 半页 RAM 缓冲（续传从页界
 * 重取），flash 已写数据与懒擦除指针原样保留；job 保持 active。 */
esp_err_t assets_store_update_pause(void)
{
    if (!s_job.active) {
        return ESP_OK;
    }
    uint32_t pg = s_job.off - (s_job.off % AST_PAGE);
    if (pg != s_job.off) {
        printf("[AST ] 断点保留 @%u B（丢弃 %u B 半页缓冲，续传从页界起）\n",
               (unsigned)pg, (unsigned)(s_job.off - pg));
        s_job.off = pg;
    } else {
        printf("[AST ] 断点保留 @%u B（页界）\n", (unsigned)pg);
    }
    return ESP_OK;
}

bool assets_store_update_in_progress(asset_kind_t kind, uint32_t size,
                                     uint32_t *flash_off)
{
    if (!s_job.active || s_job.kind != kind || s_job.total != size) {
        return false;
    }
    if (flash_off) {
        *flash_off = s_job.off;
    }
    return true;
}

esp_err_t assets_store_update_readback(uint32_t off, uint8_t *buf, size_t len)
{
    if (!s_job.active) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_partition_read(s_job.part, s_job.base + off, buf, len);
}
