/**
 * @file    geo_fence.c
 * @brief   L3 中间件：定位防丢三级状态机实现（设计包 05§3 全量 19 条迁移表）
 *
 * 状态机照抄 05§3，不另起一套。要点：
 *   1. alarm_src 是共态位域：bit0=GEO（可自动清）、bit1=TILT（只能人工清），
 *      退出 ALARMING 的唯一条件是 alarm_src==0；
 *   2. NVS 只存用户设防意图 geo_armed 与半径，基准点/计数/失效计时全内存态，
 *      重启后 armed_valid=0 等首个有效点重锁基准——避免断电位移误报；
 *   3. 定位失效期间保持最后点、out_count 冻结、不计数；30s 标失效并提示；
 *   4. G-08 静止漂移抑制：speed<0.5 且跳变>20m 的点丢弃。
 *
 * 事件位映射（位序相反，勿搞混）：
 *   alarm_src bit0(GEO)  → IPC_ALARM_GEOFENCE (BIT1)
 *   alarm_src bit1(TILT) → IPC_ALARM_TIPOVER  (BIT0)
 * TILT 位由姿态域置位（本模块不产生），本模块在 INIT 时从姿态域读取并纳入
 * alarm_src 共态；TILT 的人工复位仍由姿态域负责（本模块只响应 GEO 部分）。
 */
#include "geo_fence.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "ipc_bus.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define GEO_TAG "GEOF"

#define GEO_NS          "veh"               /* 与设计包 11 / OTA 同命名空间 */
#define GEO_KEY_ARMED   "geo_armed"         /* u8：用户设防意图（唯一持久化状态） */
#define GEO_KEY_RADIUS  "geo_radius"        /* u32：半径，米 */

/* ---- 状态机内存态（全部不持久化，重启清零） ---- */
typedef struct {
    geo_state_t state;
    bool        armed_valid;      /* 是否已锁定基准点 */
    bool        pos_lost;         /* 定位失效标记（>30s） */
    uint8_t     alarm_src;        /* bit0=GEO bit1=TILT */

    double      base_lat, base_lon;   /* 基准点（设防锁定，不存 NVS） */
    double      last_lat, last_lon;   /* 上次有效点（失效期间保持） */
    int         out_count;        /* 连续越界次数 */
    int         alarm_count;      /* 回半径连续确认次数 */
    uint32_t    fix_age_ms;       /* 距最近有效定位（失效期间累加） */
    uint32_t    arm_wait_ms;      /* 设防等待计时 */
    uint32_t    arm_start_ms;     /* 设防/恢复时刻，arm_wait 从此起算 */
    uint32_t    last_valid_ms;    /* 最近一次有效定位时间戳 */
    bool        has_last;         /* 是否已有一个有效点 */

    float       radius_m;         /* 当前半径（NVS 恢复或默认 200m） */
    bool        armed_nvs;        /* NVS 中的用户设防意图 */
    geo_reason_t reason;
    bool        inited;
} geo_ctx_t;

static geo_ctx_t s_ctx;

static uint32_t geo_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

/* ---- alarm_src ↔ 事件位映射（位序相反，集中在此，避免散落出错） ---- */
static void geo_sync_event_bits(void)
{
    ipc_bus_t *ipc = ipc_bus();
    if (ipc == NULL || ipc->eg_alarm == NULL) {
        return;
    }
    /* alarm_src bit0(GEO) → BIT1；GEO 位由本模块独占，先清后置保证 sticky 一致 */
    if (s_ctx.alarm_src & GEO_ALARM_SRC_GEO) {
        xEventGroupSetBits(ipc->eg_alarm, IPC_ALARM_GEOFENCE);
    } else {
        xEventGroupClearBits(ipc->eg_alarm, IPC_ALARM_GEOFENCE);
    }
}

/* Haversine 距离（米） */
static double geo_haversine_m(double lat1, double lon1, double lat2, double lon2)
{
    const double R = 6371000.0;
    double dlat = (lat2 - lat1) * M_PI / 180.0;
    double dlon = (lon2 - lon1) * M_PI / 180.0;
    double a = sin(dlat / 2.0) * sin(dlat / 2.0) +
               cos(lat1 * M_PI / 180.0) * cos(lat2 * M_PI / 180.0) *
               sin(dlon / 2.0) * sin(dlon / 2.0);
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    return 2.0 * R * asin(sqrt(a));
}

static void geo_enter_alarming(void)
{
    if (s_ctx.state != GEO_STATE_ALARMING) {
        s_ctx.state = GEO_STATE_ALARMING;
        printf("[%s] ALARMING: alarm_src=0x%02x dist=%.1fm out=%d\n",
               GEO_TAG, s_ctx.alarm_src,
               geo_haversine_m(s_ctx.base_lat, s_ctx.base_lon,
                               s_ctx.last_lat, s_ctx.last_lon),
               s_ctx.out_count);
    }
    geo_sync_event_bits();
}

static void geo_leave_alarming_if_clear(void)
{
    /* 唯一退出条件：alarm_src==0（TILT 只能人工清，GEO 可自动清） */
    if (s_ctx.state == GEO_STATE_ALARMING && s_ctx.alarm_src == 0) {
        s_ctx.state = GEO_STATE_ARMED;
        s_ctx.alarm_count = 0;
        printf("[%s] ALARM cleared -> ARMED\n", GEO_TAG);
    }
    geo_sync_event_bits();
}

esp_err_t geo_fence_init(void)
{
    if (s_ctx.inited) {
        return ESP_OK;
    }
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.state = GEO_STATE_DISARMED;
    s_ctx.radius_m = GEO_RADIUS_M_DEFAULT;
    s_ctx.reason = GEO_REASON_OK;

    nvs_handle_t h;
    esp_err_t err = nvs_open(GEO_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        uint8_t armed = 0;
        if (nvs_get_u8(h, GEO_KEY_ARMED, &armed) == ESP_OK && armed) {
            s_ctx.armed_nvs = true;
        }
        uint32_t radius = 0;
        if (nvs_get_u32(h, GEO_KEY_RADIUS, &radius) == ESP_OK && radius >= 10) {
            s_ctx.radius_m = (float)radius;
        }
        nvs_close(h);
    }

    /* 断电/OTA 恢复：DISARMED 保持；ARMED/ALARMING 统一恢复为 ARMED +
     * armed_valid=0 + 60s 等待（设计包 05 L200/L202）。基准点不恢复。 */
    if (s_ctx.armed_nvs) {
        s_ctx.state = GEO_STATE_ARMED;
        s_ctx.armed_valid = false;
        s_ctx.arm_start_ms = geo_now_ms();   /* 恢复时刻起算 60s 等待 */
        s_ctx.arm_wait_ms = 0;
        s_ctx.reason = GEO_REASON_ARM_WAIT;
        printf("[%s] restored ARMED (armed_valid=0, wait 60s for first fix)\n", GEO_TAG);
    } else {
        printf("[%s] restored DISARMED\n", GEO_TAG);
    }
    s_ctx.inited = true;
    return ESP_OK;
}

static esp_err_t geo_write_nvs_armed(uint8_t armed)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(GEO_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, GEO_KEY_ARMED, armed);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t geo_fence_arm(void)
{
    if (!s_ctx.inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ctx.armed_nvs = true;
    (void)geo_write_nvs_armed(1);

    /* 用户设防：有有效点则立即锁基准，否则 ARMED + armed_valid=0 + 60s 等待 */
    s_ctx.state = GEO_STATE_ARMED;
    s_ctx.out_count = 0;
    s_ctx.alarm_count = 0;
    s_ctx.alarm_src = 0;
    s_ctx.pos_lost = false;
    s_ctx.fix_age_ms = 0;

    if (s_ctx.has_last && !s_ctx.pos_lost) {
        s_ctx.base_lat = s_ctx.last_lat;
        s_ctx.base_lon = s_ctx.last_lon;
        s_ctx.armed_valid = true;
        s_ctx.arm_wait_ms = 0;
        s_ctx.reason = GEO_REASON_OK;
        printf("[%s] ARMED, base locked (%.6f,%.6f)\n",
               GEO_TAG, s_ctx.base_lat, s_ctx.base_lon);
    } else {
        s_ctx.armed_valid = false;
        s_ctx.arm_start_ms = geo_now_ms();
        s_ctx.arm_wait_ms = 0;
        s_ctx.reason = GEO_REASON_ARM_WAIT;
        printf("[%s] ARMED, waiting first valid fix (60s)\n", GEO_TAG);
    }
    geo_sync_event_bits();
    return ESP_OK;
}

esp_err_t geo_fence_disarm(void)
{
    if (!s_ctx.inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ctx.armed_nvs = false;
    (void)geo_write_nvs_armed(0);

    s_ctx.state = GEO_STATE_DISARMED;
    s_ctx.armed_valid = false;
    s_ctx.out_count = 0;
    s_ctx.alarm_count = 0;
    s_ctx.alarm_src = 0;          /* 撤防清全部告警（含 GEO；TILT 由姿态域自理） */
    s_ctx.pos_lost = false;
    s_ctx.fix_age_ms = 0;
    s_ctx.arm_wait_ms = 0;
    s_ctx.reason = GEO_REASON_OK;
    s_ctx.base_lat = s_ctx.base_lon = 0.0;
    geo_sync_event_bits();
    printf("[%s] DISARMED\n", GEO_TAG);
    return ESP_OK;
}

/* ---- 采纳门限：sats>=6 && hdop<=2 ---- */
static bool geo_fix_accepted(const geo_fix_t *fix)
{
    return fix->has_fix && fix->sats >= GEO_SATS_MIN && fix->hdop <= GEO_HDOP_MAX;
}

void geo_fence_feed(const geo_fix_t *fix)
{
    if (!s_ctx.inited || fix == NULL) {
        return;
    }
    uint32_t now = fix->ts_ms ? fix->ts_ms : geo_now_ms();

    /* 同步姿态域的 TILT 位到 alarm_src 共态（双向镜像 IPC_ALARM_TIPOVER）：
     * 姿态域置位置 TILT，姿态域人工复位（角度<25°长按1.5s）清位时同步清 TILT。
     * 否则 TILT 位会永久卡住，导致 alarm_src 永不为 0、ALARMING 无法退出。 */
    ipc_bus_t *ipc = ipc_bus();
    if (ipc != NULL && ipc->eg_alarm != NULL) {
        if (xEventGroupGetBits(ipc->eg_alarm) & IPC_ALARM_TIPOVER) {
            s_ctx.alarm_src |= GEO_ALARM_SRC_TILT;
        } else {
            s_ctx.alarm_src &= (uint8_t)~GEO_ALARM_SRC_TILT;
        }
    }

    bool accepted = geo_fix_accepted(fix);

    if (!accepted) {
        /* 未采纳/定位失效：保持最后点，不更新基准，不计数 */
        s_ctx.reason = GEO_REASON_REJECTED;
        if (s_ctx.state == GEO_STATE_ARMED) {
            if (s_ctx.armed_valid) {
                s_ctx.fix_age_ms = now - s_ctx.last_valid_ms;
                if (s_ctx.fix_age_ms > GEO_FIX_LOST_MS) {
                    if (!s_ctx.pos_lost) {
                        s_ctx.pos_lost = true;
                        printf("[%s] position LOST (age=%ums)\n", GEO_TAG,
                               (unsigned)s_ctx.fix_age_ms);
                    }
                    s_ctx.reason = GEO_REASON_POS_LOST;
                }
            } else {
                /* ARMED 但未锁基准：60s 等待超时自动撤防（从设防/恢复时刻起算） */
                s_ctx.arm_wait_ms = now - s_ctx.arm_start_ms;
                if (s_ctx.arm_wait_ms >= GEO_ARM_WAIT_MS) {
                    printf("[%s] arm wait timeout -> auto DISARM\n", GEO_TAG);
                    (void)geo_fence_disarm();
                } else {
                    s_ctx.reason = GEO_REASON_ARM_WAIT;
                }
            }
        } else if (s_ctx.state == GEO_STATE_ALARMING) {
            /* ALARMING + 失效：保持告警（设计包 L195）。但 TILT 位可能已被
             * 姿态域人工清除——若 alarm_src 已归零，仍应正常退出。 */
            s_ctx.pos_lost = true;
            s_ctx.reason = GEO_REASON_POS_LOST;
            geo_leave_alarming_if_clear();
        }
        return;
    }

    /* ---- 有效定位 ---- */
    s_ctx.pos_lost = false;
    s_ctx.fix_age_ms = 0;
    s_ctx.has_last = true;

    double dist = 0.0;
    if (s_ctx.armed_valid) {
        dist = geo_haversine_m(s_ctx.base_lat, s_ctx.base_lon, fix->lat, fix->lon);
    }

    switch (s_ctx.state) {
    case GEO_STATE_DISARMED:
        /* 不判定越界。仅缓存最近点供后续 arm() 立即锁基准。 */
        s_ctx.last_lat = fix->lat;
        s_ctx.last_lon = fix->lon;
        s_ctx.last_valid_ms = now;
        s_ctx.reason = GEO_REASON_OK;
        break;

    case GEO_STATE_ARMED:
        s_ctx.last_valid_ms = now;
        if (!s_ctx.armed_valid) {
            /* 首个有效点锁基准，不计数 */
            s_ctx.base_lat = fix->lat;
            s_ctx.base_lon = fix->lon;
            s_ctx.armed_valid = true;
            s_ctx.out_count = 0;
            s_ctx.reason = GEO_REASON_OK;
            printf("[%s] base locked (%.6f,%.6f)\n", GEO_TAG,
                   s_ctx.base_lat, s_ctx.base_lon);
        } else {
            /* G-08 静止漂移抑制：低速下跳变>20m 视为漂移点，丢弃 */
            if (fix->speed_mps < GEO_DRIFT_SPEED_MAX && dist > GEO_DRIFT_JUMP_M) {
                s_ctx.reason = GEO_REASON_OK;
                break;
            }
            if (dist <= s_ctx.radius_m) {
                s_ctx.out_count = 0;
                s_ctx.last_lat = fix->lat;
                s_ctx.last_lon = fix->lon;
                s_ctx.reason = GEO_REASON_OK;
            } else {
                s_ctx.out_count++;
                s_ctx.reason = GEO_REASON_OK;
                if (s_ctx.out_count >= GEO_OUT_COUNT_TRIG) {
                    s_ctx.alarm_src |= GEO_ALARM_SRC_GEO;
                    s_ctx.last_lat = fix->lat;
                    s_ctx.last_lon = fix->lon;
                    geo_enter_alarming();
                }
            }
        }
        break;

    case GEO_STATE_ALARMING:
        s_ctx.last_valid_ms = now;
        s_ctx.last_lat = fix->lat;
        s_ctx.last_lon = fix->lon;
        if (dist > s_ctx.radius_m) {
            /* 仍越界：清回半径确认计数，继续上报位置 */
            s_ctx.alarm_count = 0;
        } else {
            /* 回半径内：连续 2 次才清 GEO 位 */
            if (s_ctx.alarm_count < GEO_ALARM_CNT_CLEAR) {
                s_ctx.alarm_count++;
                if (s_ctx.alarm_count >= GEO_ALARM_CNT_CLEAR) {
                    s_ctx.alarm_src &= (uint8_t)~GEO_ALARM_SRC_GEO;
                    s_ctx.alarm_count = 0;
                    printf("[%s] GEO bit cleared (2x inside)\n", GEO_TAG);
                }
            }
        }
        geo_leave_alarming_if_clear();
        break;

    default:
        break;
    }
}

geo_state_t geo_fence_get_state(void)
{
    return s_ctx.state;
}

void geo_fence_get_status(geo_status_t *out)
{
    if (out == NULL) {
        return;
    }
    out->state = s_ctx.state;
    out->alarm_src = s_ctx.alarm_src;
    out->armed_valid = s_ctx.armed_valid;
    out->pos_lost = s_ctx.pos_lost;
    out->out_count = s_ctx.out_count;
    out->alarm_count = s_ctx.alarm_count;
    if (s_ctx.armed_valid && s_ctx.has_last) {
        out->distance_m = (float)geo_haversine_m(s_ctx.base_lat, s_ctx.base_lon,
                                                  s_ctx.last_lat, s_ctx.last_lon);
    } else {
        out->distance_m = 0.0f;
    }
}

geo_reason_t geo_fence_fail_reason(void)
{
    return s_ctx.reason;
}

float geo_fence_radius_m(void)
{
    return s_ctx.radius_m;
}
