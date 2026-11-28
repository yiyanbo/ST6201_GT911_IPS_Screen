/**
 * @file    ipc_bus.c
 * @brief   L2 中间层：任务间 IPC 总线实现（句柄集创建与校验）
 */
#include <stdio.h>
#include "ipc_bus.h"
#include "esp_check.h"

/* ---- 设计冻结大小校验（06§2.1）：改字段必须同步改 06 册 ---- */
_Static_assert(sizeof(ipc_imu_sample_t)  == 12, "qImuSample elem must be 12B");
_Static_assert(sizeof(ipc_touch_event_t) == 16, "qTouchEvent elem must be 16B");
_Static_assert(sizeof(ipc_gnss_fix_t)    == 48, "qGnssFix elem must be 48B");
_Static_assert(sizeof(ipc_disp_flush_t)  == 12, "qDispFlush elem must be 12B (P1 修正案)");
_Static_assert(sizeof(ipc_nvs_write_t)   == 12, "qNvsWrite elem must be 12B");
_Static_assert(sizeof(ipc_ota_state_t)   == 12, "qOtaState elem must be 12B (P4-A 扩容)");

static ipc_bus_t s_bus;
static bool      s_ready;

esp_err_t ipc_bus_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_bus.q_imu_sample  = xQueueCreate(4,  sizeof(ipc_imu_sample_t));
    s_bus.q_touch_event = xQueueCreate(8,  sizeof(ipc_touch_event_t));
    s_bus.q_gnss_fix    = xQueueCreate(1,  sizeof(ipc_gnss_fix_t));
    s_bus.q_disp_flush  = xQueueCreate(2,  sizeof(ipc_disp_flush_t));
    s_bus.sem_dma_done  = xSemaphoreCreateBinary();
    s_bus.q_nvs_write   = xQueueCreate(16, sizeof(ipc_nvs_write_t));
    s_bus.eg_alarm      = xEventGroupCreate();
    s_bus.q_ota_state   = xQueueCreate(1,  sizeof(ipc_ota_state_t));   /* P4-A：深度1 覆盖写 */
    s_bus.ev_low_power  = xEventGroupCreate();
    s_bus.q_geo_loc     = xQueueCreate(1,  sizeof(ipc_gnss_fix_t));

    const bool ok = s_bus.q_imu_sample  && s_bus.q_touch_event &&
                    s_bus.q_gnss_fix    && s_bus.q_disp_flush  &&
                    s_bus.sem_dma_done  && s_bus.q_nvs_write   &&
                    s_bus.eg_alarm      && s_bus.q_ota_state   &&
                    s_bus.ev_low_power  && s_bus.q_geo_loc;
    if (!ok) {
        return ESP_ERR_NO_MEM;
    }

    s_ready = true;
    printf("[IPC ] 10 IPC channels ready (imu4 touch8 fix1 flush2 dma nvs16 "
           "alarm4b ota4 lp2b geo1)\n");
    return ESP_OK;
}

ipc_bus_t *ipc_bus(void)
{
    return s_ready ? &s_bus : NULL;
}
