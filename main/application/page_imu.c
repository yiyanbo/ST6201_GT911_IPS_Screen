/**
 * @file    page_imu.c
 * @brief   L5 应用层：姿态页实现
 *
 * 数据流（五层纪律：本页只碰 ipc_bus 消息与 LVGL，不碰板级驱动）：
 *   tskAtt(中间层 attitude) --10Hz--> q_imu_sample --200ms timer--> 本页
 * 数据断流 >1s 显示「等待数据」，IMU 未就绪/失败时页面保持该状态不报错。
 *
 * 仪表：两个 lv_arc，SYMMETRICAL 模式（从中线向两边展开），
 *   量程 ±90°，正好映射横滚/俯仰的物理范围，水平仪式观感。
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_timer.h"

#include "lvgl.h"
#include "ipc_bus.h"
#include "ui_router.h"
#include "lv_theme_app.h"       /* theme_font_text / theme_font_num_mid（含中文） */
#include "page_imu.h"

#define REFRESH_PERIOD_MS   200     /* 收队列节奏（数据 10Hz，2 倍过采样） */
#define DATA_STALE_MS       1000    /* 超此时长无样本 → 等待数据 */

typedef struct {
    lv_obj_t *arc;              /* SYMMETRICAL arc，range ±90 */
    lv_obj_t *val;              /* arc 中央数值标签 */
} imu_gauge_t;

static lv_obj_t  *s_arc_roll, *s_arc_pitch;
static lv_obj_t  *s_lb_roll, *s_lb_pitch, *s_lb_yaw, *s_lb_state;
static lv_timer_t *s_timer;
static int64_t     s_last_data_ms;      /* esp_timer ms，最近一次样本时刻 */

/* ---------- 刷新 ---------- */

static void gauge_set(imu_gauge_t *g, float deg)
{
    lv_arc_set_value(g->arc, (int32_t)deg);
}

static void refresh(const ipc_imu_sample_t *s)
{
    imu_gauge_t g;
    char buf[24];

    g.arc = s_arc_roll;
    gauge_set(&g, s->roll);
    g.arc = s_arc_pitch;
    gauge_set(&g, s->pitch);

    snprintf(buf, sizeof(buf), "%+.1f°", (double)s->roll);
    lv_label_set_text(s_lb_roll, buf);
    snprintf(buf, sizeof(buf), "%+.1f°", (double)s->pitch);
    lv_label_set_text(s_lb_pitch, buf);

    snprintf(buf, sizeof(buf), "航向 %+.1f°", (double)s->yaw);
    lv_label_set_text(s_lb_yaw, buf);

    lv_label_set_text(s_lb_state, "实时");
    lv_obj_set_style_text_color(s_lb_state,
                                lv_palette_main(LV_PALETTE_GREEN), 0);
}

static void refresh_stale(void)
{
    lv_arc_set_value(s_arc_roll, 0);
    lv_arc_set_value(s_arc_pitch, 0);
    lv_label_set_text(s_lb_roll, "--");
    lv_label_set_text(s_lb_pitch, "--");
    lv_label_set_text(s_lb_yaw, "航向 --");
    lv_label_set_text(s_lb_state, "等待数据");
    lv_obj_set_style_text_color(s_lb_state,
                                lv_palette_main(LV_PALETTE_GREY), 0);
}

/* ---------- 内部 200ms 心跳 ---------- */

static void imu_timer_cb(lv_timer_t *t)
{
    (void)t;
    ipc_bus_t *ipc = ipc_bus();
    if (ipc == NULL || ipc->q_imu_sample == NULL) {
        return;
    }

    ipc_imu_sample_t s, latest;
    bool has = false;
    /* drain 取最新：显示只关心当前姿态，旧样本直接丢（10Hz 生产 5Hz 消费） */
    while (xQueueReceive(ipc->q_imu_sample, &s, 0) == pdTRUE) {
        latest = s;
        has = true;
    }

    if (has) {
        s_last_data_ms = esp_timer_get_time() / 1000;
        refresh(&latest);
    } else if (s_last_data_ms != 0 &&
               esp_timer_get_time() / 1000 - s_last_data_ms > DATA_STALE_MS) {
        refresh_stale();
    }
}

static void page_del_cb(lv_event_t *e)
{
    (void)e;
    if (s_timer != NULL) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }
}

/* ---------- 构建 ---------- */

/** 建一个 ±90° 对称 arc + 中央数值标签 */
static void gauge_create(lv_obj_t *parent, int x, const char *name,
                         lv_palette_t color, lv_obj_t **arc_out)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, 108, 108);
    lv_obj_set_pos(arc, x, 22);            /* 下移：标签(y2..18)不与弧环重叠 */
    lv_arc_set_rotation(arc, 270);          /* 0° 指向上 */
    lv_arc_set_bg_angles(arc, 0, 180);      /* 上半圆背景 */
    lv_arc_set_range(arc, -90, 90);
    lv_arc_set_value(arc, 0);
    lv_arc_set_mode(arc, LV_ARC_MODE_SYMMETRICAL);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(arc, 12, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 12, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_palette_main(LV_PALETTE_GREY),
                               LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_palette_main(color), LV_PART_INDICATOR);
    lv_obj_remove_flag(arc, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *tag = lv_label_create(parent);
    lv_label_set_text(tag, name);
    lv_obj_set_pos(tag, x + 34, 2);
    lv_obj_set_style_text_font(tag, theme_font_text, 0);
    lv_obj_set_style_text_color(tag, lv_palette_main(LV_PALETTE_GREY), 0);

    *arc_out = arc;
}

static void page_build(lv_obj_t *page)
{
    lv_obj_t *body = ui_router_page_header(page, "姿态");

    gauge_create(body, 12,  "横滚", LV_PALETTE_BLUE,  &s_arc_roll);
    gauge_create(body, 132, "俯仰", LV_PALETTE_GREEN, &s_arc_pitch);

    /* 右侧数值区 */
    const int rx = 262;
    s_lb_roll = lv_label_create(body);
    lv_obj_set_pos(s_lb_roll, rx, 18);
    lv_obj_set_style_text_font(s_lb_roll, theme_font_num_mid, 0);
    lv_label_set_text(s_lb_roll, "--");

    s_lb_pitch = lv_label_create(body);
    lv_obj_set_pos(s_lb_pitch, rx, 56);
    lv_obj_set_style_text_font(s_lb_pitch, theme_font_num_mid, 0);
    lv_label_set_text(s_lb_pitch, "--");

    s_lb_yaw = lv_label_create(body);
    lv_obj_set_pos(s_lb_yaw, rx, 96);
    lv_obj_set_style_text_font(s_lb_yaw, theme_font_text, 0);
    lv_label_set_text(s_lb_yaw, "航向 --");

    s_lb_state = lv_label_create(body);
    lv_obj_set_pos(s_lb_state, rx, 122);
    lv_obj_set_style_text_font(s_lb_state, theme_font_text, 0);
    lv_label_set_text(s_lb_state, "等待数据");

    /* 使用提示：数据由 10Hz 姿态任务推送 */
    lv_obj_t *hint = lv_label_create(body);
    lv_label_set_text(hint, "ICM-42670 航向=陀螺积分(相对)");
    lv_obj_set_pos(hint, rx, 150);
    lv_obj_set_style_text_font(hint, theme_font_text, 0);
    lv_obj_set_style_text_color(hint, lv_palette_main(LV_PALETTE_GREY), 0);

    s_last_data_ms = 0;
    s_timer = lv_timer_create(imu_timer_cb, REFRESH_PERIOD_MS, NULL);
    lv_obj_add_event_cb(page, page_del_cb, LV_EVENT_DELETE, NULL);

    printf("[PAGE] imu page built\n");
}

static const ui_page_t k_imu = {
    .name   = "imu",
    .build  = page_build,
    .update = NULL,             /* 刷新由内部 200ms timer 承担 */
};

const ui_page_t *page_imu_desc(void)
{
    return &k_imu;
}
