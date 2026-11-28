/**
 * @file    ble_profile.c
 * @brief   L2 中间层：BLE 设备名与广播实现
 *
 * 广播包构成（adv 31 字节上限内）：
 *   Flags(3) + TX Power(2) + Complete Local Name(2 + N)
 * 名称 "YYB_BT" 共 6 字符，整包约 13 字节，余量充足。
 *
 * 三个关键回调：
 *   sync_cb  —— host 与 controller 同步完成，此时才拿到可用地址，开始广播
 *   reset_cb —— host 复位（controller 异常/主动 reset），仅记录
 *   gap_event—— 连接/断开；断开后必须**重新广播**，否则设备从此不可见
 *
 * 广播用 BLE_GAP_CONN_MODE_UND + BLE_GAP_DISC_MODE_GEN：可连接、可被扫描。
 * 也就是说手机不仅能看见名字，还能点连接（目前没有 GATT 服务，连上后
 * 会立即因无服务而断开，这属预期）。
 */
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "esp_err.h"
#include "esp_event.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/util/util.h"
/* ble_store_util_delete_peer 声明在 host/ble_store.h（ble_hs.h 已带入） */
#include "services/gap/ble_svc_gap.h"
#include "app_config.h"
#include "ble_profile.h"

/* ---------------- 配对事件（L5 屏幕显示配对码用） ---------------- */

ESP_EVENT_DEFINE_BASE(BLE_PROFILE_EVENTS);
/* 事件 ID 与载荷约定见 ble_profile.h */

/* 本机地址类型（public / random static 等），由 ble_hs_id_infer_auto 推断 */
static uint8_t s_own_addr_type;

static int  ble_gap_event(struct ble_gap_event *event, void *arg);
static void ble_advertise(void);

/* ---------------- 广播失败延迟重试 ----------------
 * 连接尝试在链路层失败 / 断开后立即重启广播，可能撞上上一广播流程
 * 尚未解卷（BLE_HS_EBUSY）。此前失败即放弃 → 设备永久隐身。
 * 修复：EBUSY 时经 esp_timer 延迟 100ms 重试（最多 5 次），成功即清零。 */
#define ADV_RETRY_DELAY_US   (100 * 1000)
#define ADV_RETRY_MAX        5

static esp_timer_handle_t s_adv_retry_timer;
static int                s_adv_retry_cnt;

static void adv_retry_cb(void *arg)
{
    (void)arg;
    ble_advertise();            /* esp_timer 任务上下文；NimBLE API 内部自持锁 */
}

/* ---------------- 广播 ---------------- */

static void ble_advertise(void)
{
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));

    fields.flags                 = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl            = BLE_HS_ADV_TX_PWR_LVL_AUTO;

    const char *name = ble_svc_gap_device_name();
    size_t      nlen = name ? strlen(name) : 0;
    if (nlen > 0) {
        fields.name              = (uint8_t *)name;
        fields.name_len          = (uint8_t)nlen;
        fields.name_is_complete  = 1;      /* 完整名，手机可直接显示 */
    }

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        printf("[BLE ] adv set fields FAILED rc=%d\n", rc);
        goto retry_check;
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;   /* 可连接 */
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;   /* 通用可发现 */

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                           &params, ble_gap_event, NULL);
    if (rc == 0) {
        s_adv_retry_cnt = 0;
        printf("[BLE ] advertising as \"%s\"\n", name);
        return;
    } else if (rc == BLE_HS_EALREADY) {
        s_adv_retry_cnt = 0;
        /* 已经在广播：不算错误 */
        return;
    }

    printf("[BLE ] adv start FAILED rc=%d\n", rc);

retry_check:
    /* EBUSY = 上一广播/连接流程还在解卷，延迟重试；其他错误也小概率瞬态，
     * 同样走有限重试，超过上限放弃（下次连接/断开事件会再触发）。 */
    if (s_adv_retry_cnt < ADV_RETRY_MAX) {
        s_adv_retry_cnt++;
        if (s_adv_retry_timer == NULL) {
            const esp_timer_create_args_t targs = {
                .callback = adv_retry_cb,
                .name     = "adv_retry",
            };
            esp_timer_create(&targs, &s_adv_retry_timer);
        }
        esp_timer_start_once(s_adv_retry_timer, ADV_RETRY_DELAY_US);
    } else {
        s_adv_retry_cnt = 0;
        printf("[BLE ] adv retry 超限，放弃（等待下一次事件重触发）\n");
    }
}

/* ---------------- 事件 ---------------- */

static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            printf("[BLE ] central connected, conn_handle=%d\n", event->connect.conn_handle);
        } else {
            printf("[BLE ] connect failed status=%d, re-advertising\n", event->connect.status);
            ble_advertise();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        printf("[BLE ] disconnected reason=0x%02x, re-advertising\n", event->disconnect.reason);
        ble_advertise();                    /* 断开后必须重开广播 */
        return 0;

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        /* 设备 DisplayOnly：生成 6 位配对码注入 SM，同时 post 事件给
         * L5 屏幕显示。配对码每次配对随机生成，不落任何存储。 */
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            uint32_t pk;
            esp_fill_random(&pk, sizeof(pk));
            pk %= 1000000;                  /* 6 位数字 */

            struct ble_sm_io pkey = { 0 };
            pkey.action  = BLE_SM_IOACT_DISP;
            pkey.passkey = pk;
            int rc = ble_sm_inject_io(event->passkey.conn_handle, &pkey);
            if (rc != 0) {
                printf("[BLE ] passkey inject FAILED rc=%d\n", rc);
            }
            printf("[BLE ] 配对码 %06" PRIu32 "\n", pk);
            esp_event_post(BLE_PROFILE_EVENTS, BLE_PROFILE_EVT_PASSKEY,
                           &pk, sizeof(pk), 0);
        }
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        /* 手机重配对（旧密钥失效等）：删旧绑定后允许重来 */
        printf("[BLE ] repeat pairing, delete old bond & retry\n");
        {
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle,
                                  &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    default:
        return 0;
    }
}

/* ---------------- host 同步/复位 ---------------- */

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        printf("[BLE ] ensure_addr FAILED rc=%d\n", rc);
        return;
    }

    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        printf("[BLE ] id_infer_auto FAILED rc=%d\n", rc);
        return;
    }

    printf("[BLE ] host synced, own_addr_type=%d\n", s_own_addr_type);
    ble_advertise();
}

static void ble_on_reset(int reason)
{
    printf("[BLE ] host reset, reason=%d\n", reason);
}

/* ---------------- 对外接口 ---------------- */

esp_err_t ble_profile_init(void)
{
    /* 回调必须在 host 任务启动前挂上，否则可能错过第一次 sync */
    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb  = ble_on_sync;

    /* 安全配对（BLE 解锁阶段一）：LE Secure Connections + MITM + 绑定，
     * 设备 DisplayOnly（屏幕显示配对码）。SM_LVL=3 由 sdkconfig 决定，
     * 这里补 IO 能力与密钥分发；NVS_PERSIST 使绑定掉电不丢。 */
    ble_hs_cfg.sm_io_cap  = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm    = 1;
    ble_hs_cfg.sm_sc      = 1;
    ble_hs_cfg.sm_our_key_dist   = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    /* v6.1 里 ble_svc_gap_init() 返回 void（失败会走 assert，不返回错误码） */
    ble_svc_gap_init();

    /* 运行时覆盖设备名：改 app_config.h 即刻生效，不必重编 bt 组件 */
    int rc = ble_svc_gap_device_name_set(BLE_DEVICE_NAME);
    if (rc != 0) {
        printf("[BLE ] device name set FAILED rc=%d\n", rc);
        return ESP_FAIL;
    }

    printf("[BLE ] device name = \"%s\"\n", ble_svc_gap_device_name());
    return ESP_OK;
}

const char *ble_profile_name(void)
{
    return ble_svc_gap_device_name();
}
