/**
 * @file    time_service.c
 * @brief   L2 中间层：时间基准（锚点 + 单调计数器 + PPS 锁定）
 *
 * 计时模型只有一句话：
 *     当前 UTC = 锚点秒 + (esp_timer 现在 - 锚点时刻)
 *
 * 所有授时动作都只是"挪锚点"，因此：
 *   - 时间永远单调向前，不会因为再次授时而回跳
 *   - 不读系统时钟，别人调 settimeofday 也影响不到这里
 *
 * PPS 锁定后，锚点每秒被重钉一次到卫星秒沿上，秒计数从此由卫星定义。
 */
#include <stdio.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "time_service.h"

/* PPS 间隔窗：1Hz 脉冲，允许 ±100ms 的抖动。
 * 窗口取得比较宽，是因为模块刚上电、星历还不稳时抖动会偏大；
 * 真正决定精度的是"锁定后每秒重钉"，而不是这个判断窗。 */
#define PPS_PERIOD_MIN_US   900000
#define PPS_PERIOD_MAX_US   1100000

/* 连续多少个有效脉冲才认为 PPS 可信。取 5：足够滤掉偶发的毛刺，
 * 也不会让用户等太久（5 秒）。 */
#define PPS_LOCK_COUNT      5

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* ---- 锚点 ---- */
/* s_src / s_valid 由 PPS 中断写、任务侧读（s_src 还在失锁检测里被反复读），
 * 必须是 volatile，否则编译器可能把值缓存在寄存器里看不到中断的更新。 */
static volatile bool      s_valid;      /* 是否已经有过可信授时 */
static volatile time_src_t s_src = TIME_SRC_NONE;
static int64_t   s_anchor_sec;     /* 锚点对应的 UTC Unix 秒 */
static int64_t   s_anchor_us;      /* 锚点时刻的 esp_timer 微秒 */

/* ---- GNSS 兜底修正的 stale 防护（受 s_lock 保护） ----
 * UART 有 2048 字节缓冲，GNSS 任务被高优先级任务抢占后可能一次处理多条
 * 积压的旧语句，这些语句的 sec 都落后于当前锚点。若直接采纳，时间会倒退。
 * 只用"秒值发生变化的次数"计数：积压的同一秒无论重复几条都只算一次。 */
static int64_t s_gnss_obs_sec = -1;
static int     s_gnss_bad_cnt;

/* ---- PPS 统计（32 位，单独访问无需加锁） ---- */
static volatile uint32_t s_pps_cnt;
static volatile int64_t  s_pps_last_us;
static volatile int32_t  s_pps_period_us;
static volatile uint32_t s_pps_good;

/* ---- PPS 失锁回退（受 s_lock 保护） ----
 * 进入 PPS 态前记下来源，脉冲断掉后回退到它。否则走出卫星覆盖区以后，
 * s_src 会永远停在 PPS、s_pps_good 永远是满值，日志一直误报 lock=1。
 * 注意：时间本身不受影响 —— anchor_us 不动，now() 靠 esp_timer 继续前进。 */
static time_src_t s_src_prev = TIME_SRC_NONE;

/* 超过这个间隔没有脉冲就判定失锁。PPS 周期 1s，丢 3 个足以确认；
 * 单个脉冲丢失时 ISR 里的间隔校验已经把 s_pps_good 清零了，这里只处理
 * "彻底没有脉冲"的情况。 */
#define PPS_LOST_US         (3 * 1000 * 1000)

void time_service_set_unix(int64_t sec, time_src_t src)
{
    if (src <= TIME_SRC_NONE || src > TIME_SRC_PPS) {
        return;
    }

    int64_t t = esp_timer_get_time();
    bool    log_sntp_fix = false;
    bool    log_gnss_fix = false;
    int64_t gnss_diff    = 0;      /* 带出临界区供日志使用 */

    portENTER_CRITICAL(&s_lock);

    if (s_src == TIME_SRC_PPS) {
        /* 已锁定 PPS：秒**边界**（anchor_us）由卫星定义，任何来源都不许动，
         * 否则等于把卫星相位换成本地估计。可动的只有绝对秒值 anchor_sec。 */
        if (src == TIME_SRC_SNTP) {
            s_anchor_sec = sec;
            s_valid      = true;
            log_sntp_fix = true;
        } else if (src == TIME_SRC_GNSS) {
            /* GNSS 兜底：WiFi 断开、SNTP 不再更新时，靠它把绝对秒拉回来。
             * 原来这里直接丢弃 GNSS，导致"PPS 还在跑但绝对秒冻结在最后一次
             * SNTP 值上"，哪怕 GPS 一直输出正确的 UTC 也修不回来。
             *
             * 两道门槛：
             *   1) 偏差不足 1 秒不动手 —— NMEA 只有秒级精度且传输有抖动，
             *      正常情况 diff 恒为 0；
             *   2) 要求连续 5 个**不同**的秒都对不上才修正 —— 真正的时钟错误
             *      会一直存在，而 UART 积压造成的"旧秒"只占一个秒值，
             *      重复再多也只记 1 次，不会误触发。 */
            int64_t d = t - s_anchor_us;
            if (d < 0) {
                d = 0;
            }
            int64_t cur  = s_anchor_sec + d / 1000000;
            int64_t diff = sec - cur;

            if (sec != s_gnss_obs_sec) {
                s_gnss_obs_sec = sec;
                if (diff <= -1 || diff >= 1) {
                    if (++s_gnss_bad_cnt >= 5) {
                        s_anchor_sec   = sec;   /* 只平移整秒，anchor_us 不动 */
                        gnss_diff      = diff;
                        log_gnss_fix   = true;
                        s_gnss_bad_cnt = 0;
                    }
                } else {
                    s_gnss_bad_cnt = 0;
                }
            }
        }
        portEXIT_CRITICAL(&s_lock);

        /* 打印必须在临界区外：串口输出会阻塞几百微秒，占着锁等于让
         * PPS 中断排队等它 */
        if (log_sntp_fix) {
            printf("[TIME] SNTP 校正绝对秒 %lld（PPS 相位保持不变）\n",
                   (long long)sec);
        }
        if (log_gnss_fix) {
            printf("[TIME] GNSS 校正绝对秒 %lld（偏差 %+" PRId64 "s，PPS 相位保持不变）\n",
                   (long long)sec, gnss_diff);
        }
        return;
    }

    /* 未锁定 PPS 时按优先级：SNTP > GNSS。低级别不覆盖高级别，
     * 避免 GNSS 每秒都来冲掉 SNTP 已经修准的时间。 */
    if (s_valid && src < s_src) {
        portEXIT_CRITICAL(&s_lock);
        return;
    }

    /* GNSS 时间每秒都可能送来一次，若每次都重设锚点，NMEA 的传输延迟
     * 抖动会让秒显示来回跳。只在偏差达到 1 秒以上时才采纳，
     * 这样它承担"冷启动时先有个大概时间"的角色，而不是持续校时。 */
    if (src == TIME_SRC_GNSS && s_valid) {
        int64_t d = esp_timer_get_time() - s_anchor_us;
        if (d < 0) {
            d = 0;
        }
        int64_t cur  = s_anchor_sec + d / 1000000;
        int64_t diff = sec - cur;
        if (diff > -1 && diff < 1) {
            portEXIT_CRITICAL(&s_lock);
            return;
        }
    }

    s_anchor_us  = t;
    s_anchor_sec = sec;
    s_src        = src;
    s_valid      = true;

    portEXIT_CRITICAL(&s_lock);
}

bool time_service_now(int64_t *sec, int *ms)
{
    int64_t anchor_us;
    int64_t anchor_sec;
    int64_t t = esp_timer_get_time();

    /* ---- PPS 失锁检测 ----
     * 走出卫星覆盖区（或天线断开）后脉冲停止，必须把来源标记回退，
     * 否则日志长期显示 lock=1 src=PPS，让人误以为还在锁定态。
     * 时间连续性是另一回事：anchor_us 不在这里动，下面仍按
     * (t - anchor_us) 推算，所以秒照常前进，只是退化为晶振自由运行。 */
    if (s_src == TIME_SRC_PPS) {
        int64_t last = s_pps_last_us;
        if (last > 0 && (t - last) > PPS_LOST_US) {
            bool lost = false;

            portENTER_CRITICAL(&s_lock);
            /* 临界区内二次确认：可能在等到锁的这段时间里 PPS 已经恢复 */
            if (s_src == TIME_SRC_PPS) {
                s_src      = s_src_prev;      /* 回退到进入 PPS 前的来源 */
                s_pps_good = 0;               /* 恢复时需重新累计 5 个脉冲 */
                lost       = true;
            }
            portEXIT_CRITICAL(&s_lock);

            if (lost) {
                printf("[TIME] PPS 失锁（>%d 秒无脉冲），时间源回退到 %s\n",
                       (int)(PPS_LOST_US / 1000000), time_service_src_name());
            }
        }
    }

    portENTER_CRITICAL(&s_lock);
    if (!s_valid) {
        portEXIT_CRITICAL(&s_lock);
        return false;
    }
    anchor_us  = s_anchor_us;
    anchor_sec = s_anchor_sec;
    portEXIT_CRITICAL(&s_lock);

    int64_t d = t - anchor_us;
    if (d < 0) {
        d = 0;                     /* 理论上不会发生，防御性处理 */
    }

    if (sec) {
        *sec = anchor_sec + d / 1000000;
    }
    if (ms) {
        *ms = (int)((d % 1000000) / 1000);
    }
    return true;
}

time_src_t time_service_src(void)
{
    return s_src;
}

const char *time_service_src_name(void)
{
    switch (s_src) {
    case TIME_SRC_GNSS: return "GNSS";
    case TIME_SRC_SNTP: return "SNTP";
    case TIME_SRC_PPS:  return "PPS";
    default:            return "----";
    }
}

bool time_service_pps_locked(void)
{
    return s_pps_good >= PPS_LOCK_COUNT && s_src == TIME_SRC_PPS;
}

void IRAM_ATTR time_service_pps_isr(void)
{
    int64_t t = esp_timer_get_time();

    s_pps_cnt++;

    int64_t prev = s_pps_last_us;
    s_pps_last_us = t;

    if (prev == 0) {
        return;                    /* 第一个沿只记时刻，没有间隔可比 */
    }

    int32_t d = (int32_t)(t - prev);
    s_pps_period_us = d;

    if (d > PPS_PERIOD_MIN_US && d < PPS_PERIOD_MAX_US) {
        if (s_pps_good < PPS_LOCK_COUNT) {
            s_pps_good++;
        }
    } else {
        s_pps_good = 0;            /* 断了一次就重新数，不接受"偶尔对" */
    }

    if (s_pps_good < PPS_LOCK_COUNT || !s_valid) {
        return;
    }

    /* 锁定：把秒边界钉到这个沿上。
     *
     * 先按当前锚点推算此刻应处于哪一秒、四舍五入到最近的整秒，再把锚点
     * 挪过去。不写 "anchor_sec + 1" 是因为长时间无脉冲后（例如失锁重现）
     * 直接加一必然错，而重算对任何情况都成立。 */
    portENTER_CRITICAL_ISR(&s_lock);

    int64_t d_us = t - s_anchor_us;
    if (d_us < 0) {
        d_us = 0;
    }
    s_anchor_sec = s_anchor_sec + (d_us + 500000) / 1000000;
    s_anchor_us  = t;
    /* 只在"从别的来源切进 PPS"时记录旧来源。已经是 PPS 时若再写，
     * s_src_prev 会变成 PPS 自己，失锁后就回退不回去了。 */
    if (s_src != TIME_SRC_PPS) {
        s_src_prev = s_src;
    }
    s_src        = TIME_SRC_PPS;

    portEXIT_CRITICAL_ISR(&s_lock);
}

void time_service_pps_stats(uint32_t *count, int32_t *period_us, uint32_t *good)
{
    if (count)     { *count     = s_pps_cnt; }
    if (period_us) { *period_us = s_pps_period_us; }
    if (good)      { *good      = s_pps_good; }
}
