/**
 * @file    ota_service.c
 * @brief   L3 中间件：双分区 OTA 服务（06§5 + #34 状态机 + #38 七项补充）
 *
 * 状态机（#34 表，TRIAL 判据按 #38 修正）：
 *   IDLE → CHECK → DOWNLOAD → VERIFY → PENDING_REBOOT → (重启) → TRIAL
 *   → VALID / (回滚) ；失败进 FAILED（退避 5m→30m→6h）；连续版本失败 ≥3 → BLOCKED。
 *
 * #38 七项落实位置：
 *   1. 任务栈 10240（HTTP 在本任务跑）            —— ota_task 创建处
 *   2. 堆预检 ≥60KB                              —— download_do() 入口
 *   3. WiFi PS 关闭/恢复                          —— download_do()
 *   4. esp_ota_begin 预擦前先 publish 让 UI 先渲染 —— download_do()
 *   5. 射频互斥收口 radio_service_acquire/release —— check/download
 *   6. pending 版本判定「新固件没起来」→ fail+1   —— boot_bookkeeping()
 *   7. manifest 固定缓冲解析 + Content-Length 校验 —— manifest_parse/http_get
 *
 * 层级纪律：本文件在 L3，不碰 L4（lvgl_port）。「屏首帧 ACK」经
 * ota_service_set_screen_ready_fn() 由 L5（main.c）注册回调注入。
 *
 * P4-A 简化（有意的偏离，已在 #37/#38 记录）：
 *   - HTTP 无 TLS（P4-B 上）；验签+SHA 已保证镜像层安全
 *   - 分块 CRC 重试未做（TCP 校验和 + 全文 SHA-256 覆盖完整性；失败整轮退避重试）
 *   - 同版本 24h 静默仅本次开机会话内有效（跨机静默 P4-B 随断点续传一起做）
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_rom_crc.h"
#include "psa/crypto.h"

#include "app_config.h"
#include "ipc_bus.h"
#include "radio_service.h"
#include "icm42670.h"
#include "assets.h"
#include "assets_store.h"   /* P4-B：资源 A/B 槽位 + 流式写入器 */
#include "ota_service.h"
#include "ota_pubkey.h"
#include "ota_ca_cert.h"    /* P4-B：HTTPS 证书固定 CA（gen-certs 生成） */

#if OTA_ENABLE

/* ================= 常量 ================= */

#define OTA_TASK_STACK      10240       /* #38-1：HTTP+PSA 在本任务跑 */
#define OTA_TASK_PRIO       10          /* 低于 tskComm(14)，秒级事务可延后 */
#define OTA_HEAP_MIN        (60u*1024u) /* #38-2：进 DOWNLOAD 前内部堆预检 */
#define OTA_RECV_TIMEOUT_MS 15000       /* 单次收包超时（#34 表） */
#define OTA_TOTAL_BUDGET_MS (8u*60u*1000u)  /* 单轮下载总预算（#34 表） */
#define OTA_TRIAL_DEADLINE  10000       /* TRIAL 硬项窗口 10s（#34 表） */
#define OTA_MANIFEST_MAX    2048        /* #38-7：manifest 固定上限 */
#define OTA_CHUNK           4096        /* 下载分块 */

#define OTA_NS              "veh"       /* 设计包 11 key 同命名空间 */
#define OTA_KEY_FAIL        "ota_fail"      /* u8 连续失败计数（06§5.5） */
#define OTA_KEY_BLK         "ota_blk"       /* u8 BLOCKED 标志（dev_cfg 位简化版） */
#define OTA_KEY_BLKVER      "ota_blkver"    /* str 进 BLOCKED 时的版本（USB 刷新解锁判据 #44） */
#define OTA_KEY_SECVER      "ota_secver"    /* u32 security version（P4-B 反升档单调值） */
#define OTA_KEY_PENDVER     "ota_pendver"   /* str 已切槽待验证版本（#38-6） */
#define OTA_KEY_MINVER      "ota_minver"    /* str 单调最低版本（防重放，#32 P0） */
#define OTA_PENDVER_MAX     24

/* 轮询周期 */
#if OTA_TEST_MODE
#define OTA_POLL_MS         (60u*1000u)     /* 测试期 60s */
#else
#define OTA_POLL_MS         OTA_POLL_PROD_MS
#endif

/* ================= 状态 ================= */

static ota_state_t s_state  = OTA_ST_IDLE;
static ota_err_t   s_err    = OTA_ERR_NONE;
static TaskHandle_t s_task;
static volatile bool s_quit;
static volatile bool s_kick;        /* P4-B：外部立即检查请求（ota_service_kick） */

/* 屏首帧判据回调（L5 注入，#38 修正案） */
static bool (*s_screen_ready)(void);

/* 失败退避序列（#38：5m→30m→6h） */
static const uint32_t s_backoff_ms[] = {
    5u*60u*1000u, 30u*60u*1000u, OTA_POLL_PROD_MS
};

/* ================= 对外小接口 ================= */

void ota_service_set_screen_ready_fn(bool (*fn)(void))
{
    s_screen_ready = fn;
}

ota_state_t ota_service_state(void)      { return s_state; }
ota_err_t   ota_service_last_error(void) { return s_err; }

static esp_err_t nvs_u8_get(const char *key, uint8_t *val);    /* 前向：helper 在后 */

uint8_t ota_service_fail_count(void)     /* UI 显示用：NVS ota_fail 现值 */
{
    uint8_t fail = 0;
    (void)nvs_u8_get(OTA_KEY_FAIL, &fail);
    return fail;
}

void ota_service_kick(void)
{
    s_kick = true;                  /* 任务未启动时标志挂着，启动后生效一次 */
}

/* ================= 状态发布 ================= */

static void publish(ota_state_t st, uint32_t permil, ota_err_t err)
{
    s_state = st;
    if (err != OTA_ERR_NONE) {
        s_err = err;
    }
    printf("[OTA ] state -> %d (permil=%" PRIu32 ")\n", (int)st, permil);
    ipc_bus_t *ipc = ipc_bus();
    if (ipc == NULL || ipc->q_ota_state == NULL) {
        return;
    }
    ipc_ota_state_t m = {
        .state = (uint32_t)st,
        .progress_permil = permil,
        .error = (uint16_t)s_err,
    };
    (void)xQueueOverwrite(ipc->q_ota_state, &m);
}

static void publish_st(ota_state_t st)
{
    publish(st, (st == OTA_ST_DOWNLOADING) ? 0 : 1000, OTA_ERR_NONE);
}

/* ================= NVS 簿记 ================= */

static esp_err_t nvs_u8_get(const char *key, uint8_t *val)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READONLY, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_get_u8(h, key, val);
    nvs_close(h);
    return e;
}

static esp_err_t nvs_u8_set(const char *key, uint8_t val)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_set_u8(h, key, val);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

static esp_err_t nvs_str_get(const char *key, char *out, size_t n)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READONLY, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_get_str(h, key, out, &n);
    nvs_close(h);
    return e;
}

static esp_err_t nvs_str_set(const char *key, const char *val)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_set_str(h, key, val);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

static esp_err_t nvs_key_del(const char *key)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_erase_key(h, key);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

static esp_err_t nvs_u32_get(const char *key, uint32_t *val)   /* P4-B：secver 用 */
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READONLY, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_get_u32(h, key, val);
    nvs_close(h);
    return e;
}

static esp_err_t nvs_u32_set(const char *key, uint32_t val)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(OTA_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_set_u32(h, key, val);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

/* ================= 小工具 ================= */

/* "x.y.z" -> (x<<20)|(y<<10)|z；解析失败返回 0 */
static uint32_t ver_parse(const char *s)
{
    unsigned a = 0, b = 0, c = 0;
    if (s == NULL || sscanf(s, "%u.%u.%u", &a, &b, &c) != 3) {
        return 0;
    }
    if (a > 1023u || b > 1023u || c > 1023u) {
        return 0;
    }
    return ((uint32_t)a << 20) | ((uint32_t)b << 10) | (uint32_t)c;
}

static void ver_str(uint32_t v, char *out, size_t n)
{
    snprintf(out, n, "%u.%u.%u",
             (unsigned)(v >> 20), (unsigned)((v >> 10) & 0x3FF), (unsigned)(v & 0x3FF));
}

/* hex(64) -> 32B；失败 false */
static bool hex32(const char *hex, uint8_t out[32])
{
    if (strlen(hex) != 64) {
        return false;
    }
    for (int i = 0; i < 32; i++) {
        unsigned hi, lo;
        if (sscanf(hex + 2 * i, "%1x", &hi) != 1 ||
            sscanf(hex + 2 * i + 1, "%1x", &lo) != 1) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

/* ================= manifest 解析（#38-7：固定缓冲、拒超长/未知风险字段） ====== */

typedef struct {
    uint32_t ver;               /* 资产版本（单调，NVS ast_*_ver） */
    char     url[160];
    uint32_t size;
    uint8_t  sha256[32];
    bool     url_abs;
} res_img_t;

typedef struct {
    bool     has;               /* manifest 提供了该资源对象 */
    res_img_t img;
} res_opt_t;

typedef struct {
    char     version[16];
    char     url[160];
    uint32_t size;
    uint8_t  sha256[32];
    uint32_t min_version;       /* 解析后的数值 */
    uint32_t assets_version;
    uint32_t secver;            /* P4-B：security version（反升档，0=未提供） */
    bool     url_abs;           /* P4-B：url 为绝对 http(s)://（签名覆盖，可信） */
    res_opt_t font;             /* P4-B：可选远程资源（签名覆盖内） */
    res_opt_t petta;
} manifest_t;

/* 在 json 里找 "key" 后面的字符串值；返回值长度（0=未找到/超长） */
static size_t jstr(const char *json, const char *key, char *out, size_t outn)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) {
        return 0;
    }
    p += strlen(needle);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p != '"') {
        return 0;
    }
    p++;
    const char *e = strchr(p, '"');
    if (!e || (size_t)(e - p) >= outn) {
        return 0;
    }
    memcpy(out, p, e - p);
    out[e - p] = '\0';
    return (size_t)(e - p);
}

static bool jnum(const char *json, const char *key, uint32_t *out)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) {
        return false;
    }
    p += strlen(needle);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        return false;
    }
    *out = (uint32_t)strtoul(p, NULL, 10);
    return true;
}

/* 取 "key":{...} 对象体（一层扁平对象，无嵌套）；返回长度（0=未出现） */
static size_t jobj(const char *json, const char *key, char *out, size_t outn)
{
    char needle[32];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) {
        return 0;
    }
    p += strlen(needle);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p != '{') {
        return 0;
    }
    const char *e = strchr(p, '}');
    if (!e || (size_t)(e - p) + 2 > outn) {
        return 0;
    }
    memcpy(out, p, (size_t)(e - p) + 1);
    out[e - p + 1] = '\0';
    return (size_t)(e - p) + 1;
}

/* 解析可选资源对象（"font":{...} / "petta":{...}）；缺省/残缺 = 未提供 */
static void parse_res(const char *json, const char *key, res_opt_t *opt)
{
    memset(opt, 0, sizeof(*opt));
    char body[256];
    if (jobj(json, key, body, sizeof(body)) == 0) {
        return;
    }
    if (!jnum(body, "ver", &opt->img.ver) ||
        !jstr(body, "url", opt->img.url, sizeof(opt->img.url)) ||
        !jnum(body, "size", &opt->img.size) ||
        opt->img.ver == 0 || opt->img.size == 0) {
        return;
    }
    char sha_hex[80];
    if (!jstr(body, "sha256", sha_hex, sizeof(sha_hex)) ||
        !hex32(sha_hex, opt->img.sha256)) {
        return;
    }
    if (strncmp(opt->img.url, "https://", 8) == 0 ||
        strncmp(opt->img.url, "http://", 7) == 0) {
        opt->img.url_abs = true;
    } else if (opt->img.url[0] != '/') {
        return;
    }
    opt->has = true;
}

static bool manifest_parse(const char *json, manifest_t *m)
{
    memset(m, 0, sizeof(*m));
    if (!jstr(json, "version", m->version, sizeof(m->version)) ||
        !jstr(json, "url", m->url, sizeof(m->url)) ||
        !jnum(json, "size", &m->size) ||
        !jnum(json, "assets_version", &m->assets_version)) {
        return false;
    }
    char sha_hex[80];
    if (!jstr(json, "sha256", sha_hex, sizeof(sha_hex)) || !hex32(sha_hex, m->sha256)) {
        return false;
    }
    char minv[16];
    if (!jstr(json, "min_version", minv, sizeof(minv))) {
        m->min_version = 0;
    } else {
        m->min_version = ver_parse(minv);
    }
    (void)jnum(json, "secver", &m->secver);     /* P4-B：可选，缺省 0 */
    /* P4-B：可选资源对象（font/petta），在签名覆盖范围内 */
    parse_res(json, "font", &m->font);
    parse_res(json, "petta", &m->petta);
    if (m->size == 0 || m->size > (8u * 1024u * 1024u)) {   /* 槽 3MB，超 8MB 直接拒 */
        return false;
    }
    if (strncmp(m->url, "https://", 8) == 0 || strncmp(m->url, "http://", 7) == 0) {
        m->url_abs = true;                      /* P4-B：绝对 URL（manifest 已验签） */
    } else if (m->url[0] != '/') {
        return false;
    }
    return true;
}

/* ================= 验签（PSA ECDSA-P-256，raw r||s 64B） ================= */

/* #42：ESP32-S3 硬件 SHA 走 esp_crypto_shared_gdma，与常驻 SPI 刷屏 DMA 并发时产出
 * 错误摘要（espressif/esp-idf#18640 同构，实测 168B manifest 摘要错 / 3B KAT 对 /
 * psa_verify_hash -149）。已在 sdkconfig 全局关闭 MBEDTLS_HARDWARE_SHA，PSA 即走
 * 软件实现（与安全启动/TLS 同源），本文件不再保留任何手写加密实现。 */

/* #42 开机 KAT：在刷屏 DMA 运行状态下验证 SHA-256 路径（短块 / 256B / 1024B 跨块）。
 * 期望值来自 PC 端 hashlib。失败只打日志（OTA 功能照常，供产线/现场早发现）。 */
static void sha256_boot_kat(void)
{
    static const uint8_t exp_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad,
    };
    static const uint8_t exp_256[32] = {
        0x40,0xaf,0xf2,0xe9,0xd2,0xd8,0x92,0x2e,0x47,0xaf,0xd4,0x64,0x8e,0x69,0x67,0x49,
        0x71,0x58,0x78,0x5f,0xbd,0x1d,0xa8,0x70,0xe7,0x11,0x02,0x66,0xbf,0x94,0x48,0x80,
    };
    static const uint8_t exp_1024[32] = {
        0x78,0x5b,0x07,0x51,0xfc,0x2c,0x53,0xdc,0x14,0xa4,0xce,0x3d,0x80,0x0e,0x69,0xef,
        0x9c,0xe1,0x00,0x9e,0xb3,0x27,0xcc,0xf4,0x58,0xaf,0xe0,0x9c,0x24,0x2c,0x26,0xc9,
    };
    uint8_t buf[1024];
    uint8_t hv[32];
    size_t hl = 0;
    bool ok = true;

    if (psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)"abc", 3,
                         hv, sizeof(hv), &hl) != PSA_SUCCESS || hl != 32 ||
        memcmp(hv, exp_abc, 32) != 0) {
        ok = false;
    }
    for (int i = 0; i < 256; i++) {
        buf[i] = (uint8_t)i;
    }
    if (psa_hash_compute(PSA_ALG_SHA_256, buf, 256, hv, sizeof(hv), &hl)
            != PSA_SUCCESS || hl != 32 || memcmp(hv, exp_256, 32) != 0) {
        ok = false;
    }
    for (int i = 0; i < 1024; i++) {
        buf[i] = (uint8_t)(i & 0xff);
    }
    if (psa_hash_compute(PSA_ALG_SHA_256, buf, 1024, hv, sizeof(hv), &hl)
            != PSA_SUCCESS || hl != 32 || memcmp(hv, exp_1024, 32) != 0) {
        ok = false;
    }
    printf("[OTA ] SHA-256 开机 KAT（3/256/1024B）: %s\n", ok ? "PASS" : "FAIL ***");
}

/* P4-B：AES-GCM 开机 KAT（NIST TC4，刷屏运行状态）——HTTPS 握手依赖 AES-GCM，
 * DeepSeek #40 预警硬件 AES 走 esp_crypto_shared_gdma 与 SPI 刷屏 DMA 同类冲突
 * （issue #18640 里 AES 同样坏）。FAIL 则本会话拒用 https URL（安全默认拒绝）。 */
static bool s_aesgcm_ok = false;    /* 默认拒绝：KAT 未跑成前不放行 https */

static void aesgcm_boot_kat(void)
{
    /* NIST GMSpec TC4：K/IV/PT 16B；C||T 32B（tag 以本机 cryptography 实测为准） */
    static const uint8_t k_key[16] = {
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08,
    };
    static const uint8_t k_iv[12] = {
        0xca,0xfe,0xba,0xbe,0xfa,0xce,0xdb,0xad,0xde,0xca,0xf8,0x88,
    };
    static const uint8_t k_pt[16] = {
        0xd9,0x31,0x32,0x25,0xf8,0x84,0x06,0xe5,0xa5,0x59,0x09,0xc5,0xaf,0xf5,0x26,0x9a,
    };
    static const uint8_t k_exp[32] = {
        0x42,0x83,0x1e,0xc2,0x21,0x77,0x74,0x24,0x4b,0x72,0x21,0xb7,0x84,0xd0,0xd4,0x9c,
        0x57,0x92,0x6d,0xde,0x92,0xa5,0xc0,0x1e,0xe8,0x54,0xdc,0x9b,0x33,0xeb,0xc8,0x56,
    };
    psa_key_attributes_t attr = psa_key_attributes_init();
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_key_id_t kid = 0;
    psa_status_t st = psa_import_key(&attr, k_key, sizeof(k_key), &kid);
    uint8_t out[48];
    size_t olen = 0;
    if (st == PSA_SUCCESS) {
        st = psa_aead_encrypt(kid, PSA_ALG_GCM, k_iv, sizeof(k_iv),
                              NULL, 0, k_pt, sizeof(k_pt),
                              out, sizeof(out), &olen);
        psa_destroy_key(kid);
    }
    s_aesgcm_ok = (st == PSA_SUCCESS && olen == sizeof(k_exp) &&
                   memcmp(out, k_exp, sizeof(k_exp)) == 0);
    printf("[OTA ] AES-GCM 开机 KAT（NIST TC4）: %s%s\n",
           s_aesgcm_ok ? "PASS" : "FAIL ***",
           s_aesgcm_ok ? "" : "（https 通道本会话禁用）");
}

static bool sig_verify(const uint8_t *msg, size_t msg_len, const uint8_t raw_sig[64])
{
    static psa_key_id_t s_key_id = 0;       /* 公钥只导入一次 */
    psa_status_t st;

    st = psa_crypto_init();
    if (st != PSA_SUCCESS) {
        printf("[OTA ] psa_crypto_init err %ld\n", (long)st);
        return false;
    }
    if (s_key_id == 0) {
        psa_key_attributes_t attr = psa_key_attributes_init();
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
        psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
        psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&attr, 256);
        st = psa_import_key(&attr, k_ota_pubkey, OTA_PUBKEY_LEN, &s_key_id);
        if (st != PSA_SUCCESS) {
            printf("[OTA ] psa_import_key err %ld\n", (long)st);
            return false;
        }
    }
    uint8_t hash[32];
    size_t hash_len = 0;    /* #39：IDF6.1 psa_hash_compute 无条件写 *hash_length，禁传 NULL */
    st = psa_hash_compute(PSA_ALG_SHA_256, msg, msg_len, hash, sizeof(hash), &hash_len);
    if (st != PSA_SUCCESS || hash_len != sizeof(hash)) {
        printf("[OTA ] psa_hash_compute err %ld len=%u\n", (long)st, (unsigned)hash_len);
        return false;
    }
    /* #43：区分「哈希错」还是「ECDSA 验签拒」。pre-verify 哈希 + 消息前 16B hex */
    printf("[OTA ] msg[0..15]=");
    for (int i = 0; i < 16; i++) printf("%02x", msg[i]);
    printf("\n[OTA ] hash(pre) =");
    for (int i = 0; i < 16; i++) printf("%02x", hash[i]);
    printf("\n");
    st = psa_verify_hash(s_key_id, PSA_ALG_ECDSA(PSA_ALG_SHA_256),
                         hash, sizeof(hash), raw_sig, 64);
    if (st != PSA_SUCCESS) {
        printf("[OTA ] psa_verify_hash err %ld\n", (long)st);
        printf("[OTA ] hash(post)=");
        for (int i = 0; i < 16; i++) printf("%02x", hash[i]);
        printf("  sig=");
        for (int i = 0; i < 8; i++) printf("%02x", raw_sig[i]);
        printf("…\n");
        return false;
    }
    return true;
}

/* ================= HTTP GET（#38-7：Content-Length 一致性） ================= */

/* 小文件整取（manifest 2KB / sig 64B）。超限拒绝。 */
static esp_err_t http_get_small(const char *url, uint8_t *out, size_t cap,
                                size_t *got)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = OTA_RECV_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .cert_pem = k_ota_ca_cert,          /* P4-B：https 时证书固定；http 忽略 */
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        return ESP_FAIL;
    }
    esp_err_t err = ESP_FAIL;
    if (esp_http_client_open(cli, 0) != ESP_OK) {
        goto out;
    }
    esp_http_client_fetch_headers(cli);
    if (esp_http_client_get_status_code(cli) != 200) {
        goto out;
    }
    int n = esp_http_client_read_response(cli, (char *)out, (int)cap);
    if (n <= 0) {
        goto out;
    }
    /* #43：本函数二进制安全（不追加 '\0'）——此前 out[n]='\0' 在 sig 路径
     * （cap=sizeof(sig)+1）越界写 sig[64]，恰覆盖相邻 json[0]，把 manifest
     * 首字节 '{' 清零导致验签恒 FAIL。终止符由调用方按需自行写。 */
    *got = (size_t)n;
    err = ESP_OK;
out:
    esp_http_client_cleanup(cli);
    return err;
}

/* ================= 开机簿记（#38-6：pending 版本判定回滚） ================= */

static void boot_bookkeeping(void)
{
    const char *cur = esp_app_get_description()->version;
    uint8_t fail = 0, blk = 0;
    (void)nvs_u8_get(OTA_KEY_FAIL, &fail);
    (void)nvs_u8_get(OTA_KEY_BLK, &blk);

    /* 0) USB 刷新解锁（#44）：BLOCKED 时记下当时版本；现在版本不同 = USB 烧了
     *    新固件（otadata 虽被 esptool 重置，但 NVS 不擦）→ 人工干预成立，解锁。
     *    存量兜底：blkver 无记录只可能是本功能上线前的旧 BLOCKED（新代码进
     *    BLOCKED 必写 blkver），同样解锁。 */
    if (blk) {
        char bv[OTA_PENDVER_MAX] = {0};
        bool has_bv = (nvs_str_get(OTA_KEY_BLKVER, bv, sizeof(bv)) == ESP_OK && bv[0]);
        if (!has_bv || strcmp(bv, cur) != 0) {
            (void)nvs_u8_set(OTA_KEY_BLK, 0);
            (void)nvs_u8_set(OTA_KEY_FAIL, 0);
            blk = 0;
            fail = 0;
            printf("[OTA ] USB 刷新解锁：%s -> %s，BLOCKED/fail 已清零\n",
                   has_bv ? bv : "(无记录)", cur);
        }
    }

    /* 1) pending 版本判定：NVS 里记的"待验证版本"与当前运行不一致
     *    = 新固件没能起来（bootloader 回滚了）→ fail+1 */
    char pend[OTA_PENDVER_MAX] = {0};
    if (nvs_str_get(OTA_KEY_PENDVER, pend, sizeof(pend)) == ESP_OK && pend[0]) {
        if (strcmp(pend, cur) != 0) {
            fail = (uint8_t)(fail + 1);
            (void)nvs_u8_set(OTA_KEY_FAIL, fail);
            (void)nvs_key_del(OTA_KEY_PENDVER);
            printf("[OTA ] 检测到回滚：%s -> %s，连续失败 %u\n", pend, cur, fail);
            if (fail >= 3) {
                (void)nvs_u8_set(OTA_KEY_BLK, 1);
                blk = 1;
                (void)nvs_str_set(OTA_KEY_BLKVER, cur);   /* #44：记版本供 USB 刷新解锁判定 */
                printf("[OTA ] 连续失败达 3，进入 BLOCKED（停自动升级）\n");
            }
        } else {
            /* 当前版本就是 pending 版本且正常跑起来了 → 在 TRIAL 或已 VALID */
        }
    }

    /* 2) TRIAL 期自检（bootloader 把新固件标成 PENDING_VERIFY） */
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t img;
    esp_err_t se = esp_ota_get_state_partition(run, &img);

    if (se == ESP_OK && img == ESP_OTA_IMG_PENDING_VERIFY) {
        publish_st(OTA_ST_TRIAL);
        printf("[OTA ] TRIAL：新版本 %s 硬项自检开始（10s 窗口）\n", cur);
        printf("[OTA ]   等待屏首帧 ACK ...\n");

        bool ok = true;
        int64_t t0 = esp_timer_get_time();
        /* 硬项 1：屏初始化 + 首帧 ACK（#38 修正：真·推屏完成，非 display_create） */
        while ((s_screen_ready == NULL || !s_screen_ready())) {
            if (esp_timer_get_time() - t0 > OTA_TRIAL_DEADLINE * 1000) {
                printf("[OTA ]   屏首帧 10s 未完成 -> FAIL\n");
                ok = false;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        if (ok) {
            printf("[OTA ]   屏首帧 ACK ok（+%lld ms）\n",
                   (long long)((esp_timer_get_time() - t0) / 1000));
        }
        /* 硬项 2：IMU WHO_AM_I（icm42670_ready 内含 0x67 校验，L2 直调合规） */
        if (ok && !icm42670_ready()) {
            printf("[OTA ]   IMU WHO_AM_I FAIL\n");
            ok = false;
        } else if (ok) {
            printf("[OTA ]   IMU WHO_AM_I ok\n");
        }
        /* 硬项 3：PSRAM 读写（64KB 图案测试） */
        if (ok) {
            uint32_t *p = heap_caps_malloc(64 * 1024, MALLOC_CAP_SPIRAM);
            if (!p) {
                printf("[OTA ]   PSRAM 分配 FAIL\n");
                ok = false;
            } else {
                for (int i = 0; i < 64 * 1024 / 4; i++) {
                    p[i] = 0xA5A51234u ^ (uint32_t)i;
                }
                for (int i = 0; i < 64 * 1024 / 4; i++) {
                    if (p[i] != (0xA5A51234u ^ (uint32_t)i)) {
                        ok = false;
                        break;
                    }
                }
                free(p);
                printf("[OTA ]   PSRAM 64KB 图案 %s\n", ok ? "ok" : "FAIL");
            }
        }
        /* 硬项 4：assets 底图头校验（assets_base_ok 内含 CRC32） */
        if (ok && !assets_base_ok()) {
            printf("[OTA ]   assets 底图校验 FAIL\n");
            ok = false;
        } else if (ok) {
            printf("[OTA ]   assets 底图校验 ok\n");
        }
#if OTA_TEST_FAIL_SELFTEST
        printf("[OTA ]   *** OTA_TEST_FAIL_SELFTEST：强制判失败（回滚测试包）***\n");
        ok = false;
#endif

        if (ok) {
            esp_ota_mark_app_valid_cancel_rollback();
            (void)nvs_u8_set(OTA_KEY_FAIL, 0);
            (void)nvs_key_del(OTA_KEY_PENDVER);
            (void)nvs_u8_set(OTA_KEY_BLK, 0);       /* VALID 清零一切失败计数 */
            publish(OTA_ST_VALID, 1000, OTA_ERR_NONE);
            printf("[OTA ] TRIAL 全过 -> VALID（ota_fail 清零）\n");
            /* 软项只上报不判死（#38：GNSS/WiFi/SNTP 全软） */
            printf("[OTA ] 软项上报：WiFi=%s（失败不回滚）\n",
                   radio_service_wifi_connected() ? "ok" : "未连接");
        } else {
            publish(OTA_ST_TRIAL, 1000, OTA_ERR_TRIAL_HARD);
            printf("[OTA ] TRIAL 硬项失败 -> 回滚重启\n");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_ota_mark_app_invalid_rollback_and_reboot();   /* 不返回 */
        }
        return;
    }

    /* 3) 正常启动 */
    if (blk) {
        publish(OTA_ST_BLOCKED, 0, OTA_ERR_BLOCKED);
        printf("[OTA ] BLOCKED 态启动（fail=%u）：仅 USB 刷新版本可解锁\n", fail);
    } else {
        publish_st(OTA_ST_IDLE);
        printf("[OTA ] 启动 %s（fail=%u，轮询周期 %us）\n",
               cur, fail, (unsigned)(OTA_POLL_MS / 1000));
    }
}

/* ================= CHECK ================= */

static esp_err_t check_do(manifest_t *m)
{
    publish_st(OTA_ST_CHECK);
    const char *base = OTA_MANIFEST_URL;

    static char json[OTA_MANIFEST_MAX];         /* 静态缓冲，不占栈（#38-7） */
    static uint8_t sig[65];                     /* #43：+1 容量承接越限探测，要求恰 64 */

    size_t n = 0;
    char url[320];                          /* 320：容纳云端长基址 + 相对路径（旧 192 对 60+159 拼接不够） */
    snprintf(url, sizeof(url), "%s/manifest.json", base);
    esp_err_t e = http_get_small(url, (uint8_t *)json, sizeof(json) - 1, &n);
    if (e != ESP_OK) {
        printf("[OTA ] manifest 拉取失败\n");
        publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
        return ESP_ERR_INVALID_STATE;
    }
    json[n] = '\0';
    printf("[OTA ] manifest %u B\n", (unsigned)n);
    printf("[OTA ] MANIFEST<%s>\n", json);   /* #40 诊断：打印收到的原文 */

    snprintf(url, sizeof(url), "%s/manifest.sig", base);
    size_t sn = 0;
    e = http_get_small(url, sig, sizeof(sig), &sn);   /* #43：65B 容量，恰 64 才收 */
    if (e != ESP_OK || sn != 64) {
        printf("[OTA ] sig 拉取失败或长度不符（%u B）\n", (unsigned)sn);
        publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
        return ESP_ERR_INVALID_STATE;
    }

    if (!sig_verify((const uint8_t *)json, n, sig)) {
        printf("[OTA ] manifest 验签 FAIL\n");
        publish(OTA_ST_FAILED, 0, OTA_ERR_SIG);
        return ESP_ERR_INVALID_STATE;
    }
    printf("[OTA ] manifest 验签 ok\n");

    if (!manifest_parse(json, m)) {
        printf("[OTA ] manifest 解析 FAIL\n");
        publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
        return ESP_ERR_INVALID_STATE;
    }
    char cur_buf[16];
    uint32_t cur = ver_parse(esp_app_get_description()->version);
    uint32_t newv = ver_parse(m->version);
    ver_str(cur, cur_buf, sizeof(cur_buf));

    /* 同版本：无事可做 */
    if (newv == cur) {
        printf("[OTA ] 版本相同（%s），无需升级\n", m->version);
        return ESP_ERR_NOT_FINISHED;            /* 特殊：正常无更新 */
    }
    /* 降级拒绝（#34：CHECK 就拒） */
    if (newv < cur) {
        printf("[OTA ] 拒绝降级 %s -> %s\n", cur_buf, m->version);
        publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
        return ESP_ERR_INVALID_STATE;
    }
    /* 单调最低版本（防重放旧签名，#32 P0） */
    char minv_s[16] = {0};
    if (nvs_str_get(OTA_KEY_MINVER, minv_s, sizeof(minv_s)) == ESP_OK &&
        m->min_version < ver_parse(minv_s)) {
        printf("[OTA ] 拒绝：低于单调最低版本 %s\n", minv_s);
        publish(OTA_ST_FAILED, 0, OTA_ERR_SIG);
        return ESP_ERR_INVALID_STATE;
    }
    if (m->min_version > ver_parse(minv_s)) {
        (void)nvs_str_set(OTA_KEY_MINVER, m->version);
        printf("[OTA ] 单调最低版本推进 -> %s\n", m->version);
    }
    /* P4-B：security version 反升档（NVS 单调，防重放旧签名降级安全属性） */
    if (m->secver > 0) {
        uint32_t cur_sec = 0;
        (void)nvs_u32_get(OTA_KEY_SECVER, &cur_sec);
        if (m->secver < cur_sec) {
            printf("[OTA ] 拒绝：secver %u < 单调值 %u\n",
                   (unsigned)m->secver, (unsigned)cur_sec);
            publish(OTA_ST_FAILED, 0, OTA_ERR_SIG);
            return ESP_ERR_INVALID_STATE;
        }
        if (m->secver > cur_sec) {
            (void)nvs_u32_set(OTA_KEY_SECVER, m->secver);
            printf("[OTA ] secver 推进 -> %u\n", (unsigned)m->secver);
        }
    }
    /* P4-B：https 依赖 AES-GCM（TLS 内层）；KAT FAIL 时安全默认拒绝 */
    {
        const char *scheme = m->url_abs ? m->url : OTA_MANIFEST_URL;
        if (strncmp(scheme, "https://", 8) == 0 && !s_aesgcm_ok) {
            printf("[OTA ] 拒绝 https 镜像：AES-GCM KAT FAIL（GDMA 风险未解）\n");
            publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
            return ESP_ERR_INVALID_STATE;
        }
    }
    /* 槽位余量（#38：拒 size > 槽位） */
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (!next || m->size > next->size) {
        printf("[OTA ] 镜像 %u B 超备槽 %u B\n",
               (unsigned)m->size, next ? (unsigned)next->size : 0);
        publish(OTA_ST_FAILED, 0, OTA_ERR_SIZE);
        return ESP_ERR_INVALID_SIZE;
    }
    printf("[OTA ] 接受升级 %s -> %s（%u B）\n", cur_buf, m->version,
           (unsigned)m->size);
    return ESP_OK;
}

/* ================= DOWNLOAD + VERIFY ================= */

/* P4-B：会话内断点续传（传输类失败保留 esp_ota 句柄与写入点；跨重启不续） */
typedef struct {
    bool active;
    esp_ota_handle_t oh;
    const esp_partition_t *part;
    uint32_t done;              /* 已写入字节数（= Range 起点） */
    uint32_t size;
} ota_resume_t;
static ota_resume_t s_rsm;

static void rsm_drop(void)
{
    if (s_rsm.active) {
        esp_ota_abort(s_rsm.oh);    /* 半成品弃用 */
        s_rsm.active = false;
    }
}

static esp_err_t download_do(const manifest_t *m)
{
    /* #38-2：堆预检（TLS 时代 45KB 峰值，HTTP 期也留余量） */
    size_t heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (heap < OTA_HEAP_MIN) {
        printf("[OTA ] 堆预检 FAIL（%u B < %u B）\n", (unsigned)heap, OTA_HEAP_MIN);
        publish(OTA_ST_FAILED, 0, OTA_ERR_BEGIN);
        return ESP_ERR_NO_MEM;
    }

    /* #38-5：射频收口（BT 让位 + WiFi 就绪；策略在 radio_service） */
    if (radio_service_acquire_for_ota(15000) != ESP_OK) {
        printf("[OTA ] 射频占用失败（WiFi 未就绪）\n");
        publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
        return ESP_ERR_INVALID_STATE;
    }

    /* #38-3：关 WiFi 省电（省电模式收包延迟会撞 15s 超时） */
    esp_wifi_set_ps(WIFI_PS_NONE);

    /* UI 先渲染"升级中"，再让 esp_ota_begin 预擦（#38-4：预擦 1~2s 停顿） */
    publish_st(OTA_ST_DOWNLOADING);
    vTaskDelay(pdMS_TO_TICKS(600));

    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t oh = 0;
    esp_err_t err;
    bool resumed = (s_rsm.active && next && m->size == s_rsm.size &&
                    s_rsm.part->address == next->address);
    if (resumed) {
        oh = s_rsm.oh;              /* 续传：句柄与已擦区仍有效，跳过 begin 预擦 */
        printf("[OTA ] 断点续传：从 %u/%u B 继续\n",
               (unsigned)s_rsm.done, (unsigned)m->size);
    } else {
        rsm_drop();                 /* 无续传态或参数变了：整传重来 */
        err = esp_ota_begin(next, m->size, &oh);
        if (err != ESP_OK) {
            /* PENDING_VERIFY 态会在此拒绝（esp_ota_ops.h 契约） */
            printf("[OTA ] esp_ota_begin FAIL %s\n", esp_err_to_name(err));
            publish(OTA_ST_FAILED, 0, OTA_ERR_BEGIN);
            goto fail_radio;
        }
        s_rsm.active = false;
    }
    /* 放函数作用域：fail_ota 标签可能从块内声明点之前跳入 */
    bool keep = false;              /* true = 失败收尾时保留断点（仅传输类失败） */
    uint32_t rsm_off = resumed ? s_rsm.done : 0;
    uint32_t done = 0;

    {
        char url[320];                      /* 同上：容纳云端长基址拼接 */
        /* P4-B：绝对 https URL 直接用；相对路径拼 manifest 基址 */
        if (m->url_abs) {
            snprintf(url, sizeof(url), "%s", m->url);
        } else {
            snprintf(url, sizeof(url), "%s%s", OTA_MANIFEST_URL, m->url);
        }
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = OTA_RECV_TIMEOUT_MS,
            .buffer_size = 2048,
            .buffer_size_tx = 512,
            .cert_pem = k_ota_ca_cert,      /* P4-B：https 时证书固定到本地 CA；http 忽略 */
        };
        esp_http_client_handle_t cli = esp_http_client_init(&cfg);
        if (!cli) {
            err = ESP_FAIL;
            publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
            goto fail_ota;
        }
        err = ESP_FAIL;
        if (rsm_off > 0) {
            char rh[32];
            snprintf(rh, sizeof(rh), "bytes=%u-", (unsigned)rsm_off);
            esp_http_client_set_header(cli, "Range", rh);
        }
        if (esp_http_client_open(cli, 0) != ESP_OK) {
            printf("[OTA ] HTTP open FAIL\n");
            publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
            keep = true;
            goto fail_cli;
        }
        int64_t clen = esp_http_client_fetch_headers(cli);
        int status = esp_http_client_get_status_code(cli);
        if (rsm_off > 0 ? (status != 206) : (status != 200)) {
            printf("[OTA ] HTTP %d%s\n", status,
                   rsm_off > 0 ? "（服务器不支持续传，弃断点）" : "");
            publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
            goto fail_cli;
        }
        /* #38-7：Content-Length 必须与期望一致（整传 size / 续传 size-off） */
        if (clen > 0 && (uint32_t)clen != m->size - rsm_off) {
            printf("[OTA ] Content-Length %" PRId64 " != 期望 %u\n",
                   clen, (unsigned)(m->size - rsm_off));
            publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
            goto fail_cli;
        }

        uint8_t *chunk = malloc(OTA_CHUNK);
        if (!chunk) {
            goto fail_cli;
        }
        psa_hash_operation_t op = psa_hash_operation_init();
        psa_hash_setup(&op, PSA_ALG_SHA_256);
        uint32_t crc = 0;
        if (rsm_off > 0) {
            /* 续传：回读已写区重建 SHA-256 状态（语义与整传一致） */
            uint8_t rb[1024];
            uint32_t roff = 0;
            while (roff < rsm_off) {
                uint32_t take = (rsm_off - roff > sizeof(rb))
                                    ? (uint32_t)sizeof(rb) : rsm_off - roff;
                if (esp_partition_read(next, roff, rb, take) != ESP_OK) {
                    printf("[OTA ] 续传回读 FAIL @%u\n", (unsigned)roff);
                    free(chunk);
                    publish(OTA_ST_FAILED, 0, OTA_ERR_WRITE);
                    goto fail_cli;
                }
                psa_hash_update(&op, rb, take);
                crc = esp_rom_crc32_le(crc, rb, take);
                roff += take;
            }
            printf("[OTA ] 续传哈希重建：回读 %u B\n", (unsigned)rsm_off);
        }
        int64_t t0 = esp_timer_get_time();
        uint32_t last_pub = 0;

        for (;;) {
            if (esp_timer_get_time() - t0 > OTA_TOTAL_BUDGET_MS * 1000) {
                printf("[OTA ] 下载超总预算\n");
                keep = (rsm_off + done) > 0;    /* 传输类失败：保留断点 */
                psa_hash_abort(&op);
                free(chunk);
                goto fail_cli;
            }
            int n = esp_http_client_read(cli, (char *)chunk, OTA_CHUNK);
            if (n < 0) {
                printf("[OTA ] 读取失败（15s 无数据）\n");
                publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
                keep = (rsm_off + done) > 0;    /* 传输类失败：保留断点 */
                psa_hash_abort(&op);
                free(chunk);
                goto fail_cli;
            }
            if (n == 0) {
                break;                          /* EOF */
            }
            if (esp_ota_write(oh, chunk, (size_t)n) != ESP_OK) {
                printf("[OTA ] esp_ota_write FAIL\n");
                publish(OTA_ST_FAILED, 0, OTA_ERR_WRITE);
                psa_hash_abort(&op);
                free(chunk);
                goto fail_cli;
            }
            crc = esp_rom_crc32_le(crc, chunk, (size_t)n);
            psa_hash_update(&op, chunk, (size_t)n);
            done += (uint32_t)n;
            if (done - last_pub >= m->size / 20) {      /* 每 5% 发布一次进度 */
                last_pub = done;
                publish(OTA_ST_DOWNLOADING, done * 1000u / m->size, OTA_ERR_NONE);
                printf("[OTA ] %u/%u B (%u%%)\n", (unsigned)done,
                       (unsigned)m->size, (unsigned)(done * 100u / m->size));
            }
        }
        free(chunk);

        if (done != m->size) {
            printf("[OTA ] 收到 %u B != manifest %u B\n",
                   (unsigned)done, (unsigned)m->size);
            publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
            keep = (rsm_off + done) > 0;        /* 早 EOF：传输类，保留断点 */
            psa_hash_abort(&op);
            goto fail_cli;
        }
        printf("[OTA ] 下载完成 %u B，CRC32 0x%08" PRIX32 "\n",
               (unsigned)done, crc);

        /* VERIFY：全文 SHA-256 比对 */
        publish_st(OTA_ST_VERIFYING);
        uint8_t hash[32];
        size_t hn = 0;
        if (psa_hash_finish(&op, hash, sizeof(hash), &hn) != PSA_SUCCESS ||
            hn != 32 || memcmp(hash, m->sha256, 32) != 0) {
            printf("[OTA ] SHA-256 不符\n");
            err = ESP_ERR_INVALID_CRC;
            publish(OTA_ST_FAILED, 0, OTA_ERR_SHA);
            goto fail_cli;
        }
        printf("[OTA ] SHA-256 校验 ok\n");

        if (esp_ota_end(oh) != ESP_OK) {        /* 镜像头/分段完整性（bootloader 同款） */
            printf("[OTA ] esp_ota_end FAIL（镜像完整性）\n");
            err = ESP_ERR_INVALID_CRC;
            publish(OTA_ST_FAILED, 0, OTA_ERR_SHA);
            goto fail_cli;      /* oh 已 end，abort 返回 INVALID_ARG 无害 */
        }
        s_rsm.active = false;               /* 镜像已收编，续传态了结 */

        esp_http_client_cleanup(cli);
        cli = NULL;

        if (esp_ota_set_boot_partition(next) != ESP_OK) {
            printf("[OTA ] set_boot_partition FAIL\n");
            err = ESP_ERR_INVALID_STATE;
            publish(OTA_ST_FAILED, 0, OTA_ERR_SETBOOT);
            goto fail_radio_pub;
        }
        (void)nvs_str_set(OTA_KEY_PENDVER, m->version);
        publish_st(OTA_ST_PENDING_REBOOT);
        printf("[OTA ] 切槽完成，1s 后重启进 TRIAL（%s）\n", m->version);
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);     /* 恢复省电 */
        radio_service_release_for_ota();
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();                          /* 不返回 */

fail_cli:
        esp_http_client_cleanup(cli);
        /* fallthrough */
fail_ota:
        if (keep) {
            /* P4-B：传输类失败——保留 esp_ota 句柄与写入点，退避后续传 */
            s_rsm.active = true;
            s_rsm.oh     = oh;
            s_rsm.part   = next;
            s_rsm.done   = rsm_off + done;
            s_rsm.size   = m->size;
            printf("[OTA ] 保留断点 @%u B（退避后自动续传）\n",
                   (unsigned)s_rsm.done);
        } else {
            esp_ota_abort(oh);
            s_rsm.active = false;
        }
    }
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
fail_radio_pub:
    radio_service_release_for_ota();
    return (err != ESP_OK) ? err : ESP_FAIL;

fail_radio:
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    radio_service_release_for_ota();
    return err;
}

/* ================= ASSETS 远程资源更新（P4-B） ================= */

#if OTA_ASSETS_ENABLE

/* 单资产下载写入：防护与 app 下载同级（总预算/超时/全文 SHA），流式喂
 * assets_store（非活动槽 + 4KB 懒擦除）。不碰 esp_ota 流水线（app 路径零改动）。
 * 成功 commit 后旧槽仍完好；调用方决定何时重启生效。 */
static esp_err_t assets_one_update(const res_img_t *img, asset_kind_t kind,
                                   const char *name)
{
    uint32_t cur = assets_store_version(kind);
    printf("[OTA ] 资源更新 %s：ver %u -> %u（%u B）\n",
           name, (unsigned)cur, (unsigned)img->ver, (unsigned)img->size);

    /* P4-B：会话内断点续传——job 单飞，先查保留现场（kind+size 匹配） */
    uint32_t rsm_off = 0;
    bool resumed = assets_store_update_in_progress(kind, img->size, &rsm_off);
    esp_err_t err;
    bool keep = false;                  /* true = 收尾时保留现场（仅传输类失败） */
    if (resumed) {
        printf("[OTA ] %s 断点续传：从 %u/%u B 继续\n",
               name, (unsigned)rsm_off, (unsigned)img->size);
    } else {
        assets_store_update_abort();    /* 清残留其它类 job（单飞防互斥死锁） */
        err = assets_store_update_begin(kind, img->size);
        if (err != ESP_OK) {
            publish(OTA_ST_FAILED, 0, OTA_ERR_SIZE);
            return err;
        }
    }

    char url[320];                          /* 同上：容纳云端长基址拼接 */
    if (img->url_abs) {
        snprintf(url, sizeof(url), "%s", img->url);
    } else {
        snprintf(url, sizeof(url), "%s%s", OTA_MANIFEST_URL, img->url);
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = OTA_RECV_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 512,
        .cert_pem = k_ota_ca_cert,      /* https 证书固定；http 忽略 */
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        assets_store_update_abort();
        publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
        return ESP_FAIL;
    }

    uint8_t *chunk = malloc(OTA_CHUNK);
    psa_hash_operation_t op = psa_hash_operation_init();
    err = ESP_FAIL;
    if (rsm_off > 0) {
        char rh[32];
        snprintf(rh, sizeof(rh), "bytes=%u-", (unsigned)rsm_off);
        esp_http_client_set_header(cli, "Range", rh);
    }
    if (!chunk || esp_http_client_open(cli, 0) != ESP_OK) {
        printf("[OTA ] 资源下载 open FAIL\n");
        publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
        assets_store_update_pause();
        keep = true;
        goto out;
    }
    (void)esp_http_client_fetch_headers(cli);
    {
        int status = esp_http_client_get_status_code(cli);
        if (rsm_off > 0 ? (status != 206) : (status != 200)) {
            printf("[OTA ] 资源 HTTP %d%s\n", status,
                   rsm_off > 0 ? "（服务器不支持续传，弃断点）" : "");
            publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
            goto out;
        }
    }
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        goto out;
    }
    if (rsm_off > 0) {
        /* 续传：回读已写区重建 SHA-256 状态（语义与整传一致） */
        uint8_t rb[1024];
        uint32_t roff = 0;
        while (roff < rsm_off) {
            uint32_t take = (rsm_off - roff > sizeof(rb))
                                ? (uint32_t)sizeof(rb) : rsm_off - roff;
            if (assets_store_update_readback(roff, rb, take) != ESP_OK ||
                psa_hash_update(&op, rb, take) != PSA_SUCCESS) {
                printf("[OTA ] 资源续传回读 FAIL @%u\n", (unsigned)roff);
                goto out;               /* keep=false：弃断点 */
            }
            roff += take;
        }
        printf("[OTA ] %s 续传哈希重建：回读 %u B\n", name, (unsigned)rsm_off);
    }

    publish_st(OTA_ST_DOWNLOADING);
    {
        uint32_t done = 0;
        int64_t t0 = esp_timer_get_time();
        for (;;) {
            if (esp_timer_get_time() - t0 > OTA_TOTAL_BUDGET_MS * 1000) {
                printf("[OTA ] 资源下载超总预算\n");
                assets_store_update_pause();
                keep = true;
                goto out;
            }
            int n = esp_http_client_read(cli, (char *)chunk, OTA_CHUNK);
            if (n < 0) {
                printf("[OTA ] 资源读取失败（15s 无数据）\n");
                publish(OTA_ST_FAILED, 0, OTA_ERR_NET);
                assets_store_update_pause();
                keep = true;
                goto out;
            }
            if (n == 0) {
                break;                          /* EOF */
            }
            if (assets_store_update_feed((const uint8_t *)chunk, (size_t)n)
                    != ESP_OK) {
                printf("[OTA ] 资源写入 FAIL\n");
                publish(OTA_ST_FAILED, 0, OTA_ERR_WRITE);
                goto out;
            }
            if (psa_hash_update(&op, chunk, (size_t)n) != PSA_SUCCESS) {
                goto out;
            }
            done += (uint32_t)n;
            if (done % (OTA_CHUNK * 128u) == 0) {   /* ~512KB 一报进度 */
                printf("[OTA ] %s %u/%u B (%u%%)\n", name,
                       (unsigned)(rsm_off + done),
                       (unsigned)img->size,
                       (unsigned)((rsm_off + done) * 100u / img->size));
            }
        }
        if (rsm_off + done != img->size) {  /* 续传时 done 只是本轮字节数 */
            printf("[OTA ] 资源收到 %u B != manifest %u B\n",
                   (unsigned)(rsm_off + done), (unsigned)img->size);
            publish(OTA_ST_FAILED, 0, OTA_ERR_HTTP);
            assets_store_update_pause();    /* 早 EOF：传输类，保留断点 */
            keep = true;
            goto out;
        }
    }

    /* VERIFY：全文 SHA-256 与 manifest 一致才准 commit */
    publish_st(OTA_ST_VERIFYING);
    {
        uint8_t hash[32];
        size_t hn = 0;
        if (psa_hash_finish(&op, hash, sizeof(hash), &hn) != PSA_SUCCESS ||
            hn != 32 || memcmp(hash, img->sha256, 32) != 0) {
            printf("[OTA ] 资源 SHA-256 不符\n");
            publish(OTA_ST_FAILED, 0, OTA_ERR_SHA);
            goto out;
        }
    }
    err = assets_store_update_commit(kind, img->ver);
    if (err != ESP_OK) {
        publish(OTA_ST_FAILED, 0, OTA_ERR_WRITE);
        goto out;
    }
    err = ESP_OK;

out:
    psa_hash_abort(&op);
    free(chunk);
    esp_http_client_cleanup(cli);
    if (err != ESP_OK) {
        if (keep) {
            printf("[OTA ] %s 保留断点（退避后自动续传）\n", name);
        } else {
            assets_store_update_abort();    /* 新槽半成品弃用，现役槽不受影响 */
        }
    }
    return err;
}

/* 同版本轮询时的资源检查：有更高版本资源则更新，全部完成即重启加载。
 * 每 boot 每类只尝试一次（防 TEST_MODE 60s 轮询持续磨损 flash）。
 * 资源失败不计入 ota_fail（不阻塞启动，无 BLOCKED 风险）。 */
static esp_err_t assets_maybe_update(manifest_t *m)
{
    static bool tried[2] = { false, false };
    const res_opt_t *cand[2] = { &m->font, &m->petta };
    const asset_kind_t kinds[2] = { ASSET_KIND_FONT, ASSET_KIND_PETTA };
    const char *names[2] = { "font", "petta" };
    bool did = false;

    /* 射频收口：与 app 下载同规矩（BT 让位 + WiFi 就绪 + 关省电） */
    for (int i = 0; i < 2; i++) {
        if (!cand[i]->has) {
            continue;
        }
        /* 每 boot 每类只试一次（防 TEST_MODE 轮询磨损）；但有断点现场
         * （传输失败保留下的同 kind+size 半成品 job）必须放行续传 */
        if (tried[i] && !assets_store_update_in_progress(kinds[i],
                                                    cand[i]->img.size, NULL)) {
            continue;
        }
        tried[i] = true;
        if (cand[i]->img.ver <= assets_store_version(kinds[i])) {
            continue;                   /* 已是此版本 */
        }
        const char *scheme = cand[i]->img.url_abs ? cand[i]->img.url
                                                  : OTA_MANIFEST_URL;
        if (strncmp(scheme, "https://", 8) == 0 && !s_aesgcm_ok) {
            printf("[OTA ] 拒绝 https 资源镜像：AES-GCM KAT FAIL\n");
            return ESP_ERR_INVALID_STATE;
        }
        if (radio_service_acquire_for_ota(15000) != ESP_OK) {
            printf("[OTA ] 射频占用失败（WiFi 未就绪）\n");
            return ESP_ERR_INVALID_STATE;
        }
        esp_wifi_set_ps(WIFI_PS_NONE);
        esp_err_t e = assets_one_update(&cand[i]->img, kinds[i], names[i]);
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        radio_service_release_for_ota();
        if (e != ESP_OK) {
            return e;
        }
        did = true;
    }
    if (did) {
        publish_st(OTA_ST_PENDING_REBOOT);
        printf("[OTA ] 资源更新完成，1s 后重启加载新资源\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();                  /* 不返回：下次启动加载新槽 */
    }
    return ESP_OK;
}

#endif /* OTA_ASSETS_ENABLE */

/* ================= 任务主循环 ================= */

static void ota_task(void *arg)
{
    (void)arg;
    boot_bookkeeping();

    int64_t next_poll = 0;
#if !OTA_AUTO_POLL
    next_poll = INT64_MAX;          /* 手动模式：只响应 kick，不自动排程 */
#endif
#if OTA_AUTO_POLL
    bool wifi_was_up = false;
#endif
    int backoff_idx = -1;           /* -1 = 无退避 */
    bool kick_pend = false;         /* kick 已消费但尚未过联网门（用于未连反馈） */

    for (;;) {
        if (s_quit) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));

        ota_state_t st = s_state;
        if (st == OTA_ST_BLOCKED) {
            vTaskDelay(pdMS_TO_TICKS(3600u * 1000u));   /* 1h 一醒，仅打印 */
            printf("[OTA ] BLOCKED（USB 刷新版本解锁）\n");
            continue;
        }
        if (st == OTA_ST_PENDING_REBOOT || st == OTA_ST_TRIAL) {
            continue;               /* boot_bookkeeping 已处理/重启中 */
        }

        /* P4-B：外部立即检查请求（UDP OTA_CHECK）——必须在轮询门控之前消费，
         * 否则等待期永远走 continue 消费不到。只提前轮询点，不动退避。 */
        if (s_kick) {
            s_kick = false;
            next_poll = 0;
            kick_pend = true;
            printf("[OTA ] 外部触发立即检查\n");
        }

        /* 联网才有得查。自动轮询（联网 60s 首查 + 周期）仅在 OTA_AUTO_POLL
         * 时启用；手动模式（=0）只响应 kick（设置页按钮 / UDP OTA_CHECK）。 */
        bool wifi_up = radio_service_wifi_connected();
#if OTA_AUTO_POLL
        if (wifi_up && !wifi_was_up) {
            next_poll = esp_timer_get_time() + 60 * 1000 * 1000;    /* #38：首查延 60s */
        }
        wifi_was_up = wifi_up;
        if (!wifi_up || esp_timer_get_time() < next_poll) {
            continue;
        }
#else
        if (!wifi_up || esp_timer_get_time() < next_poll) {
            /* 手动模式：next_poll 恒 MAX，除非刚被 kick 置 0。
             * kick 后因未联网被拦 → 必须给 UI 反馈（1.0.18 实测：静默导致连点无横幅） */
            if (kick_pend && !wifi_up) {
                kick_pend = false;
                next_poll = INT64_MAX;  /* 清残留：否则 WiFi 重连会自动补查
                                           （1.0.19 实测：state=1 凭空出现） */
                printf("[OTA ] 手动检查：WiFi 未连接，忽略本次触发\n");
                publish_st(OTA_ST_NOWIFI);
            }
            continue;
        }
        kick_pend = false;      /* 过了联网门，正常执行检查 */
#endif

#if OTA_AUTO_POLL
        int64_t now = esp_timer_get_time();
        int64_t jitter = 0;
#if !OTA_TEST_MODE
        jitter = (int64_t)(esp_random() % (OTA_POLL_MS / 5)) - OTA_POLL_MS / 10;
#endif
        next_poll = now + (int64_t)OTA_POLL_MS * 1000 + jitter * 1000;
#else
        next_poll = INT64_MAX;  /* 手动模式：本轮查完不再排程，等下次 kick */
#endif

        manifest_t m;
        esp_err_t e = check_do(&m);
        if (e == ESP_ERR_NOT_FINISHED) {        /* 同版本 */
            backoff_idx = -1;
            publish_st(OTA_ST_UPTODATE);        /* 专用状态：不再依赖 UI 抓到 CHECK */
#if OTA_ASSETS_ENABLE
            e = assets_maybe_update(&m);        /* 完成即重启；失败走退避 */
            if (e != ESP_OK) {
                printf("[OTA ] 资源更新失败（错误码 %u），%u 分钟后重试\n",
                       (unsigned)s_err, (unsigned)(s_backoff_ms[0] / 60000));
                next_poll = esp_timer_get_time() +
                            (int64_t)s_backoff_ms[0] * 1000;
            }
#endif
            continue;
        }
        if (e != ESP_OK) {
            backoff_idx = (backoff_idx < 0) ? 0
                          : (backoff_idx < (int)(sizeof(s_backoff_ms)/sizeof(s_backoff_ms[0])) - 1)
                              ? backoff_idx + 1 : backoff_idx;
            uint32_t back = s_backoff_ms[backoff_idx];
            printf("[OTA ] CHECK 失败（错误码 %u），%u 分钟后重试\n",
                   (unsigned)s_err, (unsigned)(back / 60000));
            publish_st(OTA_ST_FAILED);          /* 检查失败也要让 UI 有反馈（原为静默） */
            next_poll = esp_timer_get_time() + (int64_t)back * 1000;
            continue;
        }
        backoff_idx = -1;

        e = download_do(&m);
        if (e != ESP_OK) {
            printf("[OTA ] 下载/校验失败：%s（错误码 %u）\n",
                   esp_err_to_name(e), (unsigned)s_err);
            next_poll = esp_timer_get_time() +
                        (int64_t)s_backoff_ms[0] * 1000;
            continue;
        }
        /* download_do 成功路径不返回（esp_restart） */
    }
    vTaskDelete(NULL);
}

/* ================= 启动 ================= */

esp_err_t ota_service_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;              /* 幂等 */
    }
    /* NVS 幂等初始化（与 key_provider 同款；radio NVS 是惰性的） */
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) {
        printf("[OTA ] NVS init FAIL %s\n", esp_err_to_name(e));
        return e;
    }
    if (xTaskCreatePinnedToCore(ota_task, "otaSvc", OTA_TASK_STACK,
                                NULL, OTA_TASK_PRIO, &s_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    sha256_boot_kat();          /* #42：刷屏运行时验证 SHA 路径（硬件 SHA 已全局关闭） */
    aesgcm_boot_kat();          /* P4-B：刷屏运行时验证 AES-GCM 路径（HTTPS 依赖） */
    printf("[OTA ] service up（stack %u, poll %us, %s）\n",
           OTA_TASK_STACK, (unsigned)(OTA_POLL_MS / 1000),
           OTA_TEST_MODE ? "TEST" : "PROD");
    return ESP_OK;
}

#else /* !OTA_ENABLE */

esp_err_t ota_service_start(void) { return ESP_OK; }
ota_state_t ota_service_state(void) { return OTA_ST_IDLE; }
ota_err_t ota_service_last_error(void) { return OTA_ERR_NONE; }
uint8_t ota_service_fail_count(void) { return 0; }
void ota_service_set_screen_ready_fn(bool (*fn)(void)) { (void)fn; }
void ota_service_kick(void) { }

#endif /* OTA_ENABLE */
