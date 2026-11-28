/**
 * @file    wifi_config.h
 * @brief   L2 中间层：WiFi 凭证持久化（NVS，最多 4 组）
 *
 * 为什么从 app_config.h 的宏搬到 NVS：宏是编译期常量，换一个网络就得
 * 重新编译烧录，而且密码明文躺在源码里。改成 NVS 后由屏幕键盘录入，
 * 换网络只需在设备上点几下。
 *
 * 多组凭证（4 组）：家里 / 公司 / 手机热点等各存一条，按「最近使用」排序——
 *   slot0 = 最近一次保存或连接的那条，开机自动连它；
 *   其余 3 条在设置界面点选，密码已在库里，进去只需再点一次「连接」。
 *   新网络写入时插到首位，满 4 组则最久未用的那条被挤出。
 *
 * 存放：namespace "wificfg"，key "ssid0".."ssid3" / "pass0".."pass3"。
 * 兼容旧版单组 key "ssid"/"pass"：首次访问自动迁移成 slot0 并删除旧键。
 * 密码明文存 NVS（NVS 本身可被物理读取，不提供加密强度）；
 * 本项目是本地开发板，不做 Threat Model。
 */
#ifndef WIFI_CONFIG_H
#define WIFI_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** SSID 上限（含终止符），与 wifi_config_t.sta.ssid 一致 */
#define WIFI_CFG_SSID_MAX   33
/** 密码上限（含终止符），WPA2 最长 63 字符 */
#define WIFI_CFG_PASS_MAX   65
/** 可记住的网络组数 */
#define WIFI_CFG_MAX        4

/**
 * @brief 读取「最近使用」的那组凭证（slot0）
 *
 * 未保存过时 ssid 置空串并返回 false（此时 pass 也置空串）。
 */
bool wifi_config_load(char *ssid, size_t ssid_len, char *pass, size_t pass_len);

/**
 * @brief 保存凭证并升为最近使用
 *
 * 同 SSID 已存在时只更新密码并提到首位；新 SSID 插到首位；
 * 超过 WIFI_CFG_MAX 组时挤掉最后一组（最久未用）。
 */
esp_err_t wifi_config_save(const char *ssid, const char *pass);

/** @brief 擦除全部 WiFi 凭证（所有组） */
esp_err_t wifi_config_clear(void);

/** @brief 是否已保存过有效凭证（不读密码，只判断存在性） */
bool wifi_config_has_saved(void);

/** @brief 已保存的组数（0..WIFI_CFG_MAX），顺序为最近使用优先 */
int wifi_config_count(void);

/** @brief 是否已保存过该 SSID */
bool wifi_config_has(const char *ssid);

/**
 * @brief 取该 SSID 已保存的密码（列表页点击已存网络时预填用）
 * @param pass 可为 NULL（只判断存在性）
 * @return 找到返回 true；未保存过返回 false 并把 pass 置空串
 */
bool wifi_config_password_of(const char *ssid, char *pass, size_t pass_len);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_CONFIG_H */
