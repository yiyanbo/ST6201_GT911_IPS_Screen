/**
 * @file    telemetry_service.h
 * @brief   L3 中间层：P1 验收遥测回传（测试期，手机热点供网）
 *
 * 职责：设备连上 WiFi 后，周期性采集一手状态快照（GNSS/G 域/姿态/OTA/
 *       内存水位），POST 到云端 ota-server 的 /telemetry，供助手在云端拉取
 *       做「实测」分析——室外验收拿不到串口日志时的取证通道。
 *
 * 分层纪律（五层单向）：
 *   - 本模块是 L3，只经公开 getter 取数：gnss_get_fix(L2)/geo_fence_get_status
 *     (L3)/attitude_get(L3)/ota_service_state(L3)/heap_caps(IDF)；不反调 L4/L5。
 *   - 发送门控用 radio_service_wifi_connected()（真拿到 IP 才发），不自行开射频。
 *   - 不引入新 CA：TLS 走 esp_crt_bundle_attach（与 weather_client 同款）。
 *
 * 测试期约定：TELEMETRY_ENABLE=1 才编译；周期与 URL 集中在 app_config.h。
 * 数据仅为只读快照上报，不参与任何控制闭环，失败静默退避，绝不影响主流程。
 */
#ifndef TELEMETRY_SERVICE_H
#define TELEMETRY_SERVICE_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 创建遥测任务（幂等）；TELEMETRY_ENABLE=0 时空实现返回 ESP_OK */
esp_err_t telemetry_service_start(void);

/**
 * @brief 请求立即上报一帧（测试期按需触发用，UDP 命令或 UI 可调）
 *
 * 只置标志，下一次任务循环（≤1s）执行；未连 WiFi 时本帧丢弃并等下一周期。
 */
void telemetry_service_kick(void);

/** @brief 最近一次上报是否成功（诊断用） */
bool telemetry_service_last_ok(void);

#ifdef __cplusplus
}
#endif

#endif /* TELEMETRY_SERVICE_H */
