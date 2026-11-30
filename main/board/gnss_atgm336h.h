/**
 * @file    gnss_atgm336h.h
 * @brief   ATGM336H-5N31 GNSS 模块驱动（UART1）—— NMEA 接收、解析与快照
 *
 * 接线（注意交叉）：
 *   模块 TX  → GPIO17  (S3 RX)
 *   模块 RX  → GPIO18  (S3 TX)
 *   模块 PPS → GPIO38  (秒脉冲，本期不处理)
 *   波特率   → 9600 8N1
 *
 * 时间信息：NMEA 里 UTC 时间出现在三处 ——
 *   GGA 字段1（hhmmss.sss，无日期）、RMC 字段1+字段9（时间+日期）、
 *   ZDA 字段1~4（时间+日/月/年）。模块只要解出任意一颗星的星历就能给出
 *   UTC 时间，所以即使没有定位也可能拿到时间；反过来，室内完全无星时
 *   GGA/RMC 的时间字段会是空串，此时 time_valid 为 false。
 *
 * 拿到完整日期与时间后会调用 settimeofday() 校准系统时钟，
 * 之后的走时由 ESP32 内部计时器维持，断信号也不会停。
 *
 * 室内无星属于正常现象：模块仍会持续输出 NMEA，只是定位质量为 0、
 * 卫星数为 0。所以“收到数据”与“定位成功”是两件事。
 */
#ifndef GNSS_ATGM336H_H
#define GNSS_ATGM336H_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_config.h"     /* GEO_NMEA_INJECT（测试钩子门控） */

#ifdef __cplusplus
extern "C" {
#endif

/** 供 UI 消费的定位快照（跨任务读取，内部用临界区保护） */
typedef struct {
    bool     fix_valid;      /* 有定位：GGA 质量>0 或 RMC 状态 A */
    int      fix_quality;    /* GGA 字段6：0=无效 1=GPS 2=DGPS 4=RTK */
    int      sats_used;      /* 参与解算的卫星数 */
    int      sats_in_view;   /* 可见卫星数（GSV） */
    int      snr;            /* 本轮 GSV 最强信噪比，dB-Hz。室外正常 35~45，
                              * 室内多为 0（无载波）。判断信号好坏的直接依据 */
    double   lat;            /* 十进制度，南纬为负 */
    double   lon;            /* 十进制度，西经为负 */
    float    alt;            /* 海拔，米 */
    float    hdop;           /* GGA 字段8：水平精度因子，采纳门限 <=2.0（P7 G-03） */
    float    speed_mps;      /* RMC 字段7：速度，节 ×0.514444 转 m/s（P7 G-08/G-09） */
    float    course_deg;     /* RMC 字段8：地面航向，度真北 */

    /* ---- UTC 时间（最近一次解析到的原始值） ---- */
    bool     time_valid;     /* 时间与日期都已解析到 */
    int      utc_year;       /* 4 位年份 */
    int      utc_mon;        /* 1~12 */
    int      utc_day;        /* 1~31 */
    int      utc_hour;       /* 0~23 */
    int      utc_min;        /* 0~59 */
    int      utc_sec;        /* 0~60（闰秒） */

    uint32_t update_seq;     /* 每次更新自增，UI 据此判断是否需要重绘 */
} gnss_fix_t;

/** @brief 初始化 UART1（9600 8N1，TX=18 RX=17）并安装驱动 */
esp_err_t gnss_init(void);

/** @brief 创建接收任务（core0，prio2）：解析 NMEA，每 5 秒打印一次摘要 */
esp_err_t gnss_start(void);

/**
 * @brief 取当前定位快照（任意任务可调用，内部临界区拷贝）
 * @param out 输出缓冲，不可为 NULL
 */
void gnss_get_fix(gnss_fix_t *out);

#if GEO_NMEA_INJECT
/**
 * @brief [测试钩子] 注入一帧 NMEA 语句（P1 防丢室内验收专用，见 app_config.h）
 *
 * 经队列转投 gnss 任务上下文解析（parse_line 单写者假设，不跨任务直调），
 * 数据随后自然流经 gnss_get_fix → tskGnss → geo_fence_feed 全链路。
 * @param line 以 '$' 开头、无 CR/LF 的完整语句
 */
void gnss_inject_nmea(const char *line);
#endif

#ifdef __cplusplus
}
#endif

#endif /* GNSS_ATGM336H_H */
