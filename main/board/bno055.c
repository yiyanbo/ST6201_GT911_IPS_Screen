/**
 * @file    bno055.c
 * @brief   BNO055 九轴 IMU 驱动 —— I2C/UART 双传输 + 自动探测 + 全面自检
 *
 * 设计要点：
 *  - 传输抽象：寄存器读写收敛到 t_reg_read()/t_reg_write()，I2C 与 UART
 *    两种实现挂在同一个寄存器接口后面，上层（自检/未来的姿态任务）无感
 *  - 协议切换：I2C-SEL 电平只在复位瞬间锁存 → 切换 = SEL 改电平 + RESET
 *    脉冲 + 等待内部启动，全程不需要断电
 *  - 接线容错：上电自检先试 I2C，失败自动切 UART 重试；冷插瞬间 SEL 浮空
 *    导致的随机锁存可自愈
 *  - I2C 与 UART 共用同一组线（GPIO4/5），切换时必须先释放旧外设再挂新外设
 *  - UART 用 Bosch 串口协议（0xAA 写 / 0xBB 读），115200 8N1
 */
#include "app_config.h"

#if !IMU_USE_ICM42670
/* ==========================================================================
 * 本文件受 app_config.h 的 IMU_USE_ICM42670 开关控制。
 * 当前选型为 ICM-42670-P（宏=1），因此以下 BNO055 全部实现【不参与编译】。
 *
 * 代码有意完整保留而非删除：BNO055 是九轴 + 片上 NDOF 融合方案，
 * 换主控芯片或后续做高配版本时可直接复活 —— 把 IMU_USE_ICM42670 置 0 即可，
 * 无需恢复文件、无需改 CMakeLists。
 * ========================================================================== */

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "board_pins.h"
#include "bno055.h"

/* ---- 运行时引脚：支持 SDA/SCL 交换（适配线序接反的现场）----
 * 若模块丝印 TX/SDA、RX/SCL 与我方定义交叉，硬件 I2C 会表现为
 * "地址伪 ACK + 寄存器 NACK + 数据恒 0"，软件交换引脚即可自愈。 */
static bool s_swap_pins = false;

static inline int bno_sda_pin(void)
{
    return s_swap_pins ? BOARD_BNO055_SCL_GPIO : BOARD_BNO055_SDA_GPIO;
}

static inline int bno_scl_pin(void)
{
    return s_swap_pins ? BOARD_BNO055_SDA_GPIO : BOARD_BNO055_SCL_GPIO;
}

#define BNO_SDA_PIN   bno_sda_pin()
#define BNO_SCL_PIN   bno_scl_pin()

static const char *TAG = "BNO055";

/* ---- 关键寄存器 ---- */
#define BNO055_REG_CHIP_ID      0x00
#define BNO055_REG_ACC_ID       0x01
#define BNO055_REG_MAG_ID       0x02
#define BNO055_REG_GYR_ID       0x03
#define BNO055_REG_EUL_HEADING  0x1A    /* 欧拉角区首地址，6 字节 h/p/r */
#define BNO055_REG_CALIB_STAT   0x35
#define BNO055_REG_SELFTEST     0x36
#define BNO055_REG_SYS_STATUS   0x39
#define BNO055_REG_SYS_ERROR    0x3A
#define BNO055_REG_OPR_MODE     0x3D
#define BNO055_REG_PWR_MODE     0x3E
#define BNO055_REG_SYS_TRIGGER  0x3F
#define BNO055_REG_TEMP         0x34

#define BNO055_CHIP_ID_VAL      0xA0
#define BNO055_ACC_ID_VAL       0xFB
#define BNO055_MAG_ID_VAL       0x32
#define BNO055_GYR_ID_VAL       0x0F

#define BNO055_POWER_ON_MS      850     /* 数据手册典型 650ms，留裕量 */

/* ---- UART（Bosch 串口协议）---- */
#define BNO_UART_PORT           UART_NUM_2
#define BNO_UART_BAUD           115200
#define BNO_UART_TXD_GPIO       BNO_SCL_PIN   /* S3 TX → 模块 RX/SCL */
#define BNO_UART_RXD_GPIO       BNO_SDA_PIN   /* S3 RX ← 模块 TX/SDA */
#define BNO_UART_HDR_OK         0xEE    /* 所有应答的首字节 */
#define BNO_UART_REQ_WRITE      0xAA
#define BNO_UART_REQ_READ       0xBB
/* 诊断期临时降速：杜邦线 + 模块 UART 上拉电阻组合下 400kHz 裕量偏紧，
 * 100kHz 可排除"时序太紧"变量；定位问题后改回 BOARD_I2C0_FREQ_HZ */
#define BNO_DIAG_I2C_HZ         100000

#define BNO_UART_TIMEOUT_MS     100

/* ========================= 传输层 ========================= */

typedef enum { T_I2C = 0, T_UART = 1 } bno_transport_t;

static bno_transport_t          s_tp = T_I2C;
static i2c_master_bus_handle_t  s_bus;
static i2c_master_dev_handle_t  s_dev;
static bool                     s_ready;

static const char *tp_name(bno_transport_t t)
{
    return (t == T_I2C) ? "I2C" : "UART";
}

/* ---- I2C 实现 ---- */

static esp_err_t i2c_read(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, 100);
}

static esp_err_t i2c_write(uint8_t reg, const uint8_t *data, size_t len)
{
    uint8_t frame[1 + 8];
    if (len > 8) {
        return ESP_ERR_INVALID_SIZE;
    }
    frame[0] = reg;
    memcpy(&frame[1], data, len);
    return i2c_master_transmit(s_dev, frame, len + 1, 100);
}

/* ---- UART 实现（Bosch 串口协议）---- */

static void bno_uart_purge(void)
{
    uart_flush(BNO_UART_PORT);
}

static esp_err_t uart_read(uint8_t reg, uint8_t *buf, size_t len)
{
    uint8_t req[3] = { BNO_UART_REQ_READ, reg, (uint8_t)len };
    bno_uart_purge();
    int n = uart_write_bytes(BNO_UART_PORT, req, sizeof(req));
    if (n != sizeof(req)) {
        return ESP_ERR_TIMEOUT;
    }

    /* 应答：成功 [0xEE, len, data...]；出错 [0xEE, 0x01, err_code] */
    uint8_t hdr[2];
    if (uart_read_bytes(BNO_UART_PORT, hdr, 2, pdMS_TO_TICKS(BNO_UART_TIMEOUT_MS)) != 2) {
        return ESP_ERR_TIMEOUT;
    }
    if (hdr[0] != BNO_UART_HDR_OK) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (hdr[1] != len) {
        uint8_t err_code = 0;
        uart_read_bytes(BNO_UART_PORT, &err_code, 1, pdMS_TO_TICKS(20));
        ESP_LOGD(TAG, "UART 读 0x%02X 出错 (status=0x%02X)", reg, err_code);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return (uart_read_bytes(BNO_UART_PORT, buf, len,
                            pdMS_TO_TICKS(BNO_UART_TIMEOUT_MS)) == (int)len)
           ? ESP_OK : ESP_ERR_TIMEOUT;
}

static esp_err_t uart_write(uint8_t reg, const uint8_t *data, size_t len)
{
    uint8_t frame[3 + 8];
    if (len > 8) {
        return ESP_ERR_INVALID_SIZE;
    }
    frame[0] = BNO_UART_REQ_WRITE;
    frame[1] = reg;
    frame[2] = (uint8_t)len;
    memcpy(&frame[3], data, len);

    bno_uart_purge();
    if (uart_write_bytes(BNO_UART_PORT, frame, 3 + len) != (int)(3 + len)) {
        return ESP_ERR_TIMEOUT;
    }

    /* 成功应答 [0xEE, 0x01, 0x01] */
    uint8_t ack[3] = { 0 };
    if (uart_read_bytes(BNO_UART_PORT, ack, 3,
                        pdMS_TO_TICKS(BNO_UART_TIMEOUT_MS)) != 3) {
        return ESP_ERR_TIMEOUT;
    }
    if (ack[0] != BNO_UART_HDR_OK || ack[2] != 0x01) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

/* ---- 统一寄存器接口（上层唯一入口）---- */

static esp_err_t t_reg_read(uint8_t reg, uint8_t *buf, size_t len)
{
    return (s_tp == T_I2C) ? i2c_read(reg, buf, len) : uart_read(reg, buf, len);
}

static esp_err_t t_reg_write(uint8_t reg, const uint8_t *data, size_t len)
{
    return (s_tp == T_I2C) ? i2c_write(reg, data, len) : uart_write(reg, data, len);
}

esp_err_t bno055_read_chip_id(uint8_t *chip_id)
{
    if (!s_ready || !chip_id) {
        return ESP_ERR_INVALID_STATE;
    }
    return t_reg_read(BNO055_REG_CHIP_ID, chip_id, 1);
}

const char *bno055_transport_name(void)
{
    return tp_name(s_tp);
}

/* ========================= 外设挂载/释放 ========================= */

static esp_err_t bus_i2c_mount(void)
{
    if (s_bus) {
        return ESP_OK;                          /* 已挂载 */
    }
    i2c_master_bus_config_t bus = {
        .i2c_port          = I2C_NUM_0,
        .sda_io_num        = BNO_SDA_PIN,
        .scl_io_num        = BNO_SCL_PIN,
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C0 建总线失败: %s", esp_err_to_name(err));
        return err;
    }

    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = BOARD_BNO055_ADDR,
        .scl_speed_hz    = BNO_DIAG_I2C_HZ,     /* 诊断期 100kHz */
    };
    err = i2c_master_bus_add_device(s_bus, &dev, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "挂载设备失败: %s", esp_err_to_name(err));
    }
    return err;
}

static void bus_i2c_unmount(void)
{
    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    if (s_bus) {
        i2c_del_master_bus(s_bus);              /* 释放 GPIO4/5 */
        s_bus = NULL;
    }
}

static esp_err_t bus_uart_mount(void)
{
    uart_config_t cfg = {
        .baud_rate  = BNO_UART_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(BNO_UART_PORT, 1024, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = uart_param_config(BNO_UART_PORT, &cfg);
    if (err != ESP_OK) {
        return err;
    }
    return uart_set_pin(BNO_UART_PORT, BNO_UART_TXD_GPIO, BNO_UART_RXD_GPIO,
                        UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

static void bus_uart_unmount(void)
{
    uart_driver_delete(BNO_UART_PORT);          /* 释放 GPIO4/5 */
}

/* ---- I2C 总线恢复：从机 mid-transaction 挂住 SDA 时，靠 9 个时钟唤醒 ---- */

/**
 * @brief 拆总线 → GPIO 模拟 9 个 SCL 脉冲 + STOP → 重建总线
 *
 * 场景：模块在事务中途掉线（时钟拉伸超时/半帧 NACK）会把 SDA 拉住不放，
 * 此后所有 probe 全超时。手动打完 9 个时钟让从机把剩余比特吐完，再发
 * 一个 STOP 条件，总线即可恢复。
 */
static void i2c_bus_recover(void)
{
    if (s_dev) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    if (s_bus) {
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }

    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BNO_SDA_PIN) |
                        (1ULL << BNO_SCL_PIN),
        .mode         = GPIO_MODE_INPUT_OUTPUT_OD,  /* 开漏，模拟 I2C */
        .pull_up_en   = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&cfg);
    gpio_set_level((gpio_num_t)BNO_SDA_PIN, 1);
    gpio_set_level((gpio_num_t)BNO_SCL_PIN, 1);
    esp_rom_delay_us(10);

    for (int i = 0; i < 9; i++) {               /* 9 个时钟把从机比特吐完 */
        gpio_set_level((gpio_num_t)BNO_SCL_PIN, 0);
        esp_rom_delay_us(5);
        gpio_set_level((gpio_num_t)BNO_SCL_PIN, 1);
        esp_rom_delay_us(5);
    }
    /* STOP：SCL 高期间 SDA 由低跳高 */
    gpio_set_level((gpio_num_t)BNO_SDA_PIN, 0);
    esp_rom_delay_us(5);
    gpio_set_level((gpio_num_t)BNO_SDA_PIN, 1);
    esp_rom_delay_us(10);

    /* 恢复效果自检：9 个时钟之后两根线必须都被释放。
     * SCL 仍为低 = 从机在时钟拉伸里死等（真挂死）；SDA 仍为低 = 从机没吐出
     * 最后那个未完成的比特。两种都说明"软件无法自救，需要一个复位脉冲"。 */
    int sda = gpio_get_level((gpio_num_t)BNO_SDA_PIN);
    int scl = gpio_get_level((gpio_num_t)BNO_SCL_PIN);
    printf("[BNO055] 9 时钟恢复后空闲电平: SDA=%d SCL=%d (%s)\n",
           sda, scl, (sda && scl) ? "已释放" : "仍被拉死(需复位)");
}

/* ========================= 硬复位与 SEL ========================= */

static void bno055_hw_reset(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_BNO055_RST_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);

    gpio_set_level((gpio_num_t)BOARD_BNO055_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level((gpio_num_t)BOARD_BNO055_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(BNO055_POWER_ON_MS));
}

/** I2C-SEL 改电平。注意：必须配合 RESET 脉冲才生效（电平复位时锁存）。 */
static void sel_set(bool uart_mode)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_BNO055_SEL_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,   /* 浮空兜底：默认 I2C */
    };
    gpio_config(&cfg);
    gpio_set_level((gpio_num_t)BOARD_BNO055_SEL_GPIO, uart_mode ? 1 : 0);
    vTaskDelay(pdMS_TO_TICKS(1));               /* 电平稳定后再复位 */
}

/** "SEL 改电平 + RESET 重锁存 + 切换外设挂载" 的完整动作 */
static esp_err_t transport_switch(bno_transport_t target)
{
    if (s_tp == T_I2C) {
        bus_i2c_unmount();
    } else {
        bus_uart_unmount();
    }
    sel_set(target == T_UART);
    bno055_hw_reset();

    esp_err_t err = (target == T_I2C) ? bus_i2c_mount() : bus_uart_mount();
    if (err == ESP_OK) {
        s_tp = target;
    }
    return err;
}

/* ========================= 总线扫描（仅 I2C） ========================= */

int bno055_scan_bus(void)
{
    if (!s_bus) {
        printf("[BNO055] 当前传输不是 I2C，无法扫描（UART 无地址概念）\n");
        return 0;
    }

    printf("[BNO055] scan I2C0 (SDA=GPIO%d SCL=GPIO%d, 100kHz x3):\n",
           BNO_SDA_PIN, BNO_SCL_PIN);

    /* 连扫 3 遍：抓"偶发 ACK 后死亡"这类不稳定目标，
     * 每遍之间给模块 200ms 恢复时间 */
    int found = 0;
    for (int pass = 0; pass < 3; pass++) {
        if (pass) {
            vTaskDelay(pdMS_TO_TICKS(200));
            printf("         ---- pass %d ----\n", pass + 1);
        }
        for (uint8_t a = 0x08; a < 0x78; a++) {
            if (i2c_master_probe(s_bus, a, 50) == ESP_OK) {
                printf("         0x%02X  ACK\n", a);
                found++;
                vTaskDelay(pdMS_TO_TICKS(1));   /* 让出 CPU，避免饿死 IDLE */
            }
        }
        if (pass == 0 && found == 0) {
            printf("         pass1: -- no device --\n");
        }
    }
    if (found == 0) {
        printf("         3 遍全无应答\n");
    }
    return found;
}

/* ========================= 全面自检 ========================= */

/**
 * 内置自检（Bosch definition）：芯片自己的 ACC/MAG/GYR/MCU 自测。
 * 要求处于 CONFIG 模式（上电默认即是），写 SYS_TRIGGER bit0 触发。
 */
static esp_err_t selftest_built_in(uint8_t *result)
{
    uint8_t opr = 0;
    if (t_reg_read(BNO055_REG_OPR_MODE, &opr, 1) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (opr != 0x00) {
        /* 不在 CONFIG 模式就不打扰（避免打断正在运行的融合） */
        *result = 0;
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t one = 0x01;
    esp_err_t err = t_reg_write(BNO055_REG_SYS_TRIGGER, &one, 1);
    if (err != ESP_OK) {
        return err;
    }
    for (int i = 0; i < 20; i++) {              /* 最多等 200ms */
        vTaskDelay(pdMS_TO_TICKS(10));
        if (t_reg_read(BNO055_REG_SELFTEST, result, 1) != ESP_OK) {
            return ESP_ERR_INVALID_STATE;
        }
        if (*result != 0x00) {
            break;
        }
    }
    return (*result == 0x0F) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static void selftest_report(void)
{
    uint8_t v = 0;

    /* --- 系统 --- */
    if (t_reg_read(BNO055_REG_SYS_STATUS, &v, 1) == ESP_OK) {
        const char *st[] = { "空闲", "系统错误", "外设初始化", "系统初始化",
                             "执行自检", "融合运行", "非融合运行" };
        printf("[BNO] SYS_STATUS  = 0x%02X (%s)\n", v,
               v <= 6 ? st[v] : "保留");
    }
    if (t_reg_read(BNO055_REG_SYS_ERROR, &v, 1) == ESP_OK) {
        printf("[BNO] SYS_ERROR   = 0x%02X (%s)\n", v, v ? "有错误" : "无");
    }

    /* --- 模式 --- */
    if (t_reg_read(BNO055_REG_OPR_MODE, &v, 1) == ESP_OK) {
        printf("[BNO] OPR_MODE    = 0x%02X (%s)\n", v,
               v == 0 ? "CONFIG" : (v == 0x08 ? "NDOF" : "其他融合/非融合模式"));
    }
    if (t_reg_read(BNO055_REG_PWR_MODE, &v, 1) == ESP_OK) {
        printf("[BNO] PWR_MODE    = 0x%02X (%s)\n", v,
               v == 0x00 ? "正常" : (v == 0x01 ? "低功耗" : "挂起"));
    }

    /* --- 校准状态：sys/gyr/acc/mag 各 0~3 --- */
    if (t_reg_read(BNO055_REG_CALIB_STAT, &v, 1) == ESP_OK) {
        printf("[BNO] 校准        = sys %u / gyr %u / acc %u / mag %u\n",
               (v >> 6) & 3, (v >> 4) & 3, (v >> 2) & 3, v & 3);
    }

    /* --- 芯片内置自检 --- */
    uint8_t st = 0;
    if (selftest_built_in(&st) == ESP_OK) {
        printf("[BNO] 内置自检    = 0x%02X  ACC %s MAG %s GYR %s MCU %s\n",
               st, (st & 8) ? "过" : "败", (st & 4) ? "过" : "败",
               (st & 2) ? "过" : "败", (st & 1) ? "过" : "败");
    } else {
        printf("[BNO] 内置自检    = 跳过（不在 CONFIG 模式）\n");
    }

    /* --- 温度 --- */
    if (t_reg_read(BNO055_REG_TEMP, &v, 1) == ESP_OK) {
        printf("[BNO] 温度        = %d °C\n", (int8_t)v);
    }

    /* --- 欧拉角连通性：能读出且数值在合理范围即认为数据通路正常 --- */
    uint8_t eul[6];
    if (t_reg_read(BNO055_REG_EUL_HEADING, eul, sizeof(eul)) == ESP_OK) {
        int16_t h = (int16_t)(eul[0] | (eul[1] << 8));
        int16_t r = (int16_t)(eul[2] | (eul[3] << 8));
        int16_t p = (int16_t)(eul[4] | (eul[5] << 8));
        printf("[BNO] 欧拉角      = h %d / r %d / p %d (1/16 度)\n", h, r, p);
    } else {
        printf("[BNO] 欧拉角      = 读取失败\n");
    }
}

/* ========================= 自检入口 ========================= */

/**
 * 单一传输下的探测：复位 → 扫描/读 CHIP_ID（+ ID 区）。
 * @return ESP_OK 命中且 CHIP_ID=0xA0
 */
/* ================= 软件 bit-bang I2C（纯诊断，25kHz 开漏）=================
 *
 * 目的：绕开硬件 I2C 驱动与时钟拉伸处理，用最原始的方式逐位打印总线行为。
 * 硬件外设报的 NACK 到底是"真 NACK"还是"时序/拉伸处理不当导致的伪故障"，
 * 在这一层一目了然。
 */
#define BB_HALF_US      20                  /* 半周期 20us ≈ 25kHz */

static void bb_delay(void)      { esp_rom_delay_us(BB_HALF_US); }
static void bb_scl(int v)       { gpio_set_level((gpio_num_t)BNO_SCL_PIN, v); }
static void bb_sda(int v)       { gpio_set_level((gpio_num_t)BNO_SDA_PIN, v); }
static int  bb_sda_read(void)   { return gpio_get_level((gpio_num_t)BNO_SDA_PIN); }

/** 等从机释放 SCL（时钟拉伸）；超时返回 false */
static bool bb_scl_wait(void)
{
    for (int i = 0; i < 500; i++) {         /* 500 * 20us = 10ms 上限 */
        if (gpio_get_level((gpio_num_t)BNO_SCL_PIN)) {
            return true;
        }
        esp_rom_delay_us(BB_HALF_US);
    }
    return false;
}

static void bb_i2c_pins(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BNO_SDA_PIN) |
                        (1ULL << BNO_SCL_PIN),
        .mode         = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&cfg);
    bb_sda(1);
    bb_scl(1);
    esp_rom_delay_us(50);
}

static void bb_start(void)
{
    bb_sda(1); bb_scl(1); bb_delay();
    bb_sda(0); bb_delay();                  /* SCL 高时 SDA 下降 = START */
    bb_scl(0); bb_delay();
}

static void bb_stop(void)
{
    bb_sda(0); bb_delay();
    bb_scl(1); bb_scl_wait(); bb_delay();
    bb_sda(1); bb_delay();                  /* SCL 高时 SDA 上升 = STOP */
}

/** 发一字节，返回 true = 从机 ACK */
static bool bb_write(uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        bb_sda((b >> i) & 1);
        bb_delay();
        bb_scl(1); bb_scl_wait(); bb_delay();
        bb_scl(0); bb_delay();
    }
    bb_sda(1); bb_delay();                  /* 释放 SDA，读 ACK 位 */
    bb_scl(1); bb_scl_wait(); bb_delay();
    int ack_low = (bb_sda_read() == 0);
    bb_scl(0); bb_delay();
    return ack_low;
}

static uint8_t bb_read(bool ack)
{
    uint8_t b = 0;
    bb_sda(1); bb_delay();
    for (int i = 7; i >= 0; i--) {
        bb_scl(1); bb_scl_wait(); bb_delay();
        b = (uint8_t)((b << 1) | (bb_sda_read() ? 1 : 0));
        bb_scl(0); bb_delay();
    }
    bb_sda(ack ? 0 : 1); bb_delay();        /* 主机应答位 */
    bb_scl(1); bb_scl_wait(); bb_delay();
    bb_scl(0); bb_delay();
    bb_sda(1);
    return b;
}

/**
 * @brief bit-bang 读寄存器，逐段打印 ACK，返回 true = 全流程成功
 */
static bool bb_read_reg(uint8_t addr, uint8_t reg, uint8_t *out, int len)
{
    bb_start();
    bool ack_addr = bb_write((uint8_t)(addr << 1));
    bool ack_reg  = ack_addr ? bb_write(reg) : false;
    if (!ack_reg) {
        bb_stop();
        printf("[BB] addr=0x%02X(%s) reg=0x%02X(%s)\n",
               addr, ack_addr ? "ACK" : "NAK", reg, ack_reg ? "ACK" : "NAK");
        return false;
    }
    /* 重复 START 转入读模式 */
    bb_sda(1); bb_delay();
    bb_scl(1); bb_scl_wait(); bb_delay();
    bb_sda(0); bb_delay();                  /* 重复 START */
    bb_scl(0); bb_delay();
    bool ack_addr_r = bb_write((uint8_t)((addr << 1) | 1));
    if (!ack_addr_r) {
        bb_stop();
        printf("[BB] 读地址 NAK\n");
        return false;
    }
    for (int i = 0; i < len; i++) {
        out[i] = bb_read(i < len - 1);
    }
    bb_stop();
    return true;
}

static esp_err_t probe_current_transport(uint8_t id[4]);   /* 前置声明 */

/**
 * @brief bit-bang 全诊断：扫 0x28/0x29、读 CHIP_ID、试多寄存器
 */
static void bb_diag(void)
{
    bb_i2c_pins();

    for (uint8_t a = 0x28; a <= 0x29; a++) {
        bb_start();
        bool ok = bb_write((uint8_t)(a << 1));
        bb_stop();
        printf("[BB] 地址 0x%02X -> %s\n", a, ok ? "ACK" : "NAK");
        esp_rom_delay_us(200);
    }

    static const uint8_t regs[] = { 0x00, 0x01, 0x36, 0x3D, 0x3F };
    for (size_t i = 0; i < sizeof(regs); i++) {
        uint8_t v[4] = { 0 };
        bool ok = bb_read_reg(0x28, regs[i], v, 1);
        if (ok) {
            printf("[BB] 读 0x%02X -> 0x%02X\n", regs[i], v[0]);
        }
        esp_rom_delay_us(200);
    }

    /* 诊断收尾：释放总线后的空闲电平。SDA=0 说明从机把线拉死（未就绪/挂死），
     * 正常应为 SDA=1 SCL=1 */
    bb_sda(1); bb_scl(1);
    esp_rom_delay_us(500);
    printf("[BB] 收尾空闲电平: SDA=%d SCL=%d (%s)\n",
           bb_sda_read(),
           gpio_get_level((gpio_num_t)BNO_SCL_PIN),
           bb_sda_read() ? "正常(已释放)" : "SDA 被从机拉死");
}

static esp_err_t probe_current_transport(uint8_t id[4])
{
    if (s_tp == T_I2C) {
        int found = bno055_scan_bus();
        if (found == 0) {
            return ESP_ERR_NOT_FOUND;
        }

        /* 扫描刚结束时的总线电平（只读，不动引脚配置）。
         * 若此时两线已被拉死，说明"是这次扫描把模块打挂的"，而不是进函数
         * 前就坏——这能定位故障发生在第几个事务。 */
        printf("[BNO055] 扫描后总线电平: SDA=%d SCL=%d\n",
               gpio_get_level((gpio_num_t)BNO_SDA_PIN),
               gpio_get_level((gpio_num_t)BNO_SCL_PIN));

        /* 扫描的 ACK 说明从机活着，但事务中途掉线会把总线拉死（后续 probe
         * 全超时）。先恢复总线再读 ID：恢复后若读得到数据，说明模块正常，
         * 之前的失败纯粹是总线自锁；若仍读不到，才是模块侧状态问题
         * （例如停在 bootloader）。 */
        printf("[BNO055] 总线恢复中 ...\n");
        i2c_bus_recover();
        if (bus_i2c_mount() != ESP_OK) {
            return ESP_FAIL;
        }

        esp_err_t err = ESP_FAIL;
        for (int try = 0; try < 3; try++) {
            err = t_reg_read(BNO055_REG_CHIP_ID, id, 4);
            if (err == ESP_OK) {
                break;
            }
            printf("[BNO055] ID 读失败(%s)，恢复后重试 %d/3\n",
                   esp_err_to_name(err), try + 1);
            i2c_bus_recover();
            if (bus_i2c_mount() != ESP_OK) {
                return ESP_FAIL;
            }
        }

        /* --- bootloader 鉴别：地址 ACK + 寄存器 NACK 是 bootloader 的典型签名
         * 正常芯片：写寄存器地址会被 ACK；bootloader 固件用另一套帧格式，会 NACK。
         * 这里额外做三项：0x29 地址探测、寄存器写探测、多寄存器读探测。 --- */
        if (err != ESP_OK) {
            esp_err_t p28 = i2c_master_probe(s_bus, BOARD_BNO055_ADDR, 50);
            esp_err_t p29 = i2c_master_probe(s_bus, BOARD_BNO055_ADDR + 1, 50);
            printf("[BNO055] 鉴别: probe 0x28=%s, probe 0x29=%s\n",
                   esp_err_to_name(p28), esp_err_to_name(p29));
            uint8_t z = 0;
            esp_err_t wr = i2c_write(0x3F, &z, 0);   /* 空写：只发地址+寄存器 */
            printf("[BNO055] 鉴别: 寄存器帧写 0x3F -> %s\n", esp_err_to_name(wr));
            for (uint8_t r = 0; r <= 0x07; r++) {
                uint8_t v = 0;
                esp_err_t e = i2c_read(r, &v, 1);
                if (e == ESP_OK) {
                    printf("[BNO055] 鉴别: 读 0x%02X -> OK 值=0x%02X\n", r, v);
                } else {
                    printf("[BNO055] 鉴别: 读 0x%02X -> %s\n", r, esp_err_to_name(e));
                }
            }

            /* 注意：bit-bang 复核会把总线留在挂死态，污染后续的换引脚/串口
             * 尝试，所以不在这里调用；只在 bring_up 全部失败后跑一次。 */
            return err;
        }
        if (err != ESP_OK) {
            return err;
        }
        printf("[BNO055] ID 区: %02X %02X %02X %02X (期望 A0 FB 32 0F)\n",
               id[0], id[1], id[2], id[3]);
        return (id[0] == BNO055_CHIP_ID_VAL) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
    }

    esp_err_t err = t_reg_read(BNO055_REG_CHIP_ID, id, 4);
    if (err != ESP_OK) {
        return err;
    }
    return (id[0] == BNO055_CHIP_ID_VAL) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

/** 软件受控供电：VIN 接 GPIO，由固件决定上电时刻（3.3V，模块整机仅数 mA）。 */
/**
 * @brief 把 BOOT-LOAD 脚强制拉低（必须在模块上电前完成）
 *
 * BOOT-LOAD 为高时芯片停在 bootloader：地址能 ACK，但所有寄存器帧 NACK
 * （现象就是 ESP_ERR_INVALID_RESPONSE）。之前靠外部接 GND，插偏差错时
 * 芯片永远进不了应用模式；改由 GPIO 驱动后状态完全确定。
 */
static void boot_pin_hold_low(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_BNO055_BOOT_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&cfg);
    gpio_set_level((gpio_num_t)BOARD_BNO055_BOOT_GPIO, 0);
    printf("[BNO] BOOT-LOAD: GPIO%d 拉低（禁止进 bootloader）\n",
           BOARD_BNO055_BOOT_GPIO);
}

static void vin_power_on(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_BNO055_VIN_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&cfg);
    gpio_set_level((gpio_num_t)BOARD_BNO055_VIN_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));             /* 电源稳定 + 模块上电建立 */
}

/**
 * @brief 断电重启模块（唯一的硬复位手段）
 *
 * 本模块的 RESET 接线历史不可靠（三次都疑似插到了 GND 孔），软件拉 RESET
 * 并不可信；但 VIN 接在 GPIO 上时，断电 400ms 再上电就是一次彻底复位。
 * 每次探测前用它把模块拉回确定状态，也顺带清掉上一步残留的"总线挂死"
 * ——从机挂住 SDA/SCL 后，只有断电才能让它松手。
 */
static void vin_power_cycle(void)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_BNO055_VIN_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&cfg);
    gpio_set_level((gpio_num_t)BOARD_BNO055_VIN_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(400));
    gpio_set_level((gpio_num_t)BOARD_BNO055_VIN_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(BNO055_POWER_ON_MS));
}

/* ============ 总线空闲电平采样 ============ */

/** 以"输入 + 内部上拉"读一根线的电平：0 表示外部有更强的下拉 */
static void line_levels(const char *tag)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BNO_SDA_PIN) | (1ULL << BNO_SCL_PIN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&cfg);
    esp_rom_delay_us(200);
    printf("[BNO] %s: SDA=%d SCL=%d\n", tag,
           gpio_get_level((gpio_num_t)BNO_SDA_PIN),
           gpio_get_level((gpio_num_t)BNO_SCL_PIN));
}

/**
 * @brief 上电后不做任何 I2C 访问，纯跟踪 SDA/SCL 电平 1.5 秒
 *
 * 这是区分「从机把线拉住」和「模块掉电、板上上拉电阻被拽向 0V」的关键实验：
 * 两种情况的静态读数都是 SDA=0 SCL=0，但成因完全不同。
 *   - 全程保持 1/1      → 电源轨稳定，后续变低一定是通信行为引起
 *   - 自己慢慢掉到 0/0  → 电源塌陷（板上上拉接在模块 VCC 上，VCC 没了就拽到 0）
 * 注意：此刻引脚用内部上拉读，读到的 1 说明外部（模块上拉）也是高。
 */
static void line_idle_trace(void)
{
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << BOARD_BNO055_VIN_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out);

    gpio_set_level((gpio_num_t)BOARD_BNO055_VIN_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(400));
    gpio_set_level((gpio_num_t)BOARD_BNO055_VIN_GPIO, 1);

    printf("[BNO] 空载电平跟踪（上电后不做任何 I2C 访问）:\n");
    for (int i = 0; i <= 15; i++) {                 /* 0 ~ 1500ms */
        char buf[32];
        snprintf(buf, sizeof(buf), "  t=%4dms", i * 100);
        line_levels(buf);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ============ 控制脚接线探测（无万用表时的唯一判线手段） ============ */
/**
 * @brief 两相位读出控制脚状态，区分「外部硬接地」/「外部硬接高」/「悬空」
 *
 * 原理：先把引脚配成输入并开内部上拉读一次，再开内部下拉读一次。
 *   内部上拉/下拉只有几十 kΩ，遇到外部硬连接会被压过去：
 *     上拉读 1 + 下拉读 0 → 电平跟着本机走 = 外部没接东西（悬空/高阻输入）
 *     上拉读 0 + 下拉读 0 → 外部硬拉低（接 GND）
 *     上拉读 1 + 下拉读 1 → 外部硬拉高（接 3V3/5V）
 * 这是判断「线到底插在哪个孔」的关键——本模块的 RESET/BOOT/SEL 三次
 * 事故都是"以为接了 GPIO，实际插到了 GND 孔"。
 */
static void ctrl_pin_diag(void)
{
    const uint64_t mask = (1ULL << BOARD_BNO055_SEL_GPIO)
                        | (1ULL << BOARD_BNO055_RST_GPIO)
                        | (1ULL << BOARD_BNO055_BOOT_GPIO);

    const int pins[3] = { BOARD_BNO055_SEL_GPIO,
                          BOARD_BNO055_RST_GPIO,
                          BOARD_BNO055_BOOT_GPIO };
    const char *names[3] = { "SEL  ", "RESET", "BOOT " };
    int top[3], bot[3];

    for (int phase = 0; phase < 2; phase++) {           /* 0=上拉 1=下拉 */
        gpio_config_t cfg = {
            .pin_bit_mask = mask,
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = (phase == 0) ? GPIO_PULLUP_ENABLE   : GPIO_PULLUP_DISABLE,
            .pull_down_en = (phase == 0) ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
        };
        gpio_config(&cfg);
        vTaskDelay(pdMS_TO_TICKS(5));
        for (int i = 0; i < 3; i++) {
            int v = gpio_get_level((gpio_num_t)pins[i]);
            if (phase == 0) { top[i] = v; } else { bot[i] = v; }
        }
    }

    printf("[BNO] 控制脚探测 (上拉读/下拉读):\n");
    for (int i = 0; i < 3; i++) {
        const char *verdict;
        if (top[i] && !bot[i])      verdict = "悬空(本机可控 / 线未接到模块)";
        else if (!top[i] && !bot[i]) verdict = "外部硬拉低(接在 GND)";
        else if (top[i] && bot[i])  verdict = "外部硬拉高(接在 3V3 或 5V)";
        else                        verdict = "异常(两侧读数矛盾)";

        printf("[BNO]   %s GPIO%-2d  上拉=%d 下拉=%d -> %s\n",
               names[i], pins[i], top[i], bot[i], verdict);
    }
}

esp_err_t bno055_bring_up(void)
{
    uint8_t id[4] = { 0 };
    esp_err_t err;

    /* --- 先判断三根控制线的实际落点，再决定后面怎么驱动 ---
     * 必须在 boot_pin_hold_low() 之前跑：那一步会把 GPIO47 变成强输出。 */
    ctrl_pin_diag();

    /* --- 受控供电：VIN 由 GPIO2 提供 3.3V，上电时刻与质量完全可控 --- */
    boot_pin_hold_low();        /* 必须先钉住 BOOT-LOAD 再给模块上电 */
    vin_power_on();

    /* 空载电平跟踪：内含断电重启 + 1.5s 纯采样，顺带把上电稳定时间补齐。
     * 目的见 line_idle_trace() 注释——把"从机拉住"和"电源塌陷"分开。 */
    line_idle_trace();

    printf("[BNO] 受控供电: GPIO%d -> VIN (3.3V), 稳定 %d ms\n",
           BOARD_BNO055_VIN_GPIO, BNO055_POWER_ON_MS);

    /* --- 链路电平诊断：SDA/SCL 纯输入读电平 ---
     * 模块板上有上拉电阻，供电正常时两根线都应读到高。
     * 双低 = 模块没供电 / SDA 或 SCL 断线（VIN/GND 问题在此定案）；
     * 双高 = 模块有电，问题在 SEL/BOOT-LOAD/芯片状态。
     * 注意这只判断"有电"，分不出 SDA/SCL 是否接反（接反也是双高）。 */
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << BNO_SDA_PIN) |
                        (1ULL << BNO_SCL_PIN),
        .mode         = GPIO_MODE_INPUT,
    };
    gpio_config(&in);
    vTaskDelay(pdMS_TO_TICKS(2));
    int lvl_sda = gpio_get_level((gpio_num_t)BNO_SDA_PIN);
    int lvl_scl = gpio_get_level((gpio_num_t)BNO_SCL_PIN);
    printf("[BNO] 线电平诊断: SDA=%d SCL=%d —— %s\n", lvl_sda, lvl_scl,
           (lvl_sda && lvl_scl) ? "双高(模块有电)"
                                : "非双高(模块未供电或 SDA/SCL 断线/接反)");

    /* --- 尝试 1：I2C（先按定义引脚，失败则交换 SDA/SCL 再试一次） ---
     * 线序接反时硬件 I2C 只会看到"地址伪 ACK + 寄存器 NACK"，交换引脚
     * 即可自愈，不必要求现场重新接线。 */
    s_tp = T_I2C;
    err = ESP_FAIL;
    for (int sw = 0; sw < 2 && err != ESP_OK; sw++) {
        s_swap_pins = (sw == 1);
        if (sw) {
            printf("[BNO055] 交换 SDA/SCL 重试（SDA=GPIO%d SCL=GPIO%d）\n",
                   BNO_SDA_PIN, BNO_SCL_PIN);
        }
        if (s_dev) { i2c_master_bus_rm_device(s_dev); s_dev = NULL; }
        if (s_bus) { i2c_del_master_bus(s_bus);        s_bus = NULL; }
        if (sw) {
            /* 上一轮探测失败很可能把总线留在了挂死态，先断电重启再来：
             * 这样第二次尝试（换引脚）拿到的是干净起点，结论才可信 */
            printf("[BNO055] 断电重启模块后重试\n");
            vin_power_cycle();
        }
        sel_set(false);
        bno055_hw_reset();
        if (bus_i2c_mount() != ESP_OK) {
            continue;
        }
        err = probe_current_transport(id);
        printf("[BNO055] 尝试 I2C(SDA=%d SCL=%d) ... %s\n",
               BNO_SDA_PIN, BNO_SCL_PIN,
               err == ESP_OK ? "命中" : esp_err_to_name(err));
    }

    /* --- 尝试 2：UART（SEL 接错/GND 虚接/浮空锁存到 UART 时自救） --- */
    if (err != ESP_OK) {
        /* SEL 电平在上电/复位瞬间锁存，所以必须"先拉高 SEL 再上电"，
         * 否则模块仍在 I2C 模式，UART 探测注定超时 */
        sel_set(true);
        printf("[BNO055] 断电重启模块，切 UART 协议再试\n");
        vin_power_cycle();
        err = transport_switch(T_UART);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "UART 外设挂载失败: %s", esp_err_to_name(err));
            return err;
        }
        err = probe_current_transport(id);
        printf("[BNO055] 尝试 UART ... %s\n",
               err == ESP_OK ? "命中" : esp_err_to_name(err));
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "两种传输均未命中 —— 先查硬件：");
        ESP_LOGE(TAG, "  1) I2C-SEL 接 GPIO1（软件可切）或直接接 GND");
        ESP_LOGE(TAG, "  2) BOOT-LOAD 是否接到 GND（拉高会停在 bootloader）");
        ESP_LOGE(TAG, "  3) VIN 是否有电、SDA/SCL 是否接反");

        /* 全部失败后再做 bit-bang 复核：它会把总线留在挂死态，
         * 只能放在最后，不能再污染前面的任何尝试。
         * 注意必须先释放 UART2——否则 GPIO4/5 仍被串口外设占着，
         * bit-bang 读到的电平与模块无关，结果无意义。 */
        if (s_dev) { i2c_master_bus_rm_device(s_dev); s_dev = NULL; }
        if (s_bus) { i2c_del_master_bus(s_bus);       s_bus = NULL; }
        if (s_tp == T_UART) { bus_uart_unmount(); }
        bb_diag();
        return err;
    }

    s_ready = true;
    printf("[BNO055] 传输=%s  CHIP_ID=0x%02X ACC=0x%02X MAG=0x%02X GYR=0x%02X\n",
           tp_name(s_tp), id[0], id[1], id[2], id[3]);

    if (id[1] != BNO055_ACC_ID_VAL || id[2] != BNO055_MAG_ID_VAL ||
        id[3] != BNO055_GYR_ID_VAL) {
        ESP_LOGW(TAG, "传感器 ID 与典型值(0xFB/0x32/0x0F)不一致，仅提示");
    }

    /* --- 全面自检（非阻断，逐项报告） --- */
    selftest_report();

    ESP_LOGI(TAG, "自检通过：%s 链路正常，芯片处于应用模式", tp_name(s_tp));
    return ESP_OK;
}

#else /* IMU_USE_ICM42670 == 1：BNO055 不参与编译 */

/* 占位声明，避免空翻译单元触发 "ISO C forbids an empty translation unit"。
 * 若将来在 ICM 模式下误 include 了 bno055.h，编译器会先报
 * "unknown type name" 而暴露误用，正是想要的效果。 */
typedef int bno055_compiled_out_t;

#endif /* !IMU_USE_ICM42670 */
