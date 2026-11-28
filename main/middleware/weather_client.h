/**
 * @file    weather_client.h
 * @brief   L2 中间层：按当前定位拉取天气（Open-Meteo）+ 反向地理编码取城市名
 *
 * 设计要点：
 *   - 只在「WiFi 已连上 且 有 3D 定位」时才请求，两个前提缺一不可
 *   - 温度/湿度/天气代码来自 api.open-meteo.com，免费、无需 API key、URL 直接带经纬度
 *   - 城市名来自 nominatim.openstreetmap.org（OSM 政策要求带 User-Agent）
 *   - 城市名按坐标缓存：移动不足 0.2°（约 22km）就复用，避免每次多一次请求
 *   - 天气 30 分钟刷新一次；坐标移动超过 0.05°（约 5.5km）立刻重拉
 *
 * 为什么手写 JSON 解析：ESP-IDF v6.1 已不再内置 cJSON（components/json 不存在），
 * 而这个响应格式固定、只需取 3 个数字和 1 个字符串，用 strstr 定位比引入
 * 组件依赖更省事，也省掉约 30KB flash。
 */
#ifndef WEATHER_CLIENT_H
#define WEATHER_CLIENT_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 供 UI 消费的天气快照（跨任务读取，内部临界区拷贝） */
typedef struct {
    bool    valid;          /* 至少成功拿到过一次天气 */
    bool    loading;        /* 正在请求中（UI 可显示 LOADING） */
    bool    has_city;       /* city[] 可用（中文等地名会被过滤成空） */
    char    city[20];       /* 城市名，仅 ASCII。例："Shenzhen" */
    float   temp_c;         /* 温度，摄氏度 */
    int     humidity;       /* 相对湿度 % */
    int     code;           /* WMO weather code，见 weather_client_desc() */
    int64_t update_unix;    /* 数据时间（UTC 秒），0 表示未知 */
    int     http_status;    /* 最近一次请求的 HTTP 状态码，0=未请求，负数=连接失败 */
} weather_snapshot_t;

/**
 * @brief 启动天气任务（core0，prio1，栈 7KB；TLS 握手需要较大栈）
 *
 * prio 故意低于 GNSS 任务（2），这样 TLS 握手不会把 NMEA 接收挤掉。
 * 重复调用安全，只会创建一个任务。
 */
esp_err_t weather_client_start(void);

/** @brief 取当前天气快照（任意任务可调用） */
void weather_client_get(weather_snapshot_t *out);

/**
 * @brief WMO weather code → 英文短描述（≤10 字符，适配 160px 宽面板）
 *
 * 点阵字库只有 ASCII，所以这里只能返回英文；未知 code 返回 "?"。
 */
const char *weather_client_desc(int code);

#ifdef __cplusplus
}
#endif

#endif /* WEATHER_CLIENT_H */
