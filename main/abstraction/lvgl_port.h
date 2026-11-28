/**
 * @file    lvgl_port.h
 * @brief   L3 抽象层：LVGL 9 移植层（显示桥 + 输入桥 + 渲染节拍）
 *
 * 职责边界：
 *   - 只做「LVGL <-> 本工程既有抽象」的桥：flush 走 lcd_panel，输入走
 *     touch_input，tick 走 esp_timer。不渲染任何具体页面（页面在应用层）。
 *   - 不创建任务：渲染循环由 tskTouchUI（tasks_boot.c）驱动，本层只提供
 *     lvgl_port_timer_step() 单步。
 *
 * P0 范围：flush 为同步直发（lcd_panel_write_region 阻塞返回）。
 * P1 现状：flush_cb 只投递 qDispFlush（渲染与推屏并行），推屏动作由
 *   tskDisp 调 lvgl_port_push_area() 完成，完成后 tskDisp 调
 *   lv_display_flush_ready 释放缓冲。TE 线硬件未引出（board_pins 无 TE），
 *   按设计包 D-08 降级模式运行：无撕裂同步，靠 40MHz 推屏短于渲染周期
 *   降低撕裂概率；后续若确认 FPC 有 TE 脚再升级。 */
#ifndef LVGL_PORT_H
#define LVGL_PORT_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "app_config.h"         /* UI_PERF_PROBE：决定探针接口是否可见 */
#include "lvgl.h"               /* lv_area_t 是匿名结构体 typedef，无法前置声明 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化显示链路并创建 LVGL 显示设备
 *
 * 内部完成（幂等）：lcd_panel_init -> 背光 70% -> GT911 初始化与 INT ->
 * touch_input_start -> lv_init + tick + draw buffer + display/flush_cb。
 * 必须在渲染任务上下文调用（flush_cb 内会阻塞在 SPI 上）。
 */
esp_err_t lvgl_port_init(void);

/** @brief 创建 LVGL 指针输入设备（桥 touch_input）。重复调用安全。 */
esp_err_t lvgl_port_indev_init(void);

/**
 * @brief 渲染单步：调 lv_timer_handler() 并按其建议值 vTaskDelay
 * @return 本次 lv_timer_handler 的建议空闲毫秒数（诊断用）
 */
uint32_t lvgl_port_timer_step(void);

/** @brief 最近 1s 的 flush 次数（≈fps，P0 诊断角标用） */
uint32_t lvgl_port_fps_last(void);

/** @brief LVGL 显示设备句柄（tskDisp 调 lv_display_flush_ready 用）
 *  @note  仅在 lvgl_port_init() 成功后有效；渲染未就绪时返回 NULL */
void *lvgl_port_display(void);

/**
 * @brief 推屏：把一个已渲染好的 draw buffer 区域写到面板（阻塞至完成）
 *
 * tskDisp 专用。px_map 必须是 flush_cb 投递时对应的 draw buffer
 * （经 qDispFlush 的 buf_idx 从 lvgl_port_draw_buf() 取回）。
 * 区域数据行连续（fb_width = 区域宽），见 lcd_panel_write_region 契约。
 */
esp_err_t lvgl_port_push_area(const lv_area_t *area, const void *px_map);

/** @brief draw buffer 指针映射（0/1；单缓冲降级时 1 返回 NULL） */
const void *lvgl_port_draw_buf(uint32_t idx);

/** @brief 显示链路就绪时刻（us，esp_timer 时基），首屏指标用 */
int64_t lvgl_port_ready_ts_us(void);

/**
 * @brief 首帧推屏完成登记（OTA TRIAL 自检的「屏 ACK」判据，#38 采纳）
 *
 * tskDisp 在第一次 lvgl_port_push_area() 返回后调用（push_area 内部
 * 等到 spi_device_get_trans_result，返回即真完成）。只记一次。
 */
void lvgl_port_note_first_flush(void);

/** @brief 首帧推屏是否已完成（OTA 自检「屏初始化+首帧 ACK」硬项判据） */
bool lvgl_port_first_flush_done(void);

/** @brief 首帧推屏完成时刻（us，esp_timer 时基；未完成返回 0） */
int64_t lvgl_port_first_flush_us(void);

#if UI_PERF_PROBE
/**
 * @brief 取走并清零性能探针累计值（诊断用，UI_PERF_PROBE=0 时不存在）
 *
 * @param render_us  LVGL 渲染任务在 lv_timer_handler 内的累计耗时（含
 *                   flush_cb 等队列的阻塞时间），传 NULL 则丢弃
 * @param push_us    tskDisp 在 lcd_panel_write_region 内的累计耗时
 * @param chunks     推屏分块次数（一个整屏帧 = 272/缓冲行数 块）
 */
void lvgl_port_perf_take(int64_t *render_us, int64_t *push_us, uint32_t *chunks);
#endif

#if UI_RENDER_PROBE
/**
 * @brief 临时把 flush 换成空回调（诊断用，UI_RENDER_PROBE=0 时不存在）
 *
 * on=true 后 lv_display_flush_ready 立即返回，页面不再真正推屏，
 * 于是 lv_refr_now() 的耗时 = 纯 LVGL 光栅化时间。
 * 用完必须 on=false 恢复，并主动 invalidate 一次让画面重新落屏。
 */
void lvgl_port_flush_bypass(bool on);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LVGL_PORT_H */
