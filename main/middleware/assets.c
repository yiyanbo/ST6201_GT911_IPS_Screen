/**
 * @file    assets.c
 * @brief   L2 中间层：静态资源访问器实现
 *
 * 本文件是全工程唯一允许包含生成资源头的源文件（理由见 assets.h）。
 *
 * petta 底图外移（P4-A 瘦身第 1 项，#36 采纳方案）：
 *   底图从编译内嵌（255KB rodata）改为 assets 分区 mmap 直读——
 *   flash cache 零拷贝、零 PSRAM、零启动拷贝；头校验失败时降级
 *   纯色背景（PSRAM 兜底缓冲），保证不黑屏。
 *   资产 bin 由 .workbuddy/gen_petta_asset.py 生成并烧录到
 *   assets 基址 0x625000 + 0x290000（分区内偏移 PETTA_OFFSET）。
 */
#include "assets.h"
#include "assets_store.h"
#include "lcd_sprite_heart.h"

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_heap_caps.h"

/* ---------------- petta 底图（assets 分区资产） ---------------- */

#define PETTA_W          480        /* 与 gen_petta_asset.py / gen_image_asset.py 约定 */
#define PETTA_H          272
#define PETTA_PIXELS     (PETTA_W * PETTA_H)
#define PETTA_PAYLOAD    (PETTA_PIXELS * 2)     /* RGB565 小端 = 261,120 B */

#define ASSET_HDR_SIZE   16
#define ASSET_MAGIC      0x54535341u    /* 'ASST' 小端 */
#define ASSET_VERSION    1u

/* P4-B：底图 A/B 双槽（布局权威定义在 assets_store.h/.c，此处仅 A 槽常量
 * 供自愈比较；实际偏移一律经 assets_store_petta_offset() 查询） */
#define PETTA_A          0x290000u

/* 降级纯色背景：深灰蓝 RGB565（与暗色主题协调） */
#define PETTA_FALLBACK_COLOR  0x2124u

typedef struct {
    bool               ready;
    bool               validated;       /* 头校验通过（mmap 真数据在用） */
    const uint16_t    *pixels;          /* mmap 直读指针或 PSRAM 兜底缓冲 */
    esp_partition_mmap_handle_t handle;
} petta_ctx_t;

static petta_ctx_t s_petta;

/* 头字段小端读取（mmap 后按字节访问，字节序显式处理不依赖宿主） */
static inline uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 单次尝试：mmap off 处资产并做头校验；成功填充 s_petta 返回 true */
static bool petta_try_at(const esp_partition_t *part, uint32_t off)
{
    const uint8_t *raw = NULL;
    esp_partition_mmap_handle_t handle;
    esp_err_t err = esp_partition_mmap(part, off,
                                       ASSET_HDR_SIZE + PETTA_PAYLOAD,
                                       ESP_PARTITION_MMAP_DATA,
                                       (const void **)&raw, &handle);
    if (err != ESP_OK) {
        return false;
    }
    /* 头校验：magic / version / length / CRC32（与 zlib.crc32 同族） */
    if (le32(raw + 0) != ASSET_MAGIC ||
        le32(raw + 4) != ASSET_VERSION ||
        le32(raw + 8) != PETTA_PAYLOAD ||
        esp_rom_crc32_le(0, raw + ASSET_HDR_SIZE, PETTA_PAYLOAD) != le32(raw + 12)) {
        esp_partition_munmap(handle);       /* 坏数据：立即解除映射 */
        return false;
    }
    s_petta.pixels   = (const uint16_t *)(raw + ASSET_HDR_SIZE);
    s_petta.handle   = handle;
    s_petta.validated = true;
    return true;
}

/* 首次调用时初始化：mmap + 头校验；失败走 PSRAM 纯色兜底 */
static void petta_lazy_init(void)
{
    if (s_petta.ready) {
        return;
    }
    s_petta.ready = true;               /* 只走一次，无论成败 */

    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                 ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (part != NULL && petta_try_at(part, assets_store_petta_offset())) {
        return;
    }
    /* P4-B 坏槽自愈：槽位非 A 时复位指针重试一次（A 槽坏 = 历史布局本身坏） */
    if (part != NULL && assets_store_petta_offset() != PETTA_A) {
        printf("[AST ] 底图槽校验失败，自愈回 A 槽\n");
        assets_store_slot_reset(ASSET_KIND_PETTA);
        if (petta_try_at(part, PETTA_A)) {
            return;
        }
    }

    /* 两槽都不可用：走 PSRAM 纯色兜底（255KB，PSRAM 8MB 下不会失败） */
    s_petta.pixels = heap_caps_malloc(PETTA_PAYLOAD, MALLOC_CAP_SPIRAM);
    if (s_petta.pixels != NULL) {
        for (uint32_t i = 0; i < PETTA_PIXELS; i++) {
            ((uint16_t *)s_petta.pixels)[i] = PETTA_FALLBACK_COLOR;
        }
    }
    /* 兜底都失败时 pixels 为 NULL——下游 fb_blit_image / ui_layer 均已判空，
     * 屏幕显示黑帧但不崩溃（PSRAM 8MB 下 255KB 分配实际不会失败） */
}

const uint16_t *assets_base_image(int *w, int *h, int *stride)
{
    petta_lazy_init();
    if (w)      { *w = PETTA_W; }
    if (h)      { *h = PETTA_H; }
    if (stride) { *stride = PETTA_W; }
    return s_petta.pixels;
}

bool assets_base_ok(void)
{
    petta_lazy_init();
    return s_petta.validated;
}

/* ---------------- 爱心精灵（仍编译内嵌，2.7KB 不值得外移） ---------------- */

const uint16_t *assets_heart(int *w, int *h)
{
    if (w) { *w = LCD_SPRITE_HEART_W; }
    if (h) { *h = LCD_SPRITE_HEART_HEIGHT; }
    return k_sprite_heart;
}
