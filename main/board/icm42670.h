/**
 * @file    icm42670.h
 * @brief   ICM-42670-P 六轴 IMU 驱动 —— I2C0，轮询读取（P2a 阶段无中断）
 *
 * 器件事实（全部取自 DS-000451 Rev 1.0，非记忆）：
 *   - WHO_AM_I(0x75) 期望 0x67
 *   - I2C 从地址 b110100X：AP_AD0=0 → 0x68，AP_AD0=1 → 0x69，总线最高 1 MHz
 *   - 数据块从 0x0B 起连续 12 字节，**加速度在前、陀螺在后**，大端二补码
 *   - 软复位 = SIGNAL_PATH_RESET(0x02) bit4，自动清零
 *   - PWR_MGMT0(0x1F)：GYRO_MODE[3:2]、ACCEL_MODE[1:0]，11 = Low Noise
 *   - OFF→ON 后 200 µs 内禁止任何寄存器写；陀螺启动 30 ms，需保持 ON ≥45 ms
 *
 * 分层：本文件属板级外设层，只做时序/寄存器，不含任何业务判定。
 * 物理量换算放在接口里给出 LSB 系数，具体姿态解算由 middleware/attitude 负责。
 *
 * 选型开关：app_config.h 的 IMU_USE_ICM42670（1 = 本驱动生效）。
 */
#ifndef ICM42670_H
#define ICM42670_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "app_config.h"

#if IMU_USE_ICM42670

#ifdef __cplusplus
extern "C" {
#endif

/* ================= 寄存器地址（手册 USER BANK 0） ================= */
#define ICM_REG_MCLK_RDY          0x00  /* bit3 MCLK_RDY（DS-000451 p45，OTP 完成后=0x01） */
#define ICM_REG_DEVICE_CONFIG     0x01
#define ICM_REG_SIGNAL_PATH_RESET 0x02  /* bit4 SOFT_RESET_DEVICE_CONFIG */
#define ICM_REG_INT_CONFIG        0x06  /* INT1/INT2 模式/驱动/极性 */
#define ICM_REG_TEMP_DATA1        0x09  /* 温度高字节 */
#define ICM_REG_ACCEL_DATA_X1     0x0B  /* 数据块首址（12 B 连续） */
#define ICM_REG_GYRO_DATA_X1      0x11
#define ICM_REG_PWR_MGMT0         0x1F
#define ICM_REG_GYRO_CONFIG0      0x20
#define ICM_REG_ACCEL_CONFIG0     0x21
#define ICM_REG_GYRO_CONFIG1      0x23
#define ICM_REG_ACCEL_CONFIG1     0x24
#define ICM_REG_INT_STATUS_DRDY   0x39  /* bit0 DATA_RDY_INT，读后自清 */
#define ICM_REG_WHO_AM_I          0x75

/** WHO_AM_I 期望值 */
#define ICM_WHO_AM_I_VAL          0x67

/** 数据块长度：ACCEL XYZ + GYRO XYZ = 6 × int16 */
#define ICM_DATA_BLOCK_LEN        12

/* ================= 量程档位 ================= */

/** 加速度满量程（对应 ACCEL_UI_FS_SEL，手册 p57） */
typedef enum {
    ICM_ACC_FS_16G = 0,     /* 2048  LSB/g */
    ICM_ACC_FS_8G  = 1,     /* 4096  LSB/g */
    ICM_ACC_FS_4G  = 2,     /* 8192  LSB/g ← 默认 */
    ICM_ACC_FS_2G  = 3,     /* 16384 LSB/g */
} icm_acc_fs_t;

/** 陀螺满量程（对应 GYRO_UI_FS_SEL，手册 p56） */
typedef enum {
    ICM_GYR_FS_2000DPS = 0, /* 16.4 LSB/(°/s) */
    ICM_GYR_FS_1000DPS = 1, /* 32.8 */
    ICM_GYR_FS_500DPS  = 2, /* 65.5 ← 默认 */
    ICM_GYR_FS_250DPS  = 3, /* 131  */
} icm_gyr_fs_t;

/** 一帧原始数据（未换算，单位 LSB） */
typedef struct {
    int16_t  ax, ay, az;    /* 加速度原始值，符号位已按二补码解释 */
    int16_t  gx, gy, gz;    /* 角速度原始值 */
    int16_t  temp;          /* 温度原始值，125 LSB/°C，0 LSB = 25 °C */
    uint32_t ts_ms;         /* 读取完成的 esp_timer 毫秒时间戳 */
} icm42670_raw_t;

/* ================= 接口 ================= */

/**
 * @brief 挂载 I2C0、探测地址、软复位、配置量程/ODR、开启传感器
 *
 * 流程：建总线 → 0x68 探测 → 失败再试 0x69 → WHO_AM_I 校验 →
 *       软复位 + 等 MCLK_RDY → 写 GYRO/ACCEL_CONFIG0/1 →
 *       写 PWR_MGMT0=0x0F → 等 50 ms（陀螺启动）
 *
 * @return ESP_OK 就绪；ESP_ERR_NOT_FOUND 两个地址都无 0x67；
 *         ESP_ERR_INVALID_RESPONSE 有应答但 ID 不符；其他为 I2C 错误
 */
esp_err_t icm42670_init(void);

/**
 * @brief 读一帧六轴 + 温度（一次 burst，12+ 字节）
 * @note  未初始化或设备已释放时返回 ESP_ERR_INVALID_STATE
 */
esp_err_t icm42670_read(icm42670_raw_t *out);

/** @brief 软复位并重新配置（失败重连用），内部含 50 ms 启动等待 */
esp_err_t icm42670_soft_reset(void);

/** @brief 运行中改量程（写 CONFIG0 即可，手册标注可 on-the-fly 修改） */
esp_err_t icm42670_set_range(icm_acc_fs_t acc, icm_gyr_fs_t gyr);

/**
 * @brief 链路自检：ID 校验 + 数据合理性 + 静止 1g 检查
 * @note  必须在静止水平状态下调用才有意义；报告逐项打印，返回失败项数
 */
int icm42670_selftest(void);

/** @brief 扫描 I2C0 上 0x08~0x77，打印所有应答地址，返回命中数 */
int icm42670_scan(void);

/**
 * @brief 引脚功能自动鉴定（诊断用）
 *
 * 前提：模块的 SDA/SCL/AD0/CS/INT1 五根线接在 GPIO1/4/5/6/7 上，
 *       但对应关系未知。本函数穷举「CS×(SDA,SCL)」共 60 种组合，
 *       每种挂总线探测 0x68/0x69；命中后再用上拉/下拉切换鉴别 AD0。
 *
 * @return 0 = 找到映射（结果已打印）；-1 = 全部组合无命中
 */
int icm42670_pin_autodetect(void);

/** @brief 驱动是否已就绪（init 成功且未被释放） */
bool icm42670_ready(void);

/**
 * @brief 尽早把 CS(GPIO1) 拉高（实验4 加固，2026-11-26）
 *
 * ICM-42670 在【模块上电瞬间】锁存接口模式：CS 浮空可能被锁成 SPI 模式，
 * 之后永远不应答 I2C。本函数只配 GPIO 不建总线，可在启动最早期调用，
 * 保证后续任何一次模块断电重上都能锁进 I2C 模式。
 */
void icm42670_cs_early_high(void);

/** @brief 当前使用的 7 位从地址（未就绪时返回 0） */
uint8_t icm42670_addr(void);

/** @brief 当前量程对应的 LSB 系数，供上层换算成 g / (°/s) */
float icm42670_acc_lsb_per_g(void);
float icm42670_gyr_lsb_per_dps(void);

/** @brief 温度换算：raw → °C */
static inline float icm42670_temp_c(int16_t raw)
{
    return (float)raw / 125.0f + 25.0f;
}

#ifdef __cplusplus
}
#endif

#endif /* IMU_USE_ICM42670 */

#endif /* ICM42670_H */
