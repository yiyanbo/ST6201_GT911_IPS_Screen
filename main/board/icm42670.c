/**
 * @file    icm42670.c
 * @brief   ICM-42670-P 六轴 IMU 驱动实现（I2C0，轮询）
 *
 * 时序依据（DS-000451 Rev 1.0）：
 *   - 上电到寄存器可读写：1 ms
 *   - 软复位后需等 MCLK_RDY(0x00.bit3)=1
 *   - OFF→ON 切换后 200 µs 内禁止寄存器写
 *   - 陀螺启动 30 ms（drive ready），且需保持 ON ≥45 ms，这里统一等 50 ms
 *
 * 只做「读寄存器 → 给原始值」，不做单位换算与业务判定。
 */
#include "app_config.h"

#if IMU_USE_ICM42670

#include <string.h>
#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "icm42670.h"

static const char *TAG = "ICM42670";

#define ICM_I2C_TIMEOUT_MS      50
#define ICM_MCLK_TIMEOUT_MS     100
#define ICM_GYRO_STARTUP_MS     50      /* 手册 30ms + 余量，且必须 ≥45ms */
#define ICM_RESET_SETTLE_MS     2

/* PWR_MGMT0 = 0x0F：GYRO_MODE=11(LN) + ACCEL_MODE=11(LN)，LP_CLK_SEL=0，IDLE=0 */
#define ICM_PWR_GYRO_LN         0x0C
#define ICM_PWR_ACCEL_LN        0x03
#define ICM_PWR_BOTH_LN         (ICM_PWR_GYRO_LN | ICM_PWR_ACCEL_LN)

/* 100 Hz ODR 编码（手册 p56/p57 一致：1001 = 100 Hz） */
#define ICM_ODR_100HZ           0x09
/* 低通 34 Hz（000=bypass 001=180 010=121 011=73 100=53 101=34 110=25 111=16） */
#define ICM_FILT_BW_34HZ        0x05

#if ICM_USE_BITBANG
#include "icm42670_bitbang.h"
/* 位模拟路径（实验3）：无 i2c_master 句柄，就绪标志 = s_attached。
 * 实验结论依据（2026-11-26）：esp_driver_i2c 在 I2C0+core1 下首个带数据
 * 事务永久阻塞（probe 正常、超时失效，实验2 打点实锤），位模拟绕开驱动栈。 */
static bool s_attached;
#define ICM_DEV_READY()   (s_attached)
#define BUS_PROBE(a, tmo) icm_bb_probe(a)
#else
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
#define ICM_DEV_READY()   (s_dev != NULL)
#define BUS_PROBE(a, tmo) i2c_master_probe(s_bus, (a), (tmo))
#endif
static uint8_t  s_addr;
static icm_acc_fs_t s_acc_fs = ICM_ACC_FS_4G;
static icm_gyr_fs_t s_gyr_fs = ICM_GYR_FS_500DPS;

/* ================= 寄存器访问 ================= */

static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
#if ICM_USE_BITBANG
    return icm_bb_write(s_addr, buf, sizeof(buf));
#else
    return i2c_master_transmit(s_dev, buf, sizeof(buf), ICM_I2C_TIMEOUT_MS);
#endif
}

/* ★ 2026-11-21 实测：i2c_master_transmit_receive（写寄存器+重复 START+读）
 * 在本板首次调用即无日志死锁（所有驱动超时分支均未触发，ERR 日志为空），
 * 导致 tskAtt 占死 core1、tskTouchUI 永不运行、整机只剩 WDT 刷屏。
 * 规避：拆成「写寄存器地址」和「独立读」两次事务，绕开重复 START 路径。
 * 置 0 可回退到原实现做对照。 */
#define ICM_READ_SPLIT          1

static esp_err_t reg_read(uint8_t reg, uint8_t *out, size_t len)
{
#if ICM_USE_BITBANG
    /* 位模拟：真·重复 START 组合事务，完全不经过 esp_driver_i2c */
#if ICM_BUS_PROBE
    printf("[ICM] bb rd(reg=0x%02X,%u) ...\n", reg, (unsigned)len);
#endif
    esp_err_t err = icm_bb_write_read(s_addr, &reg, 1, out, len);
#if ICM_BUS_PROBE
    printf("[ICM] bb rd done: %s\n", esp_err_to_name(err));
#endif
    return err;
#elif ICM_READ_SPLIT
    esp_err_t err;
#if ICM_BUS_PROBE
    printf("[ICM] tx(reg=0x%02X) ...\n", reg);
#endif
    err = i2c_master_transmit(s_dev, &reg, 1, ICM_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
#if ICM_BUS_PROBE
        printf("[ICM] tx FAILED: %s\n", esp_err_to_name(err));
#endif
        return err;
    }
#if ICM_BUS_PROBE
    printf("[ICM] tx ok, rx(%u) ...\n", (unsigned)len);
#endif
    err = i2c_master_receive(s_dev, out, len, ICM_I2C_TIMEOUT_MS);
#if ICM_BUS_PROBE
    printf("[ICM] rx done: %s\n", esp_err_to_name(err));
#endif
    return err;
#else
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, len, ICM_I2C_TIMEOUT_MS);
#endif
}

/** 读改写单个位域，避免把同一寄存器的其他保留位写坏 */
static esp_err_t reg_update_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
    uint8_t cur = 0;
    esp_err_t err = reg_read(reg, &cur, 1);
    if (err != ESP_OK) {
        return err;
    }
    return reg_write(reg, (uint8_t)((cur & ~mask) | (val & mask)));
}

/* ================= 总线 ================= */

static void dev_detach(void);           /* 前置声明：bus_unmount 需要在其定义前调用 */

/* 模块 CS 置高：I2C 模式的必要条件，浮空可能被误判为 SPI 选择 */
static void cs_hold_high(void)
{
    gpio_config_t cs = {
        .pin_bit_mask = 1ULL << BOARD_ICM42670_CS_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cs);
    gpio_set_level(BOARD_ICM42670_CS_GPIO, 1);
}

void icm42670_cs_early_high(void)
{
    cs_hold_high();
}

static esp_err_t bus_mount_ex(uint8_t sda, uint8_t scl)
{
#if ICM_USE_BITBANG
    return icm_bb_init(sda, scl, BOARD_I2C0_FREQ_HZ);
#else
    if (s_bus != NULL) {
        return ESP_OK;
    }
    i2c_master_bus_config_t cfg = {
        .i2c_port                 = BOARD_I2C0_PORT,
        .sda_io_num               = sda,
        .scl_io_num               = scl,
        .clk_source               = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt        = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus 失败: %s", esp_err_to_name(err));
        s_bus = NULL;
        return err;
    }
    ESP_LOGI(TAG, "I2C%d 已挂载 SDA=%d SCL=%d %d Hz",
             BOARD_I2C0_PORT, sda, scl, BOARD_I2C0_FREQ_HZ);
    return ESP_OK;
#endif /* ICM_USE_BITBANG */
}

static esp_err_t bus_mount(void)
{
    cs_hold_high();
    return bus_mount_ex(BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO);
}

static void bus_unmount(void)
{
    dev_detach();
#if !ICM_USE_BITBANG
    if (s_bus != NULL) {
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }
#else
    icm_bb_deinit();
#endif
}

static void dev_detach(void)
{
#if !ICM_USE_BITBANG
    if (s_dev != NULL) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
#else
    s_attached = false;
#endif
    s_addr = 0;
}

/** 在指定地址上探测并校验 WHO_AM_I，成功则挂在 s_dev */
static esp_err_t probe_attach(uint8_t addr, bool *id_mismatch)
{
    *id_mismatch = false;

    printf("[ICM ] probing 0x%02X ...\n", addr);
    esp_err_t err = BUS_PROBE(addr, ICM_I2C_TIMEOUT_MS);
    printf("[ICM ] probe 0x%02X -> %s\n", addr, esp_err_to_name(err));
    if (err != ESP_OK) {
        return err;                     /* 该地址无应答，正常情况 */
    }
#if ICM_USE_BITBANG
    s_addr = addr;                      /* 位模拟：reg_read 依赖 s_addr，必须先落位 */
#endif

#if !ICM_USE_BITBANG
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr,
        .scl_speed_hz    = BOARD_I2C0_FREQ_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        s_dev = NULL;
        return err;
    }
#endif

    printf("[ICM ] reading WHO_AM_I @0x%02X ...\n", addr);
    uint8_t id = 0;
    err = reg_read(ICM_REG_WHO_AM_I, &id, 1);
    printf("[ICM ] WHO_AM_I @0x%02X -> %s (0x%02X)\n", addr, esp_err_to_name(err), id);
    if (err != ESP_OK) {
        dev_detach();
        return err;
    }
    if (id != ICM_WHO_AM_I_VAL) {
        ESP_LOGW(TAG, "地址 0x%02X 有应答但 WHO_AM_I=0x%02X（期望 0x67）", addr, id);
        *id_mismatch = true;
        dev_detach();
        return ESP_ERR_INVALID_RESPONSE;
    }

#if ICM_USE_BITBANG
    s_attached = true;                  /* 位模拟：地址即设备状态 */
#endif
    s_addr = addr;
    return ESP_OK;
}

/* ================= 配置 ================= */

static esp_err_t wait_mclk_ready(void)
{
    int64_t deadline = esp_timer_get_time() / 1000 + ICM_MCLK_TIMEOUT_MS;
    uint8_t v = 0;

    while (esp_timer_get_time() / 1000 < deadline) {
        /* MCLK_RDY 就绪判据（实测修订，2026-11-26）：
         * DS-000451 p45 文字称 bit3（0x08），但实测 OTP 完成后寄存器恒为
         * 0x01（bit0）——「changes to 0x01 after OTP load」与 bit3 矛盾，
         * 以实测为准：bit3 或 bit0 任一置位即视为就绪，0x00 才是真未就绪。
         * 旁证：寄存器可读即证明内部时钟已在运行。 */
        if (reg_read(ICM_REG_MCLK_RDY, &v, 1) == ESP_OK && (v & 0x09) != 0) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    ESP_LOGE(TAG, "等待 MCLK_RDY 超时（0x%02X）", v);
    return ESP_ERR_TIMEOUT;
}

/**
 * @brief 写量程/ODR/滤波并上电
 * @note  必须在软复位之后调用：复位会把 PWR_MGMT0 与两个 CONFIG0 打回默认。
 *        顺序要紧 —— 先配 CONFIG0/1，最后写 PWR_MGMT0，因为 OFF→ON 之后
 *        200 µs 内不允许再写寄存器。
 */
static esp_err_t configure_and_power_on(void)
{
    /* GYRO_CONFIG0 = FS_SEL<<5 | ODR */
    uint8_t gyro_cfg0 = (uint8_t)(((uint8_t)s_gyr_fs << 5) | ICM_ODR_100HZ);
    /* ACCEL_CONFIG0 = FS_SEL<<5 | ODR */
    uint8_t accel_cfg0 = (uint8_t)(((uint8_t)s_acc_fs << 5) | ICM_ODR_100HZ);

    esp_err_t err = reg_write(ICM_REG_GYRO_CONFIG0, gyro_cfg0);
    if (err != ESP_OK) {
        return err;
    }
    err = reg_write(ICM_REG_ACCEL_CONFIG0, accel_cfg0);
    if (err != ESP_OK) {
        return err;
    }

    /* CONFIG1 的低 3 位是滤波带宽，高位有其他位域（ACCEL_UI_AVG 等），用读改写 */
    err = reg_update_bits(ICM_REG_GYRO_CONFIG1, 0x07, ICM_FILT_BW_34HZ);
    if (err != ESP_OK) {
        return err;
    }
    err = reg_update_bits(ICM_REG_ACCEL_CONFIG1, 0x07, ICM_FILT_BW_34HZ);
    if (err != ESP_OK) {
        return err;
    }

    /* 最后上电；此后 200 µs 内不再写任何寄存器 */
    err = reg_write(ICM_REG_PWR_MGMT0, ICM_PWR_BOTH_LN);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(ICM_GYRO_STARTUP_MS));
    return ESP_OK;
}

/* ================= 对外接口 ================= */

esp_err_t icm42670_soft_reset(void)
{
    if (!ICM_DEV_READY()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = reg_write(ICM_REG_SIGNAL_PATH_RESET, 0x10);  /* bit4 自动清零 */
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(ICM_RESET_SETTLE_MS));

    err = wait_mclk_ready();
    if (err != ESP_OK) {
        return err;
    }
    return configure_and_power_on();
}

#if ICM_USE_BITBANG && ICM_AB_PROBE
/* 实验4（2026-11-26）：同一启动内 A/B 对照探测
 * A 路 = 硬件 esp_driver_i2c 纯地址 probe（实验2 证明 probe 事务不冻结；
 *        本函数绝不调用 transmit/receive，无数据阶段即无时钟拉伸卡点）
 * B 路 = 现役位模拟 probe（icm42670_init 原有流程）
 * 每次开机只跑一次，避免重试刷屏。 */
static void ab_probe_hardware(void)
{
    static bool s_done;
    if (s_done) {
        return;
    }
    s_done = true;

    i2c_master_bus_config_t cfg = {
        .i2c_port                 = BOARD_I2C0_PORT,
        .sda_io_num               = BOARD_ICM42670_SDA_GPIO,
        .scl_io_num               = BOARD_ICM42670_SCL_GPIO,
        .clk_source               = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt        = 7,
        .flags.enable_internal_pullup = true,
    };
    printf("[ICM ] [实验4/A] 硬件驱动 probe SDA=%d SCL=%d ...\n",
           BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO);
    i2c_master_bus_handle_t bus = NULL;
    esp_err_t err = i2c_new_master_bus(&cfg, &bus);
    if (err != ESP_OK) {
        printf("[ICM ] [实验4/A] 建总线失败: %s\n", esp_err_to_name(err));
        return;
    }
    err = i2c_master_probe(bus, BOARD_ICM42670_ADDR, 50);
    printf("[ICM ] [实验4/A] probe 0x%02X -> %s\n",
           BOARD_ICM42670_ADDR, esp_err_to_name(err));
    err = i2c_master_probe(bus, BOARD_ICM42670_ADDR_ALT, 50);
    printf("[ICM ] [实验4/A] probe 0x%02X -> %s\n",
           BOARD_ICM42670_ADDR_ALT, esp_err_to_name(err));
    i2c_del_master_bus(bus);
    printf("[ICM ] [实验4/A] 硬件总线已卸载，交棒位模拟\n");
}
#endif /* ICM_USE_BITBANG && ICM_AB_PROBE */

/* AD0 定址（产品级，2026-11-26 收官固化）：
 * 模块 AD0 接 GPIO4，悬空时地址判决漂移（实测开机 0x68/0x69 不定），
 * 必须在 init 前固定拉低定址 0x68；probe 保留 0x69 兜底。
 * 原为实验5 诊断代码，定位完成后提升为无条件执行。 */
static void icm_ad0_drive(int level)
{
    static bool s_cfg;
    if (!s_cfg) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << BOARD_ICM42670_AD0_GPIO,
            .mode         = GPIO_MODE_OUTPUT,
            .pull_up_en   = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        gpio_config(&io);
        s_cfg = true;
    }
    gpio_set_level(BOARD_ICM42670_AD0_GPIO, level);
}

#if ICM_USE_BITBANG && ICM_PINMAP_SCH
/* 实验6（2026-11-26）：软件下拉测试——建 I2C 前的纯 GPIO 诊断。
 * 1) 静态电平普查：5 脚输入+上拉，看模块侧驱动特征（INT1 输出/CS 上拉）
 * 2) 下拉矩阵：SDA/SCL/AD0/CS 逐脚拉低，其余脚读电平——
 *    「谁跟着变低」= 两脚在外部被接通（杜邦线错位/短接的直接证据）。
 *    INT1 不下拉：模块 INT1 是推挽输出，对怼会形成短路电流。 */
static void exp6_pin_survey(void)
{
    const uint8_t pins[5] = {
        BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO,
        BOARD_ICM42670_AD0_GPIO, BOARD_ICM42670_CS_GPIO,
        BOARD_ICM42670_INT_GPIO,
    };
    const char *names[5] = { "SDA", "SCL", "AD0", "CS ", "INT1" };

    gpio_config_t in_cfg = {
        .pin_bit_mask = 0,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    for (int i = 0; i < 5; i++) {
        in_cfg.pin_bit_mask |= 1ULL << pins[i];
    }
    gpio_config(&in_cfg);
    vTaskDelay(1);

    printf("[ICM ] [实验6/静态] ");
    for (int i = 0; i < 5; i++) {
        printf("%s(GPIO%d)=%d  ", names[i], pins[i], gpio_get_level(pins[i]));
    }
    printf("\n");

    for (int i = 0; i < 5; i++) {
        if (pins[i] == BOARD_ICM42670_INT_GPIO) {
            continue;                   /* INT1 只读不拉 */
        }
        gpio_config_t lo = {
            .pin_bit_mask = 1ULL << pins[i],
            .mode         = GPIO_MODE_OUTPUT,
            .pull_up_en   = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        gpio_config(&lo);
        gpio_set_level(pins[i], 0);
        vTaskDelay(1);
        printf("[ICM ] [实验6/下拉] 拉低 %s(GPIO%d) -> ", names[i], pins[i]);
        bool follow = false;
        for (int j = 0; j < 5; j++) {
            if (j == i) {
                continue;
            }
            if (gpio_get_level(pins[j]) == 0) {
                printf("%s(GPIO%d)=低!  ", names[j], pins[j]);
                follow = true;
            }
        }
        if (!follow) {
            printf("其余 4 脚均保持高");
        }
        printf("\n");
        gpio_config(&in_cfg);           /* 恢复全部输入+上拉 */
        vTaskDelay(1);
    }
}

/* 实验5（2026-11-26）：AD0 电平矩阵。
 * 原理图映射下 AD0 接 GPIO4，固件可软件定址。若 ACK 随 AD0 电平正确翻转
 * （仅 AD0=0 时 0x68 应答），则同时证明：接线正确 + 通信真实 + 地址机制正常。
 * icm_ad0_drive 已提升为产品级函数（见上方）。 */
static void exp5_ad0_matrix(void)
{
    printf("[ICM ] [实验5] AD0 矩阵 SDA=%d SCL=%d CS=%d AD0=%d\n",
           BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO,
           BOARD_ICM42670_CS_GPIO, BOARD_ICM42670_AD0_GPIO);
    cs_hold_high();
    icm_bb_init(BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO,
                BOARD_I2C0_FREQ_HZ);
    const uint8_t cand[2] = { BOARD_ICM42670_ADDR, BOARD_ICM42670_ADDR_ALT };
    for (int lv = 0; lv <= 1; lv++) {
        icm_ad0_drive(lv);
        vTaskDelay(1);
        for (int i = 0; i < 2; i++) {
            esp_err_t e = icm_bb_probe(cand[i]);
            printf("[ICM ] [实验5] AD0=%d probe 0x%02X -> %s\n",
                   lv, cand[i], esp_err_to_name(e));
        }
    }
    icm_ad0_drive(0);       /* 定址 0x68，交给后续正常 init */
    icm_bb_deinit();        /* 引脚交还，bus_mount 会重新 init */
}
#endif /* ICM_USE_BITBANG && ICM_PINMAP_SCH */

esp_err_t icm42670_init(void)
{
    dev_detach();

    icm_ad0_drive(0);       /* AD0 固定拉低定址 0x68（悬空会漂址，产品级必须） */

#if ICM_USE_BITBANG && ICM_PINMAP_SCH
    exp6_pin_survey();      /* 实验6（已归档置 0）：建 I2C 前的线序鉴定 */
    /* 实验5 矩阵随后：CS/AD0 就位并定址 0x68 */
    exp5_ad0_matrix();
#endif

#if ICM_USE_BITBANG && ICM_AB_PROBE
    /* A 路硬件 probe（此时 AD0 已定 0，理论上应只 ACK 0x68） */
    ab_probe_hardware();
#endif

    esp_err_t err = bus_mount();
    if (err != ESP_OK) {
        return err;
    }

    bool mismatch = false;
    err = probe_attach(BOARD_ICM42670_ADDR, &mismatch);
    if (err != ESP_OK && mismatch) {
        /* 有应答但 ID 不对，说明接的不是 42670，不必再试另一个地址 */
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (err != ESP_OK) {
        err = probe_attach(BOARD_ICM42670_ADDR_ALT, &mismatch);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "0x%02X/0x%02X 均未探测到 ICM-42670-P（WHO_AM_I=0x67）",
                     BOARD_ICM42670_ADDR, BOARD_ICM42670_ADDR_ALT);
            return mismatch ? ESP_ERR_INVALID_RESPONSE : ESP_ERR_NOT_FOUND;
        }
    }

    ESP_LOGI(TAG, "命中地址 0x%02X", s_addr);

    err = icm42670_soft_reset();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "初始化失败: %s", esp_err_to_name(err));
        dev_detach();
        return err;
    }

    ESP_LOGI(TAG, "就绪：ACC=±%s GYRO=±%s ODR=100Hz BW=34Hz",
             (s_acc_fs == ICM_ACC_FS_4G) ? "4g" :
             (s_acc_fs == ICM_ACC_FS_2G) ? "2g" :
             (s_acc_fs == ICM_ACC_FS_8G) ? "8g" : "16g",
             (s_gyr_fs == ICM_GYR_FS_500DPS) ? "500dps" :
             (s_gyr_fs == ICM_GYR_FS_250DPS) ? "250dps" :
             (s_gyr_fs == ICM_GYR_FS_1000DPS) ? "1000dps" : "2000dps");
    return ESP_OK;
}

esp_err_t icm42670_read(icm42670_raw_t *out)
{
    if (!ICM_DEV_READY() || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 一次 burst 从 TEMP_DATA1(0x09) 读 14 B：
     * 0x09..0x0A 温度，0x0B..0x10 加速度，0x11..0x16 陀螺（均大端） */
    uint8_t b[14];
    esp_err_t err = reg_read(ICM_REG_TEMP_DATA1, b, sizeof(b));
    if (err != ESP_OK) {
        return err;
    }

    out->temp = (int16_t)(((uint16_t)b[0] << 8) | b[1]);
    out->ax   = (int16_t)(((uint16_t)b[2] << 8) | b[3]);
    out->ay   = (int16_t)(((uint16_t)b[4] << 8) | b[5]);
    out->az   = (int16_t)(((uint16_t)b[6] << 8) | b[7]);
    out->gx   = (int16_t)(((uint16_t)b[8] << 8) | b[9]);
    out->gy   = (int16_t)(((uint16_t)b[10] << 8) | b[11]);
    out->gz   = (int16_t)(((uint16_t)b[12] << 8) | b[13]);
    out->ts_ms = (uint32_t)(esp_timer_get_time() / 1000);
    return ESP_OK;
}

esp_err_t icm42670_set_range(icm_acc_fs_t acc, icm_gyr_fs_t gyr)
{
    if (!ICM_DEV_READY()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (acc > ICM_ACC_FS_2G || gyr > ICM_GYR_FS_250DPS) {
        return ESP_ERR_INVALID_ARG;
    }
    s_acc_fs = acc;
    s_gyr_fs = gyr;

    /* CONFIG0 手册标注可 on-the-fly 修改，保留 ODR 低 4 位 */
    esp_err_t err = reg_update_bits(ICM_REG_GYRO_CONFIG0, 0x60,
                                    (uint8_t)((uint8_t)gyr << 5));
    if (err != ESP_OK) {
        return err;
    }
    return reg_update_bits(ICM_REG_ACCEL_CONFIG0, 0x60,
                           (uint8_t)((uint8_t)acc << 5));
}

bool icm42670_ready(void)
{
    return ICM_DEV_READY();
}

uint8_t icm42670_addr(void)
{
    return ICM_DEV_READY() ? s_addr : 0;
}

float icm42670_acc_lsb_per_g(void)
{
    switch (s_acc_fs) {
    case ICM_ACC_FS_16G: return 2048.0f;
    case ICM_ACC_FS_8G:  return 4096.0f;
    case ICM_ACC_FS_2G:  return 16384.0f;
    case ICM_ACC_FS_4G:
    default:             return 8192.0f;
    }
}

float icm42670_gyr_lsb_per_dps(void)
{
    switch (s_gyr_fs) {
    case ICM_GYR_FS_2000DPS: return 16.4f;
    case ICM_GYR_FS_1000DPS: return 32.8f;
    case ICM_GYR_FS_250DPS:  return 131.0f;
    case ICM_GYR_FS_500DPS:
    default:                 return 65.5f;
    }
}

static int scan_on_bus(void)
{
    int found = 0;
    for (uint8_t a = 0x08; a <= 0x77; a++) {
        if (BUS_PROBE(a, 20) == ESP_OK) {
            printf("[ICM ] I2C0 应答 0x%02X%s\n", a,
                   (a == BOARD_ICM42670_ADDR || a == BOARD_ICM42670_ADDR_ALT) ?
                   "  <-- ICM-42670-P 候选" : "");
            found++;
        }
    }
    return found;
}

int icm42670_scan(void)
{
    if (bus_mount() != ESP_OK) {
        return -1;
    }
    printf("[ICM ] 扫描 A 向：SDA=%d SCL=%d\n",
           BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO);
    int found = scan_on_bus();
    if (found == 0) {
        /* 换向再扫：模块 SDA/SCL 丝印分不清时，用实验直接定引脚 */
        bus_unmount();
        printf("[ICM ] 扫描 B 向（换向）：SDA=%d SCL=%d\n",
               BOARD_ICM42670_SCL_GPIO, BOARD_ICM42670_SDA_GPIO);
        if (bus_mount_ex(BOARD_ICM42670_SCL_GPIO, BOARD_ICM42670_SDA_GPIO) == ESP_OK) {
            found = scan_on_bus();
        }
        bus_unmount();      /* 恢复干净状态，后续 init 按正常向重挂 */
    }
    printf("[ICM ] 扫描完成，命中 %d 个地址\n", found);
    return found;
}

/* ================= 引脚功能自动鉴定（诊断） =================
 *
 * 物理事实（2026-11-20 实接线，用户逐条确认）：
 *   - INT1 = GPIO6，CS = GPIO7，均已确认，不参与排列
 *   - 模块 SDA/SCL/AD0 三根线接在 GPIO1/4/5，对应关系未知
 *
 * 主搜索：CS 固定拉高，GPIO1/4/5 取有序对作 SDA/SCL = 6 种组合；
 *   每组把剩下那根配成开漏输出 0（若为 AD0 → 地址 0x68；
 *   若被芯片推高/上拉变 1 → 0x69），挂总线探测两候选地址。
 * 命中后用「下拉/上拉切换看地址翻转」复核该脚确是 AD0。
 * 兜底 A：主搜全败 → CS 也纳入排列（GPIO1/4/5/7，24 组合）；
 * 兜底 B：再败 → 把 INT1 脚也纳入（60 组合），防确认信息出错。
 */
#define AD_AUTO_N       5
static const uint8_t k_auto_sda_scl_ad0[3] = { 1, 4, 5 };

static void auto_pin_cfg(uint8_t io, gpio_mode_t mode, bool level,
                         gpio_pullup_t up, gpio_pulldown_t down)
{
    gpio_config_t c = {
        .pin_bit_mask = 1ULL << io,
        .mode         = mode,
        .pull_up_en   = up,
        .pull_down_en = down,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&c);
    if (mode == GPIO_MODE_OUTPUT || mode == GPIO_MODE_OUTPUT_OD) {
        gpio_set_level(io, level ? 1 : 0);
    }
}

/* 在当前挂载的总线上探测两候选地址，返回命中地址（0 = 无） */
static uint8_t auto_probe_addr(void)
{
    static const uint8_t cand[2] = { BOARD_ICM42670_ADDR, BOARD_ICM42670_ADDR_ALT };
    for (int i = 0; i < 2; i++) {
        if (BUS_PROBE(cand[i], 20) == ESP_OK) {
            return cand[i];
        }
    }
    return 0;
}

/**
 * @brief 穷举一次
 * @param pins      参与排列的 GPIO 列表
 * @param n         列表长度
 * @param cs_fixed  CS 的 GPIO（>=0 = 固定，不在 pins 里也可；-1 = CS 也参与排列）
 * @param tag       日志标签
 * @return 0 = 命中并已打印映射；-1 = 全部无命中
 */
static int auto_search(const uint8_t *pins, int n, int cs_fixed, const char *tag)
{
    const bool cs_in_pins = (cs_fixed < 0);
    uint8_t cs_cand[AD_AUTO_N];
    int cs_n = 0;
    if (cs_in_pins) {
        for (int i = 0; i < n; i++) { cs_cand[cs_n++] = pins[i]; }
    } else {
        cs_cand[cs_n++] = (uint8_t)cs_fixed;
    }
    const int combos = cs_n * (cs_in_pins ? (n - 1) * (n - 2) : n * (n - 1));
    printf("[ICM ] 自动鉴定[%s]：%d 种组合（CS=%s%d）\n", tag, combos,
           cs_in_pins ? "排列" : "固定GPIO", cs_in_pins ? 0 : cs_fixed);

    /* 候选脚全部回到安全态：输入+上拉，避免上一轮配置残留 */
    for (int i = 0; i < n; i++) {
        auto_pin_cfg(pins[i], GPIO_MODE_INPUT, false,
                     GPIO_PULLUP_ENABLE, GPIO_PULLDOWN_DISABLE);
    }
    if (!cs_in_pins) {
        auto_pin_cfg((uint8_t)cs_fixed, GPIO_MODE_OUTPUT, true,
                     GPIO_PULLUP_DISABLE, GPIO_PULLDOWN_DISABLE);
    }

    for (int c = 0; c < cs_n; c++) {
        const uint8_t cs_io = cs_cand[c];
        if (cs_in_pins) {
            auto_pin_cfg(cs_io, GPIO_MODE_OUTPUT, true,
                         GPIO_PULLUP_DISABLE, GPIO_PULLDOWN_DISABLE);
        }

        for (int si = 0; si < n; si++) {
            if (cs_in_pins && pins[si] == cs_io) { continue; }
            for (int ci = 0; ci < n; ci++) {
                if (ci == si) { continue; }
                if (cs_in_pins && pins[ci] == cs_io) { continue; }

                /* 其余脚：开漏输出 0（若为 AD0 → 0x68；被推高 → 0x69） */
                for (int i = 0; i < n; i++) {
                    if (i == si || i == ci) { continue; }
                    if (cs_in_pins && pins[i] == cs_io) { continue; }
                    auto_pin_cfg(pins[i], GPIO_MODE_OUTPUT_OD, false,
                                 GPIO_PULLUP_ENABLE, GPIO_PULLDOWN_DISABLE);
                }

                bus_unmount();
                if (bus_mount_ex(pins[si], pins[ci]) != ESP_OK) {
                    continue;
                }
                uint8_t hit = auto_probe_addr();
                if (hit == 0) {
                    continue;
                }

                /* ===== 命中！锁定 CS/SDA/SCL，再鉴别 AD0 ===== */
                printf("[ICM ] ★ 命中[%s]：CS=GPIO%u SDA=GPIO%d SCL=GPIO%d 地址=0x%02X\n",
                       tag, cs_io, pins[si], pins[ci], hit);

                for (int i = 0; i < n; i++) {
                    if (i == si || i == ci) { continue; }
                    if (cs_in_pins && pins[i] == cs_io) { continue; }
                    uint8_t io = pins[i];

                    auto_pin_cfg(io, GPIO_MODE_INPUT, false,
                                 GPIO_PULLUP_DISABLE, GPIO_PULLDOWN_ENABLE);
                    uint8_t a_low = auto_probe_addr();

                    auto_pin_cfg(io, GPIO_MODE_INPUT, false,
                                 GPIO_PULLUP_ENABLE, GPIO_PULLDOWN_DISABLE);
                    uint8_t a_high = auto_probe_addr();

                    if (a_low != a_high) {
                        printf("[ICM ] AD0=GPIO%d（下拉=0x%02X 上拉=0x%02X，地址随电平翻转）\n",
                               io, a_low, a_high);
                    } else {
                        printf("[ICM ] GPIO%d 地址不随其电平变化（INT1）\n", io);
                    }
                }

                bus_unmount();
                for (int i = 0; i < n; i++) {
                    auto_pin_cfg(pins[i], GPIO_MODE_INPUT, false,
                                 GPIO_PULLUP_ENABLE, GPIO_PULLDOWN_DISABLE);
                }
                printf("[ICM ] 鉴定完成，按以上映射改线后复位\n");
                return 0;
            }
        }
    }

    bus_unmount();
    printf("[ICM ] [%s]全部 %d 组合无命中\n", tag, combos);
    return -1;
}

int icm42670_pin_autodetect(void)
{
    /* 主搜：CS=GPIO7 固定，排列 GPIO1/4/5（SDA/SCL/AD0）→ 6 组合 */
    if (auto_search(k_auto_sda_scl_ad0, 3, BOARD_ICM42670_CS_GPIO, "主搜") == 0) {
        return 0;
    }
    /* 兜底 A：CS 假设出错 → GPIO1/4/5/7 全排列 → 24 组合 */
    static const uint8_t no_int[4] = { 1, 4, 5, BOARD_ICM42670_CS_GPIO };
    if (auto_search(no_int, 4, -1, "兜底A") == 0) {
        return 0;
    }
    /* 兜底 B：INT1 假设也出错 → 五脚全穷举 → 60 组合 */
    static const uint8_t all_pins[5] = {
        1, BOARD_ICM42670_SDA_GPIO, BOARD_ICM42670_SCL_GPIO,
        BOARD_ICM42670_INT_GPIO, BOARD_ICM42670_CS_GPIO,
    };
    return auto_search(all_pins, 5, -1, "兜底B");
}

int icm42670_selftest(void)
{
    int fail = 0;

    if (!ICM_DEV_READY()) {
        printf("[ICM ] 自检失败：驱动未就绪\n");
        return 1;
    }

    /* 1. WHO_AM_I */
    uint8_t id = 0;
    if (reg_read(ICM_REG_WHO_AM_I, &id, 1) == ESP_OK && id == ICM_WHO_AM_I_VAL) {
        printf("[ICM ] 1/4 WHO_AM_I = 0x%02X  OK\n", id);
    } else {
        printf("[ICM ] 1/4 WHO_AM_I = 0x%02X  期望 0x67  FAIL\n", id);
        fail++;
    }

    /* 2. 连续 10 帧读取，检查是否全是 0 / 全是 0xFFFF（未转换或 NACK 假数据） */
    icm42670_raw_t r;
    int zero_frames = 0, ff_frames = 0, read_ok = 0;
    float acc_sum = 0.0f;
    const float k = icm42670_acc_lsb_per_g();

    for (int i = 0; i < 10; i++) {
        if (icm42670_read(&r) == ESP_OK) {
            read_ok++;
            if (r.ax == 0 && r.ay == 0 && r.az == 0) {
                zero_frames++;
            }
            if (r.ax == -1 && r.ay == -1 && r.az == -1) {
                ff_frames++;
            }
            acc_sum += sqrtf((float)r.ax * (float)r.ax +
                             (float)r.ay * (float)r.ay +
                             (float)r.az * (float)r.az) / k;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (read_ok == 10 && zero_frames == 0 && ff_frames == 0) {
        printf("[ICM ] 2/4 连续 10 帧读取  正常\n");
    } else {
        printf("[ICM ] 2/4 连续 10 帧读取  FAIL（ok=%d zero=%d ff=%d）\n",
               read_ok, zero_frames, ff_frames);
        fail++;
    }

    /* 3. 静止模长应接近 1 g */
    float acc_avg = (read_ok > 0) ? (acc_sum / (float)read_ok) : 0.0f;
    if (acc_avg > 0.8f && acc_avg < 1.2f) {
        printf("[ICM ] 3/4 静止模长 %.3f g  正常\n", acc_avg);
    } else {
        printf("[ICM ] 3/4 静止模长 %.3f g  期望 0.8~1.2  FAIL（或未水平放置）\n",
               acc_avg);
        fail++;
    }

    /* 4. 静止时陀螺应接近 0 */
    float g = sqrtf((float)r.gx * (float)r.gx + (float)r.gy * (float)r.gy +
                    (float)r.gz * (float)r.gz) / icm42670_gyr_lsb_per_dps();
    if (g < 5.0f) {
        printf("[ICM ] 4/4 静止角速度 %.2f dps  正常\n", g);
    } else {
        printf("[ICM ] 4/4 静止角速度 %.2f dps  期望 <5  FAIL（或在晃动）\n", g);
        fail++;
    }

    printf("[ICM ] 温度 %.1f C   addr=0x%02X\n", icm42670_temp_c(r.temp), s_addr);
    printf("[ICM ] 自检完成：%d 项失败\n", fail);
    return fail;
}

#endif /* IMU_USE_ICM42670 */
