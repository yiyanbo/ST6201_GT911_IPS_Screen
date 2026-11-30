/**
 * @file    radio_service.c
 * @brief   L2 中间层：BLE(NimBLE) / WiFi 的真实开关实现
 *
 * 打开顺序（两者都遵守"先配后启"，且都只用官方一体化入口）：
 *   BT   : nimble_port_init()（内部含 controller init/enable + hci init）
 *          -> nimble_port_freertos_init(host task)
 *   WiFi : netif create -> esp_wifi_init -> set_mode(STA) -> start
 *
 * 关闭顺序严格反着来，且必须是"deinit"而非"stop"——
 * 只 stop 不 deinit 的话 RAM 不会归还，反复开关必然耗尽内部堆。
 *
 * 注意 nimble_port_stop() 不能在本 hci host 任务里调用，本文件在 radio 任务里
 * 调用它，符合要求。
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_bt.h"
#include "esp_nimble_hci.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "ble_profile.h"
#include "unlock_ble.h"
#include "sntp_client.h"
#include "app_config.h"
#include "radio_service.h"

#define RADIO_TASK_PRIO     4
#define RADIO_TASK_STACK    6144
#define RADIO_TASK_CORE     0
#define RADIO_QUEUE_LEN     6

typedef enum {
    RADIO_MSG_SET = 0,          /* 开关某个射频 */
    RADIO_MSG_SCAN,             /* 扫描 AP */
    RADIO_MSG_APPLY,            /* 保存新凭证并连接 */
} radio_msg_t;

typedef struct {
    radio_msg_t type;
    radio_id_t  id;
    bool        on;
    char        ssid[WIFI_CFG_SSID_MAX];
    char        pass[WIFI_CFG_PASS_MAX];
} radio_req_t;

static QueueHandle_t  s_q;
static TaskHandle_t   s_task;
static bool           s_on[RADIO_COUNT];
static bool           s_req[RADIO_COUNT];
static bool           s_base_ready;      /* NVS + netif + event loop 已就绪 */
static esp_netif_t   *s_wifi_netif;
static bool           s_wifi_connect_wanted;   /* 用户意图：想连 AP（关 WiFi 时置否） */
static bool           s_evt_registered;
static int            s_reconnect_fail;        /* 连续断线次数：指数退避用，拿到 IP/主动连接清零 */

/* ---- 双开兜底交替（2026-11-27：解锁走 WiFi、蓝牙兜底） ----
 * 硬约束：内部堆只够一个射频全功能运行。两个都"想要"时由 radio 任务
 * 巡检驱动轮换：WiFi 片拿到 IP 就常驻；无 IP 超 probe 时长切 BLE 值守，
 * BLE 片超时切回 WiFi 探测。单开不进入交替。 */
enum { FB_WIFI = 0, FB_BT = 1 };
static bool           s_fb_active;       /* 交替模式已启用 */
static bool           s_ota_hold;        /* OTA 独占中：BT 禁开、兜底交替停用（P4-A） */
static int            s_fb_phase;        /* 当前在场方 FB_WIFI / FB_BT */
static int64_t        s_fb_since;        /* 当前片段开始时刻 ms */

/* ---- 扫描结果缓存（只在 radio 任务里写，UI 任务只读） ---- */
static radio_ap_t        s_aps[RADIO_AP_MAX];
static int               s_ap_n;
static volatile int      s_scan_state = RADIO_SCAN_IDLE;
static volatile bool     s_wifi_got_ip;

static const char *const k_names[RADIO_COUNT] = { "BT", "WIFI" };

const char *radio_service_name(radio_id_t id)
{
    return (id < RADIO_COUNT) ? k_names[id] : "?";
}

/* ---------------- 基础设施（只做一次） ---------------- */

/* ---- WiFi 事件：连接 / 断线重连 / 拿到 IP 后启 SNTP ---- */

static esp_timer_handle_t s_reconnect_timer;

static void reconnect_cb(void *arg)
{
    (void)arg;
    if (s_wifi_connect_wanted) {
        esp_wifi_connect();
    }
}

/** 重连退避：1s→2s→4s→8s→16s→30s 封顶。
 * 失效凭证（如离开现场的旧热点）不再每 1s 疯狂重连刷日志/占射频，
 * 同时给 WiFi 扫描让出 STA idle 窗口。 */
static int reconnect_backoff_ms(void)
{
    int ms = 1000;
    for (int i = 1; i < s_reconnect_fail && ms < 30000; i++) {
        ms <<= 1;
    }
    return (ms > 30000) ? 30000 : ms;
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            if (s_wifi_connect_wanted) {
                esp_wifi_connect();
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
            int reason = ev ? ev->reason : -1;
            s_wifi_got_ip = false;
            if (s_wifi_connect_wanted && s_reconnect_timer) {
                /* 事件回调里不能 vTaskDelay，用一次性定时器异步重连；
                 * 退避避免密码错误/旧热点失效时疯狂刷日志烧 CPU。 */
                s_reconnect_fail++;
                int delay_ms = reconnect_backoff_ms();
                printf("[WIFI] 断开 reason=%d%s，%dms 后重连（第%d次）\n", reason,
                       (reason == 15 || reason == 204)
                       ? "（四次握手超时=密码或加密类型不匹配，不是信号问题）"
                       : "",
                       delay_ms, s_reconnect_fail);
                esp_timer_stop(s_reconnect_timer);
                esp_timer_start_once(s_reconnect_timer, (int64_t)delay_ms * 1000);
            } else {
                printf("[WIFI] 断开 reason=%d\n", reason);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_wifi_got_ip = true;
        s_reconnect_fail = 0;             /* 连上即清零退避 */
        printf("[WIFI] 拿到 IP " IPSTR "，启动 SNTP\n", IP2STR(&ev->ip_info.ip));
        sntp_client_start();
    }
}

static esp_err_t base_init(void)
{
    if (s_base_ready) {
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        printf("[RADIO] nvs_flash_init FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        printf("[RADIO] esp_netif_init FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        printf("[RADIO] event_loop_create_default FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    /* 事件处理器全局只注册一次：重复注册会让同一次事件回调多次 */
    if (!s_evt_registered) {
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                   wifi_event_handler, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                   wifi_event_handler, NULL);
        s_evt_registered = true;
    }

    if (!s_reconnect_timer) {
        esp_timer_create_args_t ta = {
            .callback = reconnect_cb,
            .name     = "wifi_reconn",
        };
        err = esp_timer_create(&ta, &s_reconnect_timer);
        if (err != ESP_OK) {
            printf("[RADIO] reconnect timer create FAILED: %s\n",
                   esp_err_to_name(err));
            s_reconnect_timer = NULL;
        }
    }

    s_base_ready = true;
    return ESP_OK;
}

/* ---------------- BLE ---------------- */

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();              /* 返回即表示 host 已停 */
    nimble_port_freertos_deinit();
}

/* BLE 启动前的内部堆门槛。
 *
 * 为什么必须自己查：NimBLE 的 ble_hs_init() 里是 SYSINIT_PANIC_ASSERT，
 * 连接池/mbuf 池分配失败会直接 assert 重启（实测 rc=6 = BLE_HS_ENOMEM），
 * 且断言发生在 nimble_port_init() 内部，外部拿不到返回码、无法兜底。
 * 因此只能事前拒绝：堆不够就不启动，返回 ESP_ERR_NO_MEM 让 UI 显示失败。
 *
 * 阈值依据（2026-11-26 实测）：WiFi 关闭时内部堆约 106 KB 可正常起 BLE；
 * WiFi 连接态只剩 57~63 KB，low 水位 24.7 KB。裁剪 NimBLE 配置后
 * （ACL 24→8、连接数 3→1、MSYS 12→6）实际需求约 40 KB，
 * 留 12 KB 余量取 52 KB；另需一块 >= 20 KB 的连续块供 controller 用。 */
#define RADIO_BT_MIN_HEAP_FREE    (52 * 1024)
#define RADIO_BT_MIN_HEAP_BLOCK   (20 * 1024)

static esp_err_t bt_on(void)
{
    size_t free_b  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t block_b = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (free_b < RADIO_BT_MIN_HEAP_FREE || block_b < RADIO_BT_MIN_HEAP_BLOCK) {
        printf("[RADIO] BLE 拒绝启动：内部堆不足 free=%u B block=%u B "
               "(需 %d B / 连续 %d B)——WiFi 占用中，请先关 WiFi\n",
               (unsigned)free_b, (unsigned)block_b,
               RADIO_BT_MIN_HEAP_FREE, RADIO_BT_MIN_HEAP_BLOCK);
        return ESP_ERR_NO_MEM;
    }

    /* IDF v6.x 的 nimble_port_init() 是**一体化**入口：内部依次完成
     *   esp_bt_controller_init() -> esp_bt_controller_enable(BLE)
     *   -> esp_nimble_init()（内含 esp_nimble_hci_init）
     * 因此绝不能在外面再手动调这三个，否则第二次 controller init 直接返回
     * ESP_ERR_INVALID_STATE（表现为 25ms 内就失败，且 controller 已被自己
     * 初始化过，状态机无法自愈）。 */
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        printf("[RADIO] nimble_port_init FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    /* 身份与广播：必须在 host 任务起来之前配好 ble_hs_cfg 与 GAP 名称，
     * 否则会错过第一次 sync 回调，设备干脆不广播 */
    if (ble_profile_init() != ESP_OK) {
        printf("[RADIO] ble profile init FAILED, rolling back\n");
        nimble_port_deinit();
        return ESP_FAIL;
    }

    /* BLE 解锁 GATT 服务：同样必须在 host 任务启动前注册。
     * nimble_port_deinit 会清 GATT 表，所以每次 bt_on 都重新注册。 */
    if (unlock_ble_stack_init() != ESP_OK) {
        printf("[RADIO] unlock gatt init FAILED, rolling back\n");
        nimble_port_deinit();
        return ESP_FAIL;
    }

    nimble_port_freertos_init(nimble_host_task);
    return ESP_OK;
}

static esp_err_t bt_off(void)
{
    /* 与 init 对称：nimble_port_deinit() 内部会做
     *   esp_nimble_deinit()（内含 hci deinit）-> controller disable -> controller deinit */
    nimble_port_stop();             /* 阻塞等待 host 任务处理完 stop 事件 */

    /* stop 返回时 host 任务还要执行 nimble_port_freertos_deinit() 自删除，
     * 留一点时间让它退出，避免与随后的 deinit 竞态 */
    vTaskDelay(pdMS_TO_TICKS(30));

    esp_err_t err = nimble_port_deinit();
    if (err != ESP_OK) {
        printf("[RADIO] nimble_port_deinit FAILED: %s\n", esp_err_to_name(err));
    }
    return err;
}

/* ---------------- WiFi ---------------- */

/**
 * @brief 把凭证配给 STA 并发起连接（调用前 WiFi 必须已 start）
 */
static esp_err_t wifi_apply_config(const char *ssid, const char *pass)
{
    wifi_config_t wc = { 0 };
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, pass ? pass : "", sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = (pass && pass[0])
                                ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        printf("[WIFI] set_config FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    s_wifi_connect_wanted = true;
    s_reconnect_fail = 0;             /* 主动应用凭证：退避从头 */
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        printf("[WIFI] connect FAILED: %s\n", esp_err_to_name(err));
        return err;
    }
    printf("[WIFI] 正在连接 \"%s\" ...\n", ssid);
    return ESP_OK;
}

static esp_err_t wifi_on(void)
{
    if (!s_wifi_netif) {
        s_wifi_netif = esp_netif_create_default_wifi_sta();
        if (!s_wifi_netif) {
            printf("[RADIO] create default wifi sta FAILED\n");
            return ESP_FAIL;
        }
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        printf("[RADIO] esp_wifi_init FAILED: %s\n", esp_err_to_name(err));
        return err;
    }

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        printf("[RADIO] wifi start FAILED: %s\n", esp_err_to_name(err));
        esp_wifi_deinit();
        return err;
    }

    /* 凭证从 NVS 读（屏幕键盘录入，最多 4 组）。没有凭证时只开射频不连接：
     * 既方便单独验证"能开能关、内存能归还"，也正好让设置界面能扫描 AP。
     * 有多组时连「最近使用」那条（wifi_config_load 返回 slot0）。 */
    char ssid[WIFI_CFG_SSID_MAX];
    char pass[WIFI_CFG_PASS_MAX];
    if (!wifi_config_load(ssid, sizeof(ssid), pass, sizeof(pass))) {
        printf("[WIFI] 无保存凭证（0/%d 组），只开射频（可在设置界面录入）\n",
               WIFI_CFG_MAX);
        return ESP_OK;
    }
    printf("[WIFI] 连接首选凭证 \"%s\"（已存 %d/%d 组）\n",
           ssid, wifi_config_count(), WIFI_CFG_MAX);
    return wifi_apply_config(ssid, pass);
}

static esp_err_t wifi_off(void)
{
    /* 先掐"想连"的意图，否则下面的 disconnect 会触发 handler 再排队重连 */
    s_wifi_connect_wanted = false;
    s_reconnect_fail = 0;
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
    }
    sntp_client_stop();

    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_err_t err = esp_wifi_deinit();
    if (s_wifi_netif) {
        esp_netif_destroy_default_wifi(s_wifi_netif);
        s_wifi_netif = NULL;
    }
    return err;
}

/* ---------------- WiFi 扫描 / 凭证应用 ---------------- */

/** 同 SSID 去重、按 RSSI 降序插入（只有 radio 任务调用，无需加锁） */
static void ap_insert(const char *ssid, int8_t rssi, bool secure)
{
    for (int i = 0; i < s_ap_n; i++) {
        if (strncmp(s_aps[i].ssid, ssid, sizeof(s_aps[i].ssid)) == 0) {
            if (rssi > s_aps[i].rssi) {
                s_aps[i].rssi = rssi;     /* 同 SSID 多 BSSID：只留最强 */
            }
            return;
        }
    }

    if (s_ap_n >= RADIO_AP_MAX) {
        if (rssi <= s_aps[RADIO_AP_MAX - 1].rssi) {
            return;                       /* 比末位还弱，直接丢 */
        }
        s_ap_n = RADIO_AP_MAX - 1;        /* 挤掉末位给新的腾位置 */
    }

    int pos = s_ap_n;
    for (int i = 0; i < s_ap_n; i++) {
        if (rssi > s_aps[i].rssi) {
            pos = i;
            break;
        }
    }
    for (int i = s_ap_n; i > pos; i--) {
        s_aps[i] = s_aps[i - 1];
    }
    strncpy(s_aps[pos].ssid, ssid, sizeof(s_aps[pos].ssid) - 1);
    s_aps[pos].ssid[sizeof(s_aps[pos].ssid) - 1] = '\0';
    s_aps[pos].rssi   = rssi;
    s_aps[pos].secure = secure;
    s_ap_n++;
}

static esp_err_t wifi_scan_do(void)
{
    s_scan_state = RADIO_SCAN_RUNNING;
    esp_err_t ret = ESP_OK;
    uint16_t num = 0;                     /* 提前声明：避免 goto resume 跳过初始化 */

    /* 扫描要开 WiFi 射频：蓝牙先让位（堆只够一个）。
     * 兜底意图挂起，之后用户可再手动打开蓝牙。 */
    if (s_on[RADIO_BT]) {
        printf("[RADIO] 互斥：扫描前先关 BT\n");
        bt_off();
        s_on[RADIO_BT]  = false;
        s_req[RADIO_BT] = false;
        s_fb_active     = false;
    }

    if (!s_on[RADIO_WIFI]) {
        esp_err_t e = wifi_on();
        if (e != ESP_OK) {
            s_scan_state = RADIO_SCAN_ERROR;
            return e;
        }
        s_on[RADIO_WIFI]  = true;         /* 扫描顺便把 WiFi 打开了，状态同步 */
        s_req[RADIO_WIFI] = true;
    }

    /* ★ 扫描前清场：修复"自动连接/失效凭证重连与扫描抢 STA 状态机"。
     * 失效凭证让 STA 长期卡在 connecting（reason=201 每 1s 重连），
     * esp_wifi_scan_start 要么 ESP_ERR_WIFI_STATE（STA is connecting），
     * 要么在 connecting 干扰下扫到 0 个 AP —— 实测关掉 WiFi 开关即可扫到。
     * 做法（等效用户关开关）：先掐连接意图 → 停重连定时器 → disconnect，
     * 让 STA 回 idle 再扫；扫完按原意图恢复连接。
     * 只针对"想连但没拿到 IP"的情况；已连着 IP 时不打断现有连接。 */
    bool resume_connect = s_wifi_connect_wanted && !s_wifi_got_ip;
    if (resume_connect) {
        s_wifi_connect_wanted = false;    /* 关键：先掐意图，DISCONNECTED 才不会重排重连 */
        if (s_reconnect_timer) {
            esp_timer_stop(s_reconnect_timer);
        }
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(150));   /* 等 disconnect 落地、STA 进 idle */
        printf("[WIFI] 扫描前暂停自动连接（让 STA 回 idle）\n");
    }

    wifi_scan_config_t sc = { 0 };        /* 全信道、全类型、主动扫描 */
    esp_err_t err = esp_wifi_scan_start(&sc, true);   /* true = 阻塞到扫描结束 */
    if (err != ESP_OK) {
        printf("[WIFI] scan_start FAILED: %s\n", esp_err_to_name(err));
        s_scan_state = RADIO_SCAN_ERROR;
        ret = err;
        goto resume;
    }

    esp_wifi_scan_get_ap_num(&num);
    s_ap_n = 0;

    if (num > 0) {
        if (num > 32) {
            num = 32;                     /* 堆上开一块，别用栈（栈只有 6KB） */
        }
        wifi_ap_record_t *rec = calloc(num, sizeof(wifi_ap_record_t));
        if (!rec) {
            printf("[WIFI] scan: 内存不足\n");
            s_scan_state = RADIO_SCAN_ERROR;
            ret = ESP_ERR_NO_MEM;
            goto resume;
        }
        uint16_t got = num;
        if (esp_wifi_scan_get_ap_records(&got, rec) == ESP_OK) {
            for (int i = 0; i < got; i++) {
                if (rec[i].ssid[0] == '\0') {
                    continue;             /* 隐藏 SSID 无法点选，跳过 */
                }
                ap_insert((const char *)rec[i].ssid, rec[i].rssi,
                          rec[i].authmode != WIFI_AUTH_OPEN);
            }
        }
        free(rec);
    }

    printf("[WIFI] 扫描完成：%d 个不同 SSID（原始 %u 条）\n", s_ap_n, num);
    for (int i = 0; i < s_ap_n; i++) {
        printf("[WIFI]   %d) %s  rssi=%d %s\n", i + 1, s_aps[i].ssid,
               s_aps[i].rssi, s_aps[i].secure ? "secured" : "open");
    }

    s_scan_state = RADIO_SCAN_DONE;

resume:
    /* 扫完恢复连接（若扫描前是想连但没拿到 IP 的） */
    if (resume_connect) {
        s_wifi_connect_wanted = true;
        s_reconnect_fail      = 0;        /* 新一次连接尝试，退避从头 */
        esp_err_t e = esp_wifi_connect();
        printf("[WIFI] 扫描后恢复连接 %s\n", (e == ESP_OK) ? "已发起" : "FAILED");
    }
    return ret;
}

static esp_err_t wifi_apply_do(const char *ssid, const char *pass)
{
    /* 凭证应用要开 WiFi：蓝牙先让位（同扫描） */
    if (s_on[RADIO_BT]) {
        printf("[RADIO] 互斥：凭证应用前先关 BT\n");
        bt_off();
        s_on[RADIO_BT]  = false;
        s_req[RADIO_BT] = false;
        s_fb_active     = false;
    }

    esp_err_t err = wifi_config_save(ssid, pass);
    if (err != ESP_OK) {
        printf("[WIFI] 保存凭证 FAILED: %s\n", esp_err_to_name(err));
        return err;
    }
    printf("[WIFI] 凭证已存 NVS: ssid=\"%s\" pass_len=%u（已存 %d/%d 组，本组升为首选）\n",
           ssid, (unsigned)strlen(pass ? pass : ""),
           wifi_config_count(), WIFI_CFG_MAX);

    if (!s_on[RADIO_WIFI]) {
        s_on[RADIO_WIFI]  = true;
        s_req[RADIO_WIFI] = true;
        return wifi_on();                 /* 内部会读刚存好的凭证 */
    }

    /* 已开着：先断开再重配。断开前必须先掐掉"想连"意图，
     * 否则 DISCONNECTED 事件会按旧配置排队重连，把新配置覆盖掉。 */
    s_wifi_connect_wanted = false;
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
    }
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(50));
    return wifi_apply_config(ssid, pass);
}

/* ---------------- 双开兜底交替 ---------------- */

static int64_t fb_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/** 兜底模式里切换在场方：先关再开（物理独占），失败不阻塞轮换 */
static void fb_switch_to(int phase)
{
    if (phase == FB_BT) {
        if (s_on[RADIO_WIFI]) {
            wifi_off();
            s_on[RADIO_WIFI] = false;
        }
        if (bt_on() == ESP_OK) {
            s_on[RADIO_BT] = true;
        }
    } else {
        if (s_on[RADIO_BT]) {
            bt_off();
            s_on[RADIO_BT] = false;
        }
        if (wifi_on() == ESP_OK) {
            s_on[RADIO_WIFI] = true;
        }
    }
    s_fb_phase = phase;
    s_fb_since = fb_now_ms();
    printf("[RADIO] 兜底切换 -> %s 片 | heap=%u B\n",
           (phase == FB_BT) ? "BT" : "WIFI",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

/** radio 任务空转时每秒巡检一次；两个都"想要"才生效 */
static void fb_tick(void)
{
    if (!s_req[RADIO_WIFI] || !s_req[RADIO_BT] || s_ota_hold) {
        s_fb_active = false;
        return;
    }
    int64_t now = fb_now_ms();

    if (!s_fb_active) {                 /* 首次进入：按当前在场方定相位 */
        s_fb_active = true;
        s_fb_phase  = s_on[RADIO_BT] ? FB_BT : FB_WIFI;
        s_fb_since  = now;
        printf("[RADIO] 双开兜底模式：%s 在场\n",
               (s_fb_phase == FB_BT) ? "BT" : "WIFI");
        return;
    }

    if (s_fb_phase == FB_WIFI) {
        if (s_wifi_got_ip) {
            s_fb_since = now;           /* 有 IP：WiFi 常驻，永不轮换 */
            return;
        }
        if (now - s_fb_since >= RADIO_FB_WIFI_PROBE_MS) {
            fb_switch_to(FB_BT);
        }
    } else {
        if (now - s_fb_since >= RADIO_FB_BT_WIN_MS) {
            fb_switch_to(FB_WIFI);
        }
    }
}

/* ---------------- 任务 ---------------- */

static void radio_task(void *arg)
{
    (void)arg;
    radio_req_t req;

    for (;;) {
        /* 最多等 1s：没消息时巡检双开兜底交替（片长秒级，1s 粒度足够） */
        if (xQueueReceive(s_q, &req, pdMS_TO_TICKS(1000)) != pdTRUE) {
            fb_tick();
            continue;
        }

        /* 基础设施必须先于**任何**射频动作完成：NVS / netif / 默认事件循环。
         * 尤其是事件循环——esp_wifi 的默认处理器注册（在
         * esp_netif_create_default_wifi_sta 内部）依赖它，缺了会直接
         * ESP_ERROR_CHECK abort（曾因为 SCAN 分支漏了这步导致一点设置就重启）。
         * base_init 是幂等的，每轮调用只有一次 bool 判断的开销。 */
        if (base_init() != ESP_OK) {
            if (req.type == RADIO_MSG_SCAN) {
                s_scan_state = RADIO_SCAN_ERROR;
            }
            continue;
        }

        /* 扫描与凭证应用：不改变开关状态机，先分流处理 */
        if (req.type == RADIO_MSG_SCAN) {
            int64_t t0 = esp_timer_get_time();
            wifi_scan_do();
            printf("[RADIO] SCAN 用时 %" PRId64 " ms\n",
                   (esp_timer_get_time() - t0) / 1000);
            continue;
        }
        if (req.type == RADIO_MSG_APPLY) {
            int64_t     t0  = esp_timer_get_time();
            esp_err_t   e   = wifi_apply_do(req.ssid, req.pass);
            printf("[RADIO] APPLY wifi %s in %" PRId64 " ms\n",
                   (e == ESP_OK) ? "ok" : "FAILED",
                   (esp_timer_get_time() - t0) / 1000);
            continue;
        }

        if (req.id >= RADIO_COUNT || s_on[req.id] == req.on) {
            continue;
        }

        /* OTA hold：BT 开启请求一概拒绝（堆要留给 TLS 下载，#38 补充项 5） */
        if (req.on && req.id == RADIO_BT && s_ota_hold) {
            printf("[RADIO] OTA hold：拒绝开 BT\n");
            s_req[RADIO_BT] = false;
            continue;
        }

        int64_t   t0  = esp_timer_get_time();
        esp_err_t err = ESP_OK;

        if (req.on) {
            /* 软互斥：堆只够一个射频，先同步关掉另一个（内存立即归还）。
             * 另一个的"想要"保留——开完后 fb_tick 会据此进入兜底交替。 */
            radio_id_t other = (req.id == RADIO_BT) ? RADIO_WIFI : RADIO_BT;
            if (s_on[other]) {
                esp_err_t e2 = (other == RADIO_BT) ? bt_off() : wifi_off();
                s_on[other] = (e2 != ESP_OK);   /* 关失败保持原状，堆门槛兜底 */
                printf("[RADIO] 互斥：自动关 %s %s\n",
                       radio_service_name(other), (e2 == ESP_OK) ? "ok" : "FAILED");
            }
            err = (req.id == RADIO_BT) ? bt_on() : wifi_on();
            if (err == ESP_OK) {
                s_on[req.id] = true;
            } else {
                s_req[req.id] = s_on[req.id];   /* 失败：意图回退到实际状态 */
                if (!s_on[other] && s_req[other]) {
                    /* 开失败但另一个刚被挤掉：把它拉回来，别两头都空 */
                    esp_err_t e2 = (other == RADIO_BT) ? bt_on() : wifi_on();
                    s_on[other]  = (e2 == ESP_OK);
                    s_req[other] = s_on[other];
                    printf("[RADIO] %s 启动失败，拉回 %s %s\n",
                           radio_service_name(req.id), radio_service_name(other),
                           (e2 == ESP_OK) ? "ok" : "FAILED");
                }
            }
        } else {
            err = (req.id == RADIO_BT) ? bt_off() : wifi_off();
            if (err == ESP_OK) {
                s_on[req.id] = false;
                s_fb_active  = false;
                /* 兜底交替可能把另一个轮换关了：用户现在明确关掉这个，
                 * 就把"想要但不在场"的另一个拉起来 */
                radio_id_t other = (req.id == RADIO_BT) ? RADIO_WIFI : RADIO_BT;
                if (!s_on[other] && s_req[other]) {
                    esp_err_t e2 = (other == RADIO_BT) ? bt_on() : wifi_on();
                    s_on[other]  = (e2 == ESP_OK);
                    s_req[other] = s_on[other];
                    printf("[RADIO] %s 关闭，拉起 %s %s\n",
                           radio_service_name(req.id), radio_service_name(other),
                           (e2 == ESP_OK) ? "ok" : "FAILED");
                }
            } else {
                s_req[req.id] = s_on[req.id];
            }
        }

        int64_t ms = (esp_timer_get_time() - t0) / 1000;
        printf("[RADIO] %s %s %s in %" PRId64 " ms | heap=%u B psram=%u B\n",
               radio_service_name(req.id), req.on ? "ON" : "OFF",
               (err == ESP_OK) ? "ok" : "FAILED", ms,
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}

esp_err_t radio_service_start(void)
{
    if (s_task) {
        return ESP_OK;
    }

    s_q = xQueueCreate(RADIO_QUEUE_LEN, sizeof(radio_req_t));
    if (!s_q) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(radio_task, "radio", RADIO_TASK_STACK,
                                            NULL, RADIO_TASK_PRIO, &s_task,
                                            RADIO_TASK_CORE);
    if (ok != pdPASS) {
        vQueueDelete(s_q);
        s_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool radio_service_is_on(radio_id_t id)
{
    return (id < RADIO_COUNT) ? s_on[id] : false;
}

bool radio_service_is_busy(radio_id_t id)
{
    return (id < RADIO_COUNT) ? (s_on[id] != s_req[id]) : false;
}

bool radio_service_request(radio_id_t id, bool on)
{
    if (id >= RADIO_COUNT) {
        return false;
    }
    if (s_req[id] == on && s_on[id] == on) {
        return on;                       /* 已是目标状态，不排队 */
    }

    s_req[id] = on;
    radio_req_t req = { 0 };
    req.type = RADIO_MSG_SET;
    req.id   = id;
    req.on   = on;
    if (xQueueSend(s_q, &req, 0) != pdTRUE) {
        printf("[RADIO] queue full, request dropped\n");
    }
    return on;
}

bool radio_service_toggle(radio_id_t id)
{
    if (id >= RADIO_COUNT) {
        return false;
    }
    return radio_service_request(id, !s_req[id]);
}

/* ---------------- WiFi 扫描 / 凭证 API ---------------- */

void radio_service_scan_start(void)
{
    if (!s_q) {
        return;
    }
    if (s_scan_state == RADIO_SCAN_RUNNING) {
        return;                           /* 已在扫，不重复排队 */
    }
    s_scan_state = RADIO_SCAN_RUNNING;    /* 先置位，UI 立刻能看到"扫描中" */
    radio_req_t req = { 0 };
    req.type = RADIO_MSG_SCAN;
    if (xQueueSend(s_q, &req, 0) != pdTRUE) {
        s_scan_state = RADIO_SCAN_ERROR;
        printf("[RADIO] scan request dropped: queue full\n");
    }
}

radio_scan_state_t radio_service_scan_state(void)
{
    return (radio_scan_state_t)s_scan_state;
}

int radio_service_scan_copy(radio_ap_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    int n = (s_ap_n < max) ? s_ap_n : max;
    for (int i = 0; i < n; i++) {
        out[i] = s_aps[i];
    }
    return n;
}

esp_err_t radio_service_apply_wifi(const char *ssid, const char *pass)
{
    if (!s_q) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    radio_req_t req = { 0 };
    req.type = RADIO_MSG_APPLY;
    strncpy(req.ssid, ssid, sizeof(req.ssid) - 1);
    strncpy(req.pass, pass ? pass : "", sizeof(req.pass) - 1);
    if (xQueueSend(s_q, &req, 0) != pdTRUE) {
        printf("[RADIO] apply request dropped: queue full\n");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool radio_service_wifi_connected(void)
{
    return s_wifi_got_ip;
}

bool radio_service_saved_ssid(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return false;
    }
    return wifi_config_load(out, out_len, NULL, 0);
}

/* ---------------- OTA 占用（P4-A，#38 补充项 5） ---------------- */

esp_err_t radio_service_acquire_for_ota(uint32_t timeout_ms)
{
    if (s_ota_hold) {
        return radio_service_wifi_connected() ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    s_ota_hold  = true;
    s_fb_active = false;

    printf("[RADIO] OTA acquire：BT 让位 + WiFi 请求\n");
    radio_service_request(RADIO_BT, false);
    radio_service_request(RADIO_WIFI, true);

    /* 等 WiFi 拿到 IP（radio 任务异步应用请求，本任务只轮询状态） */
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < deadline) {
        if (radio_service_wifi_connected()) {
            printf("[RADIO] OTA acquire：WiFi 就绪\n");
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    printf("[RADIO] OTA acquire 超时（WiFi 未就绪，hold 保持）\n");
    return ESP_ERR_TIMEOUT;
}

void radio_service_release_for_ota(void)
{
    if (!s_ota_hold) {
        return;
    }
    s_ota_hold = false;
    printf("[RADIO] OTA release（WiFi 保持现状）\n");
}
