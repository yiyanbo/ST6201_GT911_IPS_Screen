/**
 * @file    gt911.c
 * @brief   GT911 电容触摸控制器驱动实现 —— 最小调通版
 *
 * P2 阶段目标：确认 I2C 链路通、读到产品 ID、坐标可轮询。
 * 中断驱动 /睡眠管理/ 配置烧写等功能后续阶段再加。
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "board_pins.h"
#include "gt911.h"

static const char *TAG = "GT911";

/* ---- 关键寄存器 ---- */
#define GT911_REG_PRODUCT_ID    0x8140
#define GT911_REG_CONFIG_VER    0x8047
#define GT911_REG_X_OUT_MAX     0x8146  /* 2 字节，随后 0x8148 为 Y_OUT_MAX */
#define GT911_REG_STATUS        0x814E
/* 触点块基址：0x814F = 轨迹号，0x8150~0x8151 = X（低、高），0x8152~ = Y。
 * 2026-11-03 实测：从 0x8150 读导致整体错位 1 字节（X 高字节恒为 0x00/0x01、
 * Y 分布 51~241 才是真实坐标），基址必须从 0x814F 起。 */
#define GT911_REG_POINT0        0x814F
#define GT911_POINT_SIZE        8   /* [轨迹号 X低 X高 Y低 Y高 面积低 面积高 保留] */

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static uint8_t  s_addr;
static bool     s_inited;
static uint16_t s_x_max = 480;   /* 探测失败时的兜底值 */
static uint16_t s_y_max = 272;

/* ========================= 底层读写 ========================= */

/** 16 位寄存器地址（大端）+ 连续数据，单事务完成 */
static esp_err_t gt_write(uint16_t reg, const uint8_t *data, size_t len)
{
    uint8_t buf[2 + 8];
    if (len > 8) {
        return ESP_ERR_INVALID_SIZE;
    }
    buf[0] = (uint8_t)(reg >> 8);
    buf[1] = (uint8_t)(reg & 0xFF);
    if (data && len) {
        memcpy(&buf[2], data, len);
    }
    return i2c_master_transmit(s_dev, buf, 2 + len, 100);
}

static esp_err_t gt_read(uint16_t reg, uint8_t *data, size_t len)
{
    uint8_t wbuf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
    return i2c_master_transmit_receive(s_dev, wbuf, 2, data, len, 100);
}

/* ========================= 复位与地址选择 ========================= */

/**
 * 复位时序（决定 I2C 地址）：
 *   INT 输出 level → RST 低 10ms → RST 高 10ms → INT 释放为输入
 * 按经验：INT 高电平复位 -> 0x5D（预案地址）；低电平 -> 0x14。
 * 驱动不硬编码这个映射，而是两种都探测，实测决定。
 */
static void gt911_hw_reset(int int_level)
{
    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << BOARD_GT911_RST_GPIO) | (1ULL << BOARD_GT911_INT_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out_cfg);
    gpio_set_level((gpio_num_t)BOARD_GT911_INT_GPIO, int_level);
    gpio_set_level((gpio_num_t)BOARD_GT911_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level((gpio_num_t)BOARD_GT911_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    /* INT 释放为浮空输入，之后由 GT911 驱动作为中断信号 */
    gpio_reset_pin((gpio_num_t)BOARD_GT911_INT_GPIO);
    gpio_config_t in_cfg = {
        .pin_bit_mask = 1ULL << BOARD_GT911_INT_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_cfg);

    vTaskDelay(pdMS_TO_TICKS(60));   /* GT911 内部初始化，手册建议 >50ms */
}

/** 尝试在指定地址建立通信并读产品 ID 验证 */
static bool gt911_probe(uint8_t addr7)
{
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = addr7,
        .scl_speed_hz    = 400 * 1000,
    };
    if (i2c_master_bus_add_device(s_bus, &dev, &s_dev) != ESP_OK) {
        return false;
    }
    s_addr = addr7;

    char id[4] = { 0 };
    esp_err_t err = gt_read(GT911_REG_PRODUCT_ID, (uint8_t *)id, 3);
    if (err != ESP_OK || id[0] != '9') {
        /* '9' 开头（"911"/"910"/"917"…）即认为命中；其他情况摘除设备重试 */
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return false;
    }
    return true;
}

esp_err_t gt911_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus = {
        .i2c_port          = I2C_NUM_1,
        .sda_io_num        = BOARD_GT911_SDA_GPIO,
        .scl_io_num        = BOARD_GT911_SCL_GPIO,
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* 先靠内部上拉调通；不稳再加外部 */
    };
    esp_err_t err = i2c_new_master_bus(&bus, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_master_bus_new 失败: %s", esp_err_to_name(err));
        return err;
    }

    /* 第 1 轮：INT 高复位（对应预案地址 0x5D，先 0x5D 后 0x14） */
    gt911_hw_reset(1);
    if (gt911_probe(0x5D) || gt911_probe(0x14)) {
        s_inited = true;
        ESP_LOGI(TAG, "GT911 命中，7 位地址 0x%02X", s_addr);
        return ESP_OK;
    }

    /* 第 2 轮：INT 低复位，再探测两地址 */
    gt911_hw_reset(0);
    if (gt911_probe(0x5D) || gt911_probe(0x14)) {
        s_inited = true;
        ESP_LOGI(TAG, "GT911 命中（INT 低复位），7 位地址 0x%02X", s_addr);
        return ESP_OK;
    }

    i2c_del_master_bus(s_bus);
    s_bus = NULL;
    ESP_LOGE(TAG, "两轮复位均未探测到 GT911（0x5D/0x14 都无应答）");
    return ESP_ERR_NOT_FOUND;
}

/* ========================= 信息读取 ========================= */

esp_err_t gt911_read_product_id(char *out, size_t out_len)
{
    if (!s_inited || out == NULL || out_len < 4) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t id[3] = { 0 };
    esp_err_t err = gt_read(GT911_REG_PRODUCT_ID, id, 3);
    if (err == ESP_OK) {
        out[0] = id[0]; out[1] = id[1]; out[2] = id[2]; out[3] = '\0';
    }
    return err;
}

esp_err_t gt911_read_panel_info(uint8_t *config_ver, uint16_t *x_max, uint16_t *y_max)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[5];
    esp_err_t err = gt_read(GT911_REG_CONFIG_VER, buf, 5);
    if (err != ESP_OK) {
        return err;
    }
    if (config_ver) { *config_ver = buf[0]; }
    uint16_t xmax = (uint16_t)(buf[1] | (buf[2] << 8));
    uint16_t ymax = (uint16_t)(buf[3] | (buf[4] << 8));
    if (xmax) { s_x_max = xmax; }
    if (ymax) { s_y_max = ymax; }
    if (x_max) { *x_max = s_x_max; }
    if (y_max) { *y_max = s_y_max; }
    return ESP_OK;
}

/* ========================= 触点轮询 ========================= */

esp_err_t gt911_poll_touch(uint16_t *xs, uint16_t *ys, int max, int *count,
                           bool *event_valid)
{
    if (!s_inited || count == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    *count = 0;
    if (event_valid) {
        *event_valid = false;
    }

    uint8_t status;
    esp_err_t err = gt_read(GT911_REG_STATUS, &status, 1);
    if (err != ESP_OK) {
        return err;
    }
    if (!(status & 0x80)) {          /* bit7: 无新数据 */
        return ESP_OK;
    }
    if (event_valid) {
        *event_valid = true;         /* 本次确有事件（可能是抬起 n=0） */
    }

    int n = status & 0x0F;
    if (n > 0 && n <= max && n <= GT911_MAX_TOUCH) {
        uint8_t pts[GT911_MAX_TOUCH * GT911_POINT_SIZE];
        err = gt_read(GT911_REG_POINT0, pts, (size_t)n * GT911_POINT_SIZE);
        if (err == ESP_OK) {
            for (int i = 0; i < n; i++) {
                const uint8_t *p = &pts[i * GT911_POINT_SIZE];
                xs[i] = (uint16_t)(p[1] | (p[2] << 8));
                ys[i] = (uint16_t)(p[3] | (p[4] << 8));
            }
            *count = n;
        }
    }

    /* 清状态位（写 0），GT911 才会继续上报新数据 */
    uint8_t clr = 0;
    gt_write(GT911_REG_STATUS, &clr, 1);
    return err;
}

/* ========================= 中断模式 ========================= */

static SemaphoreHandle_t s_touch_sem;
static volatile uint32_t s_irq_count;

/* ISR 内只释放信号量，不做任何 I2C 操作 */
static void IRAM_ATTR gt911_int_isr(void *arg)
{
    (void)arg;
    BaseType_t hp = pdFALSE;
    s_irq_count++;
    if (s_touch_sem) {
        xSemaphoreGiveFromISR(s_touch_sem, &hp);
    }
    if (hp == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

esp_err_t gt911_enable_interrupt(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_touch_sem == NULL) {
        s_touch_sem = xSemaphoreCreateBinary();
        if (s_touch_sem == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "gpio_install_isr_service 失败: %s", esp_err_to_name(err));
        return err;
    }

    /* GT911 的 INT 是开漏输出、低电平有效，故用下降沿触发并开启内部上拉 */
    gpio_config_t in = {
        .pin_bit_mask = 1ULL << BOARD_GT911_INT_GPIO,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,
    };
    err = gpio_config(&in);
    if (err != ESP_OK) {
        return err;
    }
    /* 先挂 ISR 再清一次 pending，避免配置期间的边沿误触发 */
    err = gpio_isr_handler_add((gpio_num_t)BOARD_GT911_INT_GPIO, gt911_int_isr, NULL);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    ESP_LOGI(TAG, "中断模式已启用：INT=GPIO%d 下降沿", BOARD_GT911_INT_GPIO);
    return ESP_OK;
}

bool gt911_wait_touch(uint32_t timeout_ms)
{
    if (s_touch_sem == NULL) {
        return false;
    }
    return xSemaphoreTake(s_touch_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

uint32_t gt911_irq_count(void)
{
    return s_irq_count;
}
