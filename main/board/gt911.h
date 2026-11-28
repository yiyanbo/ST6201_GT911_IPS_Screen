/**
 * @file    gt911.h
 * @brief   GT911 电容触摸控制器驱动（I2C1 独立总线）—— 最小调通版
 *
 * 接线（board_pins.h）：SDA=8 SCL=9 INT=15 RST=16，7 位地址 0x5D（备选 0x14）
 *
 * 通信模型：
 *   - 寄存器地址 16 位大端（先高后低），与数据一起在同一个 I2C 事务内传输
 *   - 关键寄存器：
 *       0x8140~0x8143  产品 ID（ASCII，如 "911\0"）
 *       0x8047         配置版本号
 *       0x8146~0x8149  输出坐标 X/Y 最大值（由配置决定，通常与屏匹配）
 *       0x814E         坐标状态：bit7=数据就绪，bit0~3=触点个数；读后须写 0 清除
 *       0x814F+        触点数据块，每点 8 字节：
 *                      [0]轨迹号 [1]X低 [2]X高 [3]Y低 [4]Y高 [5]面积低 [6]面积高 [7]保留
 *                      （基址是 0x814F 而非 0x8150，实测错位 1 字节会得到乱坐标）
 */
#ifndef GT911_H
#define GT911_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#define GT911_MAX_TOUCH   5

/**
 * @brief 初始化：复位时序 + 探测 I2C 地址 + 挂载设备
 *
 * 复位流程（决定 I2C 地址）：INT 拉高 → RST 拉低 10ms → RST 拉高 10ms
 * → INT 释放为输入 → 等 50ms 后探测。先按预案探测 0x5D，失败自动试 0x14，
 * 再失败则用 INT 拉低重做一轮复位（对应另一个地址）。
 */
esp_err_t gt911_init(void);

/** 读产品 ID（如 "911"），out 至少 5 字节，带 '\0' 结尾 */
esp_err_t gt911_read_product_id(char *out, size_t out_len);

/** 读配置版本号与坐标输出范围（xmax/ymax 为 0 时驱动内部会用屏分辨率兜底） */
esp_err_t gt911_read_panel_info(uint8_t *config_ver, uint16_t *x_max, uint16_t *y_max);

/**
 * @brief 轮询触点
 * @param xs/ys       输出坐标数组（GT911 原始坐标系，调用方再缩放）
 * @param max         数组容量（<= GT911_MAX_TOUCH）
 * @param count       输出：实际读取到的触点数（0 = 无触摸）
 * @param event_valid 输出（可 NULL）：true = 状态位 bit7 置位（本次确有事件）；
 *                    false = 无新数据。调用方据此区分「抬起事件(n==0 且 valid)」
 *                    与「无新数据(n==0 且 !valid)」，二者语义不同。
 */
esp_err_t gt911_poll_touch(uint16_t *xs, uint16_t *ys, int max, int *count,
                           bool *event_valid);

/**
 * @brief 启用 INT 中断模式（GPIO15 下降沿）
 *
 * GT911 有数据时把 INT（开漏）拉低，主机读走并清状态后释放。
 * ISR 只做"释放信号量"，I2C 读写全部在任务上下文完成。
 * 重复调用安全（ISR 服务与信号量只创建一次）。
 */
esp_err_t gt911_enable_interrupt(void);

/**
 * @brief 等待一次中断（阻塞）
 * @param timeout_ms 超时毫秒
 * @return true = 被 INT 唤醒；false = 超时（建议超时后仍轮询一次兜底）
 *
 * 仍需配合 gt911_poll_touch() 真正读取数据：中断只表示"可能有新数据"。
 */
bool gt911_wait_touch(uint32_t timeout_ms);

/** 累计中断次数（用于确认中断是否真的在触发） */
uint32_t gt911_irq_count(void);

#endif /* GT911_H */
