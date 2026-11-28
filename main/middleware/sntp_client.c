/**
 * @file    sntp_client.c
 * @brief   L2 中间层：SNTP 网络授时实现
 */
#include <stdio.h>
#include <sys/time.h>
#include "esp_sntp.h"
#include "time_service.h"
#include "sntp_client.h"

static bool s_started;
static bool s_synced;

/** SNTP 同步完成回调（lwIP 上下文，不要在这里做耗时操作） */
static void sync_cb(struct timeval *tv)
{
    s_synced = true;
    time_service_set_unix((int64_t)tv->tv_sec, TIME_SRC_SNTP);
    printf("[SNTP] 同步成功 utc=%lld.%03d\n",
           (long long)tv->tv_sec, (int)(tv->tv_usec / 1000));
}

esp_err_t sntp_client_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sync_cb);
    esp_sntp_init();

    s_started = true;
    printf("[SNTP] 已启动（ntp.aliyun.com / cn.pool.ntp.org）\n");
    return ESP_OK;
}

void sntp_client_stop(void)
{
    if (!s_started) {
        return;
    }
    esp_sntp_stop();
    s_started = false;
    s_synced  = false;
    printf("[SNTP] 已停止\n");
}

bool sntp_client_synced(void)
{
    return s_synced;
}
