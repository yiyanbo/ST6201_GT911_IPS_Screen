/**
 * @file    page_settings.h
 * @brief   L5 应用层：设置页（蓝牙 / WiFi / 背光 / 系统信息）
 *
 * 只做「看得见、点得动」的部分。配网（扫描 + 屏幕键盘输密码）留给 A4，
 * 因为它要接屏幕键盘与 SSID 列表，属于一条独立链路。
 */
#ifndef PAGE_SETTINGS_H
#define PAGE_SETTINGS_H

#include "ui_router.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 设置页描述符（供 ui_router_push 使用） */
const ui_page_t *page_settings_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_SETTINGS_H */
