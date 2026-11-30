/**
 * @file    ota_service.h
 * @brief   L3 中间层：双分区 OTA 服务（06§5 + #34/#38 复核方案）
 *
 * 职责：
 *   - manifest 轮询（局域网 HTTP，P4-A）→ 下载 → 校验 → 写备槽 → 切槽重启
 *   - TRIAL 期开机自检（ota_selftest.c）→ mark valid / 自动回滚
 *   - ota_fail 连续失败计数（NVS，≥3 BLOCKED 停自动升级）
 *   - 状态经 qOtaState（ipc_bus，深度 1 覆盖写）广播给 UI
 *
 * 防砖链（缺一不可，#32 P0）：
 *   bootloader 回滚（sdkconfig）→ TRIAL 硬项自检 → mark valid → ota_fail 计数
 *
 * 签名（P4-A 应用内验签，不烧 eFuse）：
 *   manifest.json 原始字节 + manifest.sig（64B raw r||s），ECDSA P-256，
 *   公钥编译进 ota_pubkey.h；验签通过才 esp_ota_set_boot_partition。
 *   防服务器被攻破/网络篡改；不防本地 UART 刷机（那是 Secure Boot 的事，P4-B）。
 */
#ifndef OTA_SERVICE_H
#define OTA_SERVICE_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 状态机（06§5.6 + #34 表：FAILED/BLOCKED 分支） */
typedef enum {
    OTA_ST_IDLE = 0,            /* 上电初始化完成，等轮询点 */
    OTA_ST_CHECK,               /* 拉 manifest + 验签 + 版本/槽位判定 */
    OTA_ST_DOWNLOADING,         /* 分块下载写槽 */
    OTA_ST_VERIFYING,           /* SHA-256 全文比对 + esp_ota_end */
    OTA_ST_PENDING_REBOOT,      /* set_boot 完成，等重启 */
    OTA_ST_TRIAL,               /* 新固件首启，硬项自检中 */
    OTA_ST_VALID,               /* 自检通过，正常服役 */
    OTA_ST_FAILED,              /* 本轮失败，退避等重试 */
    OTA_ST_BLOCKED,             /* 连续失败 ≥3，停自动升级（USB 刷机解锁） */
    OTA_ST_UPTODATE,            /* 手动检查完无更新（q_ota_state 深度1覆盖写，
                                   CHECK→IDLE 背靠背会被覆盖丢 CHECK，UI 收不到
                                   「检查发生过」——1.0.17 实测踩坑，改专用状态） */
    OTA_ST_NOWIFI,              /* 手动触发但 WiFi 未连（1.0.18 实测踩坑：
                                   此前该路径完全静默，连点无任何反馈） */
} ota_state_t;

/* 错误码（#34 错误码枚举；经 qOtaState.error 上报 UI） */
typedef enum {
    OTA_ERR_NONE = 0,
    OTA_ERR_NET,                /* 连接/收发失败 */
    OTA_ERR_HTTP,               /* HTTP 状态非 200 / Content-Length 不符 */
    OTA_ERR_SHA,                /* SHA-256 全文不符 */
    OTA_ERR_SIG,                /* manifest 验签失败 */
    OTA_ERR_SIZE,               /* 镜像大于槽位余量 */
    OTA_ERR_BEGIN,              /* esp_ota_begin 失败（含 PENDING_VERIFY 拒绝） */
    OTA_ERR_WRITE,              /* esp_ota_write / 下载中断 */
    OTA_ERR_SETBOOT,            /* set_boot_partition 失败 */
    OTA_ERR_TRIAL_HARD,         /* TRIAL 硬项自检失败（将回滚） */
    OTA_ERR_TRIAL_SOFT,         /* 软项未达（只上报不回滚） */
    OTA_ERR_ROLLBACK,           /* 已回滚到上一槽 */
    OTA_ERR_BLOCKED,            /* 处于 BLOCKED（禁自动升级） */
} ota_err_t;

/** @brief 创建 OTA 任务并执行开机簿记（幂等；TRIAL 自检在任务内做） */
esp_err_t ota_service_start(void);

/**
 * @brief 注入「屏首帧 ACK」判据回调（L5 → L3 单向上行，#38 修正案）
 *
 * 本层不可直接调 L4（lvgl_port），由应用层注册 lvgl_port_first_flush_done。
 * 未注册时 TRIAL 自检的屏项视为通过（如 LVGL 未启用路径）。
 */
void ota_service_set_screen_ready_fn(bool (*fn)(void));

/** @brief 当前状态（UI/诊断直查，不必等队列） */
ota_state_t ota_service_state(void);

/** @brief 最近一次错误码 */
ota_err_t ota_service_last_error(void);

/** @brief 连续失败计数（NVS ota_fail，UI 显示用；≥3 即 BLOCKED） */
uint8_t ota_service_fail_count(void);

/**
 * @brief 请求立即检查一次升级（P4-B：UDP OTA_CHECK 触发，无认证 + 限速在传输侧）
 *
 * 只把下次轮询时刻提前到当前；不重置失败退避（连续失败仍按
 * 5m→30m→6h 序列，触发不会变成 DoS 放大器）。任务未启动时静默忽略。
 * 任意任务上下文可调（L3 内 unlock_service UDP 收帧路径）。
 */
void ota_service_kick(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_SERVICE_H */
