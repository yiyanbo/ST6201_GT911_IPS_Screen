/**
 * @file    app_unlock_ui.h
 * @brief   L5 应用层：WiFi 解锁成功提示横幅（顶层弹层，3s 自动消失）
 *
 * 数据流：unlock_service 成功 → esp_event(UNLOCK_EVENTS, UNLOCK_EVT_OK)
 *         → 本模块事件回调只置旗标 → 200ms lv_timer 轮询出横幅
 *         （与 app_alarm 相同的跨任务手法：事件回调不在 LVGL 上下文）
 */
#ifndef APP_UNLOCK_UI_H
#define APP_UNLOCK_UI_H

#ifdef __cplusplus
extern "C" {
#endif

/** 在 LVGL 任务上下文调用一次（tskTouchUI，page_main_build 之后） */
void app_unlock_ui_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_UNLOCK_UI_H */
