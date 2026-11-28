/**
 * @file    icm42670_bitbang.h
 * @brief   ICM-42670 GPIO 位模拟 I2C 主机（实验3，2026-11-26）
 *
 * 背景：esp_driver_i2c 在本板 I2C0 + core1 组合下，首个带数据事务在
 * 驱动事务/ISR 层永久阻塞（probe 纯地址事务正常，50ms 超时失效，
 * 实验2 打点实锤）。本模块用 GPIO 开漏 + 软件时序绕开整个驱动栈。
 *
 * 分层：板级外设层。只用 gpio 驱动 + 延时，不含任何业务逻辑。
 * 任务上下文专用（非 ISR 安全）；本驱动同一时刻只服务 ICM 一个从机，
 * 内部不做互斥（与 icm42670.c 的轮询模型一致）。
 */
#ifndef ICM42670_BITBANG_H
#define ICM42670_BITBANG_H

#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化（或重配置）位模拟总线
 * @param sda      SDA GPIO
 * @param scl      SCL GPIO
 * @param freq_hz  目标 SCL 频率（会被钳到约 20~250 kHz 的软件可达区间）
 * @note  重复调用同引脚为幂等；换引脚先 deinit。
 */
esp_err_t icm_bb_init(uint8_t sda, uint8_t scl, uint32_t freq_hz);

/** @brief 释放总线：引脚恢复输入+上拉，总线靠外部上拉保持高 */
void icm_bb_deinit(void);

/** @brief 地址探测：START + 地址(W) + 应答检查 + STOP。0 = 有应答 */
esp_err_t icm_bb_probe(uint8_t addr);

/** @brief 纯写：START + 地址(W) + len 字节 + STOP */
esp_err_t icm_bb_write(uint8_t addr, const uint8_t *buf, size_t len);

/** @brief 纯读：START + 地址(R) + len 字节（末字节 NACK）+ STOP */
esp_err_t icm_bb_read(uint8_t addr, uint8_t *out, size_t len);

/**
 * @brief 组合事务（真·重复 START）：START + 写 wlen 字节 + Sr + 读 rlen 字节 + STOP
 * @note  寄存器读的标准形态；位模拟下不存在驱动重复 START 死锁问题
 */
esp_err_t icm_bb_write_read(uint8_t addr,
                            const uint8_t *wbuf, size_t wlen,
                            uint8_t *rbuf, size_t rlen);

#ifdef __cplusplus
}
#endif

#endif /* ICM42670_BITBANG_H */
