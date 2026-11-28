/**
 * @file    page_status.h
 * @brief   L5 应用层：系统状态页（内存 / 任务 / 运行时长 / 版本）
 *
 * 定位是「现场诊断页」：不接业务数据，只回答"板子现在健不健康"。
 * 内存取 free 与历史最低（low）两个值 —— 后者才是判断泄漏的依据，
 * 只报 free 会被瞬时波动带偏。
 */
#ifndef PAGE_STATUS_H
#define PAGE_STATUS_H

#include "ui_router.h"

#ifdef __cplusplus
extern "C" {
#endif

const ui_page_t *page_status_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* PAGE_STATUS_H */
