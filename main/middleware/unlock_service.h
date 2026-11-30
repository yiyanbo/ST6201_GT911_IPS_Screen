/**
 * @file    unlock_service.h
 * @brief   L3 中间层：WiFi 解锁服务（UDP :9911，HMAC-SHA256 挑战-响应）
 *
 * 协议（跨程序对话 #27/#29 + 用户 2026-11-27 拍板：动作占位、HMAC 鉴权）：
 *   HELLO     手机→设备  "ULCK" type=1 ver=1 phone_id(8B)
 *   CHALLENGE 设备→手机  "ULCK" type=2 nonce(16B) dev_id(6B) key_ver(1B)
 *   RESPONSE  手机→设备  "ULCK" type=3 nonce(16B) hmac(32B)
 *   RESULT    设备→手机  "ULCK" type=4 result(1B: 1=OK 2=BAD_MAC 3=REPLAY 4=RATE)
 *
 *   hmac = HMAC-SHA256(K_dev, "UNLOCK1" || nonce || dev_id)
 *   （phone_id 仅作审计字段随 HELLO 上报，不进 HMAC：UDP 无会话状态，
 *     K_dev 已完成设备侧认证；多手机绑定属后续功能，届时引入绑定表）
 *
 * 防护：nonce 一次性（8 条缓存，重放=REPLAY）；限速 1s/次；
 *       连败 5 次冷却 30s（指数退避起点）；常量时间比对。
 * 生命周期：WiFi 有 IP 才 bind，掉 IP 即关（配合射频兜底交替语义）。
 * 事件：成功后向默认事件环 post UNLOCK_EVT_OK（L5 订阅显示提示）。
 */
#ifndef UNLOCK_SERVICE_H
#define UNLOCK_SERVICE_H

#include "esp_event.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 解锁事件基（L5 订阅：esp_event_handler_register(UNLOCK_EVENTS, ...)） */
ESP_EVENT_DECLARE_BASE(UNLOCK_EVENTS);

/** 事件 ID */
typedef enum {
    UNLOCK_EVT_OK = 0,          /* 解锁成功，data = unlock_ok_data_t */
} unlock_event_id_t;

/** UNLOCK_EVT_OK 载荷：来源传输 + 对端（UDP=IP 网络序，BLE=0） */
typedef struct {
    uint8_t  transport;         /* UNLOCK_TR_x */
    uint32_t peer;              /* UDP: 源 IP（网络序）；BLE: 0 */
} unlock_ok_data_t;

enum { UNLOCK_TR_UDP = 0, UNLOCK_TR_BLE = 1 };

/* ---------------- 跨传输协议核心（UDP 与 BLE 共用，2026-11-27） ----------------
 * 安全簿记（nonce 一次性缓存、限速、连败冷却、常量时间比对）都在核心里，
 * 传输层（UDP socket / GATT 特征值）只负责拆包组包。 */

#define UNLOCK_NONCE_LEN    16
#define UNLOCK_HMAC_LEN     32

/** 结果码（RESULT 包 result 字节；BLE notify 同款） */
enum {
    UNLOCK_RES_OK      = 1,
    UNLOCK_RES_BAD_MAC = 2,
    UNLOCK_RES_REPLAY  = 3,
    UNLOCK_RES_RATE    = 4,
    UNLOCK_RES_FAIL    = 5,     /* 通用失败（如 GEO 设防/撤防 NVS 写失败） */
};

/**
 * @brief 处理一次解锁请求：出 16B 挑战 nonce（内部已入防重放缓存）
 * @param peer_tag 日志用传输标签（"UDP"/"BLE"）
 * @param nonce_out 收挑战
 * @return UNLOCK_RES_OK 已出挑战；UNLOCK_RES_RATE 冷却中拒绝
 */
uint8_t unlock_core_challenge_request(const char *peer_tag,
                                      uint8_t nonce_out[UNLOCK_NONCE_LEN]);

/**
 * @brief 校验 RESPONSE：nonce 一次性 + 常量时间 HMAC 比对 + 簿记
 * @param transport UNLOCK_TR_x（进事件载荷）
 * @param peer 对端标识进事件载荷（UDP=源 IP 网络序；BLE=0）
 * @return UNLOCK_RES_OK 成功（内部已 post UNLOCK_EVT_OK）；
 *         UNLOCK_RES_BAD_MAC / REPLAY / RATE
 */
uint8_t unlock_core_verify_response(const uint8_t nonce[UNLOCK_NONCE_LEN],
                                    const uint8_t hmac[UNLOCK_HMAC_LEN],
                                    const char *peer_tag,
                                    uint8_t transport, uint32_t peer);

/** 启动服务任务（在 radio_service_start 之后调用；幂等） */
esp_err_t unlock_service_start(void);

#ifdef __cplusplus
}
#endif

#endif /* UNLOCK_SERVICE_H */
