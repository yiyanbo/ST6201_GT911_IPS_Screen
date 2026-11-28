/**
 * @file    attitude.h
 * @brief   L2 中间层：倾角解算与倾倒三条件判定（纯逻辑，无硬件依赖）
 *
 * 设计依据：设计包 04 册
 *   - Roll  = atan2(ay, az)
 *   - Pitch = atan2(-ax, sqrt(ay² + az²))
 *   - 不用磁力计、不做航向：倾倒定义为重力方向相对机体系竖直轴的角度，
 *     六轴足够（04§1.4 的因果链：不用航向 → 不需磁力计 → 不需融合）
 *
 * 判定三条件（04§3.1），三者同时满足才置倾倒：
 *   条件一 角度：|Δroll| 或 |Δpitch| > 30°（相对设防时刻零点）
 *   条件二 角速度：|ω| > 60 °/s 持续 ≥ 200 ms
 *   条件三 时间：角度超阈值持续 ≥ 1 s
 * 恢复：回落到 阈值 − 迟滞(5°) 以下并保持 ≥ 500 ms，形成迟滞带
 *
 * 本层只做状态判定。设防门控（撤防期间不判定）由应用层决定是否 feed，
 * 这样 04§3.2 的三层兜底（门控 + 零点 + 三条件）各归其位。
 *
 * 可测性：feed 只接受已换算的物理量 + 毫秒时间戳，不读硬件，
 * 因此 attitude_selftest() 能用合成数据跑完整剧本。
 */
#ifndef ATTITUDE_H
#define ATTITUDE_H

#include <stdint.h>
#include <stdbool.h>
#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================= 状态 ================= */

#define ATT_STATE_IDLE       0   /* 平稳 */
#define ATT_STATE_CANDIDATE  1   /* 角度已超阈，但时间/角速度条件未齐 */
#define ATT_STATE_CONFIRMED  2   /* 三条件全满足，判定倾倒 */

typedef struct {
    float   roll_deg;         /* 绝对滚转（机体系，未减零点） */
    float   pitch_deg;        /* 绝对俯仰 */
    float   d_roll_deg;       /* 相对零点 */
    float   d_pitch_deg;
    float   gyro_abs_dps;     /* 角速度模长 */
    float   yaw_deg;          /* 相对航向：陀螺 Z 积分。ICM-42670 无磁力计，
                               * 无绝对航向；静止零偏自校准 + 死区抑制漂移，
                               * attitude_set_zero() 时归零 */
    uint8_t state;            /* ATT_STATE_* */
    bool    zero_valid;       /* 是否已标定零点 */
} attitude_state_t;

/* ================= 参数（默认值来自 04 册基线） ================= */

#define ATT_DEF_THR_DEG        30.0f
#define ATT_DEF_HYST_DEG        5.0f
#define ATT_DEF_GYRO_THR_DPS   60.0f
#define ATT_DEF_GYRO_HOLD_MS   200u
#define ATT_DEF_ANGLE_HOLD_MS 1000u
#define ATT_DEF_RECOVER_HOLD_MS 500u

typedef struct {
    float    thr_deg;
    float    hyst_deg;
    float    gyro_thr_dps;
    uint32_t gyro_hold_ms;
    uint32_t angle_hold_ms;
    uint32_t recover_hold_ms;
} attitude_cfg_t;

/* ================= 接口 ================= */

/** @brief 初始化为默认参数、清空状态（幂等） */
void attitude_init(void);

/** @brief 运行中改参数（NULL 恢复默认）；会清空计时器但保留零点 */
void attitude_configure(const attitude_cfg_t *cfg);

/** @brief 取当前参数副本（自检与调参用） */
void attitude_get_cfg(attitude_cfg_t *out);

/**
 * @brief 喂一帧数据
 * @param acc_g     加速度，单位 g，长度 3
 * @param gyro_dps  角速度，单位 °/s，长度 3
 * @param ts_ms     毫秒时间戳（单调递增，允许 32 位回绕）
 *
 * @note 时间全部由 ts_ms 差值推算，不依赖调用频率；丢帧不会导致状态错乱，
 *       但长时间不调用（> angle_hold_ms）等价于角度不连续，计时会重新开始。
 */
void attitude_feed(const float acc_g[3], const float gyro_dps[3], uint32_t ts_ms);

/** @brief 拷贝当前状态 */
void attitude_get(attitude_state_t *out);

/** @brief 记录当前倾角为零点（设防时刻调用）；返回 false 表示尚无有效样本 */
bool attitude_set_zero(void);

/** @brief 清除零点（撤防） */
void attitude_clear_zero(void);

/** @brief 清空状态机（不改零点与参数） */
void attitude_reset_state(void);

/** @brief 由加速度直接算倾角（暴露出来供单测与 HUD 使用） */
void attitude_angles_from_acc(const float acc_g[3], float *roll_deg, float *pitch_deg);

/**
 * @brief 剧本自检：合成 7 个场景验证判定逻辑
 * @return 失败条数（0 = 全过）
 * @note  纯计算，不碰硬件；建议开机跑一次，验证后由 ATT_SELFTEST 宏关掉
 */
int attitude_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* ATTITUDE_H */
