/**
 * @file    lvgl_port.c
 * @brief   L3 抽象层：LVGL 9 移植层实现
 *
 * draw buffer 策略（06§3：双 38.4KB 内部 SRAM）：
 *   目标 2 x 480x40x2 = 76800B（MALLOC_CAP_DMA|INTERNAL）。内部 heap 在
 *   WiFi 缓冲扩容后偏紧（low watermark 曾到 41KB），因此做自适应降级：
 *   1) 双缓冲 40 行 -> 2) 双缓冲 20 行（19200B x2）-> 3) 单缓冲 20 行。
 *   行数只影响渲染吞吐（一次 flush 的面积），不影响正确性；降级结果打日志。
 *
 * 颜色格式：LVGL RGB565（LV_COLOR_16_SWAP=0，uint16 小端）与 framebuffer
 * 既有格式一致，lcd_write_region 内部 pack_be 负责换序，直传即可。
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include "app_config.h"
#include "board_pins.h"
#include "lcd_panel.h"
#include "lcd_panel_selftest.h"
#include "ipc_bus.h"
#include "gt911.h"
#include "touch_input.h"
#include "lvgl_port.h"

/* 像素流频率。40MHz 实测无误；80MHz 是超出 ST6201 标称的压测值，
 * 目的是把整屏推屏从 62ms 压到 35ms —— 渲染已降到 31ms，推屏成为唯一瓶颈。
 * 若屏上出现噪点/色彩错位/撕裂，退到 60000000 仍可到 ~20fps。 */
#define LV_PORT_HZ          80000000
#define LV_ROWS_MAX         40          /* 480x40x2 = 38400B */
#define LV_ROWS_MIN         20
#define LV_INDEV_PERIOD_MS  20

static lv_display_t *s_disp;
static lv_indev_t   *s_indev;

/* draw buffer 指针表（qDispFlush 只传 buf_idx，指针在此映射） */
static void    *s_buf[2];
static uint32_t s_buf_n;                /* 实际缓冲数：1 或 2 */
static int64_t  s_ready_ts;             /* display_create 完成时刻 */

/* ---- fps 统计（P0 诊断） ---- */
static uint32_t s_flush_cnt;            /* 累计 flush */
static uint32_t s_fps_last;             /* 最近 1s flush 数 */
static int64_t  s_fps_win_start;

/* ---- 渲染/推屏耗时探针（UI_PERF_PROBE） ----
 * 分工：render = LVGL 渲染任务在 lv_timer_handler 内的累计时间（含 flush_cb
 * 里等队列阻塞的时间）；push = tskDisp 在 lcd_panel_write_region 内的累计时间。
 * 两者相加≈墙钟说明串行，远小于墙钟说明流水已生效。 */
#if UI_PERF_PROBE
static int64_t  s_pr_render_us;
static int64_t  s_pr_push_us;
static uint32_t s_pr_chunks;
#endif

/* ================= tick ================= */

static uint32_t tick_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ================= flush（P1 异步版：只投递，不推屏） =================
 *
 * 渲染/推屏并行模型：
 *   tskTouchUI（LVGL）渲染 -> flush_cb 把 {区域, buf_idx} 投入 qDispFlush
 *   -> tskDisp 取出 -> lcd_panel_write_region 推屏 -> lv_display_flush_ready
 *   -> LVGL 确认该缓冲可复用。
 * LVGL 双缓冲保证：flush_ready 之前该缓冲不会被渲染方复用，因此投递后
 * 立即返回是安全的；队列深度 2 恰好覆盖双缓冲在飞上限（06§2.2 不丢可阻塞）。
 * TE：硬件未引出，D-08 降级模式（见 lvgl_port.h 头注释）。 */

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)disp;
    ipc_bus_t *ipc = ipc_bus();

    uint16_t idx = 2;
    for (uint16_t i = 0; i < 2; i++) {
        if ((const void *)px_map == s_buf[i]) {
            idx = i;
            break;
        }
    }
    if (idx == 2 || ipc == NULL) {      /* 理论不可达：防御 */
        lv_display_flush_ready(disp);
        return;
    }

    const ipc_disp_flush_t msg = {
        .x1 = (uint16_t)area->x1, .y1 = (uint16_t)area->y1,
        .x2 = (uint16_t)area->x2, .y2 = (uint16_t)area->y2,
        .buf_idx = idx,
    };
    /* 不丢策略（06§2.2）：满时阻塞等待。正常情况下 LVGL 双缓冲自限
     * 在飞数 <= 2 = 队列深，不会真的等到满。 */
    (void)xQueueSend(ipc->q_disp_flush, &msg, portMAX_DELAY);

    s_flush_cnt++;
    int64_t now = esp_timer_get_time();
    if (now - s_fps_win_start >= 1000000) {
        s_fps_last      = s_flush_cnt;
        s_flush_cnt     = 0;
        s_fps_win_start = now;
    }
}

/* ================= 输入桥 ================= */

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    touch_event_t ev;

    if (!touch_input_wait(&ev, 0)) {    /* 非阻塞：无事件保持上一状态 */
        return;
    }

    switch (ev.type) {
    case TOUCH_EV_DOWN:
    case TOUCH_EV_MOVE:
        data->state  = LV_INDEV_STATE_PRESSED;
        data->point.x = (int16_t)ev.x;
        data->point.y = (int16_t)ev.y;
        break;
    case TOUCH_EV_UP:
        data->state  = LV_INDEV_STATE_RELEASED;
        data->point.x = (int16_t)ev.x;
        data->point.y = (int16_t)ev.y;
        break;
    default:
        break;                          /* NONE：保持上一状态 */
    }
}

/* ================= 内部：面板与触摸上电 ================= */

static esp_err_t panel_touch_bring_up(void)
{
    esp_err_t err = lcd_panel_init();
    if (err != ESP_OK) {
        printf("[LVGL] lcd_panel_init FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

#if LCD_SELFTEST
    /* 面板硬件自检：此时 LVGL 尚未 lv_init()，SPI 归本模块独占，无冲突。
     * 自检末尾自己把背光恢复为 70%，并留下黑屏给 LVGL 覆盖。 */
    lcd_panel_selftest();
#endif

    (void)lcd_panel_backlight_set(70);

    err = gt911_init();
    if (err != ESP_OK) {
        printf("[LVGL] gt911_init FAILED: %s\n", esp_err_to_name(err));
        return err;                     /* 触摸失败也要让显示先起来 */
    }
    char pid[8] = { 0 };
    if (gt911_read_product_id(pid, sizeof(pid)) == ESP_OK) {
        printf("[LVGL] GT911 id=%s\n", pid);
    }
    err = gt911_enable_interrupt();
    if (err != ESP_OK) {
        printf("[LVGL] gt911 irq enable FAILED (回退轮询)\n");
    }
    return touch_input_start(BOARD_LCD_H_RES, BOARD_LCD_V_RES,
                             err == ESP_OK);
}


/* ================= 显示设备 ================= */

static esp_err_t display_create(void)
{
    lv_init();
    lv_tick_set_cb(tick_cb);

    s_disp = lv_display_create(BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    if (s_disp == NULL) {
        return ESP_ERR_NO_MEM;
    }
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);

    /* 自适应 draw buffer（见文件头注释） */
    static const uint8_t rows_plan[] = { LV_ROWS_MAX, LV_ROWS_MAX, LV_ROWS_MIN };
    static const uint8_t bufn_plan[] = { 2, 2, 1 };

    for (uint32_t i = 0; i < sizeof(rows_plan); i++) {
        size_t buf_bytes = (size_t)BOARD_LCD_H_RES * rows_plan[i] * 2;
        void *buf1 = heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA |
                                                  MALLOC_CAP_INTERNAL);
        void *buf2 = (bufn_plan[i] == 2)
                     ? heap_caps_malloc(buf_bytes, MALLOC_CAP_DMA |
                                                   MALLOC_CAP_INTERNAL)
                     : NULL;
        if (buf1 != NULL && (bufn_plan[i] == 1 || buf2 != NULL)) {
            lv_display_set_buffers(s_disp, buf1, buf2, buf_bytes,
                                   LV_DISPLAY_RENDER_MODE_PARTIAL);
            s_buf[0] = buf1;
            s_buf[1] = buf2;
            s_buf_n  = bufn_plan[i];
            printf("[LVGL] draw buffer: %u x %u rows x2=%u (%uB each, %s)\n",
                   (unsigned)BOARD_LCD_H_RES, rows_plan[i],
                   (unsigned)bufn_plan[i], (unsigned)buf_bytes,
                   bufn_plan[i] == 2 ? "dual" : "single");
            break;
        }
        free(buf1);
        free(buf2);
        if (i == sizeof(rows_plan) - 1) {
            printf("[LVGL] draw buffer alloc FAILED\n");
            return ESP_ERR_NO_MEM;
        }
    }

    lv_display_set_flush_cb(s_disp, flush_cb);
    s_fps_win_start = esp_timer_get_time();
    s_ready_ts      = s_fps_win_start;
    return ESP_OK;
}

/* ================= 公开接口 ================= */

esp_err_t lvgl_port_init(void)
{
    static bool s_done;
    if (s_done) {
        return ESP_OK;
    }

    esp_err_t err = panel_touch_bring_up();
    if (err != ESP_OK) {
        return err;
    }

    err = display_create();
    if (err != ESP_OK) {
        return err;
    }

    s_done = true;
    printf("[LVGL] port ready (%s, %ux%u RGB565)\n",
           lcd_panel_impl_name(), BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    return ESP_OK;
}

esp_err_t lvgl_port_indev_init(void)
{
    if (s_indev != NULL) {
        return ESP_OK;
    }
    if (s_disp == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_indev = lv_indev_create();
    if (s_indev == NULL) {
        return ESP_ERR_NO_MEM;
    }
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, indev_read_cb);
    printf("[LVGL] indev ready (%ums poll)\n", LV_INDEV_PERIOD_MS);
    return ESP_OK;
}

uint32_t lvgl_port_timer_step(void)
{
#if UI_PERF_PROBE
    const int64_t t0 = esp_timer_get_time();
#endif
    uint32_t idle_ms = lv_timer_handler();
#if UI_PERF_PROBE
    s_pr_render_us += esp_timer_get_time() - t0;
#endif
    if (idle_ms > 20) {
        idle_ms = 20;                   /* 输入响应上限（D-11 80ms 预算） */
    }
    vTaskDelay(pdMS_TO_TICKS(idle_ms ? idle_ms : 1));
    return idle_ms;
}

uint32_t lvgl_port_fps_last(void)
{
    return s_fps_last;
}

void *lvgl_port_display(void)
{
    return s_disp;
}

esp_err_t lvgl_port_push_area(const lv_area_t *area, const void *px_map)
{
    if (area == NULL || px_map == NULL || s_disp == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint16_t w = (uint16_t)(area->x2 - area->x1 + 1);
    const uint16_t h = (uint16_t)(area->y2 - area->y1 + 1);

    /* 区域数据行连续，fb_width = 区域宽（lcd_panel_write_region 契约） */
#if UI_PERF_PROBE
    const int64_t t0 = esp_timer_get_time();
#endif
    esp_err_t err = lcd_panel_write_region((uint16_t)area->x1, (uint16_t)area->y1,
                                           w, h, px_map, w, LV_PORT_HZ);
#if UI_PERF_PROBE
    s_pr_push_us += esp_timer_get_time() - t0;
    s_pr_chunks++;
#endif
    return err;
}

#if UI_PERF_PROBE
void lvgl_port_perf_take(int64_t *render_us, int64_t *push_us, uint32_t *chunks)
{
    if (render_us) { *render_us = s_pr_render_us; s_pr_render_us = 0; }
    if (push_us)   { *push_us   = s_pr_push_us;   s_pr_push_us   = 0; }
    if (chunks)    { *chunks    = s_pr_chunks;    s_pr_chunks    = 0; }
}
#endif

#if UI_RENDER_PROBE
/* 空 flush：立即 flush_ready，不投队列。用于把「光栅化」与「推屏」解耦，
 * 单独量 LVGL 渲染一块区域要多久。 */
static void flush_bypass_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    (void)px_map;
    lv_display_flush_ready(disp);
}

void lvgl_port_flush_bypass(bool on)
{
    if (s_disp == NULL) {
        return;
    }
    lv_display_set_flush_cb(s_disp, on ? flush_bypass_cb : flush_cb);
}
#endif

const void *lvgl_port_draw_buf(uint32_t idx)
{
    return (idx < s_buf_n) ? s_buf[idx] : NULL;
}

int64_t lvgl_port_ready_ts_us(void)
{
    return s_ready_ts;
}

/* ---- 首帧推屏登记（OTA TRIAL 自检判据，#38 采纳） ---- */
static int64_t s_first_flush_us;        /* 0 = 未完成 */
static bool    s_first_flush_done;

void lvgl_port_note_first_flush(void)
{
    if (!s_first_flush_done) {
        s_first_flush_us   = esp_timer_get_time();
        s_first_flush_done = true;
        printf("[LPORT] first flush registered, +%lld ms since ready\n",
               (long long)((s_first_flush_us - lvgl_port_ready_ts_us()) / 1000));
    }
}

bool lvgl_port_first_flush_done(void)
{
    return s_first_flush_done;
}

int64_t lvgl_port_first_flush_us(void)
{
    return s_first_flush_us;
}
