/**
 * @file    time_service.h
 * @brief   L2 中间层：系统时间的唯一真相源
 *
 * 为什么需要单独一层：
 *   时间有多个来源（SNTP / GNSS NMEA / PPS 秒脉冲），各自精度和可用条件
 *   完全不同。如果让每个使用者自己去读 time()、自己去判断哪个源可信，
 *   就会出现"界面显示 BLE 时间、日志显示 GNSS 时间"这种自相矛盾的状态。
 *
 *   这里把所有来源收敛成一件事：**一个锚点 + 一个单调计数器**。
 *     当前时间 = 锚点UTC秒 + (esp_timer_now - 锚点时刻)
 *   esp_timer 是 64 位微秒、单调、不受 settimeofday 影响，因此：
 *     - 有人调 settimeofday 不会让时间跳变（我们根本不读系统时间）
 *     - 授时只是"挪动锚点"，不影响已经流逝的时间
 *
 * PPS 的作用：
 *   GNSS 模块每秒输出一个上升沿，该沿对应 UTC 整秒的**开始**，精度 <1us。
 *   每收到一个有效 PPS，就把锚点重新钉到该沿上，于是秒计数永远由卫星
 *   定义，晶振漂移（典型 ±20ppm ≈ 每天 ±1.7s）被彻底消除。
 *   PPS 不可用时自动退回 esp_timer 自由运行，不阻塞、不报错。
 */
#ifndef TIME_SERVICE_H
#define TIME_SERVICE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 时间来源。数值越大表示越"近"，便于比较优先级 */
typedef enum {
    TIME_SRC_NONE = 0,      /* 从未授时，now() 返回 false */
    TIME_SRC_GNSS,          /* NMEA 报文里的 UTC（秒级，未修正传输延迟） */
    TIME_SRC_SNTP,          /* 网络授时（±10ms 量级） */
    TIME_SRC_PPS,           /* 已由 PPS 锁定秒边界（当前最优） */
} time_src_t;

/**
 * @brief 授时：把"这个 UTC 秒"钉在"现在这一刻"
 *
 * 可在任务上下文调用。若已有更高级别的来源（如已锁定 PPS），低级别授时
 * 会被忽略 —— 否则每收到一条 GNSS 报文就把 PPS 锁定的锚点冲掉，
 * 等于每秒重新引入一次 NMEA 的 ~100ms 不确定性。
 *
 * @param sec  该时刻对应的 UTC Unix 秒
 * @param src  来源
 */
void time_service_set_unix(int64_t sec, time_src_t src);

/**
 * @brief 取当前 UTC 时间
 *
 * @param sec  输出 Unix 秒（可为 NULL）
 * @param ms   输出毫秒部分 0~999（可为 NULL）
 * @return true = 已有可信时间；false = 从未授时，输出参数未改动
 */
bool time_service_now(int64_t *sec, int *ms);

/** @brief 当前时间来源（UI 用来显示标识） */
time_src_t   time_service_src(void);

/** @brief 来源的短名字："----" / "GNSS" / "SNTP" / "PPS" */
const char  *time_service_src_name(void);

/** @brief PPS 是否已锁定秒边界（连续足够多个有效脉冲） */
bool time_service_pps_locked(void);

/* ---------------- PPS 接口（中断上下文） ---------------- */

/**
 * @brief PPS 上升沿回调，必须从 ISR 调用
 *
 * 只做三件事：累加计数、算与上一个沿的间隔、在锁定后重钉锚点。
 * 不打印、不调用任何可能阻塞的 API（IRAM 安全）。
 */
void time_service_pps_isr(void);

/**
 * @brief 读取 PPS 统计（调试用）
 *
 * @param count       累计脉冲数
 * @param period_us   最近一次的间隔（微秒），无脉冲时为 0
 * @param good        连续有效计数（达到阈值即锁定）
 */
void time_service_pps_stats(uint32_t *count, int32_t *period_us, uint32_t *good);

#ifdef __cplusplus
}
#endif

#endif /* TIME_SERVICE_H */
