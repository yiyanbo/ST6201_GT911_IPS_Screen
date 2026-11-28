/**
 * @file    navscreen_page.c
 * @brief   L5 应用层：NavScreen 推帧显示页实现
 *
 * 单写者纪律：整帧推送发生在 screen 任务（app_ui 主循环内），与
 * scene_repaint() 同一写者，不会出现两处同时写面板。
 *
 * 退出条件：推帧态下 3 秒收不到新帧（手机断开/推流停止）即退出，
 * 退出时 app_ui 整屏重绘一次恢复 UI。触摸事件在推帧期间由 app_ui
 * 读取后丢弃（v1 不做触摸交互，防止输入队列膨胀）。
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <inttypes.h>
#include "esp_timer.h"
#include "app_config.h"
#include "lcd_panel.h"
#include "board_pins.h"
#include "navscreen_page.h"
#include "navscreen_server.h"

#define NAVSCREEN_IDLE_EXIT_MS  3000    /* 推帧态无新帧的退出阈值 */

static bool    s_active;                /* 是否处于推帧接管态 */
static int64_t s_last_push_us;          /* 最近一次成功推帧的时间戳 */

/* ---- 性能统计（每秒一行）：区分「网络到帧率」「推屏帧率」「单帧推屏耗时」----
 *
 * 三者对照即可定位瓶颈：
 *   rx≈push         → 网络与推屏同步，瓶颈在下游（推屏或采集）
 *   rx≫push         → 推屏来不及取，丢帧在双缓冲（推屏是瓶颈）
 *   rx<push 且 rx 小 → 手机端采集/转换跟不上（上游瓶颈） */
static int64_t  s_st_t0;                /* 统计窗口起点 */
static uint32_t s_st_push;              /* 窗口内推屏帧数 */
static int64_t  s_st_us;                /* 窗口内推屏总耗时 */
static uint32_t s_st_rx0;               /* 窗口起点的累计收帧数 */

static void nav_stat_tick(int64_t now, uint32_t rx)
{
    if (s_st_t0 == 0) {
        s_st_t0  = now;
        s_st_rx0 = rx;
        return;
    }
    if (now - s_st_t0 < 1000000) {
        return;
    }

    uint32_t rx_delta = rx - s_st_rx0;
    uint32_t avg_us   = s_st_push ? (uint32_t)(s_st_us / s_st_push) : 0;
    uint32_t drop     = rx_delta > s_st_push ? rx_delta - s_st_push : 0;

    printf("[NVSP] fps=%" PRIu32 " push_avg=%" PRIu32 "us rx=%" PRIu32
           "/s drop=%" PRIu32 "\n", s_st_push, avg_us, rx_delta, drop);

    s_st_push = 0;
    s_st_us   = 0;
    s_st_t0   = now;
    s_st_rx0  = rx;
}

void navscreen_page_init(void)
{
#if APP_ENABLE_NAVSCREEN
    (void)navscreen_server_start();
#endif
}

navscreen_page_ev_t navscreen_page_poll(void)
{
#if !APP_ENABLE_NAVSCREEN
    return NAVSCREEN_IDLE;
#else
    int64_t now = esp_timer_get_time();

    /* 新帧：整帧直推（PSRAM -> SPI DMA，整帧约 73ms @80MHz） */
    const uint16_t *frame = navscreen_frame_take();
    if (frame != NULL) {
        int64_t t0 = esp_timer_get_time();
        (void)lcd_panel_write_frame(frame, NAVSCREEN_NPIX, BOARD_LCD_SPI_FREQ_HZ);
        s_st_us += esp_timer_get_time() - t0;
        s_st_push++;

        s_last_push_us = now;
        s_active = true;
        nav_stat_tick(now, navscreen_frame_count());
        return NAVSCREEN_HANDLED;
    }

    nav_stat_tick(now, navscreen_frame_count());

    if (s_active) {
        if (now - s_last_push_us >= NAVSCREEN_IDLE_EXIT_MS * 1000) {
            s_active = false;           /* 帧流断了：交还 UI */
            return NAVSCREEN_EXIT;
        }
        return NAVSCREEN_HANDLED;       /* 帧间空隙：保持接管，继续等 */
    }
    return NAVSCREEN_IDLE;
#endif
}
