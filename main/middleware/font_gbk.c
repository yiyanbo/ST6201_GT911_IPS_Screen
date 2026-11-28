/**
 * @file    font_gbk.c
 * @brief   中间层：GBK 点阵字库读取（见 font_gbk.h）
 *
 * 为什么用 mmap 而不是读到 RAM：字库 2.55MB，PSRAM 虽放得下，但每次开机
 * 拷贝纯属浪费；S3 的外部 flash 映射窗口足够大，cache 命中后访问与 RAM 同量级。
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_partition.h"

#include "font_gbk.h"

#define SEG24_OFFSET   0x100000u    /* 24x24 段在分区内的偏移（与生成器约定） */

typedef struct {
    const uint8_t  *map;            /* 段头（FNTB）虚拟地址 */
    const uint32_t *pages;          /* 页索引表 */
    const uint8_t  *data;           /* 页数据起点 */
    uint32_t        count;
    uint32_t        data_size;
    uint16_t        page_count;
    uint8_t         page_shift;
    uint8_t         w, h, bpr;
    uint8_t         gsize;          /* 单字形字节数 = bpr * h */
} font_seg_t;

static font_seg_t s_seg[2];         /* [0]=16x16  [1]=24x24 */
static bool s_ready = false;

static inline uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 解析一个 FNTB 段头；成功时填充 seg */
static esp_err_t load_seg(const uint8_t *base, font_seg_t *seg)
{
    if (memcmp(base, "FNTB", 4) != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    uint16_t hdr_size = rd16(base + 6);
    if (hdr_size < 32) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(seg, 0, sizeof(*seg));
    seg->map        = base;         /* 有效性标记，查形前会判空 */
    seg->count      = rd32(base + 8);
    seg->w          = base[12];
    seg->h          = base[13];
    seg->bpr        = base[14];
    seg->page_shift = base[15];
    seg->page_count = rd16(base + 16);
    seg->data_size  = rd32(base + 24);
    seg->gsize      = (uint8_t)(seg->bpr * seg->h);

    if (seg->w == 0 || seg->w > 32 || seg->h == 0 || seg->h > 32 ||
        seg->page_shift == 0 || seg->page_shift > 15 || seg->page_count == 0 ||
        seg->count == 0) {
        return ESP_ERR_INVALID_SIZE;
    }

    seg->pages = (const uint32_t *)(base + hdr_size);
    seg->data  = base + hdr_size + (uint32_t)seg->page_count * 4;
    return ESP_OK;
}

esp_err_t font_gbk_init_at(uint32_t base_offset)
{
    if (s_ready) {
        return ESP_OK;
    }

    /* P0 分区表切换（2026-11-19）：旧 font(fat) 分区并入了 assets(自定义子类型)，
     * 先按旧标签找，找不到再按新标签、忽略子类型找，两个布局都兼容 */
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_DATA_FAT, "font");
    if (!part) {
        part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                        ESP_PARTITION_SUBTYPE_ANY, "assets");
    }
    if (!part) {
        return ESP_ERR_NOT_FOUND;
    }

    const void *ptr = NULL;
    esp_partition_mmap_handle_t handle;
    esp_err_t err = esp_partition_mmap(part, 0, part->size,
                                       ESP_PARTITION_MMAP_DATA,
                                       &ptr, &handle);
    if (err != ESP_OK) {
        return err;
    }
    (void)handle;                   /* 映射随分区存在，常驻不解除 */

    /* base_offset = 字库槽位（P4-B A/B 双槽，见 assets_store.h）；槽内段布局不变 */
    const uint8_t *base = (const uint8_t *)ptr + base_offset;

    err = load_seg(base, &s_seg[0]);
    if (err != ESP_OK) {
        printf("[FONT] 16x16 段校验失败: %s —— 分区 %s@0x%06x 首字节不是 FNTB，"
               "字库未烧入（应烧 .workbuddy/font_gbk.bin 到该地址）\n",
               esp_err_to_name(err), part->label, (unsigned)part->address);
        return err;
    }
    if (SEG24_OFFSET + 32 <= part->size) {
        err = load_seg(base + SEG24_OFFSET, &s_seg[1]);
        if (err != ESP_OK) {
            printf("[FONT] 24x24 段校验失败: %s（仅 16x16 可用）\n",
                   esp_err_to_name(err));
        }
    }

    s_ready = true;

    /* 自检：查一个常用字。头解析成功不代表查形正确（索引/数据指针错位时
     * 只有真正查一次才暴露），提前在日志里吼一声，别等屏幕上全是问号 */
    const uint8_t *probe = NULL;
    bool probe_ok = font_gbk_glyph(0x4E2D /* 中 */, 16, &probe)
                 && font_gbk_glyph(0x4E2D, 24, &probe);

    printf("[FONT] ready: 16x16 %u 字, 24x24 %u 字, 分区 %s @0x%06x+%06x (%u KB) 自检%s\n",
           (unsigned)s_seg[0].count, (unsigned)s_seg[1].count,
           part->label, (unsigned)part->address, (unsigned)base_offset,
           (unsigned)(part->size / 1024),
           probe_ok ? "OK" : "失败(查不到'中')");
    return ESP_OK;
}

bool font_gbk_ready(void)
{
    return s_ready;
}

bool font_gbk_glyph(uint32_t code, int size, const uint8_t **out)
{
    if (!s_ready || code > 0xFFFF || !out) {
        return false;
    }
    font_seg_t *seg = (size >= 24) ? &s_seg[1] : &s_seg[0];
    if (!seg->map || !seg->count) {
        return false;
    }

    uint32_t off = rd32((const uint8_t *)&seg->pages[code >> seg->page_shift]);
    if (off == 0xFFFFFFFFu) {
        return false;                       /* 空页 */
    }

    const uint8_t *p   = seg->data + off;
    const uint8_t *end = seg->data + seg->data_size;
    while (p + 2 <= end) {
        uint16_t c = rd16(p);
        if (c == code) {
            *out = p + 2;
            return true;
        }
        if (c > code) {
            return false;                   /* 页内升序，越过即无 */
        }
        p += 2u + seg->gsize;
    }
    return false;
}
