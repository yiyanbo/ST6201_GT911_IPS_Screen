/**
 * @file    geo_fence.h
 * @brief   L3 中间件：定位防丢三级状态机（设计包 05§3 全量 19 条迁移表）
 *
 * 职责：把 GNSS 定位快照跑过采纳门限 + DISARMED/ARMED/ALARMING 状态机，
 *       输出 alarm_src 位域并同步到 eg_alarm 事件位（IPC_ALARM_GEOFENCE）。
 *
 * 分层纪律（五层单向）：
 *   - 本模块是 L3，只被 L5（tskGnss）调用；
 *   - 输入用自定义 geo_fix_t（传值），**不引用板级 gnss_fix_t、不调 gnss_get_fix()**；
 *   - 由 tskGnss(L5) 从板级 fix 转换后喂入，L3 对 L2 零依赖。
 *
 * 告警位映射（注意位序相反，务必按此写，勿把事件位值直接当 alarm_src）：
 *   alarm_src bit0 = GEO  → eg_alarm 位 IPC_ALARM_GEOFENCE (BIT1)
 *   alarm_src bit1 = TILT → eg_alarm 位 IPC_ALARM_TIPOVER   (BIT0)
 *   GEO 可由回半径连续 2 次自动清；TILT 只能人工清（见设计包 05§3）。
 *
 * NVS 语义（关键）：只持久化用户设防意图 geo_armed 与 geo_radius。
 *   基准点/out_count/alarm_count/alarm_src/fix_age 全为内存态，重启后
 *   armed_valid=0 等首个有效定位重新锁基准——避免"断电位移=被盗"误报。
 */
#ifndef GEO_FENCE_H
#define GEO_FENCE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 判据常量（设计包 05§2/§3，均为 [假设] 值，可按实测调整） ---- */
#define GEO_SATS_MIN             6        /* 采纳门限：卫星数 >=6 */
#define GEO_HDOP_MAX             2.0f     /* 采纳门限：HDOP <=2.0 */
#define GEO_RADIUS_M_DEFAULT     200.0f   /* 越界半径，米 */
#define GEO_OUT_COUNT_TRIG       5        /* 连续越界 5 次触发告警（1Hz×5=5s） */
#define GEO_ALARM_CNT_CLEAR      2        /* 回半径连续 2 次清 GEO 位 */
#define GEO_FIX_LOST_MS          30000U   /* 定位失效判定：30s 无有效点 */
#define GEO_ARM_WAIT_MS          60000U   /* 设防等待定位超时：60s 自动撤防 */
#define GEO_DRIFT_SPEED_MAX      0.5f     /* G-08 静止漂移：速度 <0.5 m/s */
#define GEO_DRIFT_JUMP_M         20.0f    /* G-08 静止漂移：跳变 >20 m 丢弃 */

/* ---- alarm_src 位域（设计包 05§3，与事件位序相反） ---- */
#define GEO_ALARM_SRC_GEO        0x01U    /* 越界，可自动清 */
#define GEO_ALARM_SRC_TILT       0x02U    /* 倾倒，只能人工清 */

typedef enum {
    GEO_STATE_DISARMED = 0,
    GEO_STATE_ARMED,
    GEO_STATE_ALARMING,
} geo_state_t;

/**
 * 状态机输入快照（L5 从板级 fix 转换后传入；L3 不依赖 L2 类型）
 */
typedef struct {
    bool     has_fix;      /* 驱动层是否认为有定位（fix_quality>0 或 RMC A） */
    double   lat;          /* WGS84 十进制度 */
    double   lon;          /* WGS84 十进制度 */
    int      sats;         /* 参与解算卫星数（GGA 字段7） */
    float    hdop;         /* 水平精度因子（GGA 字段8） */
    float    speed_mps;    /* 速度 m/s（RMC 字段7，节 ×0.514444） */
    uint32_t ts_ms;        /* 采样时刻（esp_timer ms），供 fix_age 计时 */
} geo_fix_t;

/** 状态快照（供 UI/告警查询，只读拷贝） */
typedef struct {
    geo_state_t state;
    uint8_t     alarm_src;    /* GEO_ALARM_SRC_* 位域 */
    bool        armed_valid;  /* 是否已锁定基准点 */
    bool        pos_lost;     /* 定位失效标记（>30s 无有效点） */
    int         out_count;    /* 连续越界次数 */
    int         alarm_count;  /* 回半径连续确认次数 */
    float       distance_m;   /* 距基准点距离（米） */
} geo_status_t;

/** 失败/提示原因码 */
typedef enum {
    GEO_REASON_OK = 0,
    GEO_REASON_REJECTED,     /* 未采纳：sats<6 或 hdop>2.0 */
    GEO_REASON_POS_LOST,     /* 定位失效：>30s 无有效点 */
    GEO_REASON_ARM_WAIT,     /* 设防后等待首个有效定位（60s 内） */
} geo_reason_t;

/**
 * @brief 初始化状态机：读 NVS 恢复设防意图，建立 IPC 句柄引用
 * @note  必须在 ipc_bus_init() 之后、tskGnss 启动之前调用
 */
esp_err_t geo_fence_init(void);

/**
 * @brief 喂入一帧定位快照，跑采纳门限 + 状态机（幂等、可被 1Hz 调用）
 * @param fix 输入快照（传值，内部拷贝）
 */
void geo_fence_feed(const geo_fix_t *fix);

/** @brief 设防：写 NVS geo_armed=1，进入 ARMED 并等待首个有效点锁基准 */
esp_err_t geo_fence_arm(void);

/** @brief 撤防：写 NVS geo_armed=0，清全部状态与告警位，回 DISARMED */
esp_err_t geo_fence_disarm(void);

/** @brief 查询当前状态 */
geo_state_t geo_fence_get_state(void);

/** @brief 查询完整状态快照 */
void geo_fence_get_status(geo_status_t *out);

/** @brief 查询失败/提示原因 */
geo_reason_t geo_fence_fail_reason(void);

/** @brief 查询当前越界半径（米） */
float geo_fence_radius_m(void);

#ifdef __cplusplus
}
#endif

#endif /* GEO_FENCE_H */
