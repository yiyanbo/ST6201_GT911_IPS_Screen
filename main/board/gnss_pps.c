/**
 * @file    gnss_pps.c
 * @brief   L4 板级外设层：PPS 上升沿 → 时间服务
 *
 * ATGM336H 的 PPS 是推挽输出，上升沿对应 UTC 整秒开始，脉宽约 100ms。
 * 中断里不做任何耗时操作，全部交给 time_service 的状态机。
 */
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "board_pins.h"
#include "time_service.h"
#include "gnss_pps.h"

#define PPS_DIAG_PERIOD_MS   5
#define PPS_DIAG_STACK       2048
#define PPS_DIAG_PRIO        2
#define PPS_DIAG_CORE        0

static void IRAM_ATTR pps_isr(void *arg)
{
    (void)arg;
    time_service_pps_isr();
}

/* ---- 诊断：周期采样引脚电平 ----
 * 只看中断计数无法区分"常低"和"常高"：常高时上升沿只在接通的瞬间产生一次，
 * 之后 cnt 再也不涨，看起来和"没接"一模一样。加上电平占空比才能定性。 */
static volatile uint32_t s_diag_samples;
static volatile uint32_t s_diag_high;

void gnss_pps_diag(uint32_t *samples, uint32_t *high, int *level)
{
    /* 读后即清零：占空比必须是"上一个上报周期"的值，累加会让分母越来越大 */
    if (samples) { *samples = s_diag_samples; }
    if (high)    { *high    = s_diag_high; }
    s_diag_samples = 0;
    s_diag_high    = 0;
    if (level)   { *level   = gpio_get_level((gpio_num_t)BOARD_GNSS_PPS_GPIO); }
}

static void pps_diag_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (gpio_get_level((gpio_num_t)BOARD_GNSS_PPS_GPIO)) {
            s_diag_high++;
        }
        s_diag_samples++;
        vTaskDelay(pdMS_TO_TICKS(PPS_DIAG_PERIOD_MS));
    }
}

esp_err_t gnss_pps_init(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << BOARD_GNSS_PPS_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_POSEDGE,
    };

    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        printf("[PPS] gpio_config FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    /* GT911 的 INT 已经在用中断服务，这里必然拿到 INVALID_STATE。
     * 那不是错误 —— 服务是全局共享的，装了就直接加 handler。 */
    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        printf("[PPS] gpio_install_isr_service FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    err = gpio_isr_handler_add((gpio_num_t)BOARD_GNSS_PPS_GPIO, pps_isr, NULL);
    if (err != ESP_OK) {
        printf("[PPS] isr_handler_add FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    printf("[PPS] GPIO%d 上升沿中断已挂载（下拉使能，当前电平=%d）\n",
           BOARD_GNSS_PPS_GPIO, gpio_get_level((gpio_num_t)BOARD_GNSS_PPS_GPIO));

    /* 诊断任务：临时用，验证完 PPS 后连同 gnss_pps_diag() 一起删除 */
    if (xTaskCreatePinnedToCore(pps_diag_task, "pps_diag", PPS_DIAG_STACK, NULL,
                                PPS_DIAG_PRIO, NULL, PPS_DIAG_CORE) != pdPASS) {
        printf("[PPS] 诊断任务创建失败（不影响 PPS 中断本身）\n");
    }
    return ESP_OK;
}
