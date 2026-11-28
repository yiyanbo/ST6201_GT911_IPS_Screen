/**
 * @file    app_alarm.h
 * @brief   L5 应用层：倾倒告警横幅（顶层弹层，任意页面之上）
 *
 * 数据流：tskAtt 三条件判定 CONFIRMED → 置 eg_alarm 的 IPC_ALARM_TIPOVER
 *         → tskAtt 检测 CONFIRMED→IDLE 恢复 → 清位
 *         → 本模块 200ms lv_timer 轮询事件组 → 横幅显示/隐藏
 * 语义：告警位由生产端（tskAtt）管理生命周期，UI 只读不写。
 */
#ifndef APP_ALARM_H
#define APP_ALARM_H

#ifdef __cplusplus
extern "C" {
#endif

/** 在 LVGL 任务上下文调用一次（tskTouchUI，page_main_build 之后） */
void app_alarm_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_ALARM_H */
