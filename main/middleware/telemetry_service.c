/**
 * @file    telemetry_service.c
 * @brief   L3 中间层：P1 验收遥测回传实现（详见 telemetry_service.h）
 *
 * 发送模型：独立低优先级任务，周期 TELEMETRY_PERIOD_MS；仅在
 * radio_service_wifi_connected()==true（真拿到 IP）时才组包发送。
 * 组包只读各模块公开 getter，不写任何状态、不参与控制闭环。
 *
 * TLS：esp_crt_bundle_attach（与 weather_client 同款，已验证编译/运行），
 * 不引入新 CA、不改 OTA 核心。域名与 OTA 同为 CloudBase 公网网关。
 *
 * 失败处理：HTTP 非 2xx 或网络错误只打日志 + 标记 last_ok=false，
 * 下一周期照常重试（周期本身够长，不构成打爆）。任务栈内部单向依赖。
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"

#include "app_config.h"
#include "radio_service.h"
#include "gnss_atgm336h.h"
#include "geo_fence.h"
#include "attitude.h"
#include "ota_service.h"
#include "telemetry_service.h"

#if TELEMETRY_ENABLE

/* ---------------- 策略参数 ---------------- */
#define TLM_TASK_STACK      10240       /* TLS 握手与 HTTP 客户端同栈（同 WX） */
#define TLM_TASK_PRIO       3           /* 低于 tskComm(14)/OTA(10)，取证不抢主流程 */
#define TLM_TASK_CORE       0
#define TLM_URL             TELEMETRY_URL
#define TLM_TOKEN           TELEMETRY_TOKEN
#define TLM_UA              "ESP32S3-Telemetry/1.0"
#define TLM_BODY_CAP        1024        /* 一帧 JSON 上限，固定缓冲 */
#define TLM_TIMEOUT_MS      10000

/* ---------------- 状态（仅本任务 + 只读查询） ---------------- */
static bool     s_started;
static bool     s_last_ok;
static volatile bool s_kick;

/* ---------------- 单帧采集组包 ----------------
 * 只经公开 getter 取一手值；字段命名稳定，便于云端按 key 分析。
 * 返回一个静态缓冲指针（任务私有，非线程安全，仅本任务内使用）。 */
static const char *build_frame(void)
{
    static char body[TLM_BODY_CAP];

    /* 版本：从 app description 读（单一真源 version.txt 经 CMake 注入） */
    const esp_app_desc_t *desc = esp_app_get_description();
    const char *ver = (desc != NULL) ? desc->version : "unknown";

    /* GNSS（L2 板级快照） */
    gnss_fix_t gx;
    gnss_get_fix(&gx);

    /* G 域防丢状态（L3） */
    geo_status_t gs;
    memset(&gs, 0, sizeof(gs));
#if GEO_ENABLE
    geo_fence_get_status(&gs);
#endif

    /* 姿态（L3） */
    attitude_state_t at;
    memset(&at, 0, sizeof(at));
    attitude_get(&at);

    /* 内存水位（内部堆） */
    uint32_t heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t heap_min  = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);

    uint32_t t_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

    int n = snprintf(body, sizeof(body),
        "{\"v\":\"%s\",\"t\":%" PRIu32
        ",\"gn\":{\"fx\":%d,\"q\":%d,\"s\":%d,\"v\":%d,\"snr\":%d"
        ",\"lat\":%.6f,\"lon\":%.6f,\"alt\":%.1f,\"hdop\":%.2f"
        ",\"spd\":%.2f,\"crs\":%.1f}"
        ",\"geo\":{\"st\":%d,\"src\":%u,\"av\":%d,\"lost\":%d"
        ",\"out\":%d,\"cnt\":%d,\"dist\":%.1f,\"rad\":%.0f}"
        ",\"att\":{\"st\":%u,\"roll\":%.2f,\"pitch\":%.2f,\"droll\":%.2f,\"dpitch\":%.2f,\"w\":%.1f}"
        ",\"ota\":{\"st\":%d,\"fail\":%u}"
        ",\"mem\":{\"free\":%" PRIu32 ",\"min\":%" PRIu32 "}"
        ",\"wifi\":1}",
        ver, t_ms,
        gx.fix_valid ? 1 : 0, gx.fix_quality, gx.sats_used, gx.sats_in_view, gx.snr,
        gx.lat, gx.lon, (double)gx.alt, (double)gx.hdop,
        (double)gx.speed_mps, (double)gx.course_deg,
        (int)gs.state, (unsigned)gs.alarm_src,
        gs.armed_valid ? 1 : 0, gs.pos_lost ? 1 : 0,
        gs.out_count, gs.alarm_count, (double)gs.distance_m, (double)geo_fence_radius_m(),
        (unsigned)at.state, (double)at.roll_deg, (double)at.pitch_deg,
        (double)at.d_roll_deg, (double)at.d_pitch_deg, (double)at.gyro_abs_dps,
        (int)ota_service_state(), (unsigned)ota_service_fail_count(),
        heap_free, heap_min);

    if (n < 0 || n >= (int)sizeof(body)) {
        /* 极端截断：退回最小帧，保证云端至少收到「设备活着 + 版本 + 水位」 */
        snprintf(body, sizeof(body),
                 "{\"v\":\"%s\",\"t\":%" PRIu32 ",\"trunc\":1,\"mem\":%" PRIu32 "}",
                 ver, t_ms, heap_free);
    }
    return body;
}

/* ---------------- 发送一帧 ---------------- */
static void send_once(void)
{
    /* 门控：真拿到 IP 才发（不自行开射频，遵守射频互斥） */
    if (!radio_service_wifi_connected()) {
        return;
    }

    const char *body = build_frame();

    esp_http_client_config_t cfg = {
        .url               = TLM_URL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms        = TLM_TIMEOUT_MS,
        .buffer_size       = 512,
        .buffer_size_tx    = 256,
        .method            = HTTP_METHOD_POST,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        s_last_ok = false;
        return;
    }

    esp_http_client_set_header(cli, "Content-Type", "application/json");
    esp_http_client_set_header(cli, "User-Agent", TLM_UA);
    esp_http_client_set_header(cli, "X-TLM-TOKEN", TLM_TOKEN);
    esp_http_client_set_post_field(cli, body, (int)strlen(body));

    esp_err_t err = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);

    if (err == ESP_OK && status >= 200 && status < 300) {
        if (!s_last_ok) {
            printf("[TLM] upload OK http=%d bytes=%d\n", status, (int)strlen(body));
        }
        s_last_ok = true;
    } else {
        printf("[TLM] upload FAIL err=%s http=%d (silent retry next period)\n",
               esp_err_to_name(err), status);
        s_last_ok = false;
    }

    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
}

/* ---------------- 任务 ---------------- */
static void tlm_task(void *arg)
{
    (void)arg;
    int64_t next_us = esp_timer_get_time();   /* 启动即尝试一帧 */

    printf("[TLM] up prio=%d core=%d period=%lums url=%s\n",
           TLM_TASK_PRIO, xPortGetCoreID(),
           (unsigned long)TELEMETRY_PERIOD_MS, TLM_URL);

    for (;;) {
        if (s_kick) {
            s_kick = false;
            next_us = esp_timer_get_time();   /* 即时请求：本轮就发 */
        }
        if (esp_timer_get_time() >= next_us) {
            send_once();
            next_us = esp_timer_get_time() + (int64_t)TELEMETRY_PERIOD_MS * 1000LL;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* ---------------- 对外接口 ---------------- */
esp_err_t telemetry_service_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    if (xTaskCreatePinnedToCore(tlm_task, "telemetry", TLM_TASK_STACK,
                                NULL, TLM_TASK_PRIO, NULL, TLM_TASK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

void telemetry_service_kick(void)
{
    s_kick = true;
}

bool telemetry_service_last_ok(void)
{
    return s_last_ok;
}

#else /* !TELEMETRY_ENABLE */

esp_err_t telemetry_service_start(void) { return ESP_OK; }
void telemetry_service_kick(void) { }
bool telemetry_service_last_ok(void) { return false; }

#endif /* TELEMETRY_ENABLE */
