/**
 * @file    lcd_st6201.c
 * @brief   ST6201 480x272 IPS 屏驱动实现（SPI2 + DMA）
 *
 * 设计要点：
 *  1. 硬件只初始化一次（GPIO / SPI 总线 / 背光 / DMA 缓冲），
 *     面板初始化可以反复执行 —— 见 lcd_reinit()。
 *     这样可以不重新烧录就切换 SPI 模式与频率做排查。
 *  2. 像素按大端发送（高字节先出），与例程 LCD_WR_DATA(u16) 一致。
 *  3. 参数保持 2 字节（00 XX），与例程一致，不可"优化"成单字节。
 */
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "app_config.h"
#include "lcd_st6201.h"
#include "lcd_st6201_init_table.h"

static const char *TAG = "LCD";

/* 刷新耗时打点开关（见 app_config.h::LCD_FLUSH_PROF）
 * 关掉时 PROF_T() 折成常量 0，计时调用被编译器完全消除，零开销。 */
#if LCD_FLUSH_PROF
#define PROF_T()   esp_timer_get_time()
#else
#define PROF_T()   ((int64_t)0)
#endif

/* 默认 SPI 参数见 lcd_st6201.h（LCD_SPI_MODE_DEFAULT / LCD_SPI_CLK_HZ_DEFAULT） */

#define LCD_CHUNK_BYTES          (BOARD_LCD_H_RES * 2 * 4)   /* 4 行 = 3840 B，全屏正好 68 块 */
#define LCD_DMA_MAX_BYTES        8192

/* P1-2：整宽像素流流水线深度（与 SPI 设备 queue_size=4 一致）
 * pack 第 i+1 块与第 i 块的 DMA 并行，CPU 不再忙等传输完成 */
#define LV_CHUNK_POOL_N          4

/**
 * 常驻 SPI 设备槽
 *
 * 【为什么要"常驻"】早期实现每次推像素都 remove_device + add_device 两次
 * （发窗口命令切 1MHz、传像素切 80MHz），目的是改时钟。但 spi_bus_add_device
 * 内部要做总线锁注册、spi_hal_cal_clock_conf 分频计算、heap 分配，
 * remove_device 再做一遍反向操作。实测每推一次付约 1.8ms 的"挂载税"——
 * 16x16 的爱心只有 512 字节（0.05ms 就能传完），却花掉 1.9ms。
 *
 * IDF 的 clock_speed_hz / mode 是**每个设备独立**的配置，传输时驱动会按
 * 当前设备自动切时钟。所以根本不需要摘挂，两个设备各建一次即可常驻：
 *   - s_slot_cmd：1MHz，发命令/参数（逐字节 CS 的硬性要求不变）
 *   - s_slot_px ：高频，传像素流
 * 只有参数真的变了（如 lcd_signal_test 用 mode3/500kHz）才重建，
 * 正常绘图路径命中缓存，零开销。
 */
typedef struct {
    spi_device_handle_t h;
    uint8_t             mode;
    uint32_t            hz;
    const char         *name;
} lcd_spi_slot_t;

static lcd_spi_slot_t s_slot_cmd = { .name = "cmd" };
static lcd_spi_slot_t s_slot_px  = { .name = "px"  };

static spi_device_handle_t s_spi;        /* 当前活动句柄（lcd_send 使用） */
static uint8_t            *s_chunk;      /* DMA 中间缓冲（= s_chunks[0]，单块路径用） */
static uint8_t            *s_chunks[LV_CHUNK_POOL_N];      /* P1-2 流水线缓冲池 */
static spi_transaction_t   s_txns[LV_CHUNK_POOL_N];        /* 池事务描述符（复用） */
static uint32_t            s_cmd_count;
static bool                s_bus_inited; /* 硬件已就绪 */
static bool                s_inited;     /* 面板已初始化，可绘图 */

/* ========================= 底层传输 ========================= */

/**
 * @brief 发送一段字节，并保持指定 DC 电平
 * @param dc  0=命令, 1=数据
 *
 * 【关键】每个字节单独发起一次 SPI 事务，即每个字节都有独立的 CS 低-高周期。
 *
 * 这是被实测验证过的硬性要求：
 *   官方例程 LCD_Writ_Bus() 每发 1 字节就 LCD_CS_Clr()/LCD_CS_Set() 一次。
 *   ST6201 的 IM 配置为 8b_SPI（8 位数据包），每个包必须有 CS 边界同步。
 *   早期版本把多字节（如 0x2A 的 2 字节参数、整屏像素）合并成一次连续时钟、
 *   CS 全程拉低，屏会把 2 字节当成一个 16-bit 包，命令与参数全部错位，
 *   表现为"99 条初始化全部发送成功但面板全黑"。
 *   同样的初始化序列改用逐位 GPIO 软 SPI（每字节独立 CS）即可正常点亮。
 *
 * CS 改为手动 GPIO 控制（spics_io_num = -1）：
 *   硬件 CS 矩阵只能在事务边界自动拉高，无法实现"跨事务持续拉低"，
 *   而像素流加速实验（lcd_fill_stream）需要 CS 在多个大块传输间保持低电平。
 *   逐字节路径的 CS 建立时间由函数调用开销保证（约 1us @1MHz 足够）。
 */
static esp_err_t lcd_send(const uint8_t *buf, size_t len, int dc)
{
    if (len == 0) {
        return ESP_OK;
    }
    gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, dc);

    for (size_t i = 0; i < len; i++) {
        spi_transaction_t t = {
            .length = 8,
            .flags  = SPI_TRANS_USE_TXDATA,
        };
        t.tx_data[0] = buf[i];
        gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 0);
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 1);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t lcd_wr_reg(uint8_t cmd)
{
    esp_err_t err = lcd_send(&cmd, 1, 0);
    s_cmd_count++;
    return err;
}

/** 16 位参数按「高字节 低字节」发送，与例程 LCD_WR_DATA(u16) 完全一致 */
static esp_err_t lcd_wr_data16(uint16_t param)
{
    uint8_t b[2] = { (uint8_t)(param >> 8), (uint8_t)(param & 0xFF) };
    return lcd_send(b, 2, 1);
}

/* ========================= 硬件初始化（一次性） ========================= */

static esp_err_t lcd_gpio_init(void)
{
    /* 先在引脚仍是默认浮空输入态时挂上内部上/下拉：
     * 屏与 MCU 共 3V3，屏 POR 完成后若 CS 浮动，走线耦合噪声可能被
     * 当成有效选中、随机命令灌进寄存器（表现为反色/色彩异常）。
     * DC/RST/CS 上拉 = 空闲期"不复位、不选中、数据态"；
     * BLK 下拉 = 空闲期背光保持暗。
     * 注意：内部上拉约 45kΩ 较弱，且芯片复位即失效（ROM/bootloader
     * 与烧录下载模式的浮空窗口覆盖不了），根治需外部 10k 上拉。 */
    const gpio_num_t pullup_pins[] = {
        (gpio_num_t)BOARD_LCD_DC_GPIO,
        (gpio_num_t)BOARD_LCD_RST_GPIO,
        (gpio_num_t)BOARD_LCD_CS_GPIO,
    };
    for (size_t i = 0; i < sizeof(pullup_pins) / sizeof(pullup_pins[0]); i++) {
        gpio_pullup_en(pullup_pins[i]);
        gpio_pulldown_dis(pullup_pins[i]);
    }
    gpio_pulldown_en((gpio_num_t)BOARD_LCD_BLK_GPIO);
    gpio_pullup_dis((gpio_num_t)BOARD_LCD_BLK_GPIO);

    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_LCD_DC_GPIO) | (1ULL << BOARD_LCD_RST_GPIO)
                      | (1ULL << BOARD_LCD_CS_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 1);    /* 默认数据态 */
    gpio_set_level((gpio_num_t)BOARD_LCD_RST_GPIO, 1);   /* 复位脚空闲为高 */
    gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 1);    /* CS 空闲为高（未选中） */
    return ESP_OK;
}

static esp_err_t lcd_bus_init(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num     = BOARD_LCD_MOSI_GPIO,
        .miso_io_num     = -1,              /* 本屏单向，无 MISO */
        .sclk_io_num     = BOARD_LCD_SCLK_GPIO,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = LCD_DMA_MAX_BYTES,
    };
    esp_err_t err = spi_bus_initialize(BOARD_LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize 失败: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t lcd_backlight_init(void)
{
    /* P1 阶段刻意用普通 GPIO 而非 LEDC：
     * 背光只需要"通/断"，而 GPIO 推挽输出是最少中间环节的方案。
     * 若用 LEDC 而背光不亮，会同时存在"LEDC 配置"与"硬件回路"两个
     * 嫌疑，无法快速定位；等点亮确认后再换回 LEDC 做 PWM 调光。 */
    esp_err_t err = gpio_reset_pin((gpio_num_t)BOARD_LCD_BLK_GPIO);
    if (err != ESP_OK) {
        return err;
    }
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << BOARD_LCD_BLK_GPIO),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&cfg);
    if (err == ESP_OK) {
        gpio_set_level((gpio_num_t)BOARD_LCD_BLK_GPIO, 0);
    }
    return err;
}

esp_err_t lcd_backlight_set(uint8_t percent)
{
    return gpio_set_level((gpio_num_t)BOARD_LCD_BLK_GPIO, percent ? 1 : 0);
}

void lcd_backlight_blink(int cycles)
{
    lcd_backlight_init();   /* 允许在 lcd_init() 之前独立调用 */

    for (int i = 0; i < cycles; i++) {
        printf("[BL  ] cycle %d/%d: BLK(GPIO%d) = LOW  (屏应无光)\n",
               i + 1, cycles, BOARD_LCD_BLK_GPIO);
        gpio_set_level((gpio_num_t)BOARD_LCD_BLK_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(1200));

        printf("[BL  ] cycle %d/%d: BLK(GPIO%d) = HIGH (屏应微亮/发灰)\n",
               i + 1, cycles, BOARD_LCD_BLK_GPIO);
        gpio_set_level((gpio_num_t)BOARD_LCD_BLK_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(1200));
    }
    gpio_set_level((gpio_num_t)BOARD_LCD_BLK_GPIO, 0);
}

/* ========================= 面板初始化（可重复） ========================= */

static esp_err_t lcd_hw_reset(void)
{
    /* 例程：RES 低 100ms -> 高 100ms，硬性要求，缩短会初始化失败 */
    gpio_set_level((gpio_num_t)BOARD_LCD_RST_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level((gpio_num_t)BOARD_LCD_RST_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    return ESP_OK;
}

static esp_err_t lcd_run_init_table(void)
{
    for (size_t i = 0; i < LCD_INIT_TABLE_LEN; i++) {
        const lcd_init_cmd_t *e = &k_lcd_init_table[i];
        esp_err_t err = lcd_wr_reg(e->cmd);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "写命令 0x%02X 失败: %s", e->cmd, esp_err_to_name(err));
            return err;
        }
        if (e->param != LCD_INIT_PARAM_NONE) {
            err = lcd_wr_data16(e->param);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "写参数 0x%04X 失败: %s", e->param, esp_err_to_name(err));
                return err;
            }
        }
        if (e->delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(e->delay_ms));
        }
    }
    return ESP_OK;
}

/**
 * @brief 取一个常驻 SPI 设备的句柄；参数变化时才重建
 *
 * 命中缓存时只做一次赋值（几十 ns），这是本函数存在的全部意义。
 * 重建路径只会在参数真的不同时发生（信号自检、非常规 reinit）。
 */
static esp_err_t lcd_slot_get(lcd_spi_slot_t *slot, uint8_t spi_mode, uint32_t freq_hz)
{
    if (slot->h != NULL && slot->mode == spi_mode && slot->hz == freq_hz) {
        s_spi = slot->h;
        return ESP_OK;
    }

    if (slot->h != NULL) {
        spi_bus_remove_device(slot->h);
        slot->h = NULL;
    }

    spi_device_interface_config_t dev = {
        .clock_speed_hz = freq_hz,
        .mode           = spi_mode,
        /* CS 由本驱动手动 GPIO 控制（见 lcd_send 注释），不走 SPI 硬件矩阵 */
        .spics_io_num   = -1,
        .queue_size     = 4,
    };
    esp_err_t err = spi_bus_add_device(BOARD_LCD_SPI_HOST, &dev, &slot->h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device(%s) 失败: %s", slot->name, esp_err_to_name(err));
        slot->h = NULL;
        return err;
    }

    slot->mode = spi_mode;
    slot->hz   = freq_hz;
    s_spi      = slot->h;
    return ESP_OK;
}

/** 命令/参数阶段设备（低频，逐字节 CS） */
static esp_err_t lcd_cmd_device(uint8_t spi_mode, uint32_t freq_hz)
{
    return lcd_slot_get(&s_slot_cmd, spi_mode, freq_hz);
}

/** 像素流阶段设备（高频，CS 持续拉低 + 大块 DMA） */
static esp_err_t lcd_px_device(uint8_t spi_mode, uint32_t freq_hz)
{
    return lcd_slot_get(&s_slot_px, spi_mode, freq_hz);
}

/* ---- 刷新耗时剖析（开关见 app_config.h::LCD_FLUSH_PROF） ----
 *
 * flush 总耗时里命令占多少、像素占多少，靠猜没有意义：
 * 11 字节窗口命令 @1MHz 理论只要 88us，实测整段却接近 500us，
 * 这中间的开销必须量出来才能对症。
 * 每 64 次局部刷新输出一行平均；成品固件关闭后零开销。 */
#if LCD_FLUSH_PROF
static uint32_t s_pf_cmd_us;      /* 窗口命令段（0x2A/0x2B/0x2C） */
static uint32_t s_pf_px_us;       /* 打包 + 像素流 DMA */
static uint32_t s_pf_n;

static void lcd_pf_report(void)
{
    if (s_pf_n < 64) {
        return;
    }
    uint32_t n = s_pf_n;
    printf("[LPROF] n=%" PRIu32 " cmd=%" PRIu32 " px=%" PRIu32 " us avg\n",
           n, s_pf_cmd_us / n, s_pf_px_us / n);
    s_pf_cmd_us = 0;
    s_pf_px_us  = 0;
    s_pf_n      = 0;
}
#endif

esp_err_t lcd_reinit(uint8_t spi_mode, uint32_t freq_hz)
{
    if (!s_bus_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_inited = false;
    lcd_backlight_set(0);           /* 重配期间先灭背光，避免闪 */

    esp_err_t err = lcd_cmd_device(spi_mode, freq_hz);
    if (err != ESP_OK) {
        return err;
    }

    lcd_hw_reset();
    s_cmd_count = 0;
    err = lcd_run_init_table();
    if (err != ESP_OK) {
        return err;
    }

    /* 预热像素设备：让 add_device 的 heap 分配发生在初始化阶段，
     * 而不是首帧推送的中途。失败不致命（真用时 lcd_px_device 会再试一次），
     * 但记录一笔，便于排查极端内存紧张的场景。 */
    esp_err_t px_err = lcd_px_device(spi_mode, LCD_STREAM_HZ_DEFAULT);
    if (px_err != ESP_OK) {
        ESP_LOGW(TAG, "预热像素设备失败（将在首次推送时重试）: %s", esp_err_to_name(px_err));
    }
    /* 预热会把 s_spi 切到像素设备，这里切回命令设备，保持"默认态=命令态" */
    err = lcd_cmd_device(spi_mode, freq_hz);
    if (err != ESP_OK) {
        return err;
    }

    s_inited = true;
    return ESP_OK;
}

/* ========================= 信号自检（配合万用表/示波器） ========================= */

void lcd_signal_test(void)
{
    if (!s_bus_inited) {
        printf("[SIG ] 总线未初始化，跳过信号自检\n");
        return;
    }
    s_inited = false;
    lcd_backlight_set(0);           /* 关背光，便于观察，也降低干扰 */

    /* 1) RESET 慢速方波：最容易量，直接确认 GPIO14 通到模块 */
    printf("\n[SIG ] (1/4) RESET=GPIO%d 方波 低1s/高1s x3  -- 量模块 RESET 脚应为 0V/3.3V 交替\n",
           BOARD_LCD_RST_GPIO);
    for (int i = 0; i < 3; i++) {
        gpio_set_level((gpio_num_t)BOARD_LCD_RST_GPIO, 0);
        printf("[SIG ]   RESET = LOW\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
        gpio_set_level((gpio_num_t)BOARD_LCD_RST_GPIO, 1);
        printf("[SIG ]   RESET = HIGH\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    /* 2) DCX 慢速方波：确认 GPIO13 通到模块 DCX */
    printf("\n[SIG ] (2/4) DCX=GPIO%d 方波 低1s/高1s x3  -- 量模块 DCX 脚应为 0V/3.3V 交替\n",
           BOARD_LCD_DC_GPIO);
    for (int i = 0; i < 3; i++) {
        gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 0);
        printf("[SIG ]   DCX = LOW  (命令)\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
        gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 1);
        printf("[SIG ]   DCX = HIGH (数据)\n");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    /* 3) SCLK/MOSI 连续固定模式：给示波器一个稳定可触发的信号
     *    0xAA/0x55 交替最容易用肉眼在示波器上判断位序与电平 */
    esp_err_t err = lcd_cmd_device(3, 500 * 1000);     /* 500kHz，便于观察 */
    if (err != ESP_OK) {
        printf("[SIG ] 挂载 SPI 失败: %s\n", esp_err_to_name(err));
        return;
    }

    printf("\n[SIG ] (3/4) SCLK/MOSI 连续输出 0xAA 0x55 @500kHz, DCX=0 持续 6s\n");
    printf("[SIG ]   SCLK=GPIO%d 应有 500kHz 方波；MOSI=GPIO%d 应有 10101010/01010101 交替\n",
           BOARD_LCD_SCLK_GPIO, BOARD_LCD_MOSI_GPIO);
    printf("[SIG ]   CSX=GPIO%d 每个字节拉低一次（脉宽约 16us）\n", BOARD_LCD_CS_GPIO);

    const uint8_t pat[2] = { 0xAA, 0x55 };

    /* 用 tick 计时，避免引入额外依赖 */
    TickType_t t0 = xTaskGetTickCount();
    TickType_t dur = pdMS_TO_TICKS(6000);
    while ((xTaskGetTickCount() - t0) < dur) {
        for (int k = 0; k < 16; k++) {
            lcd_send(&pat[k & 1], 1, 0);
        }
        vTaskDelay(pdMS_TO_TICKS(2));   /* 留出空隙，示波器更易分辨字节组 */
    }

    printf("\n[SIG ] (4/4) 同一路信号，DCX=1 持续 6s（用于对比 DCX 作用）\n");
    t0 = xTaskGetTickCount();
    while ((xTaskGetTickCount() - t0) < dur) {
        for (int k = 0; k < 16; k++) {
            lcd_send(&pat[k & 1], 1, 1);
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    printf("[SIG ] 信号自检结束\n");
}

esp_err_t lcd_init(void)
{
    if (s_bus_inited) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "硬件初始化：SPI%d CS=GPIO%d SDA=GPIO%d WRX=GPIO%d DCX=GPIO%d RST=GPIO%d BLK=GPIO%d",
             BOARD_LCD_SPI_HOST, BOARD_LCD_CS_GPIO, BOARD_LCD_MOSI_GPIO,
             BOARD_LCD_SCLK_GPIO, BOARD_LCD_DC_GPIO, BOARD_LCD_RST_GPIO, BOARD_LCD_BLK_GPIO);
    ESP_LOGI(TAG, "面板 %dx%d RGB565，初始化表 %d 条",
             BOARD_LCD_H_RES, BOARD_LCD_V_RES, (int)LCD_INIT_TABLE_LEN);

    /* chunk 池：4 块 × 3840B，供整宽像素流流水线使用
     * （P1-2：pack 与 DMA 并行，见 lcd_write_region 快路径注释）。
     * s_chunk（=池 0 号）仍供整帧流/慢路径单块使用。 */
    for (int i = 0; i < LV_CHUNK_POOL_N; i++) {
        s_chunks[i] = heap_caps_malloc(LCD_CHUNK_BYTES,
                                       MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_chunks[i] == NULL) {
            ESP_LOGE(TAG, "DMA 缓冲池分配失败（需要 %d B 内部 RAM）",
                     LCD_CHUNK_BYTES * LV_CHUNK_POOL_N);
            for (int j = 0; j < i; j++) {
                free(s_chunks[j]);
                s_chunks[j] = NULL;
            }
            return ESP_ERR_NO_MEM;
        }
    }
    s_chunk = s_chunks[0];

    esp_err_t err;
    if ((err = lcd_gpio_init())      != ESP_OK) { return err; }
    if ((err = lcd_bus_init())       != ESP_OK) { return err; }
    if ((err = lcd_backlight_init()) != ESP_OK) { return err; }

    s_bus_inited = true;
    err = lcd_reinit(LCD_SPI_MODE_DEFAULT, LCD_SPI_CLK_HZ_DEFAULT);
#if LCD_STREAM_BENCH
    if (err == ESP_OK) {
        lcd_stream_bench();         /* 诊断：SCLK 是否真的线性提速 */
    }
#endif
    return err;
}

uint32_t lcd_init_cmd_count(void)
{
    return s_cmd_count;
}

/* ========================= 绘图 ========================= */

esp_err_t lcd_set_window(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2)
{
    esp_err_t err;
    if ((err = lcd_wr_reg(0x2A)) != ESP_OK) { return err; }   /* 列地址 */
    if ((err = lcd_wr_data16(x1)) != ESP_OK) { return err; }
    if ((err = lcd_wr_data16(x2)) != ESP_OK) { return err; }

    if ((err = lcd_wr_reg(0x2B)) != ESP_OK) { return err; }   /* 行地址 */
    if ((err = lcd_wr_data16(y1)) != ESP_OK) { return err; }
    if ((err = lcd_wr_data16(y2)) != ESP_OK) { return err; }

    return lcd_wr_reg(0x2C);                                  /* 写显存 */
}

/** 把主机字节序的像素转成屏幕要求的大端（高字节先发） */
static void pack_be(const uint16_t *src, size_t count, uint8_t *dst)
{
    for (size_t i = 0; i < count; i++) {
        dst[i * 2]     = (uint8_t)(src[i] >> 8);
        dst[i * 2 + 1] = (uint8_t)(src[i] & 0xFF);
    }
}

esp_err_t lcd_write_pixels(const uint16_t *pixels, size_t count)
{
    if (!s_inited || pixels == NULL || count == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    const size_t chunk_px = LCD_CHUNK_BYTES / 2;
    size_t done = 0;

    while (done < count) {
        size_t n = count - done;
        if (n > chunk_px) {
            n = chunk_px;
        }
        pack_be(pixels + done, n, s_chunk);
        esp_err_t err = lcd_send(s_chunk, n * 2, 1);
        if (err != ESP_OK) {
            return err;
        }
        done += n;
        /* 逐字节 SPI 时单个 chunk 连续占用 CPU 数十 ms，全屏连发会饿死
         * IDLE 任务触发看门狗；每个 chunk 让出一个 tick。 */
        vTaskDelay(1);
    }
    return ESP_OK;
}

esp_err_t lcd_fill(uint16_t color)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = lcd_set_window(0, 0, BOARD_LCD_H_RES - 1, BOARD_LCD_V_RES - 1);
    if (err != ESP_OK) {
        return err;
    }

    /* 整块缓冲只填一次，后续重复发送，省掉反复换字节序 */
    uint8_t hi = (uint8_t)(color >> 8), lo = (uint8_t)(color & 0xFF);
    for (size_t i = 0; i < LCD_CHUNK_BYTES; i += 2) {
        s_chunk[i]     = hi;
        s_chunk[i + 1] = lo;
    }

    const size_t total = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2;
    size_t sent = 0;
    while (sent < total) {
        size_t n = total - sent;
        if (n > LCD_CHUNK_BYTES) {
            n = LCD_CHUNK_BYTES;
        }
        err = lcd_send(s_chunk, n, 1);
        if (err != ESP_OK) {
            return err;
        }
        sent += n;
        /* 同 lcd_write_pixels：防 IDLE1 饿死触发任务看门狗 */
        vTaskDelay(1);
    }
    return ESP_OK;
}

/**
 * @brief 【DMA 实验路径】全屏填充：像素流 CS 全程拉低 + 大块 DMA 连发
 *
 * 实验目的（2026-11-03）：
 *   逐字节 CS 已确认可以点亮（约 11.6s/全屏 @1MHz，受每字节事务开销限制）。
 *   本函数验证屏是否接受"0x2C 之后像素流期间 CS 持续拉低"：
 *     - 若接受：瓶颈消失，40MHz 下全屏理论上 <0.1s（260KB 数据）
 *     - 若不接受：屏保持上一帧画面或显示异常，则像素流也必须逐字节 CS，
 *       刷新速度上限即为当前水平
 *
 * 时序安排：
 *   1. 窗口命令（0x2A/0x2B/0x2C）固定在 1MHz 逐字节 CS 发送（已验证安全）
 *   2. 之后重新挂载设备到目标频率，CS 拉低不放，直到整屏数据发完
 *
 * @param color     RGB565 颜色
 * @param stream_hz 像素流阶段的 SCLK 频率（如 1MHz / 40MHz）
 */
esp_err_t lcd_fill_stream(uint16_t color, uint32_t stream_hz)
{
    if (!s_bus_inited || !s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 1) 窗口命令固定走 1MHz 逐字节路径（已验证的硬性要求不变） */
    esp_err_t err = lcd_cmd_device(LCD_SPI_MODE_DEFAULT, LCD_SPI_CLK_HZ_DEFAULT);
    if (err != ESP_OK) {
        return err;
    }
    err = lcd_set_window(0, 0, BOARD_LCD_H_RES - 1, BOARD_LCD_V_RES - 1);
    if (err != ESP_OK) {
        return err;
    }

    /* 2) 像素流阶段：切到目标频率，CS 持续拉低，DMA 大块连发 */
    err = lcd_px_device(LCD_SPI_MODE_DEFAULT, stream_hz);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t hi = (uint8_t)(color >> 8), lo = (uint8_t)(color & 0xFF);
    for (size_t i = 0; i < LCD_CHUNK_BYTES; i += 2) {
        s_chunk[i]     = hi;
        s_chunk[i + 1] = lo;
    }

    gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 1);
    gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 0);   /* CS 拉低后直到整屏发完 */

    const size_t total = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2;
    size_t sent = 0;
    while (sent < total) {
        size_t n = total - sent;
        if (n > LCD_CHUNK_BYTES) {
            n = LCD_CHUNK_BYTES;
        }
        spi_transaction_t t = {
            .length    = n * 8,
            .tx_buffer = s_chunk,
        };
        err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            break;
        }
        sent += n;
    }
    gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 1);   /* 无论成败都释放总线 */
    return err;
}

/**
 * @brief 【DMA 路径】整帧一次性发送：整幅画面在 55ms（@40MHz）内同时绘出
 *
 * 与 lcd_fill_stream 的区别：像素内容由调用方提供（可以是任意图案），
 * 不限于单一纯色。窗口命令固定 1MHz 逐字节 CS（已验证的硬性要求），
 * 像素流 CS 全程拉低 + 大块 DMA 连发。
 *
 * @param frame     整帧像素数组（主机字节序 RGB565，共 H_RES*V_RES 个，
 *                  建议放在 PSRAM；函数内部负责转大端）
 * @param npix      像素总数（必须 >= H_RES*V_RES）
 * @param stream_hz 像素流阶段 SCLK 频率
 */
esp_err_t lcd_write_frame_stream(const uint16_t *frame, size_t npix, uint32_t stream_hz)
{
    const size_t k_full_screen = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES;
    if (!s_bus_inited || !s_inited || frame == NULL || npix < k_full_screen) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 1) 窗口命令固定走 1MHz 逐字节路径 */
    esp_err_t err = lcd_cmd_device(LCD_SPI_MODE_DEFAULT, LCD_SPI_CLK_HZ_DEFAULT);
    if (err != ESP_OK) {
        return err;
    }
    err = lcd_set_window(0, 0, BOARD_LCD_H_RES - 1, BOARD_LCD_V_RES - 1);
    if (err != ESP_OK) {
        return err;
    }

    /* 2) 像素流：切目标频率，CS 持续拉低，逐块大端打包后 DMA 连发 */
    err = lcd_px_device(LCD_SPI_MODE_DEFAULT, stream_hz);
    if (err != ESP_OK) {
        return err;
    }

    gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 1);
    gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 0);

    /* 整段持锁：68 块事务若每块各自取/放总线锁，纯开销可累积数毫秒。
     * 与 lcd_write_region 同一做法（IDF spi_master.c 顶部注释推荐）。 */
    spi_device_acquire_bus(s_spi, portMAX_DELAY);

    const size_t total = k_full_screen * 2;
    size_t sent = 0;
    while (sent < total) {
        size_t n = total - sent;
        if (n > LCD_CHUNK_BYTES) {
            n = LCD_CHUNK_BYTES;
        }
        pack_be(frame + sent / 2, n / 2, s_chunk);
        spi_transaction_t t = {
            .length    = n * 8,
            .tx_buffer = s_chunk,
        };
        err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            break;
        }
        sent += n;
    }
    gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 1);
    spi_device_release_bus(s_spi);
    return err;
}

/**
 * @brief 【局部刷新】发送任意矩形区域（区域数据语义）
 *
 * ★ 指针契约（2026-11-19 修正，历史调用方注意）：
 *   fb 指向「区域数据」首地址：h 行 × fb_width 列、行连续，
 *   fb[i * fb_width + j] 对应屏幕像素 (y+i, x+j)。
 *   不是整帧指针！整帧场景请传 fb + y*fb_width + x（framebuffer.c 用法）。
 *   旧语义（fb=整帧首址、内部按屏幕行寻址）曾导致 LVGL flush 越界读
 *   draw buffer 垃圾数据上屏（竖条纹根因），已废弃。
 *
 * 区域各行在内存中连续，逐行转大端打包进 s_chunk（攒满发一次），DMA 连发。
 * 整宽（x=0 且 w=H_RES）走单窗口快速路径；其余逐行设窗（见慢路径注释）。
 * 窗口命令固定 1MHz 逐字节 CS，像素流 CS 全程拉低（与整帧路径一致）。
 *
 * @param x / y / w / h 目标区域（屏幕坐标）
 * @param fb            区域数据指针（主机字节序 RGB565，行优先）
 * @param fb_width      区域数据行宽（>= w；LVGL flush 传区域宽，
 *                      整帧切片传 H_RES）
 * @param stream_hz     像素流阶段 SCLK 频率
 */
esp_err_t lcd_write_region(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           const uint16_t *fb, uint16_t fb_width, uint32_t stream_hz)
{
    if (!s_bus_inited || !s_inited || fb == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* 裁剪到屏幕范围 */
    if (x >= BOARD_LCD_H_RES || y >= BOARD_LCD_V_RES || w == 0 || h == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (x + w > BOARD_LCD_H_RES) { w = BOARD_LCD_H_RES - x; }
    if (y + h > BOARD_LCD_V_RES) { h = BOARD_LCD_V_RES - y; }

    const size_t row_bytes = (size_t)w * 2;
    esp_err_t err;
    int64_t q0 = PROF_T();
    int64_t q1 = q0;
    int64_t q2 = q0;

    if (x == 0 && w == BOARD_LCD_H_RES) {
        /* ============ 整宽快速路径（实测正确） ============
         * 窗口 (0,y)-(479,y+h-1) + 一次性连续像素流。
         * 0x2C 地址计数器在列 479 末尾回绕到列 0 = 下一行行首，
         * 与窗口行首重合，连续灌流必然对齐。
         *
         * 窗口命令固定走 1MHz 逐字节路径：整段用 spi_device_acquire_bus()
         * 包住，11 个字节是 11 次独立事务，不包的话每次都要走一遍总线锁
         * 的拿/放（IDF spi_master.c 顶部注释推荐此用法）。 */
        err = lcd_cmd_device(LCD_SPI_MODE_DEFAULT, LCD_SPI_CLK_HZ_DEFAULT);
        if (err != ESP_OK) {
            return err;
        }

        spi_device_acquire_bus(s_spi, portMAX_DELAY);
        err = lcd_set_window(x, y, (uint16_t)(x + w - 1), (uint16_t)(y + h - 1));
        spi_device_release_bus(s_spi);
        q1 = PROF_T();
        if (err != ESP_OK) {
            return err;
        }

        /* 像素流：切目标频率，CS 持续拉低，流水线 DMA（P1-2）
         *
         * 旧实现 polling_transmit：CPU 忙等每块 DMA 完成（40MHz 全屏
         * 忙等 ~52ms）。现改为 queue_trans 流水线：保持最多
         * LV_CHUNK_POOL_N 笔事务在飞，pack 第 i+1 块与第 i 块 DMA
         * 并行；队满/收尾用 get_trans_result 阻塞收割（驱动内部
         * ISR→task 唤醒，CPU 让出）。
         * 注：06§3 契约的 semDmaDone 暂不接线——get_trans_result
         * 即同一机制；待 tskDisp 需要在推屏期间做别的事（P5 整帧
         * 管线）时再改为 ISR 回调 give。
         * 另：此阶段不能持总线锁（acquire_bus 期间禁止 queue_trans），
         * 本总线只有面板一个设备且推屏单线程，无竞争。 */
        err = lcd_px_device(LCD_SPI_MODE_DEFAULT, stream_hz);
        if (err != ESP_OK) {
            return err;
        }

        const uint16_t rows_per_chunk =
            (uint16_t)(LCD_CHUNK_BYTES / row_bytes);
        const uint32_t n_tx =
            ((uint32_t)h + rows_per_chunk - 1) / rows_per_chunk;

        gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 1);
        gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 0);

        uint32_t sent = 0;
        uint32_t done = 0;
        while (sent < n_tx && err == ESP_OK) {
            if (sent - done < LV_CHUNK_POOL_N) {
                /* 打包第 sent 块：sent-done < 池深保证该 buffer 上的
                 * 上一笔事务（sent-池深）已被收割，可安全复用 */
                const uint16_t r0 = (uint16_t)(sent * rows_per_chunk);
                const uint16_t nr =
                    (uint16_t)(((uint32_t)h - r0) < rows_per_chunk
                                   ? ((uint32_t)h - r0) : rows_per_chunk);
                uint8_t *dst = s_chunks[sent % LV_CHUNK_POOL_N];
                for (uint16_t r = 0; r < nr; r++) {
                    pack_be(fb + (size_t)(r0 + r) * fb_width, w,
                            dst + (size_t)r * row_bytes);
                }
                spi_transaction_t *t = &s_txns[sent % LV_CHUNK_POOL_N];
                *t = (spi_transaction_t){
                    .length    = (size_t)nr * row_bytes * 8,
                    .tx_buffer = dst,
                };
                err = spi_device_queue_trans(s_spi, t, portMAX_DELAY);
                sent++;
            } else {
                spi_transaction_t *ret;
                err = spi_device_get_trans_result(s_spi, &ret, portMAX_DELAY);
                done++;
            }
        }
        while (done < sent && err == ESP_OK) {
            spi_transaction_t *ret;
            err = spi_device_get_trans_result(s_spi, &ret, portMAX_DELAY);
            done++;
        }
        if (err != ESP_OK) {
            /* 错误清理：收割残留事务，避免污染后续命令段 */
            while (done < sent) {
                spi_transaction_t *ret;
                if (spi_device_get_trans_result(s_spi, &ret, 0) != ESP_OK) {
                    break;
                }
                done++;
            }
        }

        gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 1);
        q2 = PROF_T();
    } else {
        /* ============ 任意区域慢路径：逐行设窗口 ============
         * 历史教训：本路径当初是为修「LVGL 竖条纹」而加，后来查明条纹
         * 根因是调用方传了区域指针而驱动按整帧寻址（指针契约错位），
         * 面板回绕行为从未被证实有问题。保留逐行设窗是因为非整宽多行
         * 窗口的 0x2C 回绕行为仍未实测验证，逐行设窗不依赖该行为，
         * 且 P0 阶段脏区都是小块，性能可接受（P1 再评估是否合并路径）。 */
        uint32_t cmd_us = 0;
        uint32_t px_us  = 0;
        err = ESP_OK;
        for (uint16_t i = 0; i < h && err == ESP_OK; i++) {
            const uint16_t row = (uint16_t)(y + i);
            err = lcd_cmd_device(LCD_SPI_MODE_DEFAULT, LCD_SPI_CLK_HZ_DEFAULT);
            if (err != ESP_OK) {
                break;
            }
            int64_t r0 = PROF_T();
            spi_device_acquire_bus(s_spi, portMAX_DELAY);
            esp_err_t werr = lcd_set_window(x, row,
                                            (uint16_t)(x + w - 1), row);
            spi_device_release_bus(s_spi);
            int64_t r1 = PROF_T();
            err = werr;
            if (err != ESP_OK) {
                break;
            }

            err = lcd_px_device(LCD_SPI_MODE_DEFAULT, stream_hz);
            if (err != ESP_OK) {
                break;
            }
            spi_device_acquire_bus(s_spi, portMAX_DELAY);
            gpio_set_level((gpio_num_t)BOARD_LCD_DC_GPIO, 1);
            gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 0);
            pack_be(fb + (size_t)i * fb_width, w, s_chunk);
            spi_transaction_t t = {
                .length    = row_bytes * 8,
                .tx_buffer = s_chunk,
            };
            err = spi_device_polling_transmit(s_spi, &t);
            gpio_set_level((gpio_num_t)BOARD_LCD_CS_GPIO, 1);
            spi_device_release_bus(s_spi);
            int64_t r2 = PROF_T();
            cmd_us += (uint32_t)(r1 - r0);
            px_us  += (uint32_t)(r2 - r1);
        }
        q1 = q0 + cmd_us;
        q2 = q1 + px_us;
    }

#if LCD_FLUSH_PROF
    s_pf_cmd_us += (uint32_t)(q1 - q0);
    s_pf_px_us  += (uint32_t)(q2 - q1);
    s_pf_n++;
    lcd_pf_report();
#else
    (void)q2;   /* 关掉剖析后 q2 仅用于本段，显式忽略避免 set-but-not-used */
#endif

    return err;
}

/* ================= 推屏微基准（诊断，见 app_config.h::LCD_STREAM_BENCH） =================
 *
 * 目的：判定「把 SCLK 从 40MHz 提到 80MHz 是否真的按比例变快」。
 * 同一块 480x40（38400 B，与 LVGL 一帧的 7 块之一同尺寸）分别用三档频率
 * 各推 5 次，打印实测 us/块 与实际带宽，并给出该频率下的理论值。
 *
 * 判读：
 *   - 实测随频率近似减半  -> 时钟是真瓶颈，继续提速有意义
 *   - 三档耗时接近        -> 事务/打包/等待开销占主导，提速无用，
 *                            要改的是分块大小、pack 方式或总线占用方式
 */
#if LCD_STREAM_BENCH
void lcd_stream_bench(void)
{
    const uint16_t w = BOARD_LCD_H_RES;
    const uint16_t h = 40;
    const size_t   npx = (size_t)w * h;
    const size_t   nbytes = npx * 2;

    uint16_t *buf = heap_caps_malloc(nbytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (buf == NULL) {
        printf("[SBEN] 缓冲分配失败（需要 %u B 内部 DMA RAM）\n", (unsigned)nbytes);
        return;
    }

    /* 渐变图案：既能看出撕裂/噪点，也能暴露高低字节错序 */
    for (uint16_t y = 0; y < h; y++) {
        for (uint16_t x = 0; x < w; x++) {
            const uint16_t r = (uint16_t)((x * 31u) & 0xF8u);
            const uint16_t g = (uint16_t)((y * 6u) & 0xFCu);
            const uint16_t b = (uint16_t)((x + y) & 0x1Fu);
            buf[(size_t)y * w + x] = (uint16_t)((r << 8) | (g << 3) | (b >> 3));
        }
    }

    static const uint32_t k_freq[3] = { 40000000u, 60000000u, 80000000u };
    for (size_t i = 0; i < 3; i++) {
        /* 预热：首笔会做设备槽切换与 DMA 描述符建立，不计入均值 */
        (void)lcd_write_region(0, 0, w, h, buf, w, k_freq[i]);

        const int64_t t0 = esp_timer_get_time();
        for (int k = 0; k < 5; k++) {
            (void)lcd_write_region(0, 0, w, h, buf, w, k_freq[i]);
        }
        const int64_t us = (esp_timer_get_time() - t0) / 5;

        /* 理论值：总位数 / 频率 */
        const int64_t ideal_us = (int64_t)((double)nbytes * 8.0 * 1e6 / (double)k_freq[i]);
        const double mbps = (double)nbytes / ((double)us * 1e-6) / 1e6;

        printf("[SBEN] %2uMHz: %4" PRId64 " us/块, %.2f MB/s (理论 %" PRId64
               " us, 效率 %" PRId64 "%%)\n",
               (unsigned)(k_freq[i] / 1000000u), us, mbps, ideal_us,
               ideal_us > 0 ? (ideal_us * 100 / us) : 0);
    }

    free(buf);
}
#endif
