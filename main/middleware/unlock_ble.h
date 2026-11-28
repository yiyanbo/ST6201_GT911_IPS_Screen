/**
 * @file    unlock_ble.h
 * @brief   L3 中间层：BLE 解锁 GATT 服务（阶段一，2026-11-27）
 *
 * 与 WiFi 解锁（unlock_service，UDP）共用同一套协议核心与密钥
 * （unlock_core_* + K_dev），传输不同、安全簿记相同。
 *
 * GATT 布局（自定义 128bit UUID，基址 8A5C00xx-6A4F-4B6A-9C3D-0F8E1D2C3B4A）：
 *   Service   8A5C0001-...
 *   TX 特征   8A5C0002-...  Notify，设备→手机（挑战/结果）
 *   RX 特征   8A5C0003-...  Write，手机→设备（请求/响应）
 *
 * 帧格式（GATT 层免 magic/ver，1 字节 type + 定长 body）：
 *   HELLO     RX write  type=1                → TX notify type=2 nonce(16) dev_id(6) key_ver(1)
 *   RESPONSE  RX write  type=3 nonce(16) hmac(32) → TX notify type=4 result(1)
 *
 *   hmac = HMAC-SHA256(K_dev, "UNLOCK1" || nonce)   —— 与 UDP 完全一致
 *
 * 配对：LE Secure Connections + MITM，设备 IO 能力 DisplayOnly，
 * 配对码由设备生成并经 UNLOCK_EVT_PASSKEY 事件交 L5 屏幕显示。
 */
#ifndef UNLOCK_BLE_H
#define UNLOCK_BLE_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 向当前 BLE 协议栈注册解锁 GATT 服务
 *
 * 每次协议栈冷启动（bt_on）都要调一次：nimble_port_deinit 会清掉
 * GATT 注册表。必须在 nimble_port_init() 之后、nimble_port_freertos_init()
 * 之前调用（服务随 host sync 自动 start）。
 */
esp_err_t unlock_ble_stack_init(void);

#ifdef __cplusplus
}
#endif

#endif /* UNLOCK_BLE_H */
