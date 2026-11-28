/**
 * @file    wifi_config.c
 * @brief   L2 中间层：WiFi 凭证持久化实现（4 组，最近使用优先）
 *
 * 一致性策略：
 *   - RAM 里常驻一份 s_slots[] 作为唯一读源，NVS 只在写时碰
 *   - **写者唯一**：save/clear 只由 radio 任务调用，所以组装新顺序时
 *     可以直接读 s_slots 而不用持锁
 *   - RAM 的替换用 portMUX 临界区一次性 memcpy 上交（4 组共 392 B，
 *     两个任务并发读时不会看到"新 ssid 配旧密码"的撕裂态）
 *   - NVS I/O 一律在临界区之外，避免长时间关中断
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "wifi_config.h"

#define WIFI_CFG_NS   "wificfg"
#define K_SSID_V1     "ssid"          /* v1 单组，仅迁移用 */
#define K_PASS_V1     "pass"

typedef struct {
    char ssid[WIFI_CFG_SSID_MAX];
    char pass[WIFI_CFG_PASS_MAX];
} cfg_slot_t;

static cfg_slot_t   s_slots[WIFI_CFG_MAX];
static int          s_n;              /* 有效组数，s_slots[0] 为最近使用 */
static bool         s_loaded;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* NVS 只初始化一次。radio_service 也会调 nvs_flash_init，两者都幂等，
 * 但擦除分支必须只走一次，所以这里用标志锁住。 */
static bool s_nvs_ready;

static bool ensure_nvs(void)
{
    if (s_nvs_ready) {
        return true;
    }
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    s_nvs_ready = (err == ESP_OK);
    if (!s_nvs_ready) {
        printf("[WIFICFG] nvs_flash_init FAILED: %s\n", esp_err_to_name(err));
    }
    return s_nvs_ready;
}

/** 生成槽位键："ssid2" / "pass2"（NVS key 上限 15 字符，够） */
static void slot_key(char *buf, size_t len, const char *prefix, int i)
{
    snprintf(buf, len, "%s%d", prefix, i);
}

/**
 * @brief 定长字段安全拷贝（截断 + 必带终止符）
 *
 * 不用 strncpy：源长度可能正好等于目标长度-1，gcc 会以
 * -Wstringop-truncation（本项目开了 -Werror）拒绝编译。
 */
static void copy_str(char *dst, size_t dst_len, const char *src)
{
    if (dst == NULL || dst_len == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n > dst_len - 1) {
        n = dst_len - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* ---------------- NVS 读写 ---------------- */

/**
 * @brief 读出全部槽位（跳过空槽，允许中间断档）
 * @return 有效组数；out 中按 NVS 槽位顺序排列
 */
static int nvs_read_all(cfg_slot_t *out)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_CFG_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;                     /* namespace 还没建过 = 没存过 */
    }

    int n = 0;
    for (int i = 0; i < WIFI_CFG_MAX; i++) {
        char   k[12];
        size_t len;

        slot_key(k, sizeof(k), "ssid", i);
        len = sizeof(out[n].ssid);
        if (nvs_get_str(h, k, out[n].ssid, &len) != ESP_OK || out[n].ssid[0] == '\0') {
            continue;
        }

        slot_key(k, sizeof(k), "pass", i);
        len = sizeof(out[n].pass);
        if (nvs_get_str(h, k, out[n].pass, &len) != ESP_OK) {
            out[n].pass[0] = '\0';    /* 有 ssid 无 pass：当开放网络 */
        }
        n++;
    }
    nvs_close(h);
    return n;
}

/** @brief 全量重写槽位；超出 n 的旧键删掉，避免遗留脏数据 */
static esp_err_t nvs_write_all(const cfg_slot_t *arr, int n)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_CFG_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    char k[12];
    for (int i = 0; i < WIFI_CFG_MAX && err == ESP_OK; i++) {
        if (i < n) {
            slot_key(k, sizeof(k), "ssid", i);
            err = nvs_set_str(h, k, arr[i].ssid);
            if (err == ESP_OK) {
                slot_key(k, sizeof(k), "pass", i);
                err = nvs_set_str(h, k, arr[i].pass);
            }
        } else {
            slot_key(k, sizeof(k), "ssid", i);
            (void)nvs_erase_key(h, k);   /* 本来就没有会返回 NOT_FOUND，忽略 */
            slot_key(k, sizeof(k), "pass", i);
            (void)nvs_erase_key(h, k);
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/**
 * @brief 旧版单组凭证迁移到 slot0
 *
 * 幂等：旧键迁移后即被删除，之后每次进这里只是多一次 get（返回 NOT_FOUND）。
 * 设备已升级过一次、旧键已不存在时不会破坏现有 slot0。
 */
static void migrate_v1(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_CFG_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }

    char   ssid[WIFI_CFG_SSID_MAX];
    size_t len = sizeof(ssid);
    if (nvs_get_str(h, K_SSID_V1, ssid, &len) != ESP_OK || ssid[0] == '\0') {
        nvs_close(h);
        return;
    }

    char pass[WIFI_CFG_PASS_MAX];
    len = sizeof(pass);
    if (nvs_get_str(h, K_PASS_V1, pass, &len) != ESP_OK) {
        pass[0] = '\0';
    }

    esp_err_t err = ESP_OK;
    char      k[12];
    char      exist[WIFI_CFG_SSID_MAX];
    size_t    elen = sizeof(exist);

    /* 已经有 slot0 就不覆盖（正常不会同时存在，防手改 NVS 后的怪状态） */
    slot_key(k, sizeof(k), "ssid", 0);
    if (nvs_get_str(h, k, exist, &elen) != ESP_OK) {
        err = nvs_set_str(h, k, ssid);
        slot_key(k, sizeof(k), "pass", 0);
        if (err == ESP_OK) {
            err = nvs_set_str(h, k, pass);
        }
    }
    if (err == ESP_OK) {
        (void)nvs_erase_key(h, K_SSID_V1);
        (void)nvs_erase_key(h, K_PASS_V1);
        err = nvs_commit(h);
    }
    printf("[WIFICFG] 迁移旧凭证 \"%s\" -> slot0 (%s)\n", ssid, esp_err_to_name(err));
    nvs_close(h);
}

/* ---------------- RAM 缓存加载 ---------------- */

static void slots_ensure(void)
{
    portENTER_CRITICAL(&s_mux);
    bool loaded = s_loaded;
    portEXIT_CRITICAL(&s_mux);
    if (loaded) {
        return;
    }
    if (!ensure_nvs()) {
        return;
    }

    migrate_v1();                     /* 必须在读之前，否则读不到迁移结果 */

    cfg_slot_t tmp[WIFI_CFG_MAX];      /* 392 B，各调用方栈都够 */
    memset(tmp, 0, sizeof(tmp));
    int n = nvs_read_all(tmp);

    portENTER_CRITICAL(&s_mux);
    if (!s_loaded) {                  /* 并发首次加载：谁先到谁生效，数据一致 */
        memcpy(s_slots, tmp, sizeof(s_slots));
        s_n      = n;
        s_loaded = true;
    }
    portEXIT_CRITICAL(&s_mux);
}

/* ---------------- 公共 API ---------------- */

bool wifi_config_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    if (!ssid || ssid_len == 0) {
        return false;
    }
    ssid[0] = '\0';
    if (pass && pass_len > 0) {
        pass[0] = '\0';
    }

    slots_ensure();
    if (s_n <= 0) {
        return false;
    }

    copy_str(ssid, ssid_len, s_slots[0].ssid);
    if (pass && pass_len > 0) {
        copy_str(pass, pass_len, s_slots[0].pass);
    }
    return ssid[0] != '\0';}

esp_err_t wifi_config_save(const char *ssid, const char *pass)
{
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    slots_ensure();
    if (!s_loaded) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 组装新顺序：目标放首位（同 SSID 覆盖密码），其余保持原相对次序。
     * 写者唯一，读 s_slots 不必持锁。 */
    cfg_slot_t tmp[WIFI_CFG_MAX];
    memset(tmp, 0, sizeof(tmp));
    copy_str(tmp[0].ssid, sizeof(tmp[0].ssid), ssid);
    copy_str(tmp[0].pass, sizeof(tmp[0].pass), pass ? pass : "");

    int n = 1;
    for (int i = 0; i < s_n && n < WIFI_CFG_MAX; i++) {
        if (strncmp(s_slots[i].ssid, ssid, WIFI_CFG_SSID_MAX) == 0) {
            continue;                 /* 同 SSID 的旧条目丢弃，用新密码那份 */
        }
        tmp[n++] = s_slots[i];        /* 满 4 组时最末一条自然被挤出 */
    }

    esp_err_t err = nvs_write_all(tmp, n);
    if (err != ESP_OK) {
        printf("[WIFICFG] 写入 FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    portENTER_CRITICAL(&s_mux);
    memcpy(s_slots, tmp, sizeof(s_slots));
    s_n = n;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

esp_err_t wifi_config_clear(void)
{
    if (!ensure_nvs()) {
        return ESP_ERR_INVALID_STATE;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_CFG_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;                 /* 没建过 = 已经是空的 */
    }

    portENTER_CRITICAL(&s_mux);
    memset(s_slots, 0, sizeof(s_slots));
    s_n      = 0;
    s_loaded = true;                  /* 已同步为空，别再回读 NVS */
    portEXIT_CRITICAL(&s_mux);
    return err;
}

bool wifi_config_has_saved(void)
{
    char ssid[WIFI_CFG_SSID_MAX];
    return wifi_config_load(ssid, sizeof(ssid), NULL, 0);
}

int wifi_config_count(void)
{
    slots_ensure();
    return s_n;
}

bool wifi_config_has(const char *ssid)
{
    return wifi_config_password_of(ssid, NULL, 0);
}

bool wifi_config_password_of(const char *ssid, char *pass, size_t pass_len)
{
    if (!ssid || ssid[0] == '\0') {
        return false;
    }
    slots_ensure();
    for (int i = 0; i < s_n; i++) {
        if (strncmp(s_slots[i].ssid, ssid, WIFI_CFG_SSID_MAX) != 0) {
            continue;
        }
        if (pass && pass_len > 0) {
            copy_str(pass, pass_len, s_slots[i].pass);
        }
        return true;
    }
    if (pass && pass_len > 0) {
        pass[0] = '\0';
    }
    return false;
}
