/**
 * @file    app_ota_ui.h
 * @brief   L5 应用层：OTA 进度 UI（升级中全屏页 + 结果横幅）
 *
 * 数据源：ipc_bus 的 qOtaState（深度 1 覆盖写，本模块 lv_timer 轮询取最新）。
 * 升级中（DOWNLOAD/VERIFY/PENDING_REBOOT）显示全屏纯色页吸收触摸（#38：
 * 停输入、纯色不用 petta 背景；LVGL timer 照常跑，UIWDT 心跳不受影响）。
 */
#ifndef APP_OTA_UI_H
#define APP_OTA_UI_H

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 创建 OTA UI（幂等；须在 LVGL 初始化完成后调用） */
void app_ota_ui_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_OTA_UI_H */
