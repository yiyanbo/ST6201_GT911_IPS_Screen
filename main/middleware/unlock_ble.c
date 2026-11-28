/**
 * @file    unlock_ble.c
 * @brief   L3 中间层：BLE 解锁 GATT 服务（实现见头文件协议说明）
 *
 * 分层说明：GATT 注册属协议栈中间件职责（同 radio_service 使用 NimBLE），
 * 安全判定全部走 unlock_core_*（与 UDP 共用簿记），本文件只拆包组包。
 */
#include <string.h>
#include "esp_err.h"
#include "host/ble_hs.h"
#include "services/gatt/ble_svc_gatt.h"
#include "key_provider.h"
#include "unlock_service.h"
#include "unlock_ble.h"

/* UUID 基址 8A5C00xx-6A4F-4B6A-9C3D-0F8E1D2C3B4A（NimBLE 小端字节序） */
static const ble_uuid128_t s_svc_uuid =
    BLE_UUID128_INIT(0x4a, 0x3b, 0x2c, 0x1d, 0x8e, 0x0f, 0x3d, 0x9c,
                     0x6a, 0x4b, 0x4f, 0x6a, 0x01, 0x00, 0x5c, 0x8a);
static const ble_uuid128_t s_tx_uuid =
    BLE_UUID128_INIT(0x4a, 0x3b, 0x2c, 0x1d, 0x8e, 0x0f, 0x3d, 0x9c,
                     0x6a, 0x4b, 0x4f, 0x6a, 0x02, 0x00, 0x5c, 0x8a);
static const ble_uuid128_t s_rx_uuid =
    BLE_UUID128_INIT(0x4a, 0x3b, 0x2c, 0x1d, 0x8e, 0x0f, 0x3d, 0x9c,
                     0x6a, 0x4b, 0x4f, 0x6a, 0x03, 0x00, 0x5c, 0x8a);

/* 帧内偏移：type 后直接跟 body（GATT 免 magic/ver） */
#define FTYPE_HELLO     1
#define FTYPE_CHALLENGE 2
#define FTYPE_RESPONSE  3
#define FTYPE_RESULT    4

static uint16_t s_tx_val_handle;

/** TX 特征只作 notify，无读语义 */
static int tx_access(uint16_t conn, uint16_t attr,
                     struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)ctxt; (void)arg;
    return 0;
}

/** TX notify 发送；未订阅/未连接时静默失败（正常竞态） */
static void tx_notify(uint16_t conn_handle, const uint8_t *buf, int len)
{
    struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, len);
    if (!om) {
        return;
    }
    int rc = ble_gatts_notify_custom(conn_handle, s_tx_val_handle, om);
    if (rc != 0) {
        printf("[UNLOCK-BLE] notify rc=%d（对端未订阅？）\n", rc);
    }
}

/** RX 写入：手机→设备的唯一入口 */
static int rx_access(uint16_t conn, uint16_t attr,
                     struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr; (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint8_t buf[64];
    int len = OS_MBUF_PKTLEN(ctxt->om);
    if (len < 1 || len > (int)sizeof(buf)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), NULL);

    switch (buf[0]) {
    case FTYPE_HELLO: {
        uint8_t out[1 + UNLOCK_NONCE_LEN + KEYP_DEV_ID_LEN + 1];
        out[0] = FTYPE_CHALLENGE;
        uint8_t r = unlock_core_challenge_request("BLE", out + 1);
        if (r != UNLOCK_RES_OK) {
            uint8_t res[2] = { FTYPE_RESULT, r };
            tx_notify(conn, res, sizeof(res));
            return 0;
        }
        memcpy(out + 1 + UNLOCK_NONCE_LEN, key_provider_dev_id(),
               KEYP_DEV_ID_LEN);
        out[1 + UNLOCK_NONCE_LEN + KEYP_DEV_ID_LEN] = KEYP_KEY_VER;
        tx_notify(conn, out, sizeof(out));
        return 0;
    }

    case FTYPE_RESPONSE: {
        if (len < 1 + UNLOCK_NONCE_LEN + UNLOCK_HMAC_LEN) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        uint8_t r = unlock_core_verify_response(buf + 1, buf + 1 + UNLOCK_NONCE_LEN,
                                                "BLE", UNLOCK_TR_BLE, 0);
        uint8_t res[2] = { FTYPE_RESULT, r };
        tx_notify(conn, res, sizeof(res));
        return 0;
    }

    default:
        return 0;                       /* 未知 type 静默丢弃 */
    }
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &s_tx_uuid.u, .access_cb = tx_access,
              .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &s_tx_val_handle },
            { .uuid = &s_rx_uuid.u, .access_cb = rx_access,
              .flags = BLE_GATT_CHR_F_WRITE },
            { 0 },
        },
    },
    { 0 },
};

esp_err_t unlock_ble_stack_init(void)
{
    /* 顺序照抄官方 bleprph：gatt 服务框架 init → 预统计 → 注册。
     * 服务在 host sync 时自动 start，无需显式 start。 */
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_svcs);
    if (rc != 0) {
        printf("[UNLOCK-BLE] gatts_count_cfg FAILED rc=%d\n", rc);
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_svcs);
    if (rc != 0) {
        printf("[UNLOCK-BLE] gatts_add_svcs FAILED rc=%d\n", rc);
        return ESP_FAIL;
    }
    printf("[UNLOCK-BLE] GATT 解锁服务已注册\n");
    return ESP_OK;
}
