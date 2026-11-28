/**
 * @file    navscreen_page.h
 * @brief   L5 应用层：NavScreen 推帧显示页（整帧独占模式）
 *
 * 与 app_ui 的关系：
 *   app_ui 的合成器是面板唯一渲染出口，NavScreen 激活期间整屏被手机
 *   画面接管，因此本模块**只产状态、不动像素**——app_ui 在主循环最前
 *   轮询本模块，按返回值决定跳过合成器还是退出推帧态恢复 UI。
 */
#ifndef NAVSCREEN_PAGE_H
#define NAVSCREEN_PAGE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NAVSCREEN_IDLE = 0,     /* 未激活：正常走 UI 流程 */
    NAVSCREEN_HANDLED,      /* 推帧态：本迭代已被接管（app_ui 跳过合成） */
    NAVSCREEN_EXIT,         /* 刚退出推帧态：app_ui 需整屏重绘一次 */
} navscreen_page_ev_t;

/** @brief 启动收帧服务（受 APP_ENABLE_NAVSCREEN 开关控制，幂等） */
void navscreen_page_init(void);

/**
 * @brief 轮询一次（非阻塞）
 *
 * 有新帧时整帧直推面板并返回 HANDLED；推帧态下超过 3 秒无新帧则
 * 返回 EXIT（此后回 IDLE，UI 恢复）。
 */
navscreen_page_ev_t navscreen_page_poll(void);

#ifdef __cplusplus
}
#endif

#endif /* NAVSCREEN_PAGE_H */
