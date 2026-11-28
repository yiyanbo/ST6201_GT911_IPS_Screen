/**
 * @file    navscreen_server.h
 * @brief   L2 中间层：NavScreen 推帧接收服务（STA 跟随 + TCP + 协议解析）
 *
 * 职责边界：
 *   - 只负责「网络收帧」：TCP 服务端、应用层帧格式解析、UDP 发现广播
 *   - 不碰屏幕：完整帧写入 PSRAM 双缓冲后置标志，由应用层取走并推送
 *     （面板的唯一写者是 screen 任务，见 app_ui.c 的合成器纪律）
 *   - 不碰射频：WiFi 的开关与 STA 连接全部归 radio_service（设置页录入
 *     凭证、NVS 保存）。本模块只等 radio_service_wifi_connected() 为真，
 *     然后在 STA 网口上服务 TCP 3333，并每秒 UDP 广播自己的 IP 供 App 发现。
 *
 * 协议见 .workbuddy/navscreen_protocol_v1.md：
 *   MAGIC(2)="NA" + TYPE(1) + LEN(4 小端) + PAYLOAD
 *   TYPE 0x01 = 480x272 RGB565 小端整帧（261120 B）
 *   TYPE 0x02 = 心跳（1 B 序号，原样回一个 0x02 帧）
 */
#ifndef NAVSCREEN_SERVER_H
#define NAVSCREEN_SERVER_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAVSCREEN_W          480
#define NAVSCREEN_H          272
#define NAVSCREEN_NPIX       (NAVSCREEN_W * NAVSCREEN_H)
#define NAVSCREEN_FRAME_SZ   (NAVSCREEN_NPIX * 2)   /* 261120 B RGB565 小端 */

/**
 * @brief 启动收帧服务任务（幂等：重复调用直接返回）
 *
 * 任务先阻塞等待 radio_service 完成 STA 连接（凭证由设备设置页录入），
 * 连上后在 STA 网口服务 TCP 3333，并每秒向 255.255.255.255:4445 广播
 * "NAVSCREEN|<ip>|3333" 供 App 自动发现。
 */
esp_err_t navscreen_server_start(void);

/** @brief 是否有未被取走的新帧 */
bool navscreen_frame_ready(void);

/**
 * @brief 取走当前完整帧（清除 ready 标志）
 * @return 帧指针（PSRAM，长度 NAVSCREEN_NPIX 个 uint16_t）；无新帧返回 NULL
 *
 * 指针在下一次「新帧收满」前保持有效——双缓冲会交替，不会覆盖刚取走的
 * 下一块，但连续两帧内必须用完。
 */
const uint16_t *navscreen_frame_take(void);

/** @brief 手机客户端是否处于 TCP 连接中 */
bool navscreen_client_connected(void);

/** @brief 累计收到的完整视频帧数 */
uint32_t navscreen_frame_count(void);

/** @brief 当前 STA IP（点分十进制字符串；未连接时为空串） */
const char *navscreen_ip(void);

#ifdef __cplusplus
}
#endif

#endif /* NAVSCREEN_SERVER_H */
