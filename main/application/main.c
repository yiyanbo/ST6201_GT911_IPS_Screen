/*
 * ESP32-S3-N16R8 + ST6201 480x272 IPS 屏 —— 应用入口
 * ------------------------------------------------------------------
 * 本文件只做三件事：
 *   1. 打印启动横幅
 *   2. 初始化板级外设（WS2812 / GNSS）与队列
 *   3. 创建并绑定各任务
 *
 * 其余职责已按层拆开：
 *   启动策略与应用循环  -> app_boot.c / app_ui.c
 *   叠加层与合成        -> ui_layer.c（HUD/时钟在 gnss_hud.c / gnss_clock.c）
 *   输入事件            -> touch_input.c
 *   面板接口            -> lcd_panel.c（内部屏蔽软/硬 SPI 差异）
 *   画布与图元          -> framebuffer.c / gfx.c / lcd_text.c
 *   资源                -> assets.c
 *   板级驱动            -> lcd_st6201.c / gt911.c / bno055.c / gnss_atgm336h.c / ws2812.c
 * ------------------------------------------------------------------
 */
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <esp_heap_caps.h>
#include <esp_system.h>     /* esp_restart（UI 冻结看门狗） */
#include <esp_timer.h>
#include "board_pins.h"
#include "app_config.h"
#include "lcd_panel.h"
#include "ws2812.h"
#include "gnss_atgm336h.h"
#if !IMU_USE_ICM42670
#include "bno055.h"     /* ICM-42670-P 选型下 BNO055 整体不参与编译 */
#endif
#include "app_led.h"
#include "radio_service.h"
#include "wifi_config.h"
#include "unlock_service.h"
#include "ota_service.h"
#include "telemetry_service.h"  /* P1 验收遥测回传（L3，测试期） */
#include "lvgl_port.h"      /* ota_service 屏首帧判据回调（L5 注入，#38） */
#include "app_boot.h"
#include "app_ui.h"
#include "tasks_boot.h"

/* ---- 任务参数 ---- */
#define PRIO_LOG        4
#define PRIO_MON        3
#define PRIO_SCREEN     4
#define PRIO_BNO055     2
#define STACK_LOG       3072
#define STACK_MON       4096
#define STACK_SCREEN    5120        /* 自检阶段（含浮点与报告）比产品态更吃栈 */
#define STACK_BNO055    4096

static QueueHandle_t s_color_q;
static TaskHandle_t  s_task_log;
static TaskHandle_t  s_task_mon;
/* 只在旧 UI 路径创建、或栈水位打点开启时才有意义；
 * LVGL 路径 + 打点关闭时保留会触发 -Wunused-variable */
#if !APP_ENABLE_LVGL || TASK_STACK_PROBE
static TaskHandle_t  s_task_screen;
#endif

/* ================= 任务：日志（队列消费者） ================= */

static void log_task(void *arg)
{
    (void)arg;
    uint8_t idx;

    for (;;) {
        if (xQueueReceive(s_color_q, &idx, portMAX_DELAY) == pdTRUE) {
            printf("[LOG ] core=%d tick=%" PRIu32 " <- queue: %s\n",
                   xPortGetCoreID(), (uint32_t)xTaskGetTickCount(),
                   app_led_color_name(idx));
        }
    }
}

/* ================= 任务 3：健康监控 ================= */

/* ---- UI 冻结看门狗（2026-11-27） ----
 * 三次"整机冻死"实测均为 core1 UI 链路卡死（屏幕/触摸死，MON/GNSS 照常打印）。
 * 本任务在 core0，冻结时幸存：15s 巡检三个 core1 任务的心跳增量，
 * 连续 2 轮（30s）零增量即转储全部任务状态后 esp_restart 自动复活。
 * 转储内容（R=运行 Rdy=就绪 Blk=阻塞 Sus=挂起）是定位卡死点的铁证。 */
typedef struct {
    TaskHandle_t         handle;
    const char          *name;
    volatile uint32_t   *hb;
    uint32_t             prev;
    uint8_t              zero_streak;   /* 连续零增量轮数 */
} uiwdt_ent_t;

static const char *uiwdt_state_char(eTaskState st)
{
    switch (st) {
    case eRunning:   return "Run";
    case eReady:     return "Rdy";
    case eBlocked:   return "Blk";
    case eSuspended: return "Sus";
    case eDeleted:   return "Del";
    default:         return "Inv";
    }
}

static void uiwdt_dump(void)
{
    const uiwdt_ent_t all[] = {
        { g_task_disp,    "tskDisp",    NULL, 0, 0 },
        { g_task_touchui, "tskTouchUI", NULL, 0, 0 },
        { g_task_att,     "tskAtt",     NULL, 0, 0 },
        { g_task_gnss,    "tskGnss",    NULL, 0, 0 },
        { g_task_comm,    "tskComm",    NULL, 0, 0 },
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (all[i].handle == NULL) {
            printf("[UIWDT]   %-10s (未创建)\n", all[i].name);
            continue;
        }
        printf("[UIWDT]   %-10s state=%-3s wm=%u B\n",
               all[i].name, uiwdt_state_char(eTaskGetState(all[i].handle)),
               (unsigned)uxTaskGetStackHighWaterMark(all[i].handle));
    }
}

static void monitor_task(void *arg)
{
    (void)arg;

    /* UI 冻结看门狗：entries 引用 tasks_boot.h 暴露的心跳与句柄 */
    uiwdt_ent_t ent[3] = {
        { g_task_disp,    "tskDisp",    &g_hb_disp,    0, 0 },
        { g_task_touchui, "tskTouchUI", &g_hb_touchui, 0, 0 },
        { g_task_att,     "tskAtt",     &g_hb_att,     0, 0 },
    };
    bool     first  = true;
    unsigned round  = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(15000));   /* UI 看门狗节拍：15s */
        round++;

        if (g_task_disp == NULL) {
            /* 五任务尚未创建（MON 先启动）：不判定，防止启动期误报 */
            for (int i = 0; i < 3; i++) {
                ent[i].zero_streak = 0;
                ent[i].prev        = *ent[i].hb;
            }
            continue;
        }

        if (first) {
            /* 首轮只采基线（任务可能刚起，避免创建期误报） */
            for (int i = 0; i < 3; i++) {
                ent[i].prev = *ent[i].hb;
            }
            first = false;
            continue;
        }

        int  dead   = 0;
        int  frozen = -1;                    /* streak>=2 的任务下标 */
        bool memory_line = (round % 2 == 0); /* 30s 一次内存行（原 60s 粒度） */

        for (int i = 0; i < 3; i++) {
            uint32_t cur = *ent[i].hb;
            uint32_t d   = (uint32_t)(cur - ent[i].prev);
            ent[i].prev  = cur;
            if (d == 0) {
                dead++;
                ent[i].zero_streak++;
            } else {
                ent[i].zero_streak = 0;
            }
            if (ent[i].zero_streak >= 2) {
                frozen = i;
            }
            if (memory_line || dead || ent[i].zero_streak) {
                printf("[UIWDT] %-10s hb +%u / 15s%s\n",
                       ent[i].name, (unsigned)d, d == 0 ? "  <<< 停跳" : "");
            }
        }

        if (memory_line) {
            size_t heap_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            size_t heap_low   = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

            printf("[MON ] tick=%" PRIu32 " heap free=%u B low=%u B  psram free=%u B\n",
                   (uint32_t)xTaskGetTickCount(),
                   (unsigned)heap_free, (unsigned)heap_low, (unsigned)psram_free);
#if TASK_STACK_PROBE
            if (s_task_screen != NULL) {    /* LVGL 路径下 screen 任务不存在 */
                printf("[MON ] stack free: screen=%u log=%u mon=%u B\n",
                       (unsigned)uxTaskGetStackHighWaterMark(s_task_screen),
                       (unsigned)uxTaskGetStackHighWaterMark(s_task_log),
                       (unsigned)uxTaskGetStackHighWaterMark(s_task_mon));
            } else {
                printf("[MON ] stack free: log=%u mon=%u B\n",
                       (unsigned)uxTaskGetStackHighWaterMark(s_task_log),
                       (unsigned)uxTaskGetStackHighWaterMark(s_task_mon));
            }
#endif
        }

        if (frozen >= 0) {
            printf("\n[UIWDT] *** %s 心跳连续 30s 停跳 —— UI 链路卡死，转储后重启 ***\n",
                   ent[frozen].name);
            uiwdt_dump();
            printf("[UIWDT] 转储完成，esp_restart\n\n");
            vTaskDelay(pdMS_TO_TICKS(200));   /* 让 UART 吐完 */
            esp_restart();
        }
    }
}

/* ================= 任务 4：BNO055 链路自检（不占启动关键路径） =================
 * I2C0 上电后要等芯片内部启动 850ms，放在 app_main 里会把屏幕启动推迟近 1 秒，
 * 所以独立成低优先级任务，与屏幕初始化并行。
 * ★ 受 app_config.h 的 IMU_USE_ICM42670 控制：ICM-42670-P 选型下本任务不编译，
 *   BNO055 整套代码保留在 bno055.c/.h，置宏为 0 即恢复。 */

#if !IMU_USE_ICM42670
static void bno055_task(void *arg)
{
    (void)arg;
    printf("[INIT] BNO055 self-check (I2C 优先, UART 回退; SDA=4 SCL=5 SEL=1) ...\n");
    esp_err_t err = bno055_bring_up();
    printf("[INIT] BNO055 self-check done: %s\n", esp_err_to_name(err));
    vTaskDelete(NULL);
}
#endif /* !IMU_USE_ICM42670 */

/* ================= 任务 5：屏幕（启动 + 产品态）—— 旧 UI 路径 ================= */

#if !APP_ENABLE_LVGL
static void screen_task(void *arg)
{
    (void)arg;

    bool     irq_ok = false;
    uint16_t x_max  = BOARD_LCD_H_RES;
    uint16_t y_max  = BOARD_LCD_V_RES;

    app_boot_run(&irq_ok, &x_max, &y_max);   /* 成功才返回 */
    app_ui_run(irq_ok, x_max, y_max);        /* 不返回 */
}
#endif

/* ================= 入口 ================= */

void app_main(void)
{
    printf("\n");
    printf("=================================================\n");
    printf(" ST6201 480x272 IPS  product-first boot\n");
    printf("-------------------------------------------------\n");
    printf(" panel    : %s\n", lcd_panel_impl_name());
    printf(" CS=10 SDA=11 WRX=12 DCX=13 RST=14 BLK=21\n");
    printf(" kernel   : FreeRTOS %s  cores=%d\n", tskKERNEL_VERSION_NUMBER, portNUM_PROCESSORS);
    printf(" boot     : product mode first, self-test on failure\n");
    printf(" layers   : app -> abstraction -> middleware -> board\n");
    printf("=================================================\n");

    if (ws2812_init() == ESP_OK) {
        printf("[INIT] WS2812B ready on GPIO%d\n", BOARD_WS2812_GPIO);
    } else {
        printf("[INIT] WS2812B init FAILED (GPIO%d)\n", BOARD_WS2812_GPIO);
    }

    /* ATGM336H GNSS：UART1，先起任务，让模块数据尽早开始解析 */
    if (gnss_init() == ESP_OK && gnss_start() == ESP_OK) {
        printf("[INIT] GNSS task started (UART1 9600, RX=17 TX=18)\n");
    } else {
        printf("[INIT] GNSS init FAILED\n");
    }

    /* WS2812 颜色循环（含熄灭开关）：任务与状态都在 app_led 里 */
    if (app_led_start(&s_color_q) == ESP_OK) {
        printf("[INIT] WS2812 cycle task started on GPIO%d\n", BOARD_WS2812_GPIO);
    } else {
        printf("[INIT] WS2812 cycle task FAILED\n");
    }

    /* 射频服务：只建任务与队列，不打开任何射频（由 UI 按钮按需打开） */
    if (radio_service_start() == ESP_OK) {
        printf("[INIT] radio service ready (BLE+WiFi on demand)\n");
    } else {
        printf("[INIT] radio service FAILED\n");
    }

    /* WiFi 解锁服务（UDP :9911 挑战-响应）：内部自管"有 IP 才监听"，
     * 这里只建任务；key_provider 首次开机会生成 K_root 存 NVS */
    if (unlock_service_start() == ESP_OK) {
        printf("[INIT] unlock service ready (UDP:9911)\n");
    } else {
        printf("[INIT] unlock service FAILED\n");
    }

    /* OTA 服务（P4-A）：状态机 + TRIAL 自检 + 回滚簿记；屏首帧判据由 L5 注入 */
    if (ota_service_start() == ESP_OK) {
        ota_service_set_screen_ready_fn(lvgl_port_first_flush_done);
        printf("[INIT] ota service ready\n");
    } else {
        printf("[INIT] ota service FAILED\n");
    }

    /* P1 验收遥测（L3）：只建任务，WiFi 未连时静默跳过，不自行开射频 */
#if TELEMETRY_ENABLE
    if (telemetry_service_start() == ESP_OK) {
        printf("[INIT] telemetry service ready (period=%lums)\n",
               (unsigned long)TELEMETRY_PERIOD_MS);
    } else {
        printf("[INIT] telemetry service FAILED\n");
    }
#endif

    /* 开机自动联网：有已存凭证（设置页录入过，最多 4 组）就连「最近使用」
     * 的那条，供时钟同步/天气/NavScreen 推帧使用；没存过则保持静默，
     * 等用户在设置页操作 */
    if (wifi_config_has_saved()) {
        (void)radio_service_request(RADIO_WIFI, true);
        printf("[INIT] saved WiFi creds found (%d/%d) -> auto connecting\n",
               wifi_config_count(), WIFI_CFG_MAX);
    }

    BaseType_t ok = pdPASS;
    ok &= xTaskCreatePinnedToCore(log_task,    "log",    STACK_LOG,    NULL, PRIO_LOG,    &s_task_log,    0);
    ok &= xTaskCreatePinnedToCore(monitor_task, "mon",   STACK_MON,    NULL, PRIO_MON,    &s_task_mon,    0);
#if APP_ENABLE_LVGL
    /* 新架构：五任务骨架（tskDisp/tskAtt/tskTouchUI/tskGnss/tskComm），
     * 内含 LVGL 渲染与验证页；旧 screen 任务不创建 */
    ok &= (tasks_boot_start() == ESP_OK) ? pdPASS : pdFAIL;
#else
    ok &= xTaskCreatePinnedToCore(screen_task, "screen", STACK_SCREEN, NULL, PRIO_SCREEN, &s_task_screen, 1);
#endif
    configASSERT(ok == pdPASS);

    /* BNO055 自检放最后并跑在 core0 低优先级：不阻塞屏幕启动 */
#if !IMU_USE_ICM42670
    xTaskCreatePinnedToCore(bno055_task, "bno055", STACK_BNO055, NULL, PRIO_BNO055, NULL, 0);
#endif

    printf("[INIT] tasks: screen(core1,prio%d) log(core0,prio%d) mon(core0,prio%d)\n",
           PRIO_SCREEN, PRIO_LOG, PRIO_MON);
}
