/**
 * @file    navscreen_server.c
 * @brief   L2 中间层：NavScreen 推帧接收服务实现
 *
 * 线程模型：
 *   navscreen 任务（core0, prio 3）：等 STA 连接 -> UDP 广播发现 ->
 *   TCP accept 循环 -> 逐客户端 recv 循环。收满一帧即翻缓冲置标志，
 *   永不阻塞等待 UI。
 *
 * 双缓冲：
 *   buf[0] / buf[1] 交替：一个给「网络收帧」，一个放「已收满待显示」。
 *   UI 取走 ready 帧的同时，网络侧已经在往另一块里灌下一帧，
 *   收帧与推屏并行，互不等待。
 *
 * 协议对齐策略：
 *   TCP 是字节流，断线重连/粘包都可能让帧边界错位。任何时候 MAGIC
 *   不对就逐字节滑动扫描，直到重新找到 "NA"，保证一次错位只丢一小段。
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "navscreen_server.h"
#include "radio_service.h"

/* ---------------- 协议常量 ---------------- */

#define NAV_MAGIC0          0x4E            /* 'N' */
#define NAV_MAGIC1          0x41            /* 'A' */
#define NAV_TYPE_FRAME      0x01
#define NAV_TYPE_HEARTBEAT  0x02
#define NAV_HDR_LEN         7               /* MAGIC(2)+TYPE(1)+LEN(4) */
#define NAV_TCP_PORT        3333
#define NAV_ANNOUNCE_PORT   4445            /* UDP 广播端口（App 自动发现用） */

/* ---------------- 模块状态 ---------------- */

static uint16_t *s_buf[2];              /* PSRAM 双缓冲 */
static const uint16_t *s_ready;         /* 已收满待显示的帧（NULL=无） */
static uint16_t       *s_recv;          /* 网络侧正在灌的缓冲 */
static volatile bool    s_started;
static volatile bool    s_client_on;
static volatile uint32_t s_frames;
static char             s_ip_str[16];       /* 当前 STA IP（点分十进制） */

/* ---- 传输侧打点（性能定位用）----
 *
 * 每帧一行，四个数就能把瓶颈定位到具体环节：
 *   calls     本帧 recv() 返回次数。≈ 181 (261120/1440) → 每次只有一个 MSS，
 *             说明窗口/流控卡住；≈ 5~10 → 大块到达，属正常
 *   avg       单次平均字节数
 *   speed     本帧实际接收速率
 *   gap       上一帧收满到本帧开始接收的空窗（手机端不出帧则此值大） */
static uint32_t s_rx_calls;             /* 本帧 recv() 次数 */
static int64_t  s_rx_end_us;            /* 上一帧收满的时刻 */

/* ---------------- 帧头解析 ---------------- */

/**
 * 从 socket 精确读 n 字节。返回 false 表示连接已断（含对端优雅关闭）。
 */
static bool recv_all(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    size_t   got = 0;

    while (got < n) {
        int r = recv(fd, p + got, n - got, 0);
        if (r <= 0) {
            return false;               /* 0=对端关闭 <0=错误 */
        }
        got += (size_t)r;
        s_rx_calls++;
    }
    return true;
}

/**
 * 读取并校验一个帧头。
 * @return  >0: payload 长度（type 已通过出参返回）
 *          -1: 连接断开
 *          0:  MAGIC 错位（调用方进入滑动扫描）
 */
static int read_header(int fd, uint8_t *type, uint32_t *len)
{
    uint8_t h[NAV_HDR_LEN];

    if (!recv_all(fd, h, sizeof(h))) {
        return -1;
    }
    if (h[0] != NAV_MAGIC0 || h[1] != NAV_MAGIC1) {
        return 0;
    }
    *type = h[2];
    *len  = (uint32_t)h[3] | ((uint32_t)h[4] << 8) |
            ((uint32_t)h[5] << 16) | ((uint32_t)h[6] << 24);
    return (int)*len;
}

/* ---------------- 客户端服务循环 ---------------- */

static void serve_client(int fd)
{
    uint8_t type;
    uint32_t len;

    printf("[NAVS] client serving\n");

    for (;;) {
        int plen = read_header(fd, &type, &len);
        if (plen < 0) {
            break;                          /* 连接断开 */
        }
        if (plen == 0) {
            /* MAGIC 错位：逐字节滑动扫描，找回帧边界 */
            uint8_t b;
            bool found = false;
            for (int i = 0; i < 4096 && !found; i++) {
                if (!recv_all(fd, &b, 1)) {
                    return;
                }
                if (b == NAV_MAGIC0) {
                    uint8_t n1;
                    if (!recv_all(fd, &n1, 1)) {
                        return;
                    }
                    if (n1 == NAV_MAGIC1) {
                        found = true;       /* 重新对齐，回到正常解析 */
                    }
                }
            }
            if (!found) {
                break;
            }
            continue;
        }

        if (type == NAV_TYPE_FRAME && len == NAVSCREEN_FRAME_SZ) {
            /* 收满一帧：翻缓冲、置标志。UI 取走 s_ready 的同时
             * 下一帧灌进另一块，两边并行。 */
            int64_t t0  = esp_timer_get_time();
            int64_t gap = s_rx_end_us ? (t0 - s_rx_end_us) : 0;
            s_rx_calls = 0;

            if (!recv_all(fd, s_recv, NAVSCREEN_FRAME_SZ)) {
                break;
            }

            int64_t t1 = esp_timer_get_time();
            int64_t dt = t1 - t0;
            s_rx_end_us = t1;

            s_ready = s_recv;
            s_recv  = (s_recv == s_buf[0]) ? s_buf[1] : s_buf[0];
            s_frames++;

            /* 传输侧打点：定位「每次一个 MSS」还是「整帧就是慢」 */
            printf("[NAVS] rx %" PRIu32 "ms calls=%" PRIu32 " avg=%" PRIu32
                   "B speed=%" PRIu32 "KB/s gap=%" PRIu32 "ms\n",
                   (uint32_t)(dt / 1000), s_rx_calls,
                   s_rx_calls ? (uint32_t)(NAVSCREEN_FRAME_SZ / s_rx_calls) : 0,
                   dt > 0 ? (uint32_t)((uint64_t)NAVSCREEN_FRAME_SZ * 1000 / (uint64_t)dt) : 0,
                   (uint32_t)(gap / 1000));
        } else if (type == NAV_TYPE_HEARTBEAT && len >= 1) {
            uint8_t seq;
            if (!recv_all(fd, &seq, 1)) {
                break;
            }
            uint8_t hb[NAV_HDR_LEN + 1] = {
                NAV_MAGIC0, NAV_MAGIC1, NAV_TYPE_HEARTBEAT,
                0x01, 0x00, 0x00, 0x00,         /* LEN=1 (uint32 小端) */
                seq
            };
            (void)send(fd, hb, sizeof(hb), 0);
        } else {
            /* 未知类型/长度：丢弃 payload，继续（防错位扩散） */
            uint8_t sink[256];
            uint32_t left = len;
            while (left > 0) {
                uint32_t chunk = left > sizeof(sink) ? sizeof(sink) : left;
                if (!recv_all(fd, sink, chunk)) {
                    return;
                }
                left -= chunk;
            }
        }
    }
}

/* ---------------- TCP 服务任务 ---------------- */

/* ---------------- UDP 发现广播 ----------------
 *
 * 仪表盘以 STA 模式挂在手机热点下时，IP 由手机 DHCP 分配，App 无从得知。
 * 这里每秒向 255.255.255.255:4445 广播一次自己的 IP，
 * App 监听该端口即可自动找到设备，无需手输任何地址。
 */
#define NAV_ANNOUNCE_INTERVAL_MS 1000

static void navscreen_get_ip(char *out, size_t out_len)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info = { 0 };

    out[0] = '\0';
    if (sta != NULL && esp_netif_get_ip_info(sta, &ip_info) == ESP_OK &&
        ip_info.ip.addr != 0) {
        esp_ip4addr_ntoa(&ip_info.ip, out, (int)out_len);
    }
}

static void announce_task(void *arg)
{
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        vTaskDelete(NULL);
        return;
    }
    int bcast = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    char msg[48];
    for (;;) {
        char ip[16];
        navscreen_get_ip(ip, sizeof(ip));
        if (ip[0] != '\0') {
            int n = snprintf(msg, sizeof(msg), "NAVSCREEN|%s|%d", ip, NAV_TCP_PORT);
            struct sockaddr_in dst = { 0 };
            dst.sin_family      = AF_INET;
            dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            dst.sin_port        = htons(NAV_ANNOUNCE_PORT);
            (void)sendto(fd, msg, n, 0, (struct sockaddr *)&dst, sizeof(dst));
        }
        vTaskDelay(pdMS_TO_TICKS(NAV_ANNOUNCE_INTERVAL_MS));
    }
}

static void navscreen_task(void *arg)
{
    (void)arg;

    /* ---- 1. 等 radio_service 把 STA 连上（射频归 radio_service 管，
     *       凭证在设备设置页录入、存 NVS。这里只等结果。） ---- */
    printf("[NAVS] waiting for WiFi STA (device settings -> phone hotspot)...\n");
    while (!radio_service_wifi_connected()) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    navscreen_get_ip(s_ip_str, sizeof(s_ip_str));
    printf("[NAVS] STA up: IP=%s, TCP listening on %d\n", s_ip_str, NAV_TCP_PORT);

    /* ---- 2. UDP 发现广播（独立低负载任务） ---- */
    if (xTaskCreatePinnedToCore(announce_task, "navs-ann", 3072,
                                NULL, 2, NULL, 0) != pdPASS) {
        printf("[NAVS] announce task FAILED (App 需手输 IP)\n");
    }

    /* ---- 3. TCP 服务端 ---- */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        printf("[NAVS] socket FAILED\n");
        vTaskDelete(NULL);
        return;
    }
    int reuse = 1;
    (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = { 0 };
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);   /* AP 网段 192.168.4.1 */
    addr.sin_port        = htons(NAV_TCP_PORT);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(srv, 1) != 0) {
        printf("[NAVS] bind/listen FAILED errno=%d\n", errno);
        close(srv);
        vTaskDelete(NULL);
        return;
    }
    printf("[NAVS] TCP listening on %d\n", NAV_TCP_PORT);

    /* ---- 3. accept 循环（单客户端） ---- */
    for (;;) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        int fd = accept(srv, (struct sockaddr *)&cli, &clen);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        int to = 5000;                       /* 5s 无数据视为断开 */
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
        s_client_on = true;
        serve_client(fd);
        s_client_on = false;
        close(fd);
        printf("[NAVS] client gone, total frames=%" PRIu32 "\n", s_frames);
    }
}

/* ---------------- 公共接口 ---------------- */

esp_err_t navscreen_server_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    for (int i = 0; i < 2; i++) {
        s_buf[i] = heap_caps_calloc(1, NAVSCREEN_FRAME_SZ, MALLOC_CAP_SPIRAM);
        if (s_buf[i] == NULL) {
            printf("[NAVS] PSRAM alloc FAILED (%d/%d)\n", i + 1, 2);
            return ESP_ERR_NO_MEM;
        }
    }
    s_recv  = s_buf[0];
    s_ready = NULL;

    s_ip_str[0] = '\0';

    s_started = true;

    if (xTaskCreatePinnedToCore(navscreen_task, "navscreen", 8192,
                                NULL, 3, NULL, 0) != pdPASS) {
        s_started = false;
        return ESP_ERR_NO_MEM;
    }
    printf("[NAVS] server starting (跟随 radio_service 的 STA 连接)\n");
    return ESP_OK;
}

bool navscreen_frame_ready(void)
{
    return s_ready != NULL;
}

const uint16_t *navscreen_frame_take(void)
{
    const uint16_t *f = s_ready;
    s_ready = NULL;
    return f;
}

bool navscreen_client_connected(void)
{
    return s_client_on;
}

uint32_t navscreen_frame_count(void)
{
    return s_frames;
}

const char *navscreen_ip(void)
{
    return s_ip_str;
}
