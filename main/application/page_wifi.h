/**
 * @file    page_wifi.h
 * @brief   L5 应用层：WiFi 网络列表页
 */
#ifndef PAGE_WIFI_H
#define PAGE_WIFI_H

#include "ui_router.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 网络列表页描述符（供 ui_router_push 使用） */
const ui_page_t *page_wifi_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_WIFI_H */
