/**
 * @file    page_status.c
 * @brief   L5 应用层：系统状态页实现
 */
#include <stdio.h>
#include <stdint.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board_pins.h"
#include "lv_theme_app.h"
#include "ui_router.h"
#include "page_status.h"

#define ROW_Y0      4
#define ROW_STEP    32

typedef enum {
    S_MEM = 0,
    S_PSRAM,
    S_TASK,
    S_UP,
    S_CPU,
    S_LVGL,
    S_SIZE,
    S_COUNT
} status_row_t;

static lv_obj_t *s_val[S_COUNT];

static void page_build(lv_obj_t *page)
{
    lv_obj_t *body = ui_router_page_header(page, "系统状态");

    s_val[S_MEM]   = ui_router_row(body, "内部内存", "--", ROW_Y0 + ROW_STEP * 0);
    s_val[S_PSRAM] = ui_router_row(body, "外部内存", "--", ROW_Y0 + ROW_STEP * 1);
    s_val[S_TASK]  = ui_router_row(body, "任务数",   "--", ROW_Y0 + ROW_STEP * 2);
    s_val[S_UP]    = ui_router_row(body, "运行时长", "--", ROW_Y0 + ROW_STEP * 3);
    s_val[S_CPU]   = ui_router_row(body, "主频",     "--", ROW_Y0 + ROW_STEP * 4);
    s_val[S_LVGL]  = ui_router_row(body, "LVGL",     "--", ROW_Y0 + ROW_STEP * 5);
    s_val[S_SIZE]  = ui_router_row(body, "构建",     "--", ROW_Y0 + ROW_STEP * 6);

    printf("[STAT] status page built\n");
}

static void page_update(void)
{
    if (s_val[S_MEM] == NULL) {
        return;
    }

    char buf[40];

    uint32_t in_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u;
    uint32_t in_low  = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024u;
    snprintf(buf, sizeof(buf), "%u KB / 低 %u KB", (unsigned)in_free, (unsigned)in_low);
    lv_label_set_text(s_val[S_MEM], buf);

    uint32_t ps_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024u;
    snprintf(buf, sizeof(buf), "%u KB", (unsigned)ps_free);
    lv_label_set_text(s_val[S_PSRAM], buf);

    snprintf(buf, sizeof(buf), "%u", (unsigned)uxTaskGetNumberOfTasks());
    lv_label_set_text(s_val[S_TASK], buf);

    int64_t up = esp_timer_get_time() / 1000000;
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
             (int)(up / 3600), (int)((up / 60) % 60), (int)(up % 60));
    lv_label_set_text(s_val[S_UP], buf);

    /* 未开动态调频，实际频率恒为编译期配置值；
     * esp_clk_cpu_freq() 在 esp_private/ 下，属私有 API，不引入。 */
    snprintf(buf, sizeof(buf), "%d MHz", (int)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    lv_label_set_text(s_val[S_CPU], buf);

    snprintf(buf, sizeof(buf), "%d.%d.%d", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);
    lv_label_set_text(s_val[S_LVGL], buf);

    snprintf(buf, sizeof(buf), "%s %s", __DATE__, __TIME__);
    lv_label_set_text(s_val[S_SIZE], buf);
}

static const ui_page_t k_status = {
    .name   = "status",
    .build  = page_build,
    .update = page_update,
};

const ui_page_t *page_status_desc(void)
{
    return &k_status;
}
