/**
 * @file    sntp_client.h
 * @brief   L2 中间层：SNTP 网络授时
 *
 * 与 time_service 的分工：本层只负责"从网络拿到一个可信的 UTC 秒并交出去"，
 * 不维护任何时间状态。拿到之后立即调用 time_service_set_unix()，
 * 由时间服务决定是否采纳（PPS 已锁定时它会拒绝改动秒相位）。
 */
#ifndef SNTP_CLIENT_H
#define SNTP_CLIENT_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 SNTP 客户端（幂等）
 *
 * 必须在 WiFi 拿到 IP 之后调用。内部使用 POLL 模式，lwIP 会按
 * CONFIG_LWIP_SNTP_UPDATE_DELAY（默认 1 小时）自动重同步，无需自己做定时器。
 *
 * 服务器顺序：ntp.aliyun.com → cn.pool.ntp.org。
 *
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 表示 lwIP 未就绪
 */
esp_err_t sntp_client_start(void);

/** @brief 停止 SNTP（WiFi 关闭前调用，保证 RAM 归还） */
void sntp_client_stop(void);

/** @brief 是否已经成功同步过至少一次 */
bool sntp_client_synced(void);

#ifdef __cplusplus
}
#endif

#endif /* SNTP_CLIENT_H */
