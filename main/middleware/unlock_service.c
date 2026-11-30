/**
 * @file    unlock_service.c
 * @brief   L3 中间层：WiFi 解锁服务（实现见头文件协议说明）
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "lwip/sockets.h"
#include "radio_service.h"
#include "key_provider.h"
#include "app_config.h"
#include "unlock_service.h"
#include "ota_service.h"
#include "geo_fence.h"
#include "gnss_atgm336h.h"
#include "telemetry_service.h"

#define UNLOCK_PORT         9911
#define UNLOCK_TASK_STACK   4096
#define UNLOCK_TASK_PRIO    3
#define UNLOCK_TASK_CORE    0

#define MAGIC               "ULCK"
#define MAGIC_LEN           4
#define NONCE_LEN           16
#define PHONE_ID_LEN        8
#define HMAC_LEN            32
#define DOMAIN              "UNLOCK1"

#define NONCE_CACHE_N       8        /* 防重放缓存 */
#define RATE_MIN_MS         1000     /* 解锁最小间隔 */
#define FAIL_LOCK_N         5        /* 连败 N 次进冷却 */
#define FAIL_COOL_MS        30000    /* 冷却时长 */

enum { P_HELLO = 1, P_CHALLENGE = 2, P_RESPONSE = 3, P_RESULT = 4,
       P_OTA_CHECK = 5,            /* P4-B：外部立即检查升级（无认证 + 限速） */
       P_GEO_CMD = 6,              /* P7：防丢设防/撤防（无认证 + 限速） */
       P_NMEA = 7,                 /* P7：NMEA 注入（仅 GEO_NMEA_INJECT=1 编译） */
       P_TLM_NOW = 8 };            /* P1：立即上报一帧遥测（无认证 + 限速） */

#define OTA_CHECK_MIN_MS    10000    /* 触发限速：≥10s 一次 */
/* 结果码 UNLOCK_RES_* 统一定义在 unlock_service.h（原名 ULK_*：
 * R_OK 与 POSIX 宏冲突改前缀，现随跨传输重构移入头文件） */

ESP_EVENT_DEFINE_BASE(UNLOCK_EVENTS);

typedef struct {
    TaskHandle_t    task;
    int             sock;                 /* -1 = 未 bind */
    uint8_t         nonce_cache[NONCE_CACHE_N][NONCE_LEN];
    int             nonce_head;
    int64_t         last_ok_ms;           /* 上次成功：限速用 */
    int             fail_streak;          /* 连续失败计数 */
    int64_t         lock_until_ms;        /* 冷却截止 */
} unlock_state_t;

static unlock_state_t s_u = { .sock = -1 };

/* ---------------- 报文收发 ---------------- */

/** 报文头：magic + type + ver，解析失败返回 -1 */
static int parse_header(const uint8_t *buf, int len)
{
    if (len < MAGIC_LEN + 2 || memcmp(buf, MAGIC, MAGIC_LEN) != 0) {
        return -1;
    }
    if (buf[MAGIC_LEN + 1] != 1) {                 /* ver 必须为 1 */
        return -1;
    }
    return buf[MAGIC_LEN];                          /* type */
}

/** nonce 是否已在缓存（重放判定） */
static bool nonce_seen(const uint8_t *nonce)
{
    for (int i = 0; i < NONCE_CACHE_N; i++) {
        if (memcmp(s_u.nonce_cache[i], nonce, NONCE_LEN) == 0) {
            return true;
        }
    }
    return false;
}

static void nonce_remember(const uint8_t *nonce)
{
    memcpy(s_u.nonce_cache[s_u.nonce_head], nonce, NONCE_LEN);
    s_u.nonce_head = (s_u.nonce_head + 1) % NONCE_CACHE_N;
}

/* ---------------- 协议核心（跨传输共享，见 unlock_service.h） ---------------- */

/** 成功/失败统一簿记 + 事件通告（核心层；传输层只管组包） */
static uint8_t core_succeed(uint8_t transport, uint32_t peer)
{
    s_u.last_ok_ms  = esp_timer_get_time() / 1000;
    s_u.fail_streak = 0;

    unlock_ok_data_t d = { .transport = transport, .peer = peer };
    esp_event_post(UNLOCK_EVENTS, UNLOCK_EVT_OK, &d, sizeof(d), 0);
    return UNLOCK_RES_OK;
}

static uint8_t core_fail(uint8_t reason, const char *why)
{
    s_u.fail_streak++;
    if (s_u.fail_streak >= FAIL_LOCK_N) {
        s_u.lock_until_ms = esp_timer_get_time() / 1000 + FAIL_COOL_MS;
        s_u.fail_streak   = 0;
        printf("[UNLOCK] 连败 %d 次，冷却 %ds\n", FAIL_LOCK_N,
               FAIL_COOL_MS / 1000);
    }
    printf("[UNLOCK] 拒绝: %s\n", why);
    return reason;
}

static bool core_locked(void)
{
    return esp_timer_get_time() / 1000 < s_u.lock_until_ms;
}

uint8_t unlock_core_challenge_request(const char *peer_tag,
                                      uint8_t nonce_out[UNLOCK_NONCE_LEN])
{
    if (core_locked()) {
        return UNLOCK_RES_RATE;
    }
    esp_fill_random(nonce_out, UNLOCK_NONCE_LEN);
    /* 挑战 nonce 先入缓存：RESPONSE 验过即焚，同一 nonce 第二次必 REPLAY。
     * 挑战洪泛会挤占缓存窗口（DoS 面），v1 接受，后续加每对端频率限制。 */
    nonce_remember(nonce_out);
    printf("[UNLOCK] 挑战发出 (%s)\n", peer_tag);
    return UNLOCK_RES_OK;
}

uint8_t unlock_core_verify_response(const uint8_t nonce[UNLOCK_NONCE_LEN],
                                    const uint8_t hmac[UNLOCK_HMAC_LEN],
                                    const char *peer_tag,
                                    uint8_t transport, uint32_t peer)
{
    int64_t now = esp_timer_get_time() / 1000;
    if (core_locked()) {
        return UNLOCK_RES_RATE;
    }
    if (s_u.last_ok_ms && now - s_u.last_ok_ms < RATE_MIN_MS) {
        return UNLOCK_RES_RATE;
    }
    if (!nonce_seen(nonce)) {
        return core_fail(UNLOCK_RES_REPLAY, "nonce 不在缓存（过期/伪造/重放）");
    }
    /* 一次性：验前先移除，同一 nonce 第二次必然 REPLAY */
    for (int i = 0; i < NONCE_CACHE_N; i++) {
        if (memcmp(s_u.nonce_cache[i], nonce, NONCE_LEN) == 0) {
            memset(s_u.nonce_cache[i], 0, NONCE_LEN);
            break;
        }
    }

    uint8_t expect[HMAC_LEN];
    esp_err_t err = key_provider_kdev_hmac(DOMAIN, nonce, NONCE_LEN, expect);
    if (err != ESP_OK) {
        printf("[UNLOCK] HMAC 计算失败: %s\n", esp_err_to_name(err));
        return UNLOCK_RES_BAD_MAC;                  /* 服务侧故障，按拒绝处理 */
    }

    /* 常量时间比对 */
    uint8_t diff = 0;
    for (int i = 0; i < HMAC_LEN; i++) {
        diff |= expect[i] ^ hmac[i];
    }
    if (diff != 0) {
        return core_fail(UNLOCK_RES_BAD_MAC, "HMAC 不匹配");
    }
    printf("[UNLOCK] 解锁成功 (%s)\n", peer_tag);
    return core_succeed(transport, peer);
}

/* ---------------- UDP 传输 ---------------- */

static void send_result(const struct sockaddr_in *dst, uint8_t result)
{
    uint8_t out[MAGIC_LEN + 2 + 1];
    memcpy(out, MAGIC, MAGIC_LEN);
    out[MAGIC_LEN]     = P_RESULT;
    out[MAGIC_LEN + 1] = 1;
    out[MAGIC_LEN + 2] = result;
    sendto(s_u.sock, out, sizeof(out), 0,
           (const struct sockaddr *)dst, sizeof(*dst));
}

/* ---------------- 主循环 ---------------- */

/** HELLO → 出挑战（安全簿记在核心层，UDP 只组包） */
static void handle_hello(const uint8_t *buf, int len,
                         const struct sockaddr_in *dst)
{
    if (len < MAGIC_LEN + 2 + PHONE_ID_LEN) {
        return;
    }
    uint8_t out[MAGIC_LEN + 2 + NONCE_LEN + KEYP_DEV_ID_LEN + 1];
    uint8_t *nonce = out + MAGIC_LEN + 2;

    uint8_t r = unlock_core_challenge_request("UDP", nonce);
    if (r != UNLOCK_RES_OK) {
        send_result(dst, r);
        return;
    }

    memcpy(out, MAGIC, MAGIC_LEN);
    out[MAGIC_LEN]     = P_CHALLENGE;
    out[MAGIC_LEN + 1] = 1;
    memcpy(nonce + NONCE_LEN, key_provider_dev_id(), KEYP_DEV_ID_LEN);
    out[MAGIC_LEN + 2 + NONCE_LEN + KEYP_DEV_ID_LEN] = KEYP_KEY_VER;

    sendto(s_u.sock, out, sizeof(out), 0,
           (const struct sockaddr *)dst, sizeof(*dst));
}

/** RESPONSE → 验 HMAC（核心层校验，UDP 只回结果） */
static void handle_response(const uint8_t *buf, int len,
                            const struct sockaddr_in *dst)
{
    if (len < MAGIC_LEN + 2 + NONCE_LEN + HMAC_LEN) {
        return;
    }
    const uint8_t *nonce = buf + MAGIC_LEN + 2;
    const uint8_t *rxmac = nonce + NONCE_LEN;

    uint8_t r = unlock_core_verify_response(nonce, rxmac, "UDP",
                                            UNLOCK_TR_UDP,
                                            dst->sin_addr.s_addr);
    if (r == UNLOCK_RES_OK) {
        printf("[UNLOCK] 对端 %s:%d\n",
               inet_ntoa(dst->sin_addr), (int)ntohs(dst->sin_port));
    }
    send_result(dst, r);
}

/** OTA_CHECK → 触发立即检查（无认证：manifest 自身签名兜底；10s 限速防滥用） */
static void handle_ota_check(const struct sockaddr_in *dst)
{
    static int64_t last_ms = -(int64_t)OTA_CHECK_MIN_MS;    /* 首次必放行（勿用 INT64_MIN：相减上溢回绕） */
    int64_t now = esp_timer_get_time() / 1000;
    if (now - last_ms < OTA_CHECK_MIN_MS) {
        send_result(dst, UNLOCK_RES_RATE);
        return;
    }
    last_ms = now;
    ota_service_kick();
    printf("[UNLOCK] OTA_CHECK 触发立即检查（来自 %s:%d）\n",
           inet_ntoa(dst->sin_addr), (int)ntohs(dst->sin_port));
    send_result(dst, UNLOCK_RES_OK);
}

/** GEO_CMD → 设防/撤防（payload[0]：1=设防 0=撤防；无认证 + 1s 限速）。
 * 局域网开发用入口，与 OTA_CHECK 同等信任级别；正式产品应走带认证通道。 */
static void handle_geo_cmd(const uint8_t *buf, int len,
                           const struct sockaddr_in *dst)
{
    static int64_t last_ms = -(int64_t)1000;    /* 首次必放行 */
    int64_t now = esp_timer_get_time() / 1000;
    if (now - last_ms < 1000) {
        send_result(dst, UNLOCK_RES_RATE);
        return;
    }
    if (len < MAGIC_LEN + 2 + 1) {
        return;
    }
    last_ms = now;

    uint8_t     cmd = buf[MAGIC_LEN + 2];
    esp_err_t   err = (cmd == 1) ? geo_fence_arm() : geo_fence_disarm();
    printf("[UNLOCK] GEO %s（来自 %s:%d）-> %s\n",
           cmd == 1 ? "设防" : "撤防",
           inet_ntoa(dst->sin_addr), (int)ntohs(dst->sin_port),
           err == ESP_OK ? "OK" : esp_err_to_name(err));
    send_result(dst, err == ESP_OK ? UNLOCK_RES_OK : UNLOCK_RES_FAIL);
}

#if GEO_NMEA_INJECT
/** NMEA → 注入测试语句（payload = '$' 开头的完整语句；P1 室内验收专用）。
 * 仅在 GEO_NMEA_INJECT=1 的测试构建里编译，生产构建该报文走静默丢弃。 */
static void handle_nmea(const uint8_t *buf, int len)
{
    if (len < MAGIC_LEN + 2 + 8 || len > MAGIC_LEN + 2 + 120) {
        return;                     /* 太短没有意义，太长超出语句缓冲 */
    }
    char line[128];
    int  n = len - (MAGIC_LEN + 2);
    memcpy(line, buf + MAGIC_LEN + 2, n);
    line[n] = '\0';
    if (line[0] != '$') {
        return;
    }
    gnss_inject_nmea(line);
}
#endif /* GEO_NMEA_INJECT */

/** P1 验收：立即上报一帧遥测（限速 ≥1s；WiFi 未连时任务侧静默丢弃）。 */
static void handle_tlm_now(struct sockaddr_in *dst)
{
    static int64_t last_ms = -(int64_t)1000;    /* 首次必放行 */
    int64_t now = esp_timer_get_time() / 1000;
    if (now - last_ms < 1000) {
        send_result(dst, UNLOCK_RES_RATE);
        return;
    }
    last_ms = now;
#if TELEMETRY_ENABLE
    telemetry_service_kick();
#endif
    printf("[UNLOCK] TLM now kick（来自 %s:%d）\n",
           inet_ntoa(dst->sin_addr), (int)ntohs(dst->sin_port));
    send_result(dst, UNLOCK_RES_OK);
}

static void unlock_task(void *arg)
{
    (void)arg;
    uint8_t rx[128];

    for (;;) {
        /* WiFi 有 IP 才监听；掉 IP 关 socket（配合兜底交替） */
        if (s_u.sock < 0) {
            if (!radio_service_wifi_connected()) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            s_u.sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s_u.sock < 0) {
                printf("[UNLOCK] socket FAILED errno=%d\n", errno);
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
            struct sockaddr_in addr = {
                .sin_family      = AF_INET,
                .sin_port        = htons(UNLOCK_PORT),
                .sin_addr.s_addr = htonl(INADDR_ANY),
            };
            if (bind(s_u.sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
                printf("[UNLOCK] bind :%d FAILED errno=%d\n",
                       UNLOCK_PORT, errno);
                close(s_u.sock);
                s_u.sock = -1;
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
            struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
            setsockopt(s_u.sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            printf("[UNLOCK] UDP :%d 监听中（HMAC-SHA256 挑战-响应）\n",
                   UNLOCK_PORT);
        }

        struct sockaddr_in src;
        socklen_t srclen = sizeof(src);
        int len = recvfrom(s_u.sock, rx, sizeof(rx), 0,
                           (struct sockaddr *)&src, &srclen);
        if (len <= 0) {
            /* 超时：回头检查 IP 是否还在 */
            if (!radio_service_wifi_connected()) {
                close(s_u.sock);
                s_u.sock = -1;
                printf("[UNLOCK] WiFi 掉线，停止监听\n");
            }
            continue;
        }

        int type = parse_header(rx, len);
        if (type == P_HELLO) {
            handle_hello(rx, len, &src);
        } else if (type == P_RESPONSE) {
            handle_response(rx, len, &src);
        } else if (type == P_OTA_CHECK) {
            handle_ota_check(&src);
        } else if (type == P_GEO_CMD) {
            handle_geo_cmd(rx, len, &src);
#if GEO_NMEA_INJECT
        } else if (type == P_NMEA) {
            handle_nmea(rx, len);
#endif
        } else if (type == P_TLM_NOW) {
            handle_tlm_now(&src);
        }
        /* 其它 type 静默丢弃 */
    }
}

esp_err_t unlock_service_start(void)
{
    if (s_u.task) {
        return ESP_OK;
    }
    esp_err_t err = key_provider_init();
    if (err != ESP_OK) {
        return err;
    }
    if (xTaskCreatePinnedToCore(unlock_task, "unlock", UNLOCK_TASK_STACK,
                                NULL, UNLOCK_TASK_PRIO, &s_u.task,
                                UNLOCK_TASK_CORE) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
