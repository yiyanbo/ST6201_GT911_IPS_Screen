/**
 * @file    lv_theme_app.h
 * @brief   L3 抽象层：全局视觉主题（语义色 token + 字号 + 基础样式）
 *
 * 为什么单独一层：
 *   手写 UI 时代，配色散落在 ui_drawer.c / app_menu.c / app_right_panel.c，
 *   各写各的宏。LVGL 重做后页面会变多，颜色必须收口到一处，否则改一次配色
 *   要翻七八个文件。本层只提供「语义 token -> lv_style 设置」的映射，
 *   不含任何具体页面元素。
 *
 * 色值来源：全部取自现有手写实现，视觉与之前完全一致（迁移不换脸）。
 *   ui_drawer.c   抽屉底/描边
 *   app_menu.c    按钮常态/按下/描边/文字
 *   app_right_panel.c  主文字/次要文字/分隔线
 */
#ifndef LV_THEME_APP_H
#define LV_THEME_APP_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 语义色 ---------------- */
#define THEME_COL_SURFACE       lv_color_hex(0x000000)  /* 抽屉底：黑 */
#define THEME_OPA_SURFACE       160                     /* ≈62%，与 DRW_FILL_ALPHA 同档 */
#define THEME_COL_EDGE          lv_color_hex(0xFFFFFF)  /* 抽屉描边：白 */
#define THEME_OPA_EDGE          70                      /* = DRW_BORDER_ALPHA，勾得出边界但不刺眼 */

#define THEME_COL_BTN           lv_color_hex(0xB8C4D0)  /* 按钮常态（0xBE3A） */
#define THEME_COL_BTN_DOWN      lv_color_hex(0x8A98A8)  /* 按钮按下（0x8CD5） */
#define THEME_COL_BTN_BORDER    lv_color_hex(0x6E7C8C)  /* 常态描边（0x7C53） */
#define THEME_COL_ACCENT        lv_color_hex(0x396DA4)  /* 选中描边（0x3B74） */
#define THEME_COL_BTN_TEXT      lv_color_hex(0x192A32)  /* 深墨蓝文字（0x1926） */

#define THEME_COL_TEXT          lv_color_hex(0xFFFFFF)  /* 主文字：时间/温度 */
#define THEME_COL_TEXT_MUTED    lv_color_hex(0xC0C6C6)  /* 次要文字（0xC618） */
#define THEME_COL_SEP           lv_color_hex(0x424442)  /* 分隔线（0x4208） */

/* ---------------- 几何 ---------------- */
#define THEME_RADIUS_BTN        12
#define THEME_RADIUS_CARD       8
#define THEME_RADIUS_PANEL      20                      /* = DRW_RADIUS，抽屉四角 */
#define THEME_DRAWER_W          160                     /* 与 ui_drawer.h 一致 */
#define THEME_GRAB_W            16                      /* = DRW_GRAB_W，边缘抓取带 */

/* ---------------- 字号 ----------------
 * 数字/拉丁：Montserrat（表格式数字字形，等宽感更好）
 * 中文：思源黑体 16 CJK（约 1000 常用汉字，覆盖界面全部文案）
 * 两族通过 fallback 链互兜：缺字自动落到另一族，调用方不用判断字符类型。 */
extern const lv_font_t *theme_font_num_big;   /* 28：时间、温度主数字 */
extern const lv_font_t *theme_font_num_mid;   /* 20：卫星数等中号数字 */
extern const lv_font_t *theme_font_text;      /* 16：正文、标签、日期 */

/**
 * @brief 初始化主题（构造带 fallback 的字体副本）
 * @note  必须在任何页面创建之前调用一次；重复调用安全。
 */
void theme_init(void);

/** @brief 抽屉 / 面板容器：黑底半透明 + 白细描边 + 无内边距 */
void theme_apply_panel(lv_obj_t *obj);

/** @brief 按钮：淡蓝灰底 + 圆角 + 按下切色（LV_STATE_PRESSED 内置） */
void theme_apply_btn(lv_obj_t *obj);

/** @brief 普通文字标签：设字体与颜色，去掉默认内边距 */
void theme_apply_label(lv_obj_t *obj, const lv_font_t *font, lv_color_t color);

#ifdef __cplusplus
}
#endif

#endif /* LV_THEME_APP_H */
