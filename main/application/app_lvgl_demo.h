/**
 * @file    app_lvgl_demo.h
 * @brief   L5 应用层：P0 骨架验证页（P5 将被正式页面替换后删除）
 */
#ifndef APP_LVGL_DEMO_H
#define APP_LVGL_DEMO_H

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 构建 demo 页面（须在 lvgl_port_init 成功后、渲染循环启动前调用） */
void app_lvgl_demo_build(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_LVGL_DEMO_H */
