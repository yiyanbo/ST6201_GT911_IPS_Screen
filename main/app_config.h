/**
 * @file    app_config.h
 * @brief   L0 编译期配置：只放开关，不放任何逻辑
 *
 * 分层约定：本头可以被任意层包含（属于板级配置层），但本头
 * 不得包含项目内其他头文件，也不得定义函数/变量。
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* 1 = 用软件模拟 SPI（逐位复刻 STM32 例程），仅用于点亮诊断
 * 0 = 硬件 SPI2 + 逐字节 CS + DMA 像素流（产品路径） */
#define LCD_USE_SWSPI     0

/* 1 = 第 1 次启动故意判失败，验证「回退自检 + 自动重试」这条路径
 * （自检跑完会自动重试产品态并正常进入，不需拆线） */
#define FORCE_SELFTEST    0

/* 1 = 屏幕叠加 GNSS 授时与定位信息（顶部时钟 + 右上 HUD）
 * 0 = 只保留背景图与触摸交互，叠加层不绘制、也不屏蔽触摸 */
#define UI_SHOW_GNSS_INFO 0

/* 触摸画出的爱心从出现到完全消失的时间（毫秒）
 * 渐隐分 UI_HEART_FADE_STEPS 档，每档重绘一次 16x16 区域（约 0.1ms），
 * 因此档数越多越平滑，但单位时间重绘次数也越多 */
#define UI_HEART_FADE_MS    3000
#define UI_HEART_FADE_STEPS 12

/* BLE 设备名 —— 手机蓝牙列表里显示的名字，运行时由 ble_profile 写入 GAP
 * （不依赖 sdkconfig 的 CONFIG_BT_NIMBLE_SVC_GAP_DEVICE_NAME，改这里就生效，
 *  不用重编整个 bt 组件） */
#define BLE_DEVICE_NAME     "YYB_BT"

/* ---------- WiFi STA 凭证 ----------
 * 已迁移到 NVS（namespace "wificfg"，见 wifi_config.h）。
 * 凭证由设置界面录入：左抽屉 SETTINGS -> 扫描 AP -> 屏幕键盘输密码 -> OK。
 * 这里不再保留编译期宏，换网络不需要重新烧录。 */

/* SNTP 授时来源优先级：PPS > SNTP > GNSS（见 time_service.h） */

/* 1 = 开机启动 NavScreen 推帧服务（SoftAP + TCP 收手机整帧并上屏）
 * 注意：SoftAP 开启期间 WiFi STA（设置页联网/天气）不可用，二者 v1 互斥 */
#define APP_ENABLE_NAVSCREEN  1

/* ---------- 姿态传感器选型（P2，2026-11-20） ----------
 * 1 = ICM-42670-P（当前选型）：六轴，无片上融合，Roll/Pitch 自己算；
 *     仅 I2C0 两线（SDA=GPIO4 / SCL=GPIO5），地址 0x68（AP_AD0 接地）或 0x69
 * 0 = BNO055（历史方案，代码完整保留）：九轴 + 片上 NDOF 融合；
 *     同一组 I2C0 两线，另需 I2C-SEL/VIN/RESET/BOOT-LOAD 四个控制脚
 *
 * 两者共用 I2C0 的 GPIO4/5，只能二选一。
 * 切换只改这一处：bno055.c/.h 与 icm42670.c/.h 互斥编译，
 * 文件都留在 CMakeLists 里不动（换主控或换回 BNO055 时把本宏置 0 即可复活）。 */
#define IMU_USE_ICM42670   1

/* 1 = 开机跑倾倒判定剧本自检（7 幕合成数据，100 Hz 推进）
 *     纯计算约 20~40 ms、打印 ~10 行，不依赖 IMU 是否到货
 * 0 = 不编译剧本代码（成品固件置 0，省 flash 与启动打印） */
#define ATT_SELFTEST       0

/* ---------- core1 冻结定位实验（2026-11-26）----------
 * 11-21 的 ICM_READ_SPLIT 拆分修复烧录验证后冻结依旧（WHO_AM_I 处无声、
 * tskTouchUI 未启动、LED 卡红），证明「重复 START 死锁」不是根因。
 * 本轮二分：tskAtt 开机延迟 N 秒再碰 I2C。
 *   UI 正常点亮 -> 冻结与 I2C/ICM 路径相关
 *   依旧冻死    -> 锁定 tskDisp 队列/跨核自旋锁路径
 * 定位结论（实验1）：UI 正常、第 10s init 时冻结 → 根因锁定 I2C/ICM 路径。
 * 已定位，置 0 回归正常时序（init 由 tskAtt 启动即跑）。 */
#define ICM_INIT_DELAY_S   0

/* 实验2（2026-11-26）：reg_read 细粒度打点，把 core1 冻结钉死到具体驱动调用
 * 1 = 每次寄存器读打 [ICM] tx.../tx ok/rx.../rx done 四类标记
 *     （100Hz 轮询下会刷屏，仅定位期开启；定位后置 0）
 * 0 = 成品 */
#define ICM_BUS_PROBE      0   /* 2026-11-26 定位完成，归零 */

/* 实验3（2026-11-26）：ICM 总线改 GPIO 位模拟，绕开 esp_driver_i2c
 * 依据：实验2 打点实锤——I2C0 首个带数据事务在驱动内永久阻塞
 *（probe 纯地址事务正常、50ms 超时失效 → 死点在驱动事务/ISR 层而非电气层）
 * 1 = icm42670.c 的 reg/reg_read/probe 全走 icm42670_bitbang（SDA=4 SCL=7），
 *     GT911 的硬件 I2C1 不受影响；硬件 I2C 路径代码保留，置 0 即回退
 * 0 = 硬件 esp_driver_i2c（会复现 core1 冻结） */
#define ICM_USE_BITBANG    1

/* 实验4（2026-11-26）：A/B 对照探测——同一启动内先用硬件驱动纯地址 probe
 *（实验2 已证明 probe 事务不冻结，且纯地址事务无数据阶段、无时钟拉伸卡点），
 * 再跑位模拟 probe，两路结果同屏对比：
 *   A ACK + B NACK → 模块存活，位模拟侧电气问题（内部上拉/上升沿/时序）
 *   A NACK + B NACK → 模块/供电/接线物理问题，软件侧收工
 *   A 卡死（日志停在 probe 行）→ 推翻实验2 结论，另立案
 * 定位后置 0。 */
#define ICM_AB_PROBE       0   /* 2026-11-26 定位完成（幻影 ACK 实锤），归零 */

/* 实验5（2026-11-26）：按模块原理图映射引脚 + AD0 电平矩阵。
 * 用户看不清芯片刻字，改为软件验证：AD0(GPIO4) 由固件驱动，
 * 依次测 AD0=0/1 × 地址 0x68/0x69 四种组合。判读：
 *   仅 (AD0=0,0x68) ACK → 接线正确、通信真实，WHO_AM_I 定型号
 *   四格全 ACK → 幻影/无真实器件（重演实验4 矛盾）
 *   四格全 NACK → 该映射下无器件（接线/供电问题）
 * 定位后随 ICM_AB_PROBE 一并归档。
 *
 * 实验6（2026-11-26）：实验5 发现 GPIO4=0 时位模拟报 INVALID_STATE（SCL 拉不高
 * 或 SDA 占用），GPIO4=1 时正常 NACK —— 嫌疑：GPIO4 实际接的是 SDA/SCL 而非 AD0。
 * 故在 I2C 之前先做「软件下拉测试」：静态电平普查 + 逐脚拉低看跟随，
 * INT1 不下拉（模块 INT1 为推挽输出，避免推挽对怼）。 */
#define ICM_PINMAP_SCH     0   /* 2026-11-26 定位完成（映射定稿 board_pins.h），诊断归档 */

/* ---------- 屏幕诊断自检（2026-11-20）----------
 * 用于「屏幕不亮」时二分定位；正常出图后请两个都置 0。
 *
 * LCD_SELFTEST      1 = LVGL 启动前，直接向面板刷已知图案：
 *                       背光闪 3 次 → 纯色五连 → 四象限 → 竖/横彩带 →
 *                       1px 外框+十字 → 16 级灰阶，每步打印耗时
 *                       全程约 12~15 秒，启动会明显变慢
 * LCD_SELFTEST_LVGL 1 = 用纯色循环页替代仪表主页：
 *                       红/绿/蓝/白/黑/深灰 每 1.5s 一换，中央显示中文步号
 *
 * 组合判读：
 *   (1,0) 屏有图案        → 面板/背光/接线正常，问题在 LVGL 侧
 *         屏仍全黑        → 问题在面板/背光/接线/供电
 *   (1,1) 面板有图但 LVGL 页不动 → 断在 LVGL→面板（draw buf / flush / DMA）
 *         两级都有图    → 断在页面构建（底图 / 布局）
 */
#define LCD_SELFTEST       0
#define LCD_SELFTEST_LVGL  0

/* 1 = 每 64 次 flush 打印一行耗时拆解（[LPROF] cmd=xx px=xx us avg）
 *     用于量「窗口命令段 vs 像素流」各占多少，排查刷新瓶颈
 * 0 = 成品：计时调用被编译期折叠成 0，不打印、零串口占用 */
#define LCD_FLUSH_PROF     0

/* 1 = 页面转场打点：每次 push/pop 打印实际渲染帧数与耗时
 *     用于判断「动画卡顿是帧数不够还是时长太长」
 * 0 = 成品：不打印 */
#define UI_ROUTER_TRACE    0

/* ---------- 转场骨架动画（B 方案，2026-11-20）----------
 * 1 = 推入动画期间只滑一块纯色"骨架"：
 *       - 页内所有控件临时隐藏（落地后再显示，字不会跟着滑）
 *       - 背景抽屉瞬时让开并隐藏（不参与逐帧重绘）
 *     依据：[ROUTER] 实测 push 12.3 块/帧、pop 5.3 块/帧，两个页面内容相同，
 *     差别只在 push 时抽屉还在做 120ms 收起动画 —— 两个动画并发各自产生脏区，
 *     每帧 flush 两遍。骨架化后 push 每帧成本应回落到 pop 水平。
 * 0 = 直接滑带内容的页面（内容全程可见，但每帧要画抽屉与正文）
 *
 * pop 不骨架化：页本来就在屏上，藏内容会看到"内容先消失再滑走"。 */
#define UI_ROUTER_SKELETON 1

/* 1 = 每个任务每 5s 打印一次栈水位（[DISP]/[ATT]/[TUI]/[GNS]/[COMM] wm=，
 *     以及 [MON] 的 stack free 行）。用于按实测水位定栈大小。
 * 0 = 成品：周期性打点全部编译期消除，串口只剩一次性启动信息与错误。
 *     （[MON] 的 heap/psram 行保留，周期 60s，用于观察内存泄漏） */
#define TASK_STACK_PROBE   0

/* 1 = 渲染/推屏耗时拆解（每 5s 一行，随 [TUI] 打印）
 *     渲染侧 = lv_timer_handler 累计；推屏侧 = lcd_panel_write_region 累计。
 *     两者相加≈窗内总耗时 → 串行；远小于 → 已流水并行。
 *     用于定位「单帧 100ms 究竟卡在渲染还是 SPI 推屏」。
 * 0 = 成品：计时调用全部编译期消除 */
#define UI_PERF_PROBE      0   /* 已完成：稳态 15ms/次（烘焙前 47ms）；转场 58ms/帧（前 71ms） */

/* 1 = 开机跑一次纯渲染基准（[RPF] 一行）
 *     flush 临时换成空回调（只调 flush_ready），从而只量 LVGL 光栅化：
 *     整屏 → 去时间块 → 去底图，三级差分定位慢在哪个对象。
 *     冷启动会多花 1~2 秒，用于排查转场掉帧，成品必须置 0。 */
#define UI_RENDER_PROBE    0   /* 已取数：全=67 去pill=45 去文字=33 去底图=7 抽屉=126ms */

/* 1 = 开机跑到面板层的推屏微基准（[SBEN] 三行）
 *     同一块 480x40 区域分别用 40/60/80MHz 各推 5 次，打印 us/块 与
 *     实际带宽，用来判定「提高 SCLK 是否真的按比例变快」——
 *     若 80MHz 与 40MHz 耗时接近，说明瓶颈不在时钟而在事务开销。
 *     会在屏幕顶部 40 行画一条渐变，随后被 LVGL 覆盖。成品必须置 0。 */
#define LCD_STREAM_BENCH   0

/* ---------- 射频双开兜底（2026-11-27，用户拍板：解锁走 WiFi、蓝牙兜底） ----------
 * 硬约束：内部堆只够一个射频全功能运行（WiFi 连接态余 ~25KB < BLE 门槛 52KB）。
 * 两个开关都打开时进入"兜底交替"模式，由 radio 任务轮询驱动：
 *   WiFi 片：正常驻留（拿到 IP 就一直待着，导航推帧/授时零打断）；
 *            拿不到 IP 超过 WIFI_PROBE_MS 视为 WiFi 不可用。
 *   BLE  片：关 WiFi 开蓝牙值守解锁，片长 BT_WIN_MS 后回 WiFi 探测。
 * 单开（只开一个）不进入交替，行为与从前完全一致。
 * 参数按 20s/45s 起步实测，这里是唯一调参入口。 */
#define RADIO_FB_WIFI_PROBE_MS  20000   /* WiFi 片：无 IP 的最长逗留 */
#define RADIO_FB_BT_WIN_MS      45000   /* BLE 兜底片长（值守解锁） */

/* ---------- UI 架构切换（P0，2026-11-19） ----------
 * 1 = 新架构：LVGL 9 + 五任务骨架（tskDisp/tskAtt/tskTouchUI/tskGnss/tskComm，
 *     见 tasks_boot.c），LVGL 验证页 app_lvgl_demo
 * 0 = 旧手写 UI 路径（app_boot/app_ui 全家桶），保留可一键回退 */
#define APP_ENABLE_LVGL   1

/* ---------- P4-A OTA（2026-11-27，#36/#38 方案落地） ----------
 * 状态机/回滚/签名见 ota_service.c 头注；仅 P4-A 局域网 HTTP（无 TLS）。 */
#define OTA_ENABLE            1
#define OTA_ASSETS_ENABLE     1   /* P4-B：assets 远程资源下发（字库/底图 A/B 槽） */
#define OTA_MANIFEST_URL      "https://ota-server-356988-8-1311613385.sh.run.tcloudbase.com"  /* CloudBase 云托管（公网，TLS 由平台网关终结） */
#define OTA_POLL_PROD_MS      (6u*3600u*1000u)  /* 生产轮询 6h（实际 ±20% 抖动） */
#define OTA_TEST_MODE         0   /* 1=测试期：60s 轮询；0=生产节奏（6h±20%，UDP OTA_CHECK 可即时唤醒） */
#define OTA_AUTO_POLL         0   /* 0=手动模式：关自动轮询（含联网 60s 首查），仅设置页按钮/UDP OTA_CHECK 触发 */
#define OTA_TEST_FAIL_SELFTEST 0  /* 1=自检必失败（回滚测试专用包，勿日常开） */

/* ---------- P7 G 域定位防丢（2026-11-30，方案见 G域防丢实现方案.md） ----------
 * geo_fence（L3）三级状态机 + tskGnss 喂数据链。0 = 完全退回接线前行为。 */
#define GEO_ENABLE            1
#define GEO_NMEA_INJECT       0   /* 生产构建：UDP:9911 P_NMEA 注入关闭（P1 精确控次已验收，测试期置 1） */

/* ---------- P1 验收遥测回传（2026-11-30，测试期） ----------
 * 设备连上手机热点后，周期把一手状态快照 POST 到云端 /telemetry，
 * 助手从云端拉取做室外验收分析（拿不到串口日志时的取证通道）。
 * 生产固件置 TELEMETRY_ENABLE=0 即完全不编译、零开销。 */
#define TELEMETRY_ENABLE      1
#define TELEMETRY_PERIOD_MS   (10u*1000u)   /* 10s 一帧；室外验收取证足够 */
#define TELEMETRY_URL         "https://ota-server-356988-8-1311613385.sh.run.tcloudbase.com/telemetry"
#define TELEMETRY_TOKEN       "yyb-tlm-2026"  /* 测试期简单鉴权，非生产密钥 */

#endif /* APP_CONFIG_H */
