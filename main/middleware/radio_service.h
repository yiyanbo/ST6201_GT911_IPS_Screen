/**
 * @file    radio_service.h
 * @brief   L2 中间层：片上射频服务（BLE / WiFi 的真实开关）
 *
 * 为什么单独成模块：UI 只应知道"蓝牙开/关"这件事，不该知道 esp_bt_controller_*
 * 或 esp_wifi_* 的调用顺序、也不该承担 200~800ms 的初始化耗时。
 *
 * 设计要点：
 *   - **异步**：request 只入队立即返回，真正的 init/deinit 在专用任务里做，
 *     因此点按钮不会卡住 UI 循环（抽屉动画、爱心渐隐照常）
 *   - **幂等**：同一状态重复请求直接丢弃，避免反复 init 泄漏
 *   - **状态分离**：s_on 是"已生效"，s_req 是"目标"，两者不等就说明在切换中
 *   - 关闭时真正反初始化（esp_wifi_deinit / esp_bt_controller_deinit），
 *     把 RAM 还回去，而不是只 stop
 */
#ifndef RADIO_SERVICE_H
#define RADIO_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "wifi_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RADIO_BT = 0,
    RADIO_WIFI,
    RADIO_COUNT
} radio_id_t;

/* ---------------- WiFi 扫描（供设置界面使用） ----------------
 * 扫描必须阻塞 1.5~3s，绝不能放在 UI 任务里（会冻住整个渲染），
 * 所以统一投递到 radio 任务执行，UI 侧只轮询状态与结果。
 */

/** 缓存 AP 数量上限（按信号强度排序后截断） */
#define RADIO_AP_MAX   8

typedef enum {
    RADIO_SCAN_IDLE = 0,        /* 尚未扫描过 */
    RADIO_SCAN_RUNNING,         /* 扫描进行中 */
    RADIO_SCAN_DONE,            /* 已完成，结果可读 */
    RADIO_SCAN_ERROR,           /* 失败（WiFi 未能启动等） */
} radio_scan_state_t;

typedef struct {
    char   ssid[WIFI_CFG_SSID_MAX];
    int8_t rssi;
    bool   secure;              /* 需要密码 */
} radio_ap_t;

/** @brief 创建服务任务、初始化 NVS/事件循环（不打开任何射频） */
esp_err_t radio_service_start(void);

/** @brief 射频当前是否已启用（真实状态，不是意图） */
bool radio_service_is_on(radio_id_t id);

/** @brief 是否正在切换（已请求但尚未完成） */
bool radio_service_is_busy(radio_id_t id);

/**
 * @brief 请求开关（异步）
 * @return 目标状态；若该射频正在切换中则返回当前目标（不重复排队）
 */
bool radio_service_request(radio_id_t id, bool on);

/** @brief 翻转并返回新的目标状态 */
bool radio_service_toggle(radio_id_t id);

/** @brief 名字（"BT" / "WIFI"） */
const char *radio_service_name(radio_id_t id);

/* ---------------- WiFi 扫描与凭证 ---------------- */

/**
 * @brief 请求扫描（异步，立即返回）
 *
 * WiFi 未打开时会先自动打开再扫描。扫描结果按信号强度降序、
 * 同 SSID 去重后缓存在模块内部。
 */
void radio_service_scan_start(void);

/** @brief 当前扫描状态 */
radio_scan_state_t radio_service_scan_state(void);

/**
 * @brief 拷贝扫描结果
 * @return 实际写入的条数（按 RSSI 降序）
 */
int radio_service_scan_copy(radio_ap_t *out, int max);

/**
 * @brief 保存新凭证并立即用它连接（异步）
 *
 * 写入 NVS 后，若 WiFi 已开启则断开重连；未开启则直接打开。
 * 设置界面点"确定"时调用。
 */
esp_err_t radio_service_apply_wifi(const char *ssid, const char *pass);

/** @brief 是否已获取到 IP（真的连上了，不只是射频开着） */
bool radio_service_wifi_connected(void);

/** @brief 已保存的 SSID（无则返回 false） */
bool radio_service_saved_ssid(char *out, size_t out_len);

/* ---------------- OTA 占用（P4-A，#38 补充项 5） ----------------
 * OTA 下载期间独占射频：BT 让位（堆互斥）、WiFi 必须在位。
 * 策略收口在 radio_service，ota_service 只调这一对窄接口。 */

/**
 * @brief 请求为 OTA 独占射频（阻塞至 WiFi 就绪或超时）
 *
 * 动作：关 BT + 开 WiFi + 进入 hold 态（hold 期间 BT 开启请求被拒绝、
 * 兜底交替停用）。幂等；调用方任意任务上下文（内部异步下发请求）。
 *
 * @param timeout_ms 等待 WiFi 拿到 IP 的超时（建议 ≥15000）
 * @return ESP_OK 已就绪；ESP_ERR_TIMEOUT 超时（hold 保持，可重试或 release）
 */
esp_err_t radio_service_acquire_for_ota(uint32_t timeout_ms);

/** @brief 释放 OTA 占用（WiFi 保持现状，BT 由用户自行决定是否再开） */
void radio_service_release_for_ota(void);

#ifdef __cplusplus
}
#endif

#endif /* RADIO_SERVICE_H */
