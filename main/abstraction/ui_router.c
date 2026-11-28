/**
 * @file    ui_router.c
 * @brief   L3 抽象层：子页面路由实现
 */
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "app_config.h"
#include "lv_theme_app.h"
#include "lvgl_port.h"
#include "ui_router.h"

#define SCR_W           BOARD_LCD_H_RES
#define SCR_H           BOARD_LCD_V_RES

/* 进 200 / 出 160：进比出慢一点，符合「推入要稳、退出要利落」的手感。
 * 出来用 ease_in（起步慢、末段加速离开），进去用 ease_out（末段减速落位）。
 *
 * 为什么从 240/180 缩到 200/160：实测单帧 80ms，240ms 只够画 3 帧，
 * 时长设得比画面能跟上的更久，只会让人觉得「卡了很久」。缩到 200ms 后
 * 帧数不变，但等待时间短 40ms，观感从「拖」变成「快」。 */
#define TRANS_IN_MS     200
#define TRANS_OUT_MS    160

#define HDR_H           40
#define HDR_BACK_W      40
#define HDR_BACK_H      28

static lv_obj_t *s_holder;                          /* 透明全屏容器 */
static lv_obj_t *s_page[UI_ROUTER_MAX_DEPTH];
static const ui_page_t *s_desc[UI_ROUTER_MAX_DEPTH];
static int       s_depth;
static bool      s_animating;

/* 背景层显隐（由 L5 注册，见 ui_router_set_backdrop_hook） */
static void (*s_backdrop_hook)(bool visible);

void ui_router_set_backdrop_hook(void (*fn)(bool visible))
{
    s_backdrop_hook = fn;
}

static inline void backdrop_set(bool visible)
{
#if UI_ROUTER_SKELETON
    if (s_backdrop_hook != NULL) {
        s_backdrop_hook(visible);
    }
#else
    (void)visible;
#endif
}

/* 骨架化：动画期间隐藏页内全部控件，页只剩自身的不透明底色 → 滑的是一块纯色。
 * 落地后再显示，字不会跟着一起滑（这块屏 4 帧的滑入，本来就只看得到 1 帧内容）。 */
#if UI_ROUTER_SKELETON
static void page_children_visible(lv_obj_t *p, bool visible)
{
    uint32_t n = lv_obj_get_child_count(p);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(p, i);
        if (c != NULL) {
            lv_obj_set_hidden(c, !visible);
        }
    }
}
#define SKEL_HIDE(p)   page_children_visible((p), false)
#define SKEL_SHOW(p)   page_children_visible((p), true)
#else
#define SKEL_HIDE(p)   do { (void)(p); } while (0)
#define SKEL_SHOW(p)   do { (void)(p); } while (0)
#endif

#if UI_ROUTER_TRACE
static int      s_frames;       /* 本次转场动画实际执行的帧数 */
static uint32_t s_t0_ms;
/* 转场期间的渲染/推屏耗时（只在 UI_PERF_PROBE 开启时可用）。
 * 单帧 80ms 到底是渲染贵还是推屏贵，必须逐次转场量出来：
 * 全局 5s 窗口会把空闲时的时钟重绘混进来，除以块数得到的是假值。 */
#if UI_PERF_PROBE
#define TRACE_BEGIN()  do { s_frames = 0; s_t0_ms = lv_tick_get(); \
                            lvgl_port_perf_take(NULL, NULL, NULL); } while (0)
#define TRACE_END(tag) do { \
        int64_t r_ms = 0, p_ms = 0; uint32_t c = 0; \
        lvgl_port_perf_take(&r_ms, &p_ms, &c); \
        printf("[ROUTER] %s done: %d 帧 / %u ms | render=%lld ms push=%lld ms 块=%u\n", \
               tag, s_frames, (unsigned)(lv_tick_get() - s_t0_ms), \
               (long long)(r_ms / 1000), (long long)(p_ms / 1000), (unsigned)c); \
    } while (0)
#else
#define TRACE_BEGIN()  do { s_frames = 0; s_t0_ms = lv_tick_get(); } while (0)
#define TRACE_END(tag) do { printf("[ROUTER] %s done: %d 帧 / %u ms\n", \
                                   tag, s_frames, (unsigned)(lv_tick_get() - s_t0_ms)); } while (0)
#endif
#else
#define TRACE_BEGIN()  do { } while (0)
#define TRACE_END(tag) do { (void)(tag); } while (0)
#endif

static void anim_x_cb(void *obj, int32_t v)
{
#if UI_ROUTER_TRACE
    s_frames++;
#endif
    lv_obj_set_x((lv_obj_t *)obj, v);
}

/* 页面对象在全屏容器内，按屏幕宽定位（holder 自身坐标恒为 0,0） */
static void page_place(lv_obj_t *o, int32_t x)
{
    lv_obj_set_pos(o, x, 0);
}

/* ready_cb 里不能直接删对象：LVGL 在回调之后还要做 lv_anim_del(a->var,…)，
 * 那时对象已释放就是野指针。转投异步调用，删在下一轮 timer 空闲处。 */
static void async_delete_cb(void *p)
{
    lv_obj_t *o = (lv_obj_t *)p;
    if (o != NULL) {
        lv_obj_delete(o);
    }
}

static void pop_done_cb(lv_anim_t *a)
{
    lv_obj_t *o = (lv_obj_t *)a->var;
    s_animating = false;
    TRACE_END("pop ");
    lv_async_call(async_delete_cb, o);
    if (s_depth == 0) {
        lv_obj_set_hidden(s_holder, true);
        /* 子页已退场，主页重新成为可见画面：把抽屉/抓取条放回来 */
        backdrop_set(true);
    }
}

static void push_done_cb(lv_anim_t *a)
{
    s_animating = false;    /* 少了这一句，push 之后 pop 会被 s_animating 永久拦住 */
    SKEL_SHOW((lv_obj_t *)a->var);   /* 骨架落地，正文一次性显形 */
    TRACE_END("push");
}

static lv_obj_t *page_create(void)
{
    lv_obj_t *p = lv_obj_create(s_holder);
    lv_obj_set_size(p, SCR_W, SCR_H);
    page_place(p, 0);
    lv_obj_set_style_bg_color(p, lv_color_hex(0x101018), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(p, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(p, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(p, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(p, false);
    lv_obj_set_scroll_dir(p, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_OFF);
    return p;
}

void ui_router_init(lv_obj_t *screen)
{
    if (s_holder != NULL) {
        return;                     /* 重复调用安全 */
    }

    /* 容器透明：转场时左侧露出的仍是主页底图，形成「推入」观感，
     * 而不是先铺一层深色再盖上来（那样会看到一次全屏闪烁）。 */
    s_holder = lv_obj_create(screen);
    lv_obj_set_size(s_holder, SCR_W, SCR_H);
    lv_obj_set_pos(s_holder, 0, 0);
    lv_obj_set_style_bg_opa(s_holder, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_holder, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s_holder, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_holder, 0, LV_PART_MAIN);
    lv_obj_set_clickable(s_holder, false);   /* 空白处透传，不吞主页点击 */
    lv_obj_set_scrollable(s_holder, false);
    lv_obj_set_scroll_dir(s_holder, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(s_holder, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_hidden(s_holder, true);

    s_depth     = 0;
    s_animating = false;
}

bool ui_router_push(const ui_page_t *page)
{
    if (page == NULL || page->build == NULL) {
        return false;
    }
    if (s_holder == NULL || s_animating) {
        return false;
    }
    if (s_depth >= UI_ROUTER_MAX_DEPTH) {
        printf("[ROUTER] 栈已满(%d)，忽略 push %s\n", s_depth, page->name);
        return false;
    }

    lv_obj_t *p = page_create();
    page->build(p);

    /* 推入期间只滑纯色块，且背景抽屉瞬时让开（不允许第二个动画并发） */
    SKEL_HIDE(p);
    backdrop_set(false);

    s_page[s_depth] = p;
    s_desc[s_depth] = page;
    s_depth++;

    lv_obj_set_hidden(s_holder, false);

    /* 从右侧滑入到 0；ease-out 让末段慢下来，观感更稳 */
    page_place(p, SCR_W);
    s_animating = true;
    TRACE_BEGIN();
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, p);
    lv_anim_set_exec_cb(&a, anim_x_cb);
    lv_anim_set_values(&a, SCR_W, 0);
    lv_anim_set_time(&a, TRANS_IN_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_ready_cb(&a, push_done_cb);
    lv_anim_start(&a);

    printf("[ROUTER] push %s depth=%d\n", page->name, s_depth);
    return true;
}

bool ui_router_pop(void)
{
    if (s_holder == NULL || s_depth <= 0 || s_animating) {
        return false;
    }

    lv_obj_t *p = s_page[s_depth - 1];
    s_depth--;

    s_animating = true;
    TRACE_BEGIN();
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, p);
    lv_anim_set_exec_cb(&a, anim_x_cb);
    lv_anim_set_values(&a, lv_obj_get_x(p), SCR_W);
    lv_anim_set_time(&a, TRANS_OUT_MS);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_ready_cb(&a, pop_done_cb);
    lv_anim_start(&a);

    printf("[ROUTER] pop -> depth=%d\n", s_depth);
    return true;
}

bool ui_router_active(void)
{
    /* 转场期间也算"在用"：pop 时 s_depth 已减到 0，但旧页还在滑出，
     * 这时让主页心跳先别动，否则会在被遮挡区域刷一份无用的脏区。 */
    return (s_depth > 0) || s_animating;
}

void ui_router_tick(void)
{
    if (s_depth > 0 && s_desc[s_depth - 1] != NULL &&
        s_desc[s_depth - 1]->update != NULL) {
        s_desc[s_depth - 1]->update();
    }
}

/* ---------------- 页面内通用构件 ---------------- */

static void back_clicked_cb(lv_event_t *e)
{
    (void)e;
    ui_router_pop();
}

lv_obj_t *ui_router_page_header(lv_obj_t *page, const char *title)
{
    /* 顶部细线，压住页内容与标题栏的分界 */
    lv_obj_t *line = lv_obj_create(page);
    lv_obj_set_size(line, SCR_W, 1);
    lv_obj_set_pos(line, 0, HDR_H - 1);
    lv_obj_set_style_bg_color(line, THEME_COL_SEP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(line, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(line, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(line, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(line, 0, LV_PART_MAIN);
    lv_obj_set_clickable(line, false);
    lv_obj_set_scrollable(line, false);

    lv_obj_t *back = lv_button_create(page);
    lv_obj_set_size(back, HDR_BACK_W, HDR_BACK_H);
    lv_obj_set_pos(back, 6, (HDR_H - 1 - HDR_BACK_H) / 2);
    theme_apply_btn(back);
    lv_obj_set_style_radius(back, 8, LV_PART_MAIN);
    lv_obj_add_event_cb(back, back_clicked_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, "<");
    theme_apply_label(bl, theme_font_text, THEME_COL_BTN_TEXT);
    lv_obj_center(bl);

    lv_obj_t *t = lv_label_create(page);
    lv_label_set_text(t, title);
    theme_apply_label(t, theme_font_text, THEME_COL_TEXT);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 12);

    /* 内容区：从标题栏下沿开始，占满剩余高度 */
    lv_obj_t *body = lv_obj_create(page);
    lv_obj_set_size(body, SCR_W, SCR_H - HDR_H);
    lv_obj_set_pos(body, 0, HDR_H);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(body, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(body, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(body, 0, LV_PART_MAIN);
    lv_obj_set_clickable(body, false);
    lv_obj_set_scrollable(body, false);

    return body;
}

lv_obj_t *ui_router_row(lv_obj_t *parent, const char *title, const char *value, int y)
{
    lv_obj_t *t = lv_label_create(parent);
    lv_label_set_text(t, title);
    theme_apply_label(t, theme_font_text, THEME_COL_TEXT);
    lv_obj_set_pos(t, 16, y);

    lv_obj_t *v = lv_label_create(parent);
    lv_label_set_text(v, value);
    theme_apply_label(v, theme_font_text, THEME_COL_TEXT_MUTED);
    lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -16, y);

    return v;
}

void ui_router_sep(lv_obj_t *parent, int y)
{
    lv_obj_t *s = lv_obj_create(parent);
    lv_obj_set_size(s, SCR_W - 32, 1);
    lv_obj_set_pos(s, 16, y);
    lv_obj_set_style_bg_color(s, THEME_COL_SEP, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(s, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s, 0, LV_PART_MAIN);
    lv_obj_set_clickable(s, false);
    lv_obj_set_scrollable(s, false);
}
