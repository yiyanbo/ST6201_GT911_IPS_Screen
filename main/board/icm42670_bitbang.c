/**
 * @file    icm42670_bitbang.c
 * @brief   ICM-42670 GPIO 位模拟 I2C 主机实现（实验3，2026-11-26）
 *
 * 时序模型：开漏输出 + 上拉，SCL 高电平期采样。
 *   - 每个半位用 esp_rom_delay_us 忙等（任务上下文，ICM 只需 100 Hz×14B，
 *     忙等 ~1.5ms/帧 可接受，且期间 IDLE1 不被饿死——有延时让出微秒级空隙）
 *   - SCL 拉高后等待其真实变高（容忍从机 clock stretch，250 µs 超时）
 *   - init 时检测 SDA 卡低并做 9 次 SCL 脉冲解锁（I2C 标准总线恢复）
 */
#include "app_config.h"

#if IMU_USE_ICM42670 && ICM_USE_BITBANG

#include <stddef.h>
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_log.h"
#include "icm42670_bitbang.h"

static const char *TAG = "ICM_BB";

static uint8_t  s_sda, s_scl;
static uint32_t s_half_us;

/* ================= 底层电平 ================= */

static inline void bb_delay(void) { esp_rom_delay_us(s_half_us); }

static inline void bb_sda_write(int level) { gpio_set_level(s_sda, level); }
static inline int  bb_sda_read(void)       { return gpio_get_level(s_sda); }
static inline void bb_scl_low(void)        { gpio_set_level(s_scl, 0); }

/** SCL 拉高并等待其真实变高（从机 stretch 容忍），~250 µs 超时 */
static bool bb_scl_high_wait(void)
{
    gpio_set_level(s_scl, 1);
    for (int i = 0; i < 50; i++) {
        if (gpio_get_level(s_scl)) {
            return true;
        }
        esp_rom_delay_us(5);
    }
    return false;
}

static void bb_stop(void);      /* 前置声明：bb_bus_recover 在其定义前调用 */

/** 总线解锁（I2C 标准恢复流程）：SDA 被拉低时打最多 9 个 SCL 脉冲，
 *  释放后【必须补一个 STOP】——从机停在字节中途时只给时钟不给 STOP
 *  仍处于等待状态，不算真正解锁（2026-11-26 实验3b 修正） */
static void bb_bus_recover(void)
{
    /* ★ 无条件执行 9 时钟 + STOP（2026-11-26 实验3c）：
     * 从机卡在事务中途等时钟时 SDA 不一定为低（如在等 ACK/输出 1 位），
     * 旧逻辑"SDA 高就直接 return"导致恢复从未真正发过时钟。
     * 本板从机自 10:40 硬件驱动 core1 冻结起就卡在事务中途（ESP 复位
     * 不断模块电），必须不看 SDA 状态直接给满 9 个时钟 + STOP。 */
    for (int i = 0; i < 9; i++) {
        bb_scl_low();
        bb_delay();
        (void)bb_scl_high_wait();
        bb_delay();
        bb_scl_low();
        bb_delay();
    }
    bb_stop();
    if (!bb_sda_read()) {
        ESP_LOGE(TAG, "总线恢复失败：9时钟+STOP 后 SDA 仍被拉低");
    }
}

/** 起始条件：SCL 高电平期 SDA 下跳 */
static esp_err_t bb_start(void)
{
    bb_sda_write(1);
    if (!bb_scl_high_wait()) {
        return ESP_ERR_INVALID_STATE;
    }
    bb_delay();
    if (!bb_sda_read()) {
        return ESP_ERR_INVALID_STATE;   /* 总线被占用（SDA 低） */
    }
    bb_sda_write(0);
    bb_delay();
    bb_scl_low();
    bb_delay();
    return ESP_OK;
}

/** 重复起始：当前 SCL 低（刚 ACK 完），SDA 上抬后在 SCL 高期下跳 */
static esp_err_t bb_rep_start(void)
{
    bb_sda_write(1);
    bb_delay();
    if (!bb_scl_high_wait()) {
        return ESP_ERR_INVALID_STATE;
    }
    bb_delay();
    bb_sda_write(0);
    bb_delay();
    bb_scl_low();
    bb_delay();
    return ESP_OK;
}

/** 停止条件：SCL 高电平期 SDA 上跳，总线归空闲 */
static void bb_stop(void)
{
    bb_sda_write(0);
    bb_delay();
    (void)bb_scl_high_wait();
    bb_delay();
    bb_sda_write(1);
    bb_delay();
}

/** 发 1 字节 + 检查从机 ACK；返回 ESP_ERR_INVALID_RESPONSE = NACK */
static esp_err_t bb_tx_byte(uint8_t b)
{
    for (int i = 7; i >= 0; i--) {
        bb_sda_write((b >> i) & 1);
        bb_delay();
        if (!bb_scl_high_wait()) {
            return ESP_ERR_INVALID_STATE;
        }
        bb_delay();
        bb_scl_low();
        bb_delay();
    }
    /* 第 9 拍：释放 SDA 收 ACK */
    bb_sda_write(1);
    bb_delay();
    if (!bb_scl_high_wait()) {
        return ESP_ERR_INVALID_STATE;
    }
    bb_delay();
    int nack = bb_sda_read();
    bb_scl_low();
    bb_delay();
    return nack ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
}

/** 收 1 字节；last=true 发 NACK（读结束），否则 ACK */
static esp_err_t bb_rx_byte(uint8_t *out, bool last)
{
    bb_sda_write(1);                    /* 释放 SDA 由从机驱动 */
    uint8_t b = 0;
    for (int i = 7; i >= 0; i--) {
        bb_delay();
        if (!bb_scl_high_wait()) {
            return ESP_ERR_INVALID_STATE;
        }
        bb_delay();
        if (bb_sda_read()) {
            b |= (uint8_t)(1u << i);
        }
        bb_scl_low();
    }
    /* 第 9 拍：主机 ACK/NACK */
    bb_sda_write(last ? 1 : 0);
    bb_delay();
    (void)bb_scl_high_wait();
    bb_delay();
    bb_scl_low();
    bb_delay();
    bb_sda_write(1);
    *out = b;
    return ESP_OK;
}

static esp_err_t bb_addr_byte(uint8_t addr7, bool read)
{
    return bb_tx_byte((uint8_t)((addr7 << 1) | (read ? 1 : 0)));
}

/* ================= 对外接口 ================= */

esp_err_t icm_bb_init(uint8_t sda, uint8_t scl, uint32_t freq_hz)
{
    if (s_sda == sda && s_scl == scl && s_half_us != 0) {
        return ESP_OK;                  /* 幂等 */
    }
    icm_bb_deinit();

    s_sda = sda;
    s_scl = scl;
    /* ★ 降速（2026-11-26 实验3b）：内部上拉 ~45k + 杜邦线电容，上升沿 ~10µs 量级，
     * 半位 2µs 时主机在 SCL 刚过高就采样 SDA，可能仍低于从机 VIH → 全组合 NACK。
     * 半位下限 10µs（有效时钟 ~25kHz），ICM 仅需 100 Hz 采样，速度毫无压力。 */
    uint32_t half = 500000UL / (freq_hz ? freq_hz : 100000UL);
    if (half < 10)  half = 10;          /* 上限 ~25 kHz：迁就内部上拉上升沿 */
    if (half > 100) half = 100;         /* 下限 ~5 kHz 兜底 */
    s_half_us = half;

    /* ★ 必须用 INPUT_OUTPUT_OD：纯 OUTPUT_OD 不使能输入缓冲，
     * gpio_get_level 恒读 0，位时序全部误判（2026-11-26 实测踩坑） */
    gpio_config_t c = {
        .pin_bit_mask = (1ULL << sda) | (1ULL << scl),
        .mode         = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&c);
    gpio_set_level(sda, 1);
    gpio_set_level(scl, 1);

    /* PHY 自检（仅首次）：验证开漏输出真能拉低线、输入真能回读——
     * 若拉低回读仍为 1，说明输出路径失效（发送全 1 地址 → 必然全 NACK） */
    static bool s_phy_tested = false;
    if (!s_phy_tested) {
        s_phy_tested = true;
        gpio_set_level(scl, 0);
        esp_rom_delay_us(50);
        int scl_rb = gpio_get_level(scl);
        gpio_set_level(scl, 1);
        esp_rom_delay_us(50);
        gpio_set_level(sda, 0);
        esp_rom_delay_us(50);
        int sda_rb = gpio_get_level(sda);
        gpio_set_level(sda, 1);
        esp_rom_delay_us(50);
        ESP_LOGI(TAG, "PHY 自检: 拉低回读 SCL=%d SDA=%d (期望 0 0) | 空闲 SCL=%d SDA=%d (期望 1 1)",
                 scl_rb, sda_rb, gpio_get_level(scl), gpio_get_level(sda));
    }

    bb_bus_recover();
    ESP_LOGI(TAG, "bit-bang I2C 就绪 SDA=%d SCL=%d 目标~%lu Hz",
             sda, scl, (unsigned long)(500000UL / s_half_us / 2));
    return ESP_OK;
}

void icm_bb_deinit(void)
{
    if (s_sda == 0 && s_scl == 0) {
        return;
    }
    /* 恢复输入+上拉，引脚交还给外部上拉维持高电平 */
    gpio_config_t c = {
        .pin_bit_mask = (1ULL << s_sda) | (1ULL << s_scl),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&c);
    s_sda = s_scl = 0;
    s_half_us = 0;
}

esp_err_t icm_bb_probe(uint8_t addr)
{
    if (s_half_us == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = bb_start();
    if (err != ESP_OK) {
        bb_bus_recover();
        err = bb_start();
        if (err != ESP_OK) {
            return err;
        }
    }
    err = bb_addr_byte(addr, false);
    bb_stop();
    if (err == ESP_ERR_INVALID_RESPONSE) {
        /* NACK 重试：先做一次 9 时钟+STOP 解锁（从机可能停在字节中途），再试一次 */
        bb_bus_recover();
        err = bb_start();
        if (err == ESP_OK) {
            err = bb_addr_byte(addr, false);
            bb_stop();
        }
    }
    return err;
}

esp_err_t icm_bb_write(uint8_t addr, const uint8_t *buf, size_t len)
{
    if (s_half_us == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = bb_start();
    if (err != ESP_OK) {
        return err;
    }
    err = bb_addr_byte(addr, false);
    for (size_t i = 0; err == ESP_OK && i < len; i++) {
        err = bb_tx_byte(buf[i]);
    }
    bb_stop();
    return err;
}

esp_err_t icm_bb_read(uint8_t addr, uint8_t *out, size_t len)
{
    if (s_half_us == 0 || len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = bb_start();
    if (err != ESP_OK) {
        return err;
    }
    err = bb_addr_byte(addr, true);
    for (size_t i = 0; err == ESP_OK && i < len; i++) {
        err = bb_rx_byte(&out[i], i == len - 1);
    }
    bb_stop();
    return err;
}

esp_err_t icm_bb_write_read(uint8_t addr,
                            const uint8_t *wbuf, size_t wlen,
                            uint8_t *rbuf, size_t rlen)
{
    if (s_half_us == 0 || wlen == 0 || rlen == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = bb_start();
    if (err != ESP_OK) {
        return err;
    }
    err = bb_addr_byte(addr, false);
    for (size_t i = 0; err == ESP_OK && i < wlen; i++) {
        err = bb_tx_byte(wbuf[i]);
    }
    if (err == ESP_OK) {
        err = bb_rep_start();
    }
    if (err == ESP_OK) {
        err = bb_addr_byte(addr, true);
    }
    for (size_t i = 0; err == ESP_OK && i < rlen; i++) {
        err = bb_rx_byte(&rbuf[i], i == rlen - 1);
    }
    bb_stop();
    return err;
}

#endif /* IMU_USE_ICM42670 && ICM_USE_BITBANG */
