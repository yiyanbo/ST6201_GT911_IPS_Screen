/**
 * @file    page_wifi_pwd.h
 * @brief   L5 应用层：WiFi 密码输入页
 */
#ifndef PAGE_WIFI_PWD_H
#define PAGE_WIFI_PWD_H

#include <stdbool.h>

#include "ui_router.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 打开密码页并记下目标 SSID
 *
 * SSID 先存进本模块的静态缓冲，再推入页面——页面描述符里没有参数位，
 * 这样调用方不必自己维护一份字符串。
 *
 * @return true = 已推入路由栈
 */
bool page_wifi_pwd_open(const char *ssid);

/** @brief 密码页描述符（一般用 page_wifi_pwd_open，不用直接 push） */
const ui_page_t *page_wifi_pwd_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_WIFI_PWD_H */
