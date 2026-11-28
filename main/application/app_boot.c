/**
 * @file    app_boot.c
 * @brief   L5 应用层：启动流程实现
 *
 * 依赖：lcd_panel（抽象层面板接口）、framebuffer（画布）、assets（底图）、
 *       gt911（触摸）。
 * 注意：本文件不再出现任何 `#if LCD_USE_SWSPI`——软/硬 SPI 的差异已被
 *       lcd_panel 吸收。
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "app_config.h"
#include "lcd_panel.h"
#include "framebuffer.h"
#include "gfx.h"
#include "assets.h"
#include "assets_store.h"
#include "font_gbk.h"
#include "gt911.h"
#include "gnss_pps.h"
#include "app_boot.h"

#define BOOT_ATTEMPTS   2

/* ---------------- 面板初始化（抽象层之上，无 #if） ---------------- */

static bool s_panel_ready;          /* 是否已跑过一次初始化表 */

/**
 * 面板初始化。
 *
 * 第二次及以后的调用必须真正重跑整张表（lcd_panel_reinit），否则会
 * "秒回 OK 但面板状态未知"——这正是重试路径最容易踩的坑。
 */
static esp_err_t panel_bringup(uint32_t *out_ms)
{
    int64_t t0 = esp_timer_get_time();

    esp_err_t err = s_panel_ready ? lcd_panel_reinit() : lcd_panel_init();
    if (err == ESP_OK) {
        s_panel_ready = true;
    }

    if (out_ms) {
        *out_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    }
    return err;
}

/* ---------------- 产品态：最短路径把画面点起来 ---------------- */

static boot_stage_t product_display_boot(uint32_t *init_ms)
{
    esp_err_t err = panel_bringup(init_ms);
    if (err != ESP_OK) {
        printf("[BOOT] panel init FAILED: %s\n", esp_err_to_name(err));
        return BOOT_ERR_PANEL;
    }

    /* 只统计初始化表本身：之后的 set_window 会把 0x2A/0x2B/0x2C 也算进去，
     * 所以必须在任何绘图之前取值 */
    uint32_t cmds = lcd_panel_cmd_count();
    if (cmds == 0) {
        printf("[BOOT] panel init sent 0 commands (init table not executed)\n");
        return BOOT_ERR_PANEL_CMDS;
    }
    printf("[BOOT] panel init done: %u cmds in %u ms\n",
           (unsigned)cmds, (unsigned)(init_ms ? *init_ms : 0));

    if (fb_get() == NULL) {
        err = fb_init();
        if (err != ESP_OK) {
            printf("[BOOT] framebuffer init FAILED: %s\n", esp_err_to_name(err));
            return BOOT_ERR_FB;
        }
    }

    /* GBK 字库映射失败只降级为无中文（lcd_text 按 '?' 兜底），不阻塞启动。
     * P4-B：槽位查询在 L3（assets_store），A/B 槽 + 坏槽自愈都在那层做 */
    if (assets_store_font_init_with_slot() != ESP_OK) {
        printf("[BOOT] font 分区未找到或校验失败，中文将显示为 ?\n");
    }

    int w = 0, h = 0, stride = 0;
    const uint16_t *base = assets_base_image(&w, &h, &stride);
    (void)stride;

    int64_t t0 = esp_timer_get_time();
    fb_blit_image(base, (size_t)w * (size_t)h);
    err = fb_flush_full(BOARD_LCD_SPI_FREQ_HZ);
    if (err != ESP_OK) {
        printf("[BOOT] first frame flush FAILED: %s\n", esp_err_to_name(err));
        return BOOT_ERR_FLUSH;
    }
    lcd_panel_backlight_set(100);           /* 画面就绪后再开背光，避免白闪 */
    printf("[BOOT] image on screen in %" PRId64 " ms\n", (esp_timer_get_time() - t0) / 1000);
    return BOOT_OK;
}

static boot_stage_t product_touch_boot(bool *irq_ok, uint16_t *x_max, uint16_t *y_max)
{
    esp_err_t err = gt911_init();
    if (err != ESP_OK) {
        printf("[BOOT] GT911 init FAILED: %s -- 检查 SDA=8 SCL=9 INT=15 RST=16\n",
               esp_err_to_name(err));
        return BOOT_ERR_TOUCH;
    }

    char id[5] = { 0 };
    uint8_t cfg_ver = 0;
    gt911_read_product_id(id, sizeof(id));
    gt911_read_panel_info(&cfg_ver, x_max, y_max);
    if (*x_max == 0) { *x_max = BOARD_LCD_H_RES; }   /* 读失败兜底，防除零 */
    if (*y_max == 0) { *y_max = BOARD_LCD_V_RES; }
    printf("[BOOT] GT911 product_id=%s config_ver=0x%02X output_range=%ux%u\n",
           id, cfg_ver, *x_max, *y_max);

    err = gt911_enable_interrupt();
    *irq_ok = (err == ESP_OK);
    if (*irq_ok) {
        printf("[BOOT] GT911 interrupt mode ON: INT=GPIO%d falling edge, fallback poll 250ms\n",
               BOARD_GT911_INT_GPIO);
    } else {
        printf("[BOOT] GT911 interrupt enable FAILED (%s) -- 退回 15ms 轮询\n",
               esp_err_to_name(err));
    }
    return BOOT_OK;
}

/* ---------------- 自检态：完整显示链路逐级验证 ---------------- */

typedef struct {
    boot_stage_t trigger;
    bool     panel_ok;
    bool     fb_ok;
    bool     partial_ok;
    bool     frame_ok;
    bool     stream_ok;
    uint32_t panel_ms;
    uint32_t cmds;
    int64_t  partial_ms;
    int64_t  frame3_ms;
    int64_t  frame5_ms;
    int64_t  slow_ms;
    int64_t  fast_ms;
} selftest_rep_t;

static void selftest_dump(const selftest_rep_t *r)
{
    const char *verdict = "display pipeline OK（故障不在显示侧）";
    if (!r->panel_ok)        { verdict = "FAULT at panel init"; }
    else if (!r->fb_ok)      { verdict = "FAULT at framebuffer"; }
    else if (!r->partial_ok) { verdict = "FAULT at partial flush"; }
    else if (!r->frame_ok)   { verdict = "FAULT at full-frame flush"; }
    else if (!r->stream_ok)  { verdict = "FAULT at pixel stream"; }

    printf("\n[TEST] ================ SELF-TEST REPORT ================\n");
    printf("[TEST] trigger      : product boot failed at %s\n", boot_stage_name(r->trigger));
    printf("[TEST] panel init   : %s  (%u cmds, %u ms)\n",
           r->panel_ok ? "PASS" : "FAIL", (unsigned)r->cmds, (unsigned)r->panel_ms);
    printf("[TEST] framebuffer  : %s\n", r->fb_ok ? "PASS" : "FAIL");
    printf("[TEST] partial flush: %s  (%" PRId64 " ms, 25.6KB)\n",
           r->partial_ok ? "PASS" : "FAIL", r->partial_ms);
    printf("[TEST] full frame   : %s  (3bar %" PRId64 " ms / 5bar %" PRId64 " ms)\n",
           r->frame_ok ? "PASS" : "FAIL", r->frame3_ms, r->frame5_ms);
    printf("[TEST] pixel stream : %s  (1MHz %" PRId64 " ms / 80MHz %" PRId64 " ms)\n",
           r->stream_ok ? "PASS" : "FAIL", r->slow_ms, r->fast_ms);
    printf("[TEST] verdict      : %s\n", verdict);
    printf("[TEST] =================================================\n\n");
}

static void selftest_display(selftest_rep_t *r, boot_stage_t trigger)
{
    memset(r, 0, sizeof(*r));
    r->trigger = trigger;

    printf("\n[TEST] ================ SELF-TEST START ================\n");

    /* STAGE 1 背光：面板未初始化时，这是唯一可见的现象 */
    printf("[TEST] STAGE 1: backlight blink x3 (panel not initialized yet)\n");
    lcd_panel_backlight_blink(3);

    /* STAGE 2 面板初始化：强制重跑整张表，不复用产品态的结果 */
    printf("[TEST] STAGE 2: panel init (full table, byte-wise CS @1MHz)\n");
    esp_err_t err = panel_bringup(&r->panel_ms);
    r->cmds = lcd_panel_cmd_count();
    r->panel_ok = (err == ESP_OK && r->cmds > 0);
    if (!r->panel_ok) {
        printf("[TEST] STAGE 2: FAIL (%s, %u cmds, %u ms)\n",
               esp_err_to_name(err), (unsigned)r->cmds, (unsigned)r->panel_ms);
        selftest_dump(r);
        return;
    }
    printf("[TEST] STAGE 2: PASS (%u cmds, %u ms)\n",
           (unsigned)r->cmds, (unsigned)r->panel_ms);

    /* STAGE 3 帧缓冲 + 局部刷新 */
    printf("[TEST] STAGE 3: framebuffer + 160x80 partial flush\n");
    err = (fb_get() == NULL) ? fb_init() : ESP_OK;
    r->fb_ok = (err == ESP_OK);
    if (!r->fb_ok) {
        printf("[TEST] STAGE 3: FAIL (framebuffer init: %s)\n", esp_err_to_name(err));
        selftest_dump(r);
        return;
    }
    {
        int64_t t0 = esp_timer_get_time();
        fb_clear(GFX_BLACK);
        fb_fill_rect(160, 96, 160, 80, GFX_WHITE);
        err = fb_flush(BOARD_LCD_SPI_FREQ_HZ);
        r->partial_ms = (esp_timer_get_time() - t0) / 1000;
        r->partial_ok = (err == ESP_OK);
        lcd_panel_backlight_set(100);
        printf("[TEST] STAGE 3: %s (%" PRId64 " ms)\n",
               r->partial_ok ? "PASS" : "FAIL", r->partial_ms);
    }
    vTaskDelay(pdMS_TO_TICKS(500));

    /* STAGE 4 竖条：3 等分 R|G|B，5 等分 R|G|B|W|K，各一次整帧绘出 */
    static const uint16_t bars3[3] = { GFX_RED, GFX_GREEN, GFX_BLUE };
    static const uint16_t bars5[5] = { GFX_RED, GFX_GREEN, GFX_BLUE, GFX_WHITE, GFX_BLACK };

    printf("[TEST] STAGE 4: vertical bars, full-frame flush\n");
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < 3; i++) {
        fb_fill_rect((uint16_t)(i * 160), 0, 160, BOARD_LCD_V_RES, bars3[i]);
    }
    esp_err_t e3 = fb_flush(BOARD_LCD_SPI_FREQ_HZ);
    r->frame3_ms = (esp_timer_get_time() - t0) / 1000;
    vTaskDelay(pdMS_TO_TICKS(500));

    t0 = esp_timer_get_time();
    for (int i = 0; i < 5; i++) {
        uint16_t x = (uint16_t)(i * 96);
        uint16_t w = (i == 4) ? (uint16_t)(BOARD_LCD_H_RES - x) : 96;
        fb_fill_rect(x, 0, w, BOARD_LCD_V_RES, bars5[i]);
    }
    esp_err_t e5 = fb_flush(BOARD_LCD_SPI_FREQ_HZ);
    r->frame5_ms = (esp_timer_get_time() - t0) / 1000;
    r->frame_ok = (e3 == ESP_OK && e5 == ESP_OK);
    printf("[TEST] STAGE 4: %s (3bar %" PRId64 " ms / 5bar %" PRId64 " ms)\n",
           r->frame_ok ? "PASS" : "FAIL", r->frame3_ms, r->frame5_ms);
    vTaskDelay(pdMS_TO_TICKS(500));

    /* STAGE 5 像素流：验证 0x2C 之后可以 CS 全程拉低 + 大块连发 */
    printf("[TEST] STAGE 5: pixel stream, CS held low after 0x2C\n");
    t0 = esp_timer_get_time();
    esp_err_t eA = lcd_panel_fill_stream(GFX_RED, 1 * 1000 * 1000);
    r->slow_ms = (esp_timer_get_time() - t0) / 1000;
    vTaskDelay(pdMS_TO_TICKS(500));

    t0 = esp_timer_get_time();
    esp_err_t eB = lcd_panel_fill_stream(GFX_GREEN, BOARD_LCD_SPI_FREQ_HZ);
    vTaskDelay(pdMS_TO_TICKS(500));

    t0 = esp_timer_get_time();
    esp_err_t eC = lcd_panel_fill_stream(GFX_BLUE, BOARD_LCD_SPI_FREQ_HZ);
    r->fast_ms = (esp_timer_get_time() - t0) / 1000;
    r->stream_ok = (eA == ESP_OK && eB == ESP_OK && eC == ESP_OK);
    printf("[TEST] STAGE 5: %s (1MHz %" PRId64 " ms / 80MHz %" PRId64 " ms)\n",
           r->stream_ok ? "PASS" : "FAIL", r->slow_ms, r->fast_ms);
    vTaskDelay(pdMS_TO_TICKS(500));

    /* STAGE 6 高速稳定性：白黑交替各 5 次 */
    printf("[TEST] STAGE 6: WHITE/BLACK x5 @80MHz\n");
    for (int i = 0; i < 5; i++) {
        lcd_panel_fill_stream(GFX_WHITE, BOARD_LCD_SPI_FREQ_HZ);
        vTaskDelay(pdMS_TO_TICKS(500));
        lcd_panel_fill_stream(GFX_BLACK, BOARD_LCD_SPI_FREQ_HZ);
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    /* STAGE 7 真实图片：整帧帧缓冲推送 */
    printf("[TEST] STAGE 7: image display (framebuffer full frame)\n");
    t0 = esp_timer_get_time();
    int w = 0, h = 0, stride = 0;
    const uint16_t *base = assets_base_image(&w, &h, &stride);
    (void)stride;
    fb_blit_image(base, (size_t)w * (size_t)h);
    esp_err_t e7 = fb_flush_full(BOARD_LCD_SPI_FREQ_HZ);
    printf("[TEST] STAGE 7: %s (%" PRId64 " ms)\n",
           e7 == ESP_OK ? "PASS" : "FAIL", (esp_timer_get_time() - t0) / 1000);

    selftest_dump(r);
}

/* ---------------- 对外：启动主流程 ---------------- */

const char *boot_stage_name(boot_stage_t st)
{
    switch (st) {
    case BOOT_OK:             return "ok";
    case BOOT_ERR_PANEL:      return "panel-init";
    case BOOT_ERR_PANEL_CMDS: return "panel-cmd-table";
    case BOOT_ERR_FB:         return "framebuffer";
    case BOOT_ERR_FLUSH:      return "full-frame-flush";
    case BOOT_ERR_TOUCH:      return "gt911-touch";
    default:                  return "unknown";
    }
}

void app_boot_run(bool *irq_ok, uint16_t *x_max, uint16_t *y_max)
{
    int64_t t_boot = esp_timer_get_time();

    for (int attempt = 1; attempt <= BOOT_ATTEMPTS; attempt++) {
        printf("\n[BOOT] ===== product boot attempt %d/%d (t=+%" PRId64 " ms) =====\n",
               attempt, BOOT_ATTEMPTS, (esp_timer_get_time() - t_boot) / 1000);

        uint32_t     init_ms = 0;
        boot_stage_t st;

#if FORCE_SELFTEST
        if (attempt == 1) {
            printf("[BOOT] FORCE_SELFTEST=1: skip product boot, exercise fallback path\n");
            st = BOOT_ERR_PANEL;
        } else {
            st = product_display_boot(&init_ms);
        }
#else
        st = product_display_boot(&init_ms);
#endif

        if (st == BOOT_OK) {
            bool     local_irq = false;
            uint16_t lx = 0, ly = 0;
            st = product_touch_boot(&local_irq, &lx, &ly);
            if (st == BOOT_OK) {
                if (irq_ok) { *irq_ok = local_irq; }
                if (x_max)  { *x_max = lx; }
                if (y_max)  { *y_max = ly; }

                /* PPS 只影响时间精度，挂了也要正常进产品态 —— 时间服务会
                 * 自动退回 esp_timer 自由运行，不阻塞任何交互。 */
                if (gnss_pps_init() != ESP_OK) {
                    printf("[BOOT] PPS init FAILED -- 秒脉冲不可用，时间将本地走时\n");
                }
                return;
            }
        }

        /* ---- 失败：转入自检态，跑完整显示链路并留下报告 ---- */
        printf("[BOOT] product boot FAILED at %s (attempt %d) -> self-test\n",
               boot_stage_name(st), attempt);

        selftest_rep_t rep;
        selftest_display(&rep, st);

        if (attempt >= BOOT_ATTEMPTS) {
            printf("[BOOT] FATAL: still not ready after self-test; screen task halted.\n");
            printf("[BOOT] 自检报告见上方 [TEST] 段落，按报告定位硬件后重新上电\n");
            for (;;) {
                vTaskDelay(portMAX_DELAY);
            }
        }
        printf("[BOOT] self-test done, retry product boot\n");
    }
}
