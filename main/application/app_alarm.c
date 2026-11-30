/**
 * @file    app_alarm.c
 * @brief   L5 应用层：告警横幅实现（倾倒 + 防丢越界共态）
 *
 * 挂在 lv_layer_top() 上的全宽红条，任何页面（含抽屉、弹窗）之上。
 * 轮询 eg_alarm 事件组（FreeRTOS 原语，跨任务读安全，非阻塞）：
 *   IPC_ALARM_TIPOVER   倾倒（BIT0，姿态域置位，人工复位清除）
 *   IPC_ALARM_GEOFENCE  越界（BIT1，geo_fence 置位，回半径 2 次自动清）
 * 双来源共态：任一位有效即显示，文案按来源组合切换；
 * 全部位清除 → 隐藏。本模块不碰板级驱动，只碰 ipc_bus 消息与 LVGL —— 五层纪律。
 */
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "lvgl.h"
#include "board_pins.h"         /* BOARD_LCD_H_RES */
#include "ipc_bus.h"
#include "lv_theme_app.h"       /* theme_font_text（GBK 中文） */
#include "app_alarm.h"

#define ALARM_POLL_MS   200     /* 告警呈现延迟上限，远小于 1s 判定窗 */

static lv_obj_t  *s_banner;
static lv_obj_t  *s_label;      /* 文案随告警来源组合切换 */
static lv_timer_t *s_timer;

static void alarm_timer_cb(lv_timer_t *t)
{
    (void)t;
    ipc_bus_t *ipc = ipc_bus();
    if (ipc == NULL || ipc->eg_alarm == NULL) {
        return;
    }
    EventBits_t bits = xEventGroupGetBits(ipc->eg_alarm);
    bool tilt = (bits & IPC_ALARM_TIPOVER) != 0;
    bool geo  = (bits & IPC_ALARM_GEOFENCE) != 0;

    if (tilt && geo) {
        lv_label_set_text(s_label, "双重告警  倾倒 + 越界！");
        lv_obj_set_hidden(s_banner, false);
    } else if (tilt) {
        lv_label_set_text(s_label, "倾倒告警  设备姿态异常！");
        lv_obj_set_hidden(s_banner, false);
    } else if (geo) {
        lv_label_set_text(s_label, "防丢告警  车辆越界！");
        lv_obj_set_hidden(s_banner, false);
    } else {
        lv_obj_set_hidden(s_banner, true);
    }
}

void app_alarm_init(void)
{
    ipc_bus_t *ipc = ipc_bus();
    if (ipc == NULL || ipc->eg_alarm == NULL) {
        printf("[ALRM] ipc_bus 未就绪，告警横幅不启动\n");
        return;
    }

    /* 顶层容器：全宽，顶部横条；覆盖在所有页面之上。
     * 注意顺序：remove_style_all 必须在 set_size/set_pos 之前——它会把
     * 本地样式（尺寸/位置也是本地样式）一并清掉，先设后清等于白设，
     * 横幅会退化成内容自适应的小块（2026-11-26 实测根因）。 */
    s_banner = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_banner);
    lv_obj_set_size(s_banner, BOARD_LCD_H_RES, 40);
    lv_obj_set_pos(s_banner, 0, 0);
    lv_obj_set_style_bg_color(s_banner, lv_palette_main(LV_PALETTE_RED), 0);
    lv_obj_set_style_bg_opa(s_banner, LV_OPA_90, 0);
    lv_obj_set_style_radius(s_banner, 0, 0);
    lv_obj_set_style_border_width(s_banner, 0, 0);
    lv_obj_set_scrollable(s_banner, false);
    lv_obj_set_hidden(s_banner, true);               /* 默认隐藏 */

    lv_obj_t *lb = lv_label_create(s_banner);
    lv_obj_set_style_text_font(lb, theme_font_text, 0);
    lv_obj_set_style_text_color(lb, lv_color_white(), 0);
    lv_label_set_text(lb, "倾倒告警  设备姿态异常！");
    lv_obj_center(lb);
    s_label = lb;

    s_timer = lv_timer_create(alarm_timer_cb, ALARM_POLL_MS, NULL);
    (void)s_timer;

    printf("[ALRM] 告警横幅就绪（倾倒+越界共态，轮询 %dms）\n", ALARM_POLL_MS);
}
