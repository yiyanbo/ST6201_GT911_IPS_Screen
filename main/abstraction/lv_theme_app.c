/**
 * @file    lv_theme_app.c
 * @brief   L3 抽象层：全局视觉主题实现
 */
#include <stdbool.h>
#include <stdio.h>
#include "lv_theme_app.h"
#include "lv_font_gbk.h"
#include "font_gbk.h"
#include "assets_store.h"

const lv_font_t *theme_font_num_big;
const lv_font_t *theme_font_num_mid;
const lv_font_t *theme_font_text;

/* 字体副本：LVGL 内置字体是 const，无法直接改 fallback 字段，
 * 所以拷一份结构体出来（dsc 指针仍指向原字体数据，不复制字形，零额外 flash）。 */
static lv_font_t s_font_num_big;
static lv_font_t s_font_num_mid;
static lv_font_t s_font_text;

static bool s_inited;

void theme_init(void)
{
    if (s_inited) {
        return;
    }

    /* ★ 中文字体必须用工程自己的 GBK 点阵字库，不能用 LVGL 内置的
     *   SOURCE_HAN_SANS_SC_16_CJK —— 后者只有 1126 个汉字，且是日文/繁体
     *   混合子集（営図塩國圍塊嗎嘛），「蓝」「牙」「设」「开」「关」「网」
     *   「态」全缺，屏上直接是方块。
     *
     *   GBK 字库覆盖 GB2312 6763 字 + ASCII，在 flash 独立分区里 mmap，
     *   零新增 flash。font_gbk_init() 是幂等的，这里再调一次是为了不依赖
     *   启动流程的调用顺序。 */
    if (!font_gbk_ready()) {
        (void)assets_store_font_init_with_slot();
    }

    /* ★ 降级判断必须看 font_gbk_ready()，不能只看 lv_font_gbk_get() 非空：
     *   后者永远返回静态实例，字库分区没烧/校验失败时它照样非空，
     *   结果字体对象存在但每次查形都失败 → LVGL 走 placeholder 画空心方块，
     *   比缺字更糟（整屏中文全变方块）。 */
    const lv_font_t *cjk = font_gbk_ready() ? lv_font_gbk_get(16) : NULL;
    if (cjk == NULL) {
        /* 字库分区缺失/损坏时的降级：内置 CJK 虽缺字，总比整屏无中文好 */
        cjk = &lv_font_source_han_sans_sc_16_cjk;
        printf("[THEME] GBK 字库不可用，降级为内置 CJK（部分汉字会缺）\n");
    }

    /* 数字字体：缺中文时落到 GBK 16 */
    s_font_num_big = lv_font_montserrat_28;
    s_font_num_big.fallback = cjk;

    s_font_num_mid = lv_font_montserrat_20;
    s_font_num_mid.fallback = cjk;

    /* 正文字体：GBK 字库自带拉丁字形，缺字再落到 Montserrat 20 */
    s_font_text = *cjk;
    s_font_text.fallback = &lv_font_montserrat_20;

    theme_font_num_big = &s_font_num_big;
    theme_font_num_mid = &s_font_num_mid;
    theme_font_text    = &s_font_text;

    s_inited = true;

    printf("[THEME] 中文字体 = %s (line=%d base=%d)\n",
           font_gbk_ready() ? "GBK 点阵 16" : "内置 CJK 降级",
           (int)cjk->line_height, (int)cjk->base_line);
}

void theme_apply_panel(lv_obj_t *obj)
{
    lv_obj_set_style_bg_color(obj, THEME_COL_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(obj, THEME_OPA_SURFACE, LV_PART_MAIN);
    lv_obj_set_style_border_color(obj, THEME_COL_EDGE, LV_PART_MAIN);
    lv_obj_set_style_border_opa(obj, THEME_OPA_EDGE, LV_PART_MAIN);
    lv_obj_set_style_border_width(obj, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, THEME_RADIUS_PANEL, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(obj, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(obj, false);
    /* 子对象超出圆角的角部要裁掉，否则按钮会盖住圆角轮廓 */
    lv_obj_set_style_clip_corner(obj, true, LV_PART_MAIN);
}

void theme_apply_btn(lv_obj_t *obj)
{
    lv_obj_set_style_bg_color(obj, THEME_COL_BTN, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(obj, THEME_COL_BTN_DOWN, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_border_color(obj, THEME_COL_BTN_BORDER, LV_PART_MAIN);
    lv_obj_set_style_border_width(obj, 1, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, THEME_RADIUS_BTN, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_text_color(obj, THEME_COL_BTN_TEXT, LV_PART_MAIN);
    lv_obj_set_scrollable(obj, false);   /* 按钮内无溢内容，禁滚避免被 indev 拽动 */
    /* 按下时轻微缩小：手写版没有的反馈，靠 LVGL 的 transform 直接做，
     * 不改变布局，不额外产生脏区 */
    lv_obj_set_style_transform_scale(obj, 245, LV_PART_MAIN | LV_STATE_PRESSED);
}

void theme_apply_label(lv_obj_t *obj, const lv_font_t *font, lv_color_t color)
{
    if (font != NULL) {
        lv_obj_set_style_text_font(obj, font, LV_PART_MAIN);
    }
    lv_obj_set_style_text_color(obj, color, LV_PART_MAIN);
    lv_obj_set_style_pad_all(obj, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(obj, false);
}
