/**
 * @file    lcd_st6201.h
 * @brief   ST6201 (ST7701 家族) 480x272 IPS 屏驱动 —— SPI 接口
 *
 * 移植自 example/STM32F103C8T6_SPI 例程，仅保留其可用资产：
 *   - 99 条初始化寄存器序列（表驱动，见 lcd_st6201_init_table.h）
 *   - 0x2A 列 / 0x2B 行 / 0x2C 写显存 的窗口写入模型
 *   - RGB565 大端像素格式
 * 软模拟 SPI 位操作层整体丢弃，改用硬件 SPI2 + DMA。
 *
 * 接线（见 board_pins.h）：
 *   CSX->GPIO10  SDA->GPIO11  WRX->GPIO12  DCX->GPIO13  RESET->GPIO14  BLK->GPIO21
 */
#ifndef LCD_ST6201_H
#define LCD_ST6201_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* ---------- RGB565 颜色宏（与例程 lcd.h 取值一致） ---------- */
#define LCD_RGB565(r, g, b)  ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xF8) >> 3)))

#define LCD_BLACK   0x0000
#define LCD_WHITE   0xFFFF
#define LCD_RED     0xF800
#define LCD_GREEN   0x07E0
#define LCD_BLUE    0x001F
#define LCD_YELLOW  0xFFE0
#define LCD_CYAN    0x07FF
#define LCD_MAGENTA 0xF81F
#define LCD_GRAY    0x8410

/* ---------- 默认 SPI 参数 ----------
 * 模式推导（2026-11-03 修正）：
 *   例程 LCD_Writ_Bus 每个 bit 都是「SCLK 拉低 → 设置 MOSI → SCLK 拉高」，
 *   数据在 SCLK 低电平期间建立、由上升沿被屏采样，即 CPOL=0 / CPHA=0 = Mode 0。
 *   早前认为"字节末尾 SCLK 停在高电平 => CPOL=1 => Mode 3"是错的：
 *   CPOL 定义的是 CS 无效时的空闲电平，而下一字节开头会立刻把 SCLK 拉低，
 *   字节末尾的高电平并不构成空闲态。软 SPI 复刻版按 Mode 0 时序工作正常，
 *   已在实物上验证通过，故此处以 Mode 0 为准。
 * 频率：1MHz 提高到 10MHz（2026-11-14）。
 *   依据 [LPROF] 实测：11 字节窗口命令 @1MHz 耗时 319us，其中 8us/字节
 *   是时钟本身、13us/字节是逐字节事务的软件开销。1MHz 下时钟白占 88us，
 *   纯属浪费 —— ST6201 的 8b_SPI 写周期 min 100ns，10MHz 即 100ns/bit，
 *   正好卡在规格上；参数阶段不变，仍是逐字节独立 CS。
 *   若出现花屏/初始化失败，先回退到 5MHz 再排查。 */
#define LCD_SPI_MODE_DEFAULT     0
#define LCD_SPI_CLK_HZ_DEFAULT   (10 * 1000 * 1000)

/* ---------- 像素流时钟（0x2C 之后的显存连发） ----------
 * 窗口命令阶段走 10MHz 逐字节 CS（逐字节独立 CS 是已验证的硬性要求），像素流可提速。
 * 40MHz 实测整帧 55ms（理论纯时钟 52.2ms）；80MHz 是 ESP32-S3 SPI 主控上限
 * （APB 80MHz 一分频），理论整帧 26.1ms，可靠性需实物验证。
 * 注意：与 board_pins.h 的 BOARD_LCD_SPI_FREQ_HZ 保持一致。 */
#define LCD_STREAM_HZ_DEFAULT    (80 * 1000 * 1000)

/**
 * @brief 初始化屏幕：GPIO / SPI2 / LEDC 背光 / 面板寄存器
 *
 * 完成后屏幕为全黑状态，背光仍关闭（需调用 lcd_backlight_set 打开）。
 * 之所以延后开背光，是因为例程在寄存器配置前就点亮背光，上电瞬间会白闪。
 *
 * @return ESP_OK 成功
 */
esp_err_t lcd_init(void);

/**
 * @brief 重新配置 SPI 参数并重跑面板初始化（硬件只初始化一次，可反复调用）
 *
 * 用于排查 SPI 模式/频率不匹配：无需重新烧录即可遍历各种组合。
 * 内部会先关背光、重新挂载 SPI 设备、硬件复位、再跑 99 条初始化表。
 *
 * @param spi_mode  0~3
 * @param freq_hz   SCLK 频率
 */
esp_err_t lcd_reinit(uint8_t spi_mode, uint32_t freq_hz);

/**
 * @brief 信号自检：用万用表/示波器逐根确认 SPI 与复位信号是否真的到达模块
 *
 * 依次输出：RESET 慢速方波(3 轮) -> DCX 慢速方波(3 轮)
 *           -> SCLK/MOSI 连续 0xAA/0x55 @500kHz，DCX=0 六秒
 *           -> 同上但 DCX=1 六秒
 *
 * 目的：把难以触发的一次性初始化脉冲，变成稳定的可测量信号。
 */
void lcd_signal_test(void);

/**
 * @brief 设置绘图窗口（含端点，内部直接映射 0x2A/0x2B/0x2C）
 *
 * 注意与例程 LCD_Fill 的区别：例程的 xend/yend 是开区间，调用前自己减了 1。
 * 本函数是闭区间，语义更直观，不易踩坑。
 */
esp_err_t lcd_set_window(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2);

/**
 * @brief 全屏填充单一颜色
 * @param color RGB565，例如 LCD_RED
 */
esp_err_t lcd_fill(uint16_t color);

/**
 * @brief 【DMA 实验路径】全屏填充：像素流 CS 全程拉低 + 大块 DMA 连发
 *
 * 窗口命令固定 1MHz 逐字节 CS（已验证的硬性要求），仅像素流提速。
 * 若屏不接受连续 CS 的像素流，画面不会更新（保持上一帧）。
 *
 * @param color     RGB565 颜色
 * @param stream_hz 像素流阶段 SCLK 频率，例如 1MHz 或 40MHz
 * @return ESP_OK 成功（注意：返回 OK 不代表屏真的画了，需肉眼确认）
 */
esp_err_t lcd_fill_stream(uint16_t color, uint32_t stream_hz);

/**
 * @brief 【DMA 路径】整帧一次性发送：整幅画面同时绘出（@40MHz 约 55ms）
 *
 * 像素内容由调用方提供（任意图案），窗口命令固定 1MHz 逐字节 CS，
 * 像素流 CS 全程拉低 + 大块 DMA 连发。
 *
 * @param frame     整帧像素数组（主机字节序 RGB565，H_RES*V_RES 个，
 *                  建议 PSRAM；函数内部转大端）
 * @param npix      像素总数（必须 >= H_RES*V_RES）
 * @param stream_hz 像素流阶段 SCLK 频率
 */
esp_err_t lcd_write_frame_stream(const uint16_t *frame, size_t npix, uint32_t stream_hz);

/**
 * @brief 【局部刷新】发送帧缓冲中任意矩形区域
 *
 * 帧缓冲为整帧行优先布局，区域各行内存不连续，驱动内部逐行打包攒块后
 * DMA 连发（窗口命令 1MHz 逐字节 CS，像素流 CS 全程拉低）。
 * 区域超出屏幕范围会被自动裁剪。
 *
 * @param x / y / w / h 屏幕坐标目标区域
 * @param fb            帧缓冲指针（主机字节序 RGB565）
 * @param fb_width      帧缓冲行宽
 * @param stream_hz     像素流阶段 SCLK 频率
 */
esp_err_t lcd_write_region(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                           const uint16_t *fb, uint16_t fb_width, uint32_t stream_hz);

/**
 * @brief 向当前窗口连续写入像素数据
 * @param pixels RGB565 数组（主机字节序，函数内部负责转大端）
 * @param count  像素个数
 */
esp_err_t lcd_write_pixels(const uint16_t *pixels, size_t count);

/**
 * @brief 背光亮度
 * @param percent 0=灭，非 0=亮（P1 阶段为开关控制，PWM 调光点亮后再启用）
 */
esp_err_t lcd_backlight_set(uint8_t percent);

/**
 * @brief 关闭背光（调试时用于判断"黑屏"是背光问题还是初始化问题）
 */
static inline esp_err_t lcd_backlight_off(void) { return lcd_backlight_set(0); }

/**
 * @brief 背光闪烁自检：连续亮灭若干次，用于肉眼判断背光回路是否通
 *
 * 必须在 lcd_init() 之前调用（此时面板未初始化，屏幕全黑，
 * 唯一可见的现象就是背光本身）。若完全看不到亮暗变化，
 * 说明是供电 / BLK 接线问题，与面板初始化无关。
 *
 * @param cycles 闪烁次数
 */
void lcd_backlight_blink(int cycles);

/**
 * @brief 读回本次初始化实际发送的寄存器条数（自检用）
 */
uint32_t lcd_init_cmd_count(void);

/**
 * @brief 推屏微基准（诊断，编译开关 app_config.h::LCD_STREAM_BENCH）
 *
 * 把同一块 480x40 区域分别用 40/60/80MHz 各推 5 次，打印 us/块 与实际带宽。
 * 用于判定「提高 SCLK 是否真的按比例变快」，由 lcd_init() 末尾自动调用。
 * 会在屏幕顶部 40 行画一条渐变，随后被上层覆盖。
 */
void lcd_stream_bench(void);

#endif /* LCD_ST6201_H */
