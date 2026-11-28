/**
 * @file    key_provider.h
 * @brief   L3 中间层：解锁密钥提供者（BLE/WiFi 解锁共用的密钥抽象）
 *
 * 设计（跨程序对话 #27/#29 定稿）：
 *   K_root 32B：首次开机由硬件 RNG 生成，存 NVS（命名空间 "unlock"）。
 *               阶段二烧进 eFuse HMAC_UP 键块后，NVS 副本删除——接口不变。
 *   K_dev     = HMAC-SHA256(K_root, "KDF1" || dev_id)，开机派生一次驻留内存。
 *   阶段一    mbedTLS 软实现；阶段二换 esp_hmac_calculate()（HMAC_UP），
 *               只改本文件实现，协议与手机端零改动（key_provider 换后端）。
 *
 * 安全纪律：K_root/K_dev 永不打印、不进日志；对外只有"用 K_dev 算 HMAC"。
 */
#ifndef KEY_PROVIDER_H
#define KEY_PROVIDER_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KEYP_DEV_ID_LEN   6      /* 设备 ID（STA MAC） */
#define KEYP_KEY_VER      1      /* 密钥版本：换根密钥/换派生算法时 +1 */

/** 初始化：读/生成 K_root、派生 K_dev、跑 RFC4231 自检。可重复调用（幂等）。 */
esp_err_t key_provider_init(void);

/** K_dev 域分离 HMAC：out = HMAC-SHA256(K_dev, domain || msg)。
 *  domain 用于用途分离（如 "UNLOCK1"），防同一密钥跨协议复用。 */
esp_err_t key_provider_kdev_hmac(const char *domain,
                                 const void *msg, size_t msg_len,
                                 uint8_t out[32]);

/** 设备 ID（STA MAC，6B），绑定/协议用 */
const uint8_t *key_provider_dev_id(void);

#ifdef __cplusplus
}
#endif

#endif /* KEY_PROVIDER_H */
