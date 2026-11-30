/**
 * @file    tasks_boot.c
 * @brief   L5 应用层：五任务骨架实现（设计包 06§1.1 总表 + 06§1.6 优先级映射）
 *
 * 优先级映射陷阱（06§1.6）：逻辑排名 1~5（越小越重要）→ FreeRTOS uxPriority
 * 22/20/18/16/14（越大越优先）。tskDisp 不给 24 的原因：压住 WiFi 任务(23)
 * 会让 DHCP/重连超时；显示实时性靠 DMA 不靠抢 CPU。
 *
 * P0 骨架说明：
 *   - tskTouchUI 栈为 8192B，偏离 06§1.3 的 3072B：LVGL 渲染路径实测栈消耗
 *     远超 3K（社区经验 6~12K），先按 8K 起步，P1 实测 watermark 后要么缩回
 *     （给 06 册提修正案）要么定档。其余四任务严格按 06§1.3。
 *   - 旧 GNSS 解析任务（gnss_atgm336h 自带）继续运行，tskGnss 为占位骨架，
 *     P3 时把 NMEA 链路迁进来后退役旧任务。
 *   - 每任务每 30s 打一条 watermark（P0 专用诊断，P6 前清理）。
 */
#include <stdio.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "lvgl.h"
#include "app_config.h"
#include "ipc_bus.h"
#include "lvgl_port.h"
#include "app_lvgl_demo.h"
#include "page_main.h"
#include "app_alarm.h"
#include "app_unlock_ui.h"
#include "app_ota_ui.h"
#include "lcd_page_selftest.h"
#include "icm42670.h"
#include "board_pins.h"
#include "attitude.h"
#include "gnss_atgm336h.h"      /* P7：板级 fix 快照（L2，只读） */
#include "geo_fence.h"          /* P7：L3 防丢状态机（feed 传值，不反调 L2） */
#include "tasks_boot.h"

/* ---- 设计参数（06§1.1/1.6） ---- */
#define T_DISP_PRIO     22
#define T_ATT_PRIO      20
#define T_TOUCHUI_PRIO  18
#define T_GNSS_PRIO     16
#define T_COMM_PRIO     14

#define T_DISP_STACK    4096        /* 06§1.3 */
#define T_ATT_STACK     6144        /* 偏差：设计 2048，含剧本自检的 printf 峰值 */
#define T_TOUCHUI_STACK 8192        /* 偏差：设计 3072，LVGL 渲染实测后定档 */
#define T_GNSS_STACK    2048
#define T_COMM_STACK    8192        /* 06§1.3：mbedTLS 握手 6.5~7.5K */

#define WATERMARK_PERIOD_MS 30000   /* P0 诊断：每 30s 一条 */

/* ---- UI 冻结自诊断：心跳与句柄（见 tasks_boot.h 注释） ---- */
volatile uint32_t g_hb_disp    = 0;
volatile uint32_t g_hb_touchui = 0;
volatile uint32_t g_hb_att     = 0;
TaskHandle_t g_task_disp    = NULL;
TaskHandle_t g_task_touchui = NULL;
TaskHandle_t g_task_att     = NULL;
TaskHandle_t g_task_gnss    = NULL;
TaskHandle_t g_task_comm    = NULL;

/* ================= tskDisp：显示（逻辑优先级 1） =================
 * P1：qDispFlush 消费者——推屏 + flush_ready 释放缓冲，与 tskTouchUI
 * 渲染并行（渲染下一缓冲的同时推上一缓冲）。
 * TE：硬件未引出（board_pins 无 TE 脚），按设计包 D-08 降级模式运行。
 * semDmaDone：推屏已在驱动内改为 queue_trans 流水线（P1-2），完成检测走
 * spi_device_get_trans_result（驱动内部即 ISR→task 唤醒，语义等价于等
 * 信号量）。待 P5 整帧管线需要「推屏期间做别的事」时，再切换为
 * post_cb ISR give 本信号量，暂不消费。 */
static void tsk_disp(void *arg)
{
    (void)arg;
    ipc_bus_t *ipc = ipc_bus();
    ipc_disp_flush_t msg;
    bool first_done = false;
#if TASK_STACK_PROBE
    uint32_t n = 0;
    int64_t next_wm = 0;
#endif
#if UI_PERF_PROBE
    int64_t next_prf = 0;
#endif

    printf("[DISP] async flush worker up prio=%d core=%d\n",
           T_DISP_PRIO, xPortGetCoreID());
    /* 冻结定位实验：一次性标记。若此行打印但 WDT 回溯仍停在
       tasks_boot.c 的 xQueueReceive，则实锤冻死在首次收队列 */
    printf("[DISP] before first receive (freeze probe)\n");
    uint32_t flood_n = 0;
    int64_t  flood_t0 = esp_timer_get_time() / 1000;
    for (;;) {
        g_hb_disp++;                    /* UI 心跳：MON 巡检增量 */
        /* 不丢策略（06§2.2）：flush 满时等，永不丢失 */
        if (xQueueReceive(ipc->q_disp_flush, &msg, pdMS_TO_TICKS(200)) == pdTRUE) {
            flood_n++;
            if (flood_n >= 100) {
                int64_t now_ms = esp_timer_get_time() / 1000;
                printf("[DISP] FLOOD %u flush / %lld ms\n",
                       (unsigned)flood_n, (long long)(now_ms - flood_t0));
                flood_n = 0;
                flood_t0 = now_ms;
            }
            const void *px = lvgl_port_draw_buf(msg.buf_idx);
            if (px != NULL) {
                lv_area_t a;
                a.x1 = msg.x1; a.y1 = msg.y1;
                a.x2 = msg.x2; a.y2 = msg.y2;
                (void)lvgl_port_push_area(&a, px);
                lvgl_port_note_first_flush();   /* OTA 自检「屏 ACK」判据（#38） */
            }
            /* 释放缓冲给渲染方（LVGL 官方 port 同款跨任务用法） */
            lv_display_t *disp = lvgl_port_display();
            if (disp != NULL) {
                lv_display_flush_ready(disp);
            }
            if (!first_done) {          /* P1 验收：首屏时延（诊断，P6 前清） */
                int64_t dt = esp_timer_get_time() - lvgl_port_ready_ts_us();
                printf("[DISP] first flush done, +%lld ms since port ready\n",
                       (long long)(dt / 1000));
                first_done = true;
            }
#if TASK_STACK_PROBE
            n++;
#endif
        }
#if TASK_STACK_PROBE || UI_PERF_PROBE
        int64_t now = esp_timer_get_time() / 1000;
#endif
#if TASK_STACK_PROBE
        if (now >= next_wm) {
            printf("[DISP] flush_n=%" PRIu32 " wm=%" PRIu32 "\n",
                   n, (uint32_t)uxTaskGetStackHighWaterMark(NULL));
            next_wm = now + WATERMARK_PERIOD_MS;
        }
#endif
#if UI_PERF_PROBE
        if (now >= next_prf) {
            int64_t r = 0, p = 0;
            uint32_t c = 0;
            lvgl_port_perf_take(&r, &p, &c);
            printf("[PRF ] render=%lldms push=%lldms chunks=%u\n",
                   (long long)(r / 1000), (long long)(p / 1000), (unsigned)c);
            next_prf = now + 5000;
        }
#endif
    }
}

/* ================= tskAtt：姿态（逻辑优先级 2） =================
 * P2a：ICM-42670-P 轮询 100 Hz → attitude 三条件判定 → IPC / 事件组
 *
 * 为什么先轮询不用 INT1：本阶段要验证的是「数据对不对 + 判定对不对」，
 * 中断只省 CPU，不改变结果；等数据链路稳定后再切 INT1（P2b）。
 * 100 Hz 轮询经 I2C 400 kHz 读 14 字节约 0.4 ms，占用 <5% CPU。
 *
 * 降级策略：模块未接/未到货时初始化失败，任务空转而非崩溃，
 * 其余四任务与 UI 照常启动。
 */
static void tsk_att(void *arg)
{
    (void)arg;
    printf("[ATT ] start prio=%d core=%d stack=%d\n",
           T_ATT_PRIO, xPortGetCoreID(), T_ATT_STACK);

#if ATT_SELFTEST
    /* 纯计算剧本，先验证判定逻辑，与硬件是否到货无关 */
    attitude_selftest();
#endif

    attitude_init();

#if ICM_INIT_DELAY_S > 0
    /* 冻结定位实验：延迟再碰 I2C，给 tskTouchUI/LVGL 留出先跑起来的窗口 */
    printf("[ATT ] delaying icm42670_init %ds (freeze experiment)\n", ICM_INIT_DELAY_S);
    vTaskDelay(pdMS_TO_TICKS(ICM_INIT_DELAY_S * 1000));
#endif

    esp_err_t err = icm42670_init();
    for (int retry = 1; err != ESP_OK && retry <= 3; retry++) {
        printf("[ATT ] icm42670_init 失败(%s)，重试 %d/3\n",
               esp_err_to_name(err), retry);
        vTaskDelay(pdMS_TO_TICKS(500));
        err = icm42670_init();
    }
    if (err != ESP_OK) {
        printf("[ATT ] ICM-42670-P 未就绪，姿态任务空转（接上模块后复位即可）\n");
        /* 排障 1：全总线扫描，看总线上有没有任何器件 */
        if (icm42670_scan() == 0) {
            /* 排障 2：穷举 GPIO1/4/5/7 的引脚功能映射（INT1=GPIO6 已确认） */
            icm42670_pin_autodetect();
        }
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }

    icm42670_selftest();

    const float k_acc = icm42670_acc_lsb_per_g();
    const float k_gyr = icm42670_gyr_lsb_per_dps();
    ipc_bus_t  *bus   = ipc_bus();

    uint8_t  last_state = ATT_STATE_IDLE;
    uint32_t read_err   = 0;
    uint32_t n_sample   = 0;
#if TASK_STACK_PROBE
    int64_t  next_wm    = esp_timer_get_time() / 1000 + WATERMARK_PERIOD_MS;
#endif

    TickType_t       last_wake = xTaskGetTickCount();
    const TickType_t period    = pdMS_TO_TICKS(10);   /* CONFIG_FREERTOS_HZ=100 */

    for (;;) {
        g_hb_att++;                     /* UI 心跳：MON 巡检增量 */
        icm42670_raw_t raw;
        esp_err_t rerr = icm42670_read(&raw);

        if (rerr == ESP_OK) {
            const float acc[3] = { (float)raw.ax / k_acc,
                                   (float)raw.ay / k_acc,
                                   (float)raw.az / k_acc };
            const float gyr[3] = { (float)raw.gx / k_gyr,
                                   (float)raw.gy / k_gyr,
                                   (float)raw.gz / k_gyr };

            attitude_feed(acc, gyr, raw.ts_ms);

            attitude_state_t st;
            attitude_get(&st);

            if (st.state != last_state) {
                printf("[ATT ] state %d -> %d  dRoll=%+.1f dPitch=%+.1f w=%.1f dps\n",
                       last_state, st.state, st.d_roll_deg, st.d_pitch_deg,
                       st.gyro_abs_dps);
                if (bus != NULL) {
                    if (st.state == ATT_STATE_CONFIRMED) {
                        xEventGroupSetBits(bus->eg_alarm, IPC_ALARM_TIPOVER);
                    } else if (last_state == ATT_STATE_CONFIRMED &&
                               st.state == ATT_STATE_IDLE) {
                        /* 恢复：角度回落至阈值下并保持 recover_hold_ms，
                         * 告警位随之解除（UI 只读，生命周期归生产端） */
                        xEventGroupClearBits(bus->eg_alarm, IPC_ALARM_TIPOVER);
                        printf("[ATT ] 倾倒恢复，告警解除\n");
                    }
                }
                last_state = st.state;
            }

            /* 100 Hz 采样、10 Hz 推送：UI 用不到 100 Hz，省 IPC 与队列踢旧 */
            if ((++n_sample % 10u) == 0u && bus != NULL) {
                ipc_imu_sample_t s = { st.roll_deg, st.pitch_deg, st.yaw_deg };
                if (xQueueSend(bus->q_imu_sample, &s, 0) != pdTRUE) {
                    ipc_imu_sample_t drop;
                    (void)xQueueReceive(bus->q_imu_sample, &drop, 0);
                    (void)xQueueSend(bus->q_imu_sample, &s, 0);
                }
            }
        } else {
            read_err++;
            if ((read_err % 100u) == 1u) {
                printf("[ATT ] 读取失败 %s（累计 %" PRIu32 "）\n",
                       esp_err_to_name(rerr), read_err);
            }
        }

#if TASK_STACK_PROBE
        int64_t now = esp_timer_get_time() / 1000;
        if (now >= next_wm) {
            printf("[ATT ] wm=%" PRIu32 " state=%d samples=%" PRIu32
                   " err=%" PRIu32 "\n",
                   (uint32_t)uxTaskGetStackHighWaterMark(NULL), last_state,
                   n_sample, read_err);
            next_wm = now + WATERMARK_PERIOD_MS;
        }
#endif

        vTaskDelayUntil(&last_wake, period);
    }
}

/* ================= tskTouchUI：触摸与 UI（逻辑优先级 3） =================
 * P0：本任务即 LVGL 渲染任务——init + demo 页 + lv_timer_handler 循环。
 * 映射说明：设计 06§1.1 中本任务职责含"注册 LVGL 输入设备、UI 事件分发"，
 * 渲染循环按 qDispFlush 的生产者侧契约应属本任务（flush 回调投递），P1 校准 */
static void tsk_touchui(void *arg)
{
    (void)arg;
    printf("[TUI ] starting LVGL port prio=%d core=%d\n",
           T_TOUCHUI_PRIO, xPortGetCoreID());

    esp_err_t err = lvgl_port_init();       /* 面板 + GT911 + LVGL 显示/缓冲 */
    if (err != ESP_OK) {
        printf("[TUI ] lvgl_port_init FAILED: %s\n", esp_err_to_name(err));
        vTaskDelay(portMAX_DELAY);
    }
    err = lvgl_port_indev_init();           /* touch_input -> lv_indev */
    if (err != ESP_OK) {
        printf("[TUI ] lvgl_port_indev_init FAILED (触摸不可用): %s\n",
               esp_err_to_name(err));
        /* 不退出：显示仍可用 */
    }

#if LCD_SELFTEST_LVGL
    lcd_page_selftest_build();              /* 诊断：纯色循环页，替代正式主页 */
#else
    page_main_build();                      /* A2 正式主页（底图 + 时间 + 左右抽屉） */
    app_alarm_init();                       /* 倾倒告警横幅（lv_layer_top，任意页面之上） */
    app_unlock_ui_init();                   /* WiFi 解锁成功提示横幅（绿色，3s 自动消失） */
    app_ota_ui_init();                      /* OTA 进度页 + 结果横幅（P4-A） */
#if UI_RENDER_PROBE
    page_main_render_bench();               /* 诊断：纯渲染基准，定位掉帧来源 */
#endif
#endif

#if TASK_STACK_PROBE
    int64_t next_wm = 0;
#endif
    for (;;) {
        g_hb_touchui++;                 /* UI 心跳：MON 巡检增量 */
        uint32_t idle_ms = lvgl_port_timer_step();   /* 内部已 vTaskDelay */
#if TASK_STACK_PROBE
        int64_t now = esp_timer_get_time() / 1000;
        if (now >= next_wm) {
            printf("[TUI ] wm=%" PRIu32 " flush_fps_last=%" PRIu32 "\n",
                   (uint32_t)uxTaskGetStackHighWaterMark(NULL),
                   lvgl_port_fps_last());
            next_wm = now + WATERMARK_PERIOD_MS;
        }
#endif
        (void)idle_ms;
    }
}

/* ================= tskGnss：定位解析（逻辑优先级 4） =================
 * P7：真实数据链上线——1Hz 拉板级快照 → 转 L3 geo_fix_t 喂防丢状态机，
 * 并覆盖式发布 48B ipc_gnss_fix_t 到 q_gnss_fix（UI 数据源）。
 * 旧 gnss 接收任务（gnss_atgm336h 自带）继续负责 UART 收包与解析。 */
static void tsk_gnss(void *arg)
{
    (void)arg;
#if TASK_STACK_PROBE
    int64_t next_wm = 0;
#endif
    ipc_bus_t *ipc = ipc_bus();

#if GEO_ENABLE
    /* geo_fence_init：读 NVS 恢复设防意图。ipc_bus_init 在任务创建前已就绪 */
    if (geo_fence_init() == ESP_OK) {
        printf("[GNS ] geo_fence ready (radius=%.0fm, sats>=%d hdop<=%.1f)\n",
               geo_fence_radius_m(), GEO_SATS_MIN, (double)GEO_HDOP_MAX);
    } else {
        printf("[GNS ] geo_fence init FAIL（防丢功能停用，定位链继续）\n");
    }
#endif

    printf("[GNS ] link up prio=%d 1Hz (旧 gnss 任务仍负责 UART 收包)\n",
           T_GNSS_PRIO);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
#if GEO_ENABLE
        gnss_fix_t fix;
        gnss_get_fix(&fix);
        geo_fix_t gf = {
            .has_fix   = fix.fix_valid,
            .lat       = fix.lat,
            .lon       = fix.lon,
            .sats      = fix.sats_used,
            .hdop      = fix.hdop,
            .speed_mps = fix.speed_mps,
            .ts_ms     = (uint32_t)(esp_timer_get_time() / 1000ULL),
        };
        geo_fence_feed(&gf);

        /* 48B IPC 契约（06§2.1）：q_gnss_fix 深度 1 覆盖式，只作 UI 数据源，
         * 不作状态机输入（状态机走 feed 传值，分层纪律）。 */
        if (ipc != NULL && ipc->q_gnss_fix != NULL) {
            ipc_gnss_fix_t q = { 0 };
            q.lat        = fix.lat;
            q.lon        = fix.lon;
            q.alt_m      = fix.alt;
            q.speed_mps  = fix.speed_mps;
            q.course_deg = fix.course_deg;
            q.sats       = (uint8_t)fix.sats_used;
            q.fix        = fix.fix_valid ? 3 : 0;   /* 板级无 2D/3D 区分，有效即 3 */
            q.month      = (uint8_t)fix.utc_mon;
            q.day        = (uint8_t)fix.utc_day;
            q.hour       = (uint8_t)fix.utc_hour;
            q.min        = (uint8_t)fix.utc_min;
            q.sec        = (uint8_t)fix.utc_sec;
            q.year       = (uint16_t)fix.utc_year;
            q.ts_ms      = gf.ts_ms;
            (void)xQueueOverwrite(ipc->q_gnss_fix, &q);
        }
#endif
#if TASK_STACK_PROBE
        int64_t now = esp_timer_get_time() / 1000;
        if (now >= next_wm) {
            printf("[GNS ] wm=%" PRIu32 "\n",
                   (uint32_t)uxTaskGetStackHighWaterMark(NULL));
            next_wm = now + WATERMARK_PERIOD_MS;
        }
#endif
    }
}

/* ================= tskComm：通信与服务（逻辑优先级 5） =================
 * P0：占位骨架；P4 填 NVS 聚合写 / OTA 状态机 / 低功耗管理 */
static void tsk_comm(void *arg)
{
    (void)arg;
    ipc_bus_t *ipc = ipc_bus();
    ipc_nvs_write_t nv;
#if TASK_STACK_PROBE
    int64_t next_wm = 0;
#endif

    printf("[COMM] skeleton up prio=%d core=%d\n", T_COMM_PRIO, xPortGetCoreID());
    for (;;) {
        /* 两个来源都要响应：100ms 轮询占位，P4 换事件组/队列组 */
        if (xQueueReceive(ipc->q_nvs_write, &nv, pdMS_TO_TICKS(100)) == pdTRUE) {
            printf("[COMM] nvs wr key=%" PRIu32 " (P4 实现)\n", nv.key);
        }
        /* q_ota_state 不在此消费：q_ota_state 唯一消费者是 app_ota_ui，
         * 这里若 xQueueReceive 会与 UI 抢消息（1.0.19 实测：NOWIFI/UPTODATE
         * 横幅被 COMM 偷走打印后丢弃，UI 永远收不到）。状态打印改由
         * ota_service.publish() 自带。 */
#if TASK_STACK_PROBE
        int64_t now = esp_timer_get_time() / 1000;
        if (now >= next_wm) {
            printf("[COMM] wm=%" PRIu32 "\n",
                   (uint32_t)uxTaskGetStackHighWaterMark(NULL));
            next_wm = now + WATERMARK_PERIOD_MS;
        }
#endif
    }
}

/* ================= 启动 ================= */

esp_err_t tasks_boot_start(void)
{
    static bool s_started;
    if (s_started) {
        return ESP_OK;
    }
    if (ipc_bus() == NULL && ipc_bus_init() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 实验4 加固（2026-11-26）：ICM 在模块上电瞬间锁存接口模式，
     * CS 浮空可能被锁成 SPI 模式。任务创建前就拉高，保证用户此后
     * 任何一次模块断电重上都锁进 I2C 模式。 */
#if IMU_USE_ICM42670
    icm42670_cs_early_high();
    printf("[TBOOT] ICM CS(GPIO%d) 提前拉高（接口模式锁存保障）\n",
           BOARD_ICM42670_CS_GPIO);
#endif

    BaseType_t ok = pdPASS;
    ok &= xTaskCreatePinnedToCore(tsk_disp,    "tskDisp",   T_DISP_STACK,
                                  NULL, T_DISP_PRIO,    &g_task_disp,    1);
    ok &= xTaskCreatePinnedToCore(tsk_att,     "tskAtt",    T_ATT_STACK,
                                  NULL, T_ATT_PRIO,     &g_task_att,     1);
    ok &= xTaskCreatePinnedToCore(tsk_touchui, "tskTouchUI", T_TOUCHUI_STACK,
                                  NULL, T_TOUCHUI_PRIO, &g_task_touchui, 1);
    ok &= xTaskCreatePinnedToCore(tsk_gnss,    "tskGnss",   T_GNSS_STACK,
                                  NULL, T_GNSS_PRIO,    &g_task_gnss,    tskNO_AFFINITY);
    ok &= xTaskCreatePinnedToCore(tsk_comm,    "tskComm",   T_COMM_STACK,
                                  NULL, T_COMM_PRIO,    &g_task_comm,    0);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    printf("[TBOOT] five tasks: Disp(p22,c1) Att(p20,c1) TouchUI(p18,c1) "
           "Gnss(p16,free) Comm(p14,c0)\n");
    return ESP_OK;
}
