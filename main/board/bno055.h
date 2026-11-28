/**
 * @file    bno055.h
 * @brief   BNO055 九轴 IMU 驱动 —— I2C/UART 双传输 + 自动探测 + 全面自检
 *
 * 模块 6 信号脚（丝印）：TX/SDA、RX/SCL、I2C-SEL、INT、RESET、BOOT-LOAD
 *   TX/SDA → GPIO4，RX/SCL → GPIO5，I2C-SEL → GPIO1（低=I2C 高=UART，软件可切），
 *   INT → GPIO6，RESET → GPIO7，BOOT-LOAD → GND（必接）
 *
 * 上电探测顺序：先 I2C 后 UART，失败自动切换（SEL 改电平 + RESET 重锁存）。
 */
#ifndef BNO055_H
#define BNO055_H

#include "app_config.h"

#if !IMU_USE_ICM42670
/* 当前选型为 ICM-42670-P，BNO055 的接口整体关闭。
 * 本头文件保留完整内容，置 IMU_USE_ICM42670=0 即原样恢复。 */

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 一次性自检：I2C/UART 自动探测、读 ID 区、系统状态/校准/内置自检/
 *        温度/欧拉角逐项报告
 *
 * @return ESP_OK           命中且 CHIP_ID == 0xA0（此时传输层已就绪）
 *         ESP_ERR_NOT_FOUND 两种传输都没探测到芯片
 *         ESP_ERR_INVALID_RESPONSE 有应答但 CHIP_ID 不是 0xA0（多半停在 bootloader）
 */
esp_err_t bno055_bring_up(void);

/** @brief 扫描 I2C0 上 0x08~0x77，打印所有应答地址，返回命中数量（仅 I2C 时可用） */
int bno055_scan_bus(void);

/** @brief 读寄存器 0x00 CHIP_ID（正常值 0xA0） */
esp_err_t bno055_read_chip_id(uint8_t *chip_id);

/** @brief 当前生效的传输协议名（"I2C" / "UART"），供上层显示与决策 */
const char *bno055_transport_name(void);

#ifdef __cplusplus
}
#endif

#endif /* !IMU_USE_ICM42670 */

#endif /* BNO055_H */
