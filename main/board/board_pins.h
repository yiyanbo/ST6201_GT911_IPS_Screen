/**
 * @file    board_pins.h
 * @brief   ESP32-S3-N16R8 板级引脚定义（单一定义源）
 *
 * 硬件：ESP32-S3-N16R8（16MB Flash / 8MB Octal PSRAM）
 * 板载已引出：GPIO0-21、GPIO35-42、GPIO45-48
 *
 * 约束（改动前务必阅读）：
 *  - GPIO19/20         : USB D-/D+，烧录与日志，禁止他用
 *  - GPIO35/36/37      : Octal PSRAM 专用（33-37 整组），虽有焊盘但不可接外设
 *  - GPIO0             : strapping，BOOT 按键
 *  - GPIO3/45/46       : strapping，见各段注释
 *  - GPIO43/44         : console UART0，板上未引出；日志走 USB-Serial/JTAG
 *
 * 接线若有调整，只改本文件。
 */

#ifndef BOARD_PINS_H
#define BOARD_PINS_H

/* ==========================================================================
 * 1. BNO055 九轴 IMU  ——  I2C0
 *
 * ★ 选型开关：app_config.h 的 IMU_USE_ICM42670
 *   当前 = 1（ICM-42670-P），本段引脚与代码均不生效，仅为换回 BNO055 时保留。
 *   与 ICM 共用 GPIO4/5，故两套定义可并存而不冲突。
 *
 * 模块背面丝印（实为 6 脚）→ 芯片功能 → S3 引脚：
 *   TX/SDA     芯片 SDA/RXD 复用     → GPIO4   (S3 SDA / UART2 RX)
 *   RX/SCL     芯片 SCL/TXD 复用     → GPIO5   (S3 SCL / UART2 TX)
 *   I2C-SEL    协议选择 PS0          → GPIO1   (低=I2C 高=UART，软件可切)
 *   INT        数据就绪中断          → GPIO6   (输入)
 *   RESET      芯片 NRST，低有效     → GPIO7   (输出；协议重锁存靠它)
 *   BOOT-LOAD  固件升级脚            → GND     (拉高 = 进 bootloader)
 *
 * 地址：固定 0x28（7 位）。该模块无 ADDR 脚，I2C-SEL 只切协议、不改地址。
 *
 * ★ 警示 1：协议电平在上电/复位瞬间锁存。固件上电自检顺序为 I2C → 失败自动
 *           切 UART（SEL 拉高 + RESET 脉冲重锁存），两种都试，接线容错。
 *           冷插瞬间 GPIO1 尚未由 app 接管而浮空，模块可能随机锁存到 UART，
 *           自动探测可自愈；若要绝对确定可加 10k 外部下拉（SEL→GND）。
 * ★ 警示 2：BOOT-LOAD 必须确认接地（或确认模块板上已有下拉）。它被拉高时芯片
 *           停在 bootloader，现象是 I2C 全地址无应答。自检读 0x00 CHIP_ID
 *           应得到 0xA0。
 * ★ 警示 3：TX/SDA 与 RX/SCL 是 UART/I2C 复用脚，两种协议共用同一组线：
 *           I2C 模式 = GPIO4 SDA + GPIO5 SCL；UART 模式 = GPIO4 RX + GPIO5 TX。
 * ★ 警示 4：模块 VIN 若带 LDO 可接 5V，无 LDO 的裸芯片版必须 3.3V。IO 为
 *           3.3V 电平，可直连 S3，无需电平转换。
 * ========================================================================== */
#define BOARD_I2C0_PORT         0           /* I2C 控制器编号 */
#define BOARD_BNO055_SEL_GPIO   1           /* ← 模块 I2C-SEL，低=I2C 高=UART */
#define BOARD_BNO055_VIN_GPIO   2           /* ← 模块 VIN，软件受控供电（GPIO 只输出 3.3V） */
#define BOARD_BNO055_SDA_GPIO   4           /* ← 模块 TX/SDA */
#define BOARD_BNO055_SCL_GPIO   5           /* ← 模块 RX/SCL */
#define BOARD_BNO055_INT_GPIO   6           /* ← 模块 INT，数据就绪中断，输入 */
#define BOARD_BNO055_RST_GPIO   7           /* ← 模块 RESET，低有效输出 */
#define BOARD_BNO055_BOOT_GPIO  47          /* ← 模块 BOOT-LOAD，软件强制拉低
                                             *   拉高 = 停在 bootloader（只 ACK 地址、
                                             *   所有寄存器帧 NACK）。改由 GPIO 控制是
                                             *   为了消除"接到 GND 但插偏差错"的不确定性 */
#define BOARD_I2C0_FREQ_HZ      400000
#define BOARD_BNO055_ADDR       0x28        /* 7 位地址，模块无地址选择脚，固定值 */

/* ==========================================================================
 * 1b. ICM-42670-P 六轴 IMU  ——  I2C0（与 BNO055 共用同一组线，二选一）
 *
 * 选型开关：app_config.h 的 IMU_USE_ICM42670（1=ICM / 0=BNO055）
 *
 * 模块 3 信号脚（相对 BNO055 省掉 SEL/VIN/RESET/BOOT-LOAD 四个控制脚）：
 *   SDA    → GPIO4   （与 BOARD_BNO055_SDA_GPIO 同脚）
 *   SCL    → GPIO5   （与 BOARD_BNO055_SCL_GPIO 同脚）
 *   INT1   → GPIO6   （与 BOARD_BNO055_INT_GPIO 同脚；数据就绪，高有效）
 *
 * 地址：0x68（AP_AD0 接地）/ 0x69（AP_AD0 接 VDD）。固件两位自动探测。
 * WHO_AM_I(0x75) = 0x67（读不到 0x67 即选错器件或总线异常）。
 *
 * ★ 无 I2C-SEL：不存在 BNO055「上电瞬间锁存协议」的坑，上电即从机。
 * ★ 无 RESET 脚：软复位走 DEVICE_CONFIG(0x11).SOFT_RESET_CONFIG。
 * ★ 400kHz 需总线有效上拉：模块板载有则不加；裸片必须外置 2.2kΩ。
 * ★ 原 BNO055 的 GPIO1/GPIO2/GPIO7/GPIO47 在 ICM 方案下全部释放
 *   （其中 47 按设计包 07 册 §3.1 预留给屏 TE，现有实验板未接此线，暂不分配）。
 * ==========================================================================
 * ★ 2026-11-20「实测鉴定」已作废：实验4 证明硬件驱动 probe 的 ACK 是幻影
 *   （内部上拉弱、上升沿慢，任何地址都误判 ACK），该次鉴定不可信。
 * ★ 2026-11-26 改按模块原理图映射（实验5）：AD0 由 GPIO4 软件驱动，
 *   可切换 0x68/0x69，ACK 随 AD0 电平翻转 = 接线与通信真实性的双重证明。
 * ========================================================================== */
#define BOARD_ICM42670_SDA_GPIO  1        /* 原理图：SDA -> GPIO1 */
#define BOARD_ICM42670_SCL_GPIO  5        /* 原理图：SCL -> GPIO5 */
#define BOARD_ICM42670_AD0_GPIO  4        /* 原理图：AD0 -> GPIO4（软件定址） */
#define BOARD_ICM42670_CS_GPIO   7        /* 原理图：CS  -> GPIO7；I2C 模式必须保持高 */
#define BOARD_ICM42670_INT_GPIO  6        /* 原理图：INT1 -> GPIO6 */
#define BOARD_ICM42670_ADDR      0x68       /* AP_AD0 = GND */
#define BOARD_ICM42670_ADDR_ALT  0x69       /* AP_AD0 = VDD */
#define BOARD_ICM42670_WHO_AM_I  0x67        /* 若读到 0x47 = ICM-42688-P（另案适配）*/

/* ==========================================================================
 * 2. GT911 电容触摸  ——  I2C1（独立总线，不与 BNO055 共用）
 *    注意：I2C 地址(0x5D/0x14)由上电时 INT/RST 电平时序决定，
 *          故 RST 与 INT 必须接 GPIO，不能省。
 * ========================================================================== */
#define BOARD_I2C1_PORT         1
#define BOARD_GT911_SDA_GPIO    8
#define BOARD_GT911_SCL_GPIO    9
#define BOARD_GT911_INT_GPIO    15          /* 中断输入 + 上电地址选择（需输出后切输入） */
#define BOARD_GT911_RST_GPIO    16          /* 复位输出 */
#define BOARD_I2C1_FREQ_HZ      400000
#define BOARD_GT911_ADDR        0x5D        /* 7 位地址（备选 0x14） */

/* ==========================================================================
 * 3. 4.3 寸屏幕控制板（ST6201 / ST7701 类命令集）  ——  SPI2 (FSPI)
 *    通信模型：0x2A 列 / 0x2B 行 / 0x2C 写显存，单向无 MISO
 * ========================================================================== */
#define BOARD_LCD_SPI_HOST      SPI2_HOST
#define BOARD_LCD_CS_GPIO       10          /* CSX  片选 */
#define BOARD_LCD_MOSI_GPIO     11          /* SDA  SPI 数据（单向） */
#define BOARD_LCD_SCLK_GPIO     12          /* WRX  SPI 时钟 */
#define BOARD_LCD_DC_GPIO       13          /* DCX  命令(0)/数据(1) */
#define BOARD_LCD_RST_GPIO      14          /* RESET 硬复位 */
#define BOARD_LCD_BLK_GPIO      21          /* BLK  背光，用 LEDC PWM 调光 */
#define BOARD_LCD_SPI_FREQ_HZ   (80 * 1000 * 1000)  /* 像素流上限；命令阶段走 10MHz */
#define BOARD_LCD_H_RES         480
#define BOARD_LCD_V_RES         272
#define BOARD_LCD_BITS_PER_PIXEL 16         /* RGB565 */

/* ==========================================================================
 * 4. ATGM336H-5N31 GNSS  ——  UART1
 * ========================================================================== */
#define BOARD_GNSS_UART_PORT    1
#define BOARD_GNSS_RX_GPIO      17          /* 接模块 TX，S3 收 NMEA */
#define BOARD_GNSS_TX_GPIO      18          /* 接模块 RX，S3 发配置 */
#define BOARD_GNSS_PPS_GPIO     38          /* 秒脉冲输入，时间同步用 */
#define BOARD_GNSS_BAUDRATE     9600

/* ==========================================================================
 * 5. 板载 WS2812B RGB 指示灯  ——  RMT
 * ========================================================================== */
#define BOARD_WS2812_GPIO       48
#define BOARD_WS2812_LED_NUM    1

/* ==========================================================================
 * 6. 保留 / 禁用 / 空闲（仅供接线核对，勿在此定义外设）
 *
 *   保留   : GPIO0  (BOOT 按键, strapping)
 *            GPIO19 GPIO20  (USB D-/D+)
 *            GPIO48 (板载 WS2812B)
 *   禁用   : GPIO35 GPIO36 GPIO37  (Octal PSRAM)
 *   避开   : GPIO3  (strapping, JTAG 源选择)
 *            GPIO45 (strapping, VDD_SPI 电压选择)
 *   可扩展 : GPIO1 GPIO2 GPIO39 GPIO40 GPIO41 GPIO42 GPIO47  (完全自由)
 *            GPIO46 (strapping，仅建议作输入，内部上拉，勿常低)
 * ========================================================================== */

#endif /* BOARD_PINS_H */
