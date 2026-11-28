/**
 * @file    ui_router.h
 * @brief   L3 抽象层：子页面路由（推入 / 返回 + 转场动画）
 *
 * 为什么需要这一层：
 *   主页是「底图 + 左右抽屉」，一直常驻；设置页、状态页这类子页面需要
 *   「盖上来一屏、返回时还原」。如果直接 lv_obj_clean(screen) 重建主页，
 *   底图描述符、抽屉位置、定时器全要重来一遍，返回时还会闪一下。
 *   路由层把子页面装进一个独立的全屏容器，主页对象一个都不动。
 *
 * 转场：新页从右侧 480px 滑入（320ms ease-out），返回时滑回右侧（240ms）。
 *   容器本身透明，所以滑入过程中左侧露出的仍是主页 —— 形成「推入」观感。
 *
 * 层级：页面栈深度上限 UI_ROUTER_MAX_DEPTH。不追求无限深，
 *   480×272 的屏上一屏只承载一件事，4 层足够且能防止误操作把栈塞爆。
 */
#ifndef UI_ROUTER_H
#define UI_ROUTER_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_ROUTER_MAX_DEPTH   4

/** 页面描述：调用方只声明，不持有对象 */
typedef struct {
    const char *name;                   /* 日志用，如 "settings" */
    void      (*build)(lv_obj_t *page); /* 在 page（全屏空容器）上建内容 */
    void      (*update)(void);          /* 可选：1s 心跳时刷新，可为 NULL */
} ui_page_t;

/**
 * @brief 注册“背景层显隐”钩子（可选）
 *
 * 转场骨架动画（UI_ROUTER_SKELETON）需要在推入期间把主页的背景元素
 * （抽屉、抓取条等）让开并隐藏，避免它们参与逐帧重绘。
 *
 * 这些元素属于 L5 应用层，路由层不该认识它们，所以只留一个回调：
 * 路由层在推入前后调用 fn(false) / fn(true)，具体藏什么由注册方决定。
 * 钩子内部不允许开动画 —— 转场期间只能有一个动画在跑。
 */
void ui_router_set_backdrop_hook(void (*fn)(bool visible));

/**
 * @brief 初始化路由层（创建透明全屏容器，初始隐藏）
 * @param screen 通常是 lv_screen_active()
 */
void ui_router_init(lv_obj_t *screen);

/** @brief 推入一页；栈满或参数非法返回 false */
bool ui_router_push(const ui_page_t *page);

/** @brief 返回上一页；已在主页则返回 false */
bool ui_router_pop(void);

/** @brief 是否有子页在前台（主页心跳可据此跳过无谓刷新） */
bool ui_router_active(void);

/** @brief 主页心跳转发：只刷新栈顶页 */
void ui_router_tick(void);

/**
 * @brief 在当前页顶部建一条标题栏（返回箭头 + 居中标题）
 * @return 标题栏下方的内容容器（已设好位置/尺寸/裁剪），供页面往里加控件
 *
 * 返回箭头只占左侧 44px，右侧留空保持标题视觉居中。
 */
lv_obj_t *ui_router_page_header(lv_obj_t *page, const char *title);

/* ---------------- 卡片式列表项（设置页/状态页共用） ----------------
 * 两处都要画「一行标签 + 右侧值」的紧凑行，抽出来避免各写一遍坐标。
 */

/** @brief 建一行：左侧 title（16 号），右侧 value（16 号，右对齐）。返回 value 标签供更新 */
lv_obj_t *ui_router_row(lv_obj_t *parent, const char *title, const char *value, int y);

/** @brief 建一条 1px 分隔线 */
void ui_router_sep(lv_obj_t *parent, int y);

#ifdef __cplusplus
}
#endif

#endif /* UI_ROUTER_H */
