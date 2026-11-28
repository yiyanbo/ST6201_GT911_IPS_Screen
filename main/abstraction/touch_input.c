/**
 * @file    touch_input.c
 * @brief   L4 输入抽象层实现
 *
 * 依赖方向：touch_input -> gt911（板级外设层）
 * 不依赖 framebuffer / 任何 UI 组件，因此可单独复用。
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "board_pins.h"
#include "gt911.h"
#include "touch_input.h"

#define TOUCH_POLL_MS   15      /* 无中断时的轮询周期 */

static uint16_t      s_x_max = BOARD_LCD_H_RES;
static uint16_t      s_y_max = BOARD_LCD_V_RES;
static bool          s_irq;
static bool          s_down;
static int           s_x, s_y;         /* 上一次面板坐标 */
static int           s_x0, s_y0;       /* 本次按下起点 */
static touch_stats_t s_stats;

esp_err_t touch_input_start(uint16_t x_max, uint16_t y_max, bool irq_enabled)
{
    memset(&s_stats, 0, sizeof(s_stats));
    s_x_max = (x_max > 0) ? x_max : BOARD_LCD_H_RES;
    s_y_max = (y_max > 0) ? y_max : BOARD_LCD_V_RES;
    s_irq   = irq_enabled;
    s_down  = false;
    s_x = s_y = s_x0 = s_y0 = 0;
    return ESP_OK;
}

static inline int scale_x(uint16_t raw)
{
    return (int)((uint32_t)raw * BOARD_LCD_H_RES / s_x_max);
}

static inline int scale_y(uint16_t raw)
{
    return (int)((uint32_t)raw * BOARD_LCD_V_RES / s_y_max);
}

bool touch_input_wait(touch_event_t *ev, uint32_t timeout_ms)
{
    if (!ev) {
        return false;
    }

    /* 1. 等事件：有中断就阻塞在信号量上，否则定时轮询 */
    if (s_irq) {
        if (gt911_wait_touch(timeout_ms)) {
            s_stats.wake++;
        } else {
            s_stats.timeout++;
        }
    } else {
        vTaskDelay(pdMS_TO_TICKS(timeout_ms > 0 ? timeout_ms : TOUCH_POLL_MS));
        s_stats.timeout++;
    }

    /* 2. 读取触点（中断只表示"可能有新数据"，仍需主动读） */
    uint16_t xs[GT911_MAX_TOUCH], ys[GT911_MAX_TOUCH];
    int      n     = 0;
    bool     valid = false;
    if (gt911_poll_touch(xs, ys, GT911_MAX_TOUCH, &n, &valid) != ESP_OK || !valid) {
        return false;
    }

    memset(ev, 0, sizeof(*ev));

    if (n > 0) {
        int px = scale_x(xs[0]);
        int py = scale_y(ys[0]);

        ev->rx = (int)xs[0];
        ev->ry = (int)ys[0];
        ev->x  = px;
        ev->y  = py;

        if (!s_down) {
            s_down = true;
            s_x0 = px;
            s_y0 = py;
            ev->type = TOUCH_EV_DOWN;
            ev->x0 = px;
            ev->y0 = py;
            s_stats.down++;
        } else if (px != s_x || py != s_y) {
            ev->type = TOUCH_EV_MOVE;
            ev->x0 = s_x0;
            ev->y0 = s_y0;
            s_stats.move++;
        } else {
            /* 按住不动时的重复上报：不是新事件，也不改变状态 */
            return false;
        }
    } else {
        if (!s_down) {
            return false;       /* 本来就没有按下，无关的"空事件" */
        }
        s_down = false;
        ev->type = TOUCH_EV_UP;
        ev->x  = s_x;
        ev->y  = s_y;
        ev->x0 = s_x0;
        ev->y0 = s_y0;
        s_stats.up++;
    }

    s_x = ev->x;
    s_y = ev->y;
    return true;
}

void touch_input_stats(touch_stats_t *out)
{
    if (!out) {
        return;
    }
    *out = s_stats;
    out->irq = gt911_irq_count();
}
