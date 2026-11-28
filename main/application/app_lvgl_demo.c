/**
 * @file    app_lvgl_demo.c
 * @brief   L5 应用层：P0 骨架验证页
 *
 * 验证点（对应 P0 验收标准）：
 *   1. 渲染管线：arc 动画持续重绘，flush 无撕裂
 *   2. 输入链路：按钮按下变色 + 计数
 *   3. 吞吐观测：FPS 角标（lvgl_port_fps_last）
 */
#include "lvgl.h"
#include "lvgl_port.h"
#include "app_lvgl_demo.h"

static lv_obj_t *s_fps_label;
static lv_obj_t *s_btn_label;
static uint32_t  s_tap_cnt;

static void fps_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    lv_label_set_text_fmt(s_fps_label, "FPS %u", (unsigned)lvgl_port_fps_last());
}

static void btn_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CLICKED) {
        s_tap_cnt++;
        lv_label_set_text_fmt(s_btn_label, "TOUCH %u", (unsigned)s_tap_cnt);
    }
}

static void arc_anim_cb(void *var, int32_t v)
{
    lv_arc_set_value((lv_obj_t *)var, v);
}

void app_lvgl_demo_build(void)
{
    lv_obj_t *scr = lv_screen_active();

    /* 深色底 */
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x101018), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);

    /* 1) arc 动画（渲染管线负载源） */
    lv_obj_t *arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 140, 140);
    lv_obj_align(arc, LV_ALIGN_CENTER, -90, 0);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_bg_angles(arc, 0, 300);
    lv_arc_set_range(arc, 0, 100);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);      /* 去旋钮只留弧 */
    lv_obj_set_clickable(arc, false);                  /* 9.3 弃用 flag 宏 */
    lv_obj_set_style_arc_color(arc, lv_palette_main(LV_PALETTE_BLUE),
                               LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(arc, 12, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(arc, 12, LV_PART_MAIN);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, arc);
    lv_anim_set_exec_cb(&a, arc_anim_cb);
    lv_anim_set_values(&a, 0, 100);
    lv_anim_set_time(&a, 1200);
    lv_anim_set_playback_time(&a, 1200);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);

    /* 2) 触摸按钮（输入链路验证） */
    lv_obj_t *btn = lv_button_create(scr);
    lv_obj_set_size(btn, 150, 60);
    lv_obj_align(btn, LV_ALIGN_CENTER, 80, 0);
    lv_obj_add_event_cb(btn, btn_event_cb, LV_EVENT_ALL, NULL);
    s_btn_label = lv_label_create(btn);
    lv_label_set_text(s_btn_label, "TOUCH");
    lv_obj_center(s_btn_label);

    /* 3) FPS 角标 */
    s_fps_label = lv_label_create(scr);
    lv_obj_set_style_text_color(s_fps_label, lv_palette_main(LV_PALETTE_LIME),
                                LV_PART_MAIN);
    lv_obj_align(s_fps_label, LV_ALIGN_BOTTOM_RIGHT, -8, -8);
    lv_label_set_text(s_fps_label, "FPS --");

    lv_timer_create(fps_timer_cb, 1000, NULL);

    printf("[DEMO] P0 verification page built\n");
}
