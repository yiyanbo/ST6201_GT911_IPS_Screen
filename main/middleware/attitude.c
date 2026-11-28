/**
 * @file    attitude.c
 * @brief   L2 中间层：倾角解算与倾倒三条件判定（纯逻辑实现）
 *
 * 本文件不 include 任何硬件头，也不调用 FreeRTOS/esp 接口，
 * 只依赖 <math.h>。因此同一份代码可以直接拿到 PC 上跑回归测试。
 *
 * 时间来源全部是调用方传入的 ts_ms，状态机不依赖调用频率；
 * 但两次调用间隔超过 ATT_STREAM_GAP_MS 时视为数据流中断，
 * 计时器会重置，避免「久停后第一帧」被当成已持续超阈。
 */
#include "attitude.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define ATT_R2D                  57.29577951308232f
#define ATT_D2R                  0.017453292519943295f
#define ATT_STREAM_GAP_MS        2000u   /* 超过此间隔视为断流 */
#define ATT_GYRO_EVENT_TTL_MS    5000u   /* 角速度事件的有效期 */

static attitude_cfg_t   s_cfg;
static attitude_state_t s_st;

static float    s_zero_roll;
static float    s_zero_pitch;
static float    s_yaw_deg;        /* 相对航向积分器 */
static float    s_gz_bias;        /* 陀螺 Z 零偏（静止慢速跟踪） */
static bool     s_bias_valid;
static bool     s_has_sample;
static uint32_t s_last_ts;

/* 计时器统一用「active + 起点」而不是「起点==0」做哨兵，
 * 因为 ts_ms 理论上可以取到 0。 */
static bool     s_angle_active;
static uint32_t s_angle_since;

static bool     s_gyro_active;
static uint32_t s_gyro_since;
static bool     s_gyro_ok;
static uint32_t s_gyro_ok_ts;

static bool     s_recover_active;
static uint32_t s_recover_since;

/* ================= 内部 ================= */

static void cfg_default(attitude_cfg_t *c)
{
    c->thr_deg           = ATT_DEF_THR_DEG;
    c->hyst_deg          = ATT_DEF_HYST_DEG;
    c->gyro_thr_dps      = ATT_DEF_GYRO_THR_DPS;
    c->gyro_hold_ms      = ATT_DEF_GYRO_HOLD_MS;
    c->angle_hold_ms     = ATT_DEF_ANGLE_HOLD_MS;
    c->recover_hold_ms   = ATT_DEF_RECOVER_HOLD_MS;
}

static void timers_clear(void)
{
    s_angle_active   = false;
    s_angle_since    = 0;
    s_gyro_active    = false;
    s_gyro_since     = 0;
    s_gyro_ok        = false;
    s_gyro_ok_ts     = 0;
    s_recover_active = false;
    s_recover_since  = 0;
}

/* ================= 对外 ================= */

void attitude_init(void)
{
    cfg_default(&s_cfg);
    memset(&s_st, 0, sizeof(s_st));
    s_st.state      = ATT_STATE_IDLE;
    s_st.zero_valid = false;
    s_zero_roll     = 0.0f;
    s_zero_pitch    = 0.0f;
    s_yaw_deg       = 0.0f;
    s_gz_bias       = 0.0f;
    s_bias_valid    = false;
    s_has_sample    = false;
    s_last_ts       = 0;
    timers_clear();
}

void attitude_configure(const attitude_cfg_t *cfg)
{
    if (cfg == NULL) {
        cfg_default(&s_cfg);
    } else {
        s_cfg = *cfg;
    }
    /* 参数变了，正在累计的时间没有意义 */
    timers_clear();
    if (s_st.state != ATT_STATE_CONFIRMED) {
        s_st.state = ATT_STATE_IDLE;
    }
}

void attitude_get_cfg(attitude_cfg_t *out)
{
    if (out != NULL) {
        *out = s_cfg;
    }
}

void attitude_angles_from_acc(const float acc_g[3], float *roll_deg, float *pitch_deg)
{
    if (acc_g == NULL) {
        return;
    }
    const float ax = acc_g[0];
    const float ay = acc_g[1];
    const float az = acc_g[2];

    if (roll_deg != NULL) {
        *roll_deg = atan2f(ay, az) * ATT_R2D;
    }
    if (pitch_deg != NULL) {
        *pitch_deg = atan2f(-ax, sqrtf(ay * ay + az * az)) * ATT_R2D;
    }
}

bool attitude_set_zero(void)
{
    if (!s_has_sample) {
        s_st.zero_valid = false;
        return false;
    }
    s_zero_roll     = s_st.roll_deg;
    s_zero_pitch    = s_st.pitch_deg;
    s_st.zero_valid = true;
    /* 设防时刻重新起算，迟滞与计时全部清零 */
    timers_clear();
    s_st.state = ATT_STATE_IDLE;
    s_st.d_roll_deg  = 0.0f;
    s_st.d_pitch_deg = 0.0f;
    s_yaw_deg       = 0.0f;
    s_st.yaw_deg    = 0.0f;
    return true;
}

void attitude_clear_zero(void)
{
    s_st.zero_valid = false;
    s_zero_roll     = 0.0f;
    s_zero_pitch    = 0.0f;
    timers_clear();
    s_st.state = ATT_STATE_IDLE;
}

void attitude_reset_state(void)
{
    timers_clear();
    s_st.state = ATT_STATE_IDLE;
}

void attitude_get(attitude_state_t *out)
{
    if (out != NULL) {
        *out = s_st;
    }
}

void attitude_feed(const float acc_g[3], const float gyro_dps[3], uint32_t ts_ms)
{
    if (acc_g == NULL || gyro_dps == NULL) {
        return;
    }

    float roll  = 0.0f;
    float pitch = 0.0f;
    attitude_angles_from_acc(acc_g, &roll, &pitch);
    s_st.roll_deg  = roll;
    s_st.pitch_deg = pitch;

    /* 第一帧只建立基准，不做判定 —— 此时还没有 dt 可用 */
    if (!s_has_sample) {
        s_has_sample = true;
        s_last_ts    = ts_ms;
        s_gz_bias    = gyro_dps[2];   /* 航向积分的零偏基准 */
        s_bias_valid = true;
        s_st.yaw_deg = 0.0f;
        if (!s_st.zero_valid) {
            s_zero_roll     = roll;
            s_zero_pitch    = pitch;
            s_st.zero_valid = true;
        }
        s_st.d_roll_deg  = roll - s_zero_roll;
        s_st.d_pitch_deg = pitch - s_zero_pitch;
        return;
    }

    const uint32_t dt = ts_ms - s_last_ts;   /* 无符号差值，天然抗回绕 */
    s_last_ts = ts_ms;

    if (dt > ATT_STREAM_GAP_MS) {
        /* 断流：计时作废。已确认的告警不因断流自动解除（那要人工/恢复条件） */
        s_angle_active   = false;
        s_recover_active = false;
        s_gyro_active    = false;
        s_gyro_ok        = false;
    }

    const float d_roll  = roll - s_zero_roll;
    const float d_pitch = pitch - s_zero_pitch;
    s_st.d_roll_deg  = d_roll;
    s_st.d_pitch_deg = d_pitch;

    const float d_max = fmaxf(fabsf(d_roll), fabsf(d_pitch));
    const float g_abs = sqrtf(gyro_dps[0] * gyro_dps[0] +
                              gyro_dps[1] * gyro_dps[1] +
                              gyro_dps[2] * gyro_dps[2]);

    /* ---- 相对航向：陀螺 Z 积分（六轴无磁力计，只有相对值） ----
     * 零偏：整机角速度模长 < 3dps 视为静止，慢速指数跟踪吸收温漂；
     * 运动时不更新，避免把转向当零偏。死区 1dps 滤静止慢漂。 */
    if (g_abs < 3.0f) {
        s_gz_bias += 0.001f * (gyro_dps[2] - s_gz_bias);
    }
    float rz = gyro_dps[2] - s_gz_bias;
    if (fabsf(rz) < 1.0f) {
        rz = 0.0f;
    }
    s_yaw_deg += rz * ((float)dt * 0.001f);
    if (s_yaw_deg > 180.0f) {
        s_yaw_deg -= 360.0f;
    } else if (s_yaw_deg < -180.0f) {
        s_yaw_deg += 360.0f;
    }
    s_st.yaw_deg = s_yaw_deg;
    s_st.gyro_abs_dps = g_abs;

    /* ---------- 条件二：角速度事件（连续超阈 ≥ gyro_hold_ms） ---------- */
    if (g_abs > s_cfg.gyro_thr_dps) {
        if (!s_gyro_active) {
            s_gyro_active = true;
            s_gyro_since  = ts_ms;
        }
        if ((uint32_t)(ts_ms - s_gyro_since) >= s_cfg.gyro_hold_ms) {
            if (!s_gyro_ok) {
                s_gyro_ok    = true;
                s_gyro_ok_ts = ts_ms;
            } else {
                s_gyro_ok_ts = ts_ms;
            }
        }
    } else {
        s_gyro_active = false;
    }

    /* 角速度事件过期作废，避免「很久以前抖过一次」长期抬高确认概率 */
    if (s_gyro_ok && (uint32_t)(ts_ms - s_gyro_ok_ts) > ATT_GYRO_EVENT_TTL_MS) {
        s_gyro_ok = false;
    }

    /* ---------- 条件一 + 条件三：角度与持续时间 ---------- */
    const float recover_thr = s_cfg.thr_deg - s_cfg.hyst_deg;

    if (d_max > s_cfg.thr_deg) {
        if (!s_angle_active) {
            s_angle_active = true;
            s_angle_since  = ts_ms;
        }
        s_recover_active = false;

        if (s_st.state != ATT_STATE_CONFIRMED) {
            const uint32_t held = (uint32_t)(ts_ms - s_angle_since);
            if (held >= s_cfg.angle_hold_ms && s_gyro_ok) {
                s_st.state = ATT_STATE_CONFIRMED;
            } else {
                s_st.state = ATT_STATE_CANDIDATE;
            }
        }
        /* 已 CONFIRMED：保持，等恢复条件 */
        return;
    }

    /* 角度回到阈值以下 */
    s_angle_active = false;

    if (s_st.state == ATT_STATE_CANDIDATE) {
        /* 候选态没有告警语义，掉下阈值立即回稳，不必等恢复期 */
        s_st.state    = ATT_STATE_IDLE;
        s_gyro_ok     = false;
        s_gyro_active = false;
        s_recover_active = false;
        return;
    }

    if (s_st.state != ATT_STATE_CONFIRMED) {
        s_recover_active = false;
        return;
    }

    /* CONFIRMED 的恢复：必须跌到 recover_thr 以下并保持 recover_hold_ms */
    if (d_max < recover_thr) {
        if (!s_recover_active) {
            s_recover_active = true;
            s_recover_since  = ts_ms;
        }
        if ((uint32_t)(ts_ms - s_recover_since) >= s_cfg.recover_hold_ms) {
            s_st.state    = ATT_STATE_IDLE;
            s_gyro_ok     = false;
            s_gyro_active = false;
            s_recover_active = false;
        }
    } else {
        s_recover_active = false;
    }
}

/* ================= 剧本自检 ================= */

#if ATT_SELFTEST

/** 关键帧：在 t_ms 时刻达到给定倾角，段内按线性匀速转 */
typedef struct {
    uint32_t t_ms;
    float    roll_deg;
    float    pitch_deg;
} att_kf_t;

/** 由倾角反解重力分量（正解公式的逆） */
static void synth_acc(float roll_deg, float pitch_deg, float acc[3])
{
    const float r = roll_deg * ATT_D2R;
    const float p = pitch_deg * ATT_D2R;
    acc[0] = -sinf(p);
    acc[1] =  sinf(r) * cosf(p);
    acc[2] =  cosf(r) * cosf(p);
}

/**
 * @brief 在关键帧之间线性插值，同时给出该段的平均角速度
 * @note  用平均角速度而不是解析导数，是为了让「快速倾倒=大角速度、
 *        缓慢上支架=小角速度」这个因果关系在剧本里自然成立。
 */
static void kf_eval(const att_kf_t *kf, int n, uint32_t t,
                    float *roll, float *pitch, float *wr, float *wp)
{
    if (n <= 0) {
        *roll = *pitch = *wr = *wp = 0.0f;
        return;
    }
    if (t <= kf[0].t_ms || n == 1) {
        *roll  = kf[0].roll_deg;
        *pitch = kf[0].pitch_deg;
        *wr = *wp = 0.0f;
        return;
    }
    for (int i = 0; i + 1 < n; i++) {
        if (t <= kf[i + 1].t_ms) {
            const uint32_t span = kf[i + 1].t_ms - kf[i].t_ms;
            if (span == 0) {
                *roll  = kf[i + 1].roll_deg;
                *pitch = kf[i + 1].pitch_deg;
                *wr = *wp = 0.0f;
                return;
            }
            const float u = (float)(t - kf[i].t_ms) / (float)span;
            *roll  = kf[i].roll_deg  + (kf[i + 1].roll_deg  - kf[i].roll_deg)  * u;
            *pitch = kf[i].pitch_deg + (kf[i + 1].pitch_deg - kf[i].pitch_deg) * u;
            *wr = (kf[i + 1].roll_deg  - kf[i].roll_deg)  * 1000.0f / (float)span;
            *wp = (kf[i + 1].pitch_deg - kf[i].pitch_deg) * 1000.0f / (float)span;
            return;
        }
    }
    *roll  = kf[n - 1].roll_deg;
    *pitch = kf[n - 1].pitch_deg;
    *wr = *wp = 0.0f;
}

/**
 * @brief 跑一个剧本
 * @param expect  期望终态；用 -1 表示「只要不是 CONFIRMED」即可
 * @return 0 = 符合期望
 */
static int run_script(const char *name, const att_kf_t *kf, int n,
                      uint32_t dur_ms, int expect)
{
    attitude_init();          /* 每幕独立，首帧自动把 0° 设为零点 */

    float acc[3], gyro[3];
    uint8_t final_state = ATT_STATE_IDLE;
    float   peak_d = 0.0f, peak_g = 0.0f;

    for (uint32_t t = 0; t <= dur_ms; t += 10u) {
        float roll, pitch, wr, wp;
        kf_eval(kf, n, t, &roll, &pitch, &wr, &wp);
        synth_acc(roll, pitch, acc);

        gyro[0] = wr;
        gyro[1] = wp;
        gyro[2] = 0.0f;

        attitude_feed(acc, gyro, t);

        attitude_state_t st;
        attitude_get(&st);
        final_state = st.state;
        if (fabsf(st.d_roll_deg) > peak_d)  { peak_d = fabsf(st.d_roll_deg); }
        if (fabsf(st.d_pitch_deg) > peak_d) { peak_d = fabsf(st.d_pitch_deg); }
        if (st.gyro_abs_dps > peak_g)       { peak_g = st.gyro_abs_dps; }
    }

    bool pass = (expect < 0) ? (final_state != ATT_STATE_CONFIRMED)
                             : (final_state == (uint8_t)expect);

    static const char *k_state_name[] = { "IDLE", "CANDIDATE", "CONFIRMED" };
    const char *want = (expect < 0) ? "!=CONFIRMED" : k_state_name[expect];

    printf("[ATT ] %-22s 期望 %-12s 实际 %-10s 峰值 %5.1f°/%5.1f dps  %s\n",
           name, want, k_state_name[final_state], peak_d, peak_g,
           pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

int attitude_selftest(void)
{
    int fail = 0;

    printf("\n[ATT ] ===== 倾倒判定剧本自检（合成数据，100 Hz）=====\n");
    printf("[ATT ] 参数：阈值 %.0f°  迟滞 %.0f°  角速度 %.0f dps/%u ms  持续 %u ms\n",
           ATT_DEF_THR_DEG, ATT_DEF_HYST_DEG, ATT_DEF_GYRO_THR_DPS,
           (unsigned)ATT_DEF_GYRO_HOLD_MS, (unsigned)ATT_DEF_ANGLE_HOLD_MS);

    /* S1 静止水平 2 s */
    {
        static const att_kf_t kf[] = { { 0, 0, 0 } };
        fail += run_script("S1 静止水平", kf, 1, 2000, ATT_STATE_IDLE);
    }

    /* S2 过减速带：pitch 0→20° 用 100 ms（200 dps），保持 300 ms 后回位
     * 期望：角度不足 30°，不告警 */
    {
        static const att_kf_t kf[] = {
            { 0, 0, 0 }, { 100, 0, 20 }, { 400, 0, 20 }, { 600, 0, 0 }
        };
        fail += run_script("S2 过减速带", kf, 4, 2000, ATT_STATE_IDLE);
    }

    /* S3 上支架：pitch 缓慢 0→35° 用 4 s（8.75 dps），保持到 9 s
     * 期望：角度与时间都满足，但角速度不足 → 不得 CONFIRMED */
    {
        static const att_kf_t kf[] = {
            { 0, 0, 0 }, { 4000, 0, 35 }, { 9000, 0, 35 }
        };
        fail += run_script("S3 上支架(缓慢)", kf, 3, 10000, -1);
    }

    /* S4 急刹：pitch 0→15° 用 150 ms，300 ms 后回位
     * 期望：角度不足 + 持续时间不足，不告警 */
    {
        static const att_kf_t kf[] = {
            { 0, 0, 0 }, { 150, 0, 15 }, { 300, 0, 15 }, { 500, 0, 0 }
        };
        fail += run_script("S4 急刹点头", kf, 4, 2000, ATT_STATE_IDLE);
    }

    /* S5 停车侧倾：roll 0→20° 用 200 ms（100 dps），静止保持 12 s
     * 期望：角速度事件成立，但角度只有 20° 不足 30°，不告警 */
    {
        static const att_kf_t kf[] = {
            { 0, 0, 0 }, { 200, 20, 0 }, { 12000, 20, 0 }
        };
        fail += run_script("S5 停车侧倾", kf, 3, 13000, ATT_STATE_IDLE);
    }

    /* S6 真倾倒：pitch 0→80° 用 300 ms（267 dps），保持 3 s
     * 期望：三条件齐 → CONFIRMED */
    {
        static const att_kf_t kf[] = {
            { 0, 0, 0 }, { 300, 0, 80 }, { 3300, 0, 80 }
        };
        fail += run_script("S6 真倾倒", kf, 3, 3500, ATT_STATE_CONFIRMED);
    }

    /* S7 倾倒后回正：先 CONFIRMED，5 s 后回正到 10°（< 25° 恢复阈）并保持
     * 期望：恢复期满足 → 回 IDLE */
    {
        static const att_kf_t kf[] = {
            { 0, 0, 0 }, { 300, 0, 80 }, { 3300, 0, 80 },
            { 3800, 0, 10 }, { 6000, 0, 10 }
        };
        fail += run_script("S7 倾倒后回正", kf, 5, 6500, ATT_STATE_IDLE);
    }

    printf("[ATT ] ===== 自检结束：%d 幕失败 =====\n\n", fail);
    return fail;
}

#else  /* ATT_SELFTEST == 0：不编译剧本，接口保留便于随时打开 */

int attitude_selftest(void)
{
    return 0;
}

#endif /* ATT_SELFTEST */
