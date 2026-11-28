/**
 * @file    ipc_bus.h
 * @brief   L2 中间层：任务间 IPC 总线（设计包 06§2.1 全量 10 条）
 *
 * 设计要点（06§2.3）：所有 IPC 传值不传指针——最大元素 gnss_fix_t 48B，
 * 传值总量 <2KB/s，换来的是零生命周期管理、零跨核 cache 问题。
 *
 * 溢出策略（06§2.2）按数据类型分四类：
 *   姿态/定位 = 丢旧保新（队列满时生产者先取走最旧再入队）
 *   事件类    = 丢新或阻塞
 *   告警类    = 不可丢（事件组位 sticky）
 *   显示 flush = 不丢可阻塞
 *
 * 消息结构体大小为设计冻结值，用静态断言锁定，防止后续加字段悄悄变。
 */
#ifndef IPC_BUS_H
#define IPC_BUS_H

#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================= 消息类型（大小冻结） ================= */

/** qImuSample 元素：12 B（06§2.1） */
typedef struct {
    float roll, pitch, yaw;     /* deg */
} ipc_imu_sample_t;

/** qTouchEvent 元素：16 B（06§2.1） */
typedef struct {
    int16_t  x, y;              /* 面板坐标 */
    uint8_t  type;              /* 0=NONE 1=DOWN 2=MOVE 3=UP（同 touch_ev_type_t 值域） */
    uint8_t  pressed;           /* 1 = 仍有接触 */
    uint16_t seq;               /* 事件序号（去重/对账用） */
    uint32_t ts_ms;
    uint32_t reserved;          /* 补齐到 16 B（冻结值） */
} ipc_touch_event_t;

/** qGnssFix / qGeoLoc 元素：48 B（06§2.1） */
typedef struct {
    double   lat, lon;          /* deg，WGS84 */
    float    alt_m;
    float    speed_mps;
    float    course_deg;
    uint8_t  sats;
    uint8_t  fix;               /* 0=无效 2=2D 3=3D */
    uint8_t  month, day;
    uint8_t  hour, min, sec;
    uint16_t year;
    uint32_t ts_ms;
} ipc_gnss_fix_t;

/** qDispFlush 元素：12 B（06§2.1 冻结 8B，P1 修正案 +4B，见下方说明）
 *
 * 修正案说明：LVGL 部分渲染的 flush 需要指明「哪个 draw buffer」，
 * 但指针不进 IPC（传值纪律），只传缓冲序号（0/1），指针映射表在
 * lvgl_port 内部。渲染/推屏的并行安全由 LVGL 双缓冲 + flush_ready
 * 握手机制保证（缓冲在 flush_ready 之前不会被渲染方复用）。 */
typedef struct {
    uint16_t x1, y1, x2, y2;    /* 闭区间 */
    uint16_t buf_idx;           /* draw buffer 序号（lvgl_port 映射表） */
    uint16_t reserved;
} ipc_disp_flush_t;

/** qNvsWrite 元素：12 B（同 key 覆盖由 tskComm 侧聚合实现） */
typedef struct {
    uint32_t key;               /* NVS key 枚举（P4 定义） */
    uint8_t  type;              /* 0=u32 1=i32 2=str 3=blob */
    uint8_t  op;                /* 0=write 1=erase */
    uint16_t len;               /* str/blob 长度 */
    uint32_t value;             /* u32/i32 值或 blob 首字（P0 仅占位） */
} ipc_nvs_write_t;

/** qOtaState 元素：12 B（P4-A 扩容：+error；#34/#38 契约修订）
 *  队列深度 1 + xQueueOverwrite：只保留最新状态，UI 轮询永远拿到最新进度 */
typedef struct {
    uint32_t state;             /* OTA 状态枚举（ota_service.h 定义） */
    uint32_t progress_permil;   /* 0~1000 */
    uint16_t error;             /* ota_err_t（0=无错） */
    uint16_t reserved;
} ipc_ota_state_t;

/* ================= 事件组位定义 ================= */

/** egAlarm：4 bit，sticky，置位后由 svcAlarm 清零（06§2.2 告警红线） */
#define IPC_ALARM_TIPOVER    ((EventBits_t)BIT0)   /* tskAtt：倾倒 */
#define IPC_ALARM_GEOFENCE   ((EventBits_t)BIT1)   /* geofence：越界 */
#define IPC_ALARM_COMM       ((EventBits_t)BIT2)   /* tskComm：链路失联 */
#define IPC_ALARM_RSVD       ((EventBits_t)BIT3)   /* 预留 */

/** evLowPower：2 bit，sticky（06§2.1） */
#define IPC_LP_SCREEN_OFF    ((EventBits_t)BIT0)
#define IPC_LP_DEEPSLEEP_ARM ((EventBits_t)BIT1)

/* ================= 句柄集 ================= */

typedef struct {
    QueueHandle_t       q_imu_sample;    /* 深度4  x 12B  tskAtt 消费 */
    QueueHandle_t       q_touch_event;   /* 深度8  x 16B  tskTouchUI 消费 */
    QueueHandle_t       q_gnss_fix;      /* 深度1  x 48B  覆盖式 */
    QueueHandle_t       q_disp_flush;    /* 深度2  x  8B  tskDisp 消费，不丢 */
    SemaphoreHandle_t   sem_dma_done;    /* 二值，DMA 完成 ISR give */
    QueueHandle_t       q_nvs_write;     /* 深度16 x 12B  tskComm 消费 */
    EventGroupHandle_t  eg_alarm;        /* 4 bit sticky */
    QueueHandle_t       q_ota_state;     /* 深度4  x  8B  丢新 */
    EventGroupHandle_t  ev_low_power;    /* 2 bit sticky */
    QueueHandle_t       q_geo_loc;       /* 深度1  x 48B  覆盖式 */
} ipc_bus_t;

/**
 * @brief 创建全部 10 条 IPC（幂等：重复调用返回已建实例）
 * @note  必须在任何任务启动前调用（main 启动路径最早段）
 */
esp_err_t ipc_bus_init(void);

/** @brief 取 IPC 总线句柄集（未初始化时返回 NULL） */
ipc_bus_t *ipc_bus(void);

#ifdef __cplusplus
}
#endif

#endif /* IPC_BUS_H */
