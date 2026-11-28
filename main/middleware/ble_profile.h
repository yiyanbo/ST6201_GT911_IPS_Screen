/**
 * @file    ble_profile.h
 * @brief   L2 中间层：BLE 身份与可发现性（设备名 + 广播）
 *
 * 职责边界：
 *   - radio_service 只管**协议栈生命周期**（init / deinit / 内存归还）
 *   - 本模块只管**BLE 对外长什么样**：设备名、广播包、连接事件
 *   - 两者都不碰 UI；UI 只看到 radio_service 的 on/off
 *
 * 为什么独立成模块：以后要加 GATT 服务（臂甲项目要传姿态数据）时，
 * 服务注册、特征值回调都应落在这里，而不是继续堆进 radio_service。
 *
 * 调用时序（必须遵守）：
 *   nimble_port_init()  ->  ble_profile_init()  ->  nimble_port_freertos_init()
 * 因为 ble_hs_cfg（含 sync_cb）必须在 host 任务启动前配置好。
 */
#ifndef BLE_PROFILE_H
#define BLE_PROFILE_H

#include "esp_err.h"
#include "esp_event.h"

#ifdef __cplusplus
extern "C" {
#endif

/** BLE 配对事件基（L5 订阅显示配对码） */
ESP_EVENT_DECLARE_BASE(BLE_PROFILE_EVENTS);

/** 事件 ID：配对码就绪，data = uint32_t（6 位数字） */
typedef enum {
    BLE_PROFILE_EVT_PASSKEY = 0,
} ble_profile_event_id_t;

/**
 * @brief 配置 BLE 身份：注册同步/复位回调、初始化 GAP 服务、写入设备名
 *
 * 必须在 nimble_port_init() 之后、nimble_port_freertos_init() 之前调用。
 * 广播不在这里启动 —— 要等 host 与 controller 同步完成（sync_cb）才有地址可用。
 *
 * @return ESP_OK 成功；ESP_FAIL 表示 GAP 服务或设备名设置失败
 */
esp_err_t ble_profile_init(void);

/** @brief 当前对外广播的设备名（来自 app_config.h 的 BLE_DEVICE_NAME） */
const char *ble_profile_name(void);

#ifdef __cplusplus
}
#endif

#endif /* BLE_PROFILE_H */
