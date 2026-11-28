/**
 * @file    key_provider.c
 * @brief   L3 中间层：解锁密钥提供者（实现见头文件说明）
 *
 * 实现说明：IDF v6.1 的 mbedTLS 6.x 把 mbedtls_md_hmac / mbedtls_sha256
 * 等传统 API 藏进 MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS 守卫，公开路径是
 * PSA Crypto（psa_mac_compute）。阶段二切 esp_hmac_calculate(HMAC_UP)
 * 时只需替换本文件的 hmac_kdev() 后端。
 */
#include <string.h>
#include "esp_err.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "key_provider.h"

#define KROOT_NVS_NS    "unlock"
#define KROOT_NVS_KEY   "kroot"
#define KROOT_LEN       32

static uint8_t  s_dev_id[KEYP_DEV_ID_LEN];
static psa_key_id_t s_kdev_id = 0;      /* K_dev 的 PSA 槽（RAM 常驻） */
static bool     s_ready;

/* ---------------- 内部工具 ---------------- */

/** 一次性 HMAC：临时导入原始密钥 → psa_mac_compute → 销毁。
 *  仅限低频调用（自检、K_dev 派生）；运行时走 s_kdev_id 常驻槽。 */
static esp_err_t hmac_with_raw_key(const uint8_t *key, size_t key_len,
                                   const void *msg, size_t msg_len,
                                   uint8_t out[32])
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    /* bits 必须与实际密钥长度一致：自检用 4 字节 "Jefe"，固定 256 位
     * 会被 psa_import_key 以 INVALID_ARGUMENT 拒绝（踩过） */
    psa_set_key_bits(&attr, key_len * 8);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));

    mbedtls_svc_key_id_t kid;
    psa_status_t st = psa_import_key(&attr, key, key_len, &kid);
    if (st != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    size_t out_len = 0;
    st = psa_mac_compute(kid, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                         msg, msg_len, out, 32, &out_len);
    psa_destroy_key(kid);
    return (st == PSA_SUCCESS && out_len == 32) ? ESP_OK : ESP_FAIL;
}

/** K_dev 域分离 HMAC（unlock_service 每次解锁调用一次） */
static esp_err_t hmac_kdev(const char *domain,
                           const void *msg, size_t msg_len,
                           uint8_t out[32])
{
    /* domain 拼接：PSA 单缓冲，域 < 16B + msg <= 16B，栈上 64B 足够 */
    uint8_t buf[64];
    size_t dlen = strlen(domain);
    if (dlen + msg_len > sizeof(buf)) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buf, domain, dlen);
    memcpy(buf + dlen, msg, msg_len);

    size_t out_len = 0;
    psa_status_t st = psa_mac_compute(s_kdev_id,
                                      PSA_ALG_HMAC(PSA_ALG_SHA_256),
                                      buf, dlen + msg_len,
                                      out, 32, &out_len);
    return (st == PSA_SUCCESS && out_len == 32) ? ESP_OK : ESP_FAIL;
}

/** RFC 4231 Test Case 2 已知答案：验证 HMAC-SHA256 路径正确性。
 *  key="Jefe" data="what do ya want for nothing?"
 *  期望 5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843 */
static esp_err_t selftest(void)
{
    static const uint8_t expect[32] = {
        0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e,
        0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
        0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83,
        0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43,
    };
    uint8_t got[32];
    uint8_t data[28];
    memcpy(data, "what do ya want for nothing?", 28);

    esp_err_t err = hmac_with_raw_key((const uint8_t *)"Jefe", 4,
                                      data, 28, got);
    if (err != ESP_OK || memcmp(got, expect, 32) != 0) {
        printf("[KEYP] 自检 FAILED (err=%s)\n", esp_err_to_name(err));
        return ESP_FAIL;
    }
    printf("[KEYP] RFC4231 自检通过\n");
    return ESP_OK;
}

/* ---------------- 对外接口 ---------------- */

esp_err_t key_provider_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    /* NVS 不保证在前面就绪：radio_service_start 只建任务，nvs_flash_init
     * 在其 base_init（首次开射频）才跑，而 unlock_service_start 早于它。
     * 这里做幂等初始化（与 wifi_config ensure_nvs 同款，擦除分支用标志
     * 锁住避免多处并发重复擦）。 */
    static bool s_nvs_ready;
    if (!s_nvs_ready) {
        esp_err_t e = nvs_flash_init();
        if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
            nvs_flash_erase();
            e = nvs_flash_init();
        }
        if (e != ESP_OK) {
            printf("[KEYP] nvs_flash_init FAILED: %s\n", esp_err_to_name(e));
            return e;
        }
        s_nvs_ready = true;
    }

    psa_status_t st = psa_crypto_init();
    if (st != PSA_SUCCESS) {
        printf("[KEYP] psa_crypto_init FAILED: %d\n", (int)st);
        return ESP_FAIL;
    }

    /* 设备 ID：STA MAC */
    esp_read_mac(s_dev_id, ESP_MAC_WIFI_STA);

    /* K_root：NVS 读，没有则生成（首次开机）。只在派生期间短暂进 PSA 槽，
     * 派生完立即销毁——RAM 常驻的只有 K_dev 槽。 */
    nvs_handle_t h;
    esp_err_t err = nvs_open(KROOT_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        printf("[KEYP] nvs_open FAILED: %s\n", esp_err_to_name(err));
        return err;
    }
    uint8_t kroot[KROOT_LEN];
    size_t len = KROOT_LEN;
    err = nvs_get_blob(h, KROOT_NVS_KEY, kroot, &len);
    if (err == ESP_OK && len == KROOT_LEN) {
        printf("[KEYP] K_root 已加载 (v%d)\n", KEYP_KEY_VER);
    } else {
        esp_fill_random(kroot, KROOT_LEN);
        err = nvs_set_blob(h, KROOT_NVS_KEY, kroot, KROOT_LEN);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        if (err != ESP_OK) {
            printf("[KEYP] K_root 写入 FAILED: %s\n", esp_err_to_name(err));
            nvs_close(h);
            return err;
        }
        printf("[KEYP] K_root 首次生成并已保存 (v%d)\n", KEYP_KEY_VER);
    }
    nvs_close(h);

    /* K_dev = HMAC(K_root, "KDF1" || dev_id) */
    uint8_t kdf_in[4 + KEYP_DEV_ID_LEN];
    uint8_t kdev[32];
    memcpy(kdf_in, "KDF1", 4);
    memcpy(kdf_in + 4, s_dev_id, KEYP_DEV_ID_LEN);
    err = hmac_with_raw_key(kroot, KROOT_LEN, kdf_in, sizeof(kdf_in), kdev);
    memset(kroot, 0, KROOT_LEN);            /* 派生完即擦栈副本 */
    if (err != ESP_OK) {
        printf("[KEYP] K_dev 派生 FAILED\n");
        return err;
    }

    /* K_dev 常驻 PSA 槽 */
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    st = psa_import_key(&attr, kdev, 32, &s_kdev_id);
    memset(kdev, 0, 32);
    if (st != PSA_SUCCESS) {
        printf("[KEYP] K_dev 导入 PSA FAILED: %d\n", (int)st);
        return ESP_FAIL;
    }

    err = selftest();
    if (err != ESP_OK) {
        return err;
    }

    s_ready = true;
    return ESP_OK;
}

esp_err_t key_provider_kdev_hmac(const char *domain,
                                 const void *msg, size_t msg_len,
                                 uint8_t out[32])
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    return hmac_kdev(domain, msg, msg_len, out);
}

const uint8_t *key_provider_dev_id(void)
{
    return s_dev_id;
}
