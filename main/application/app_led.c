/**
 * @file    app_led.c
 * @brief   L5 应用层：WS2812 颜色循环任务与开关状态
 *
 * 任务模型（与 main.c 里的版本相比只多了一个开关分支）：
 *   cycle on  —— 每 LED_PERIOD_MS 换一色，并把序号投进队列给日志任务
 *   cycle off —— 停在这一分支里，灯珠保持熄灭，直到被 set_cycle(true) 唤醒
 *
 * 熄灭由本任务执行而不是调用方直接写 RMT：ws2812_set_rgb 不是线程安全的，
 * 让唯一的 owner 去碰外设，避免 UI 任务与 LED 任务同时发起传输。
 */
#include <stdio.h>
#include <inttypes.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "ws2812.h"
#include "app_led.h"

#define LED_PERIOD_MS   500
/* 必须低于 screen(4)：两者同在 core1，LED 只是指示灯，晚 20ms 无感，
 * 但优先级高于 UI 就会在 SPI 推送中途抢占，造成可感知的顿挫。
 * WS2812 传输只需 30us/set，降到 3 不会影响灯的观感周期。 */
#define PRIO_LED        3
#define STACK_LED       3072
#define LED_CORE        1

typedef struct {
    uint8_t r, g, b;
    const char *name;
} color_t;

static const color_t k_colors[] = {
    { 255,   0,   0, "RED"   },
    {   0, 255,   0, "GREEN" },
    {   0,   0, 255, "BLUE"  },
    { 255, 255, 255, "WHITE" },
};
#define COLOR_NUM ((int)(sizeof(k_colors) / sizeof(k_colors[0])))

static QueueHandle_t  s_q;
static TaskHandle_t   s_task;
static volatile bool  s_cycle_on = true;
/* 开机自检演示：上电自动循环，跑满 3 轮（4 色 x 3 = 12 次换色，约 6s）后
 * 自动熄灭，之后完全交给屏幕触控开关。计数只被消耗一次——手动 set_cycle(true)
 * 会把它清零，保证用户打开的灯效不会自己熄灭。 */
static int            s_boot_demo_rounds = 3;

int app_led_color_count(void)
{
    return COLOR_NUM;
}

const char *app_led_color_name(unsigned idx)
{
    return (idx < (unsigned)COLOR_NUM) ? k_colors[idx].name : "?";
}

static void led_task(void *arg)
{
    (void)arg;
    uint8_t    idx       = 0;
    TickType_t last_wake = xTaskGetTickCount();
    int64_t    t_prev    = esp_timer_get_time();

    for (;;) {
        if (!s_cycle_on) {
            /* 唯一 owner 写外设：熄灭后挂起，不做任何周期动作 */
            ws2812_set_rgb(0, 0, 0);
            printf("[LED ] cycle stopped, LED off\n");

            /* 用「状态重查 + 超时兜底」而不是单次等待：
             * 关闭动作本身也会 xTaskNotifyGive，若这里只等一次，残留计数会让
             * 它立刻返回并误报 resumed（一次关闭打出两条 stopped/一条 resumed）。
             * 循环重查 s_cycle_on 把残留计数吞掉；50ms 超时则保证 notify 真的
             * 丢失时也不会永久挂起。 */
            while (!s_cycle_on) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
            }

            /* 被重新打开：重对齐节拍与统计基准，避免补跑与假漂移 */
            last_wake = xTaskGetTickCount();
            t_prev    = esp_timer_get_time();
            idx       = 0;
            printf("[LED ] cycle resumed\n");
            continue;
        }

        ws2812_set_rgb(k_colors[idx].r, k_colors[idx].g, k_colors[idx].b);

        if (xQueueSend(s_q, &idx, 0) != pdTRUE) {
            printf("[LED ] queue full, event dropped\n");
        }

        idx = (uint8_t)((idx + 1) % COLOR_NUM);
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(LED_PERIOD_MS));

        if (idx == 0) {
            int64_t t_now = esp_timer_get_time();
            int64_t dt_us = t_now - t_prev;
            t_prev = t_now;
            printf("[LED ] core=%d tick=%" PRIu32 " avg_period=%" PRId64 ".%03" PRId64 "ms stack_free=%u B\n",
                   xPortGetCoreID(), (uint32_t)xTaskGetTickCount(),
                   dt_us / 4000, (dt_us % 4000) / 4,
                   (unsigned)uxTaskGetStackHighWaterMark(NULL));

            /* 开机演示倒计时：在任务自身里收尾，set_cycle(false) 会 notify
             * 唤醒下一轮循环顶部的熄灭分支，不会与其他写外设路径竞争 */
            if (s_boot_demo_rounds > 0 && --s_boot_demo_rounds == 0) {
                printf("[LED ] boot demo done (3 rounds), auto off\n");
                app_led_set_cycle(false);
            }
        }
    }
}

esp_err_t app_led_start(QueueHandle_t *out_q)
{
    s_q = xQueueCreate(4, sizeof(uint8_t));
    if (!s_q) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(led_task, "led", STACK_LED, NULL,
                                            PRIO_LED, &s_task, LED_CORE);
    if (ok != pdPASS) {
        vQueueDelete(s_q);
        s_q = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (out_q) {
        *out_q = s_q;
    }
    return ESP_OK;
}

void app_led_set_cycle(bool on)
{
    if (s_cycle_on == on) {
        return;
    }
    if (on) {
        s_boot_demo_rounds = 0;    /* 手动打开：撤销开机演示，灯效常亮直到再关 */
    }
    s_cycle_on = on;

    /* 唤醒被挂起的任务（开），或让它尽快走到熄灭分支（关） */
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

bool app_led_cycle_on(void)
{
    return s_cycle_on;
}
