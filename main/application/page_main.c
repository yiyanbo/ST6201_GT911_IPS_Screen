/**
 * @file    page_main.c
 * @brief   L5 应用层：仪表主页实现
 *
 * 抽屉交互与旧手写版（ui_drawer.c / app_ui.c）保持同一套语义：
 *   - 跟手拖动：按下后抽屉左边界直接跟随手指，限位在 [closed_x, open_x]
 *   - 松手吸附：越过中点开、否则收；位移 < TAP_SLOP_PX 视为点击，直接切换
 *   - 面板内部也能抓住推回（旧版 ui_drawer_can_grab 的"已露出面板内部"）
 *   - 边缘 16px 抓取带在完全收起时起手（与 DRW_GRAB_W 同值）
 *
 * 为什么不用 LVGL 手势事件：
 *   LVGL 事件默认不冒泡，手势落在抽屉上时 scr 的 GESTURE 回调收不到；
 *   早前版本靠"点抓取条"开关抽屉，打开后又把抓取条隐藏了，于是关不掉。
 *   改为按下/拖动/抬起三个事件挂在 scren 与抽屉本体上，问题根除。
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <stdint.h>

#include "esp_heap_caps.h"

#include "lvgl.h"
#include "board_pins.h"
#include "lv_theme_app.h"
#include "ui_router.h"
#include "assets.h"
#include "time_service.h"
#include "gnss_atgm336h.h"

#include "page_drawer_left.h"
#include "page_drawer_right.h"
#include "page_main.h"

/* 抽屉几何（与 ui_drawer.c 完全一致）
 *   左：closed_x = -160，open_x = 0
 *   右：closed_x = 480，open_x = 320 */
#define DRW_W            THEME_DRAWER_W
#define LEFT_CLOSED      (-DRW_W)
#define LEFT_OPEN        0
#define RIGHT_CLOSED     BOARD_LCD_H_RES
#define RIGHT_OPEN       (BOARD_LCD_H_RES - DRW_W)

#define SLIDE_OUT_MS     260
#define SLIDE_IN_MS      180
#define DRAWER_FAST_MS   120    /* 翻页前让开画面：比推入动画(200ms)快，被其掩盖 */
#define TAP_SLOP_PX      6      /* 位移小于此值判为点击 */

static lv_obj_t *s_scr;
static lv_obj_t *s_bg_img;
static lv_obj_t *s_pill;
static lv_obj_t *s_time_label;
static lv_obj_t *s_date_label;

/* 拖动状态 */
static lv_obj_t *s_drag;        /* 本次按下的抽屉 */
static int32_t   s_drag_x0;     /* 按下瞬间抽屉的 x */
static int32_t   s_drag_px0;    /* 按下点 x */
static int32_t   s_drag_px;     /* 最后一次按压点 x（抬起时用） */

static lv_image_dsc_t s_bg_dsc;
static uint16_t      *s_bg_ram;      /* 底图 PSRAM 副本（每帧读取用） */
static bool           s_bg_ready;

/* ---------------- 底图 ---------------- */

static void bg_build(lv_obj_t *scr)
{
    int w = 0, h = 0, stride = 0;
    const uint16_t *px = assets_base_image(&w, &h, &stride);

    if (px == NULL || w <= 0 || h <= 0) {
        printf("[PAGE] 底图不可用，退化为纯色背景\n");
        return;
    }

    /* ★ 底图搬到 PSRAM 再交给 LVGL。
     * 底图 261KB，每帧都要整块读一遍。它原本在 flash rodata，读带宽受 flash
     * 模式限制：实测整屏 blit 24ms ≈ 11MB/s，与 DIO 80MHz 的缓存未命中代价
     * （261KB / 32B 行 = 8160 次未命中 ≈ 13ms）同量级。
     * 拷一份到 PSRAM（8MB 余量，占 261KB 无所谓），每帧从 PSRAM 读。
     * 拷贝失败则退回 flash 原址，功能不受影响。 */
    const uint16_t *src_px = px;
    if (!s_bg_ram) {
        const size_t bytes = (size_t)w * (size_t)h * 2u;
        uint16_t *ram = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
        if (ram != NULL) {
            memcpy(ram, px, bytes);
            s_bg_ram = ram;
            src_px   = ram;
            printf("[PAGE] 底图已搬入 PSRAM (%u KB)\n", (unsigned)(bytes / 1024));
        } else {
            printf("[PAGE] PSRAM 分配失败，底图仍从 flash 读（每帧较慢）\n");
        }
    } else {
        src_px = s_bg_ram;
    }

    memset(&s_bg_dsc, 0, sizeof(s_bg_dsc));
    s_bg_dsc.header.magic    = LV_IMAGE_HEADER_MAGIC;
    s_bg_dsc.header.cf       = LV_COLOR_FORMAT_RGB565;
    s_bg_dsc.header.flags    = 0;
    s_bg_dsc.header.w        = (uint16_t)w;
    s_bg_dsc.header.h        = (uint16_t)h;
    s_bg_dsc.header.stride   = (uint16_t)(w * 2);
    s_bg_dsc.data_size       = (uint32_t)w * (uint32_t)h * 2u;
    s_bg_dsc.data            = (const uint8_t *)src_px;

    lv_obj_t *img = lv_image_create(scr);
    lv_image_set_src(img, &s_bg_dsc);
    lv_obj_set_pos(img, 0, 0);
    lv_obj_set_clickable(img, false);
    lv_obj_set_scrollable(img, false);
    s_bg_img   = img;
    s_bg_ready = true;
}

/* ---------------- 抽屉位置与动画 ---------------- */

static bool is_left_drawer(lv_obj_t *o)
{
    return o == drawer_left_obj();
}

/** 是否已经离开完全收起位置（含动画途中） */
static bool drawer_openish(lv_obj_t *o)
{
    if (o == NULL) {
        return false;
    }
    int32_t x = lv_obj_get_x(o);
    return is_left_drawer(o) ? (x > LEFT_CLOSED) : (x < RIGHT_CLOSED);
}

static int32_t drawer_clamp(lv_obj_t *o, int32_t x)
{
    if (is_left_drawer(o)) {
        if (x < LEFT_CLOSED) x = LEFT_CLOSED;
        if (x > LEFT_OPEN)   x = LEFT_OPEN;
    } else {
        if (x < RIGHT_OPEN)   x = RIGHT_OPEN;
        if (x > RIGHT_CLOSED) x = RIGHT_CLOSED;
    }
    return x;
}

static void anim_x_cb(void *obj, int32_t v)
{
    lv_obj_set_x((lv_obj_t *)obj, v);
}

/** 从当前位置滑到 to（起点取实时 x，动画被打断也不会跳） */
static void slide_to(lv_obj_t *obj, int32_t to, uint32_t ms)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_exec_cb(&a, anim_x_cb);
    lv_anim_set_values(&a, lv_obj_get_x(obj), to);
    lv_anim_set_time(&a, ms);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

/** 开/关一个抽屉，同时把对侧收起（两侧不会同时打开） */
static void drawer_set_open(lv_obj_t *o, bool open)
{
    if (o == NULL) {
        return;
    }
    lv_anim_del(o, NULL);

    if (open) {
        lv_obj_t *other = is_left_drawer(o) ? drawer_right_obj() : drawer_left_obj();
        if (drawer_openish(other)) {
            lv_anim_del(other, NULL);
            slide_to(other, is_left_drawer(other) ? LEFT_CLOSED : RIGHT_CLOSED,
                     SLIDE_IN_MS);
        }
    }

    int32_t to;
    if (is_left_drawer(o)) {
        to = open ? LEFT_OPEN : LEFT_CLOSED;
    } else {
        to = open ? RIGHT_OPEN : RIGHT_CLOSED;
    }
    slide_to(o, to, open ? SLIDE_OUT_MS : SLIDE_IN_MS);
}

/* 转场骨架用：把背景层（两个抽屉）瞬时归位并隐藏 / 复原。
 * 必须瞬时 —— 转场期间再开一个动画会让每帧 flush 两遍（实测块数翻倍）。 */
void page_main_backdrop_visible(bool visible)
{
    lv_obj_t *dl = drawer_left_obj();
    lv_obj_t *dr = drawer_right_obj();

    if (dl != NULL) {
        lv_anim_del(dl, NULL);
        lv_obj_set_pos(dl, LEFT_CLOSED, 0);
        lv_obj_set_hidden(dl, !visible);
    }
    if (dr != NULL) {
        lv_anim_del(dr, NULL);
        lv_obj_set_pos(dr, RIGHT_CLOSED, 0);
        lv_obj_set_hidden(dr, !visible);
    }
}

void page_main_drawer_close_fast(void)
{
    lv_obj_t *dl = drawer_left_obj();
    lv_obj_t *dr = drawer_right_obj();

    if (dl != NULL && drawer_openish(dl)) {
        lv_anim_del(dl, NULL);          /* 打断正在进行的吸附/拖动动画 */
        slide_to(dl, LEFT_CLOSED, DRAWER_FAST_MS);
    }
    if (dr != NULL && drawer_openish(dr)) {
        lv_anim_del(dr, NULL);
        slide_to(dr, RIGHT_CLOSED, DRAWER_FAST_MS);
    }
}

/* ---------------- 拖动交互 ---------------- */

static void drv_pressed_cb(lv_event_t *e)
{
    lv_obj_t *tgt = lv_event_get_current_target(e);
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }

    lv_point_t p;
    lv_indev_get_point(indev, &p);

    lv_obj_t *d = NULL;
    if (tgt == s_scr) {
        /* 落在底图或时间块上：只有左右边缘 16px 抓取带能起手 */
        if (p.x < THEME_GRAB_W) {
            d = drawer_left_obj();
        } else if (p.x >= BOARD_LCD_H_RES - THEME_GRAB_W) {
            d = drawer_right_obj();
        }
    } else {
        /* 直接按在抽屉本体（含其内侧提示条）上 */
        d = tgt;
    }
    if (d == NULL) {
        return;
    }

    s_drag     = d;
    s_drag_x0  = lv_obj_get_x(d);
    s_drag_px0 = p.x;
    s_drag_px  = p.x;
    lv_anim_del(d, NULL);           /* 拖动优先，打断吸附动画 */
}

static void drv_pressing_cb(lv_event_t *e)
{
    if (s_drag == NULL) {
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }

    lv_point_t p;
    lv_indev_get_point(indev, &p);
    s_drag_px = p.x;

    lv_obj_set_x(s_drag, drawer_clamp(s_drag, s_drag_x0 + (p.x - s_drag_px0)));
}

static void drv_released_cb(lv_event_t *e)
{
    lv_obj_t *d = s_drag;
    s_drag = NULL;
    if (d == NULL) {
        return;
    }

    int32_t dx = s_drag_px - s_drag_px0;
    int32_t x  = lv_obj_get_x(d);

    if (dx > -TAP_SLOP_PX && dx < TAP_SLOP_PX) {
        /* 短按：直接切换（老版本"打开了关不掉"就是缺这条路径） */
        drawer_set_open(d, !drawer_openish(d));
        return;
    }

    /* 越过中点则吸附到全开，否则收回 */
    bool open;
    if (is_left_drawer(d)) {
        open = x > (LEFT_CLOSED + LEFT_OPEN) / 2;       /* > -80 */
    } else {
        open = x < (RIGHT_OPEN + RIGHT_CLOSED) / 2;     /* < 400 */
    }
    drawer_set_open(d, open);
}

static void drag_attach(lv_obj_t *o)
{
    if (o == NULL) {
        return;
    }
    lv_obj_set_clickable(o, true);
    lv_obj_add_event_cb(o, drv_pressed_cb,  LV_EVENT_PRESSED,  NULL);
    lv_obj_add_event_cb(o, drv_pressing_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(o, drv_released_cb, LV_EVENT_RELEASED, NULL);
}

/** 抽屉内侧的视觉提示条：贴在"抽屉靠屏内那一侧"，随抽屉一起移动 */
static void grip_create(lv_obj_t *drawer, bool on_left_drawer)
{
    lv_obj_t *g = lv_obj_create(drawer);
    lv_obj_set_size(g, 4, 44);
    lv_obj_set_pos(g, on_left_drawer ? (DRW_W - 8) : 4,
                   (BOARD_LCD_V_RES - 44) / 2);
    lv_obj_set_style_bg_color(g, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(g, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_border_width(g, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(g, 2, LV_PART_MAIN);
    lv_obj_set_style_pad_all(g, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(g, false);
    lv_obj_set_clickable(g, false);     /* 事件落到抽屉，整块面板都能起手 */
}

/* ---------------- 时间与数据 ---------------- */

static const char *const WD_CN[] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };

/* 文本未变时不刷新：lv_label_set_text 无条件重排 + 标记失效重绘，
 * 心跳每秒调用一次，日期/静默文本不变时不应产生脏区。 */
static void label_set_if_changed(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (cur != NULL && strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

static void tick_cb(lv_timer_t *timer)
{
    (void)timer;

    /* 子页在前台时只刷栈顶页：主页的 label 看不见，改了也是白改，
     * 还会多产生一份脏区把子页的刷新挤掉。 */
    if (ui_router_active()) {
        ui_router_tick();
        return;
    }

    int64_t sec = 0;
    int     ms  = 0;
    char    main_s[16];
    char    sub_s[32];

    if (time_service_now(&sec, &ms)) {
        time_t    tt = (time_t)sec + 8 * 3600;      /* UTC+8，与右面板口径一致 */
        struct tm tm_local;
        gmtime_r(&tt, &tm_local);

        snprintf(main_s, sizeof(main_s), "%02d:%02d:%02d",
                 tm_local.tm_hour, tm_local.tm_min, tm_local.tm_sec);
        snprintf(sub_s, sizeof(sub_s), "%04d-%02d-%02d %s",
                 tm_local.tm_year + 1900, tm_local.tm_mon + 1, tm_local.tm_mday,
                 WD_CN[tm_local.tm_wday]);

        if (s_time_label != NULL) {
            label_set_if_changed(s_time_label, main_s);
        }
        if (s_date_label != NULL) {
            label_set_if_changed(s_date_label, sub_s);
        }
        drawer_right_set_clock(main_s, sub_s);
    } else {
        if (s_time_label != NULL) {
            label_set_if_changed(s_time_label, "--:--");
        }
        if (s_date_label != NULL) {
            label_set_if_changed(s_date_label, "等待授时");
        }
        drawer_right_set_clock("--:--:--", "---- -- --");
    }

    gnss_fix_t fix;
    gnss_get_fix(&fix);
    if (fix.sats_in_view > 0) {
        char m[24], s[24];
        snprintf(m, sizeof(m), "卫星 %d/%d", fix.sats_used, fix.sats_in_view);
        snprintf(s, sizeof(s), "信噪 %d dB", fix.snr);
        drawer_right_set_sats(m, s);
    } else {
        drawer_right_set_sats("卫星 --/--", "信噪 --");
    }

    drawer_right_set_version(NULL);     /* 格 4：版本 + OTA 失败计数（去重零开销） */

    drawer_left_refresh();      /* 蓝牙 / WiFi 按钮标签跟随真实射频状态 */
}

/* ---------------- 构建 ---------------- */

void page_main_build(void)
{
    theme_init();

    s_scr = lv_screen_active();
    lv_obj_clean(s_scr);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x101018), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_scr, 0, LV_PART_MAIN);

    /* ★ 必须禁掉屏幕滚动。
     * 两个抽屉收起时分别停在 x=-160 与 x=480（屏幕外），会把 screen 的
     * content 宽度撑到 640px。LVGL 的 indev 在 PRESSING 阶段除了派发事件，
     * 还会自动滚动「按下对象最近的可滚动祖先」——于是手指一拖，整个画面
     * （含底图）就跟着平移，表现为"底图可拖动"。
     * scrollable=false 后 LVGL 不再生成滚动区域，底图彻底固定。 */
    lv_obj_set_scrollable(s_scr, false);
    lv_obj_set_scroll_dir(s_scr, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(s_scr, LV_SCROLLBAR_MODE_OFF);

    /* 1) 底图 */
    bg_build(s_scr);

    /* 2) 中央时间块：底图是照片，纯文字压不住，垫一层底色。
     * ★ 底板已「离线烘进底图」（.workbuddy/bake_pill.py，矩形 156,97-323,158，
     *   像素值 ×0.702 = OPA_30 黑），所以这里必须设 TRANSP，运行时零成本。
     *   实测：运行时用 bg_opa=LV_OPA_30 画同样 168x62 的块要 28ms
     *   （[RPF] 全=73ms / 去pill=45ms）——1 万像素比 13 万像素的底图还贵，
     *   因为 alpha<COVER 会走 lv_draw_layer：168*62*4=41.6KB 超过
     *   LV_DRAW_LAYER_SIMPLE_BUF_SIZE(24KB)，每帧堆分配 + 逐像素混合。
     *   当前内部堆只剩 ~43KB，抬高该阈值不可行，故改为离线合成。 */
    lv_obj_t *pill = lv_obj_create(s_scr);
    lv_obj_set_size(pill, 168, 62);
    lv_obj_align(pill, LV_ALIGN_CENTER, 0, -8);
    lv_obj_set_style_bg_color(pill, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(pill, LV_OPA_TRANSP, LV_PART_MAIN);   /* 已烘焙，勿改回 */
    lv_obj_set_style_border_width(pill, 0, LV_PART_MAIN);
    /* ★ 圆角必须为 0。
     * LVGL 9.3 的 lv_draw_sw_fill.c:60 里只有 `radius == 0 && 无渐变` 才走
     * 简单填充，否则走 "Complex case" —— 为整块矩形生成 radius 遮罩再逐像素
     * 带 alpha 混合。实测 168x62（1 万像素）耗时 17ms（1.6us/像素），
     * 是同面积底图 blit 的 9 倍。转场时这部分直接吃掉 1/6 的帧时间。
     * 想要圆角观感就把圆角烘进底图（离线合成，运行时零成本）。 */
    lv_obj_set_style_radius(pill, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(pill, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(pill, false);
    lv_obj_set_clickable(pill, false);
    s_pill = pill;

    s_time_label = lv_label_create(s_scr);
    lv_label_set_text(s_time_label, "--:--");
    theme_apply_label(s_time_label, theme_font_num_big, THEME_COL_TEXT);
    lv_obj_align(s_time_label, LV_ALIGN_CENTER, 0, -20);

    s_date_label = lv_label_create(s_scr);
    lv_label_set_text(s_date_label, "等待授时");
    theme_apply_label(s_date_label, theme_font_text, THEME_COL_TEXT_MUTED);
    lv_obj_align(s_date_label, LV_ALIGN_CENTER, 0, 12);

    /* 3) 抽屉（最后创建，保证盖在底图与时间之上） */
    drawer_left_create(s_scr);
    drawer_right_create(s_scr);

    /* 4) 抽屉内侧提示条（随抽屉移动，打开后仍可见） */
    grip_create(drawer_left_obj(), true);
    grip_create(drawer_right_obj(), false);

    /* 5) 拖动交互：屏幕（边缘抓取带）+ 两个抽屉本体（面板内任意处） */
    drag_attach(s_scr);
    drag_attach(drawer_left_obj());
    drag_attach(drawer_right_obj());

    /* 6) 子页面路由容器：最后创建，保证盖在抽屉之上 */
    ui_router_init(s_scr);
    /* 推入转场时由路由层回调，把抽屉瞬时让开并隐藏 */
    ui_router_set_backdrop_hook(page_main_backdrop_visible);

    /* 7) 1s 心跳：时钟 + 卫星 */
    lv_timer_create(tick_cb, 1000, NULL);
    tick_cb(NULL);

    printf("[PAGE] main built: bg=%s drawer=%dpx grab=%dpx radius=%d font=%s\n",
           s_bg_ready ? "ok" : "none", THEME_DRAWER_W, THEME_GRAB_W,
           THEME_RADIUS_PANEL, theme_font_text != NULL ? "cjk16" : "none");
}

/* ---------------- 纯渲染基准（诊断，UI_RENDER_PROBE） ---------------- */

#if UI_RENDER_PROBE
#include "esp_timer.h"
#include "lvgl_port.h"

/** 强制整屏重绘 iters 次，返回单次光栅化毫秒（flush 已置空，不含推屏） */
static int32_t bench_ms(int iters)
{
    lv_display_t *d = (lv_display_t *)lvgl_port_display();
    if (d == NULL) {
        return -1;
    }
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; i < iters; i++) {
        lv_obj_invalidate(s_scr);
        lv_refr_now(d);
    }
    int64_t dt = esp_timer_get_time() - t0;
    return (int32_t)(dt / 1000 / iters);
}

void page_main_render_bench(void)
{
    lvgl_port_flush_bypass(true);           /* 只量渲染 */

    const int32_t full = bench_ms(3);

    /* 去掉半透明底板（保留文字）：验证 radius 遮罩路径的代价 */
    lv_obj_set_hidden(s_pill, true);
    const int32_t no_pill = bench_ms(3);

    /* 再去掉两个 label：只剩底图，量化 261KB 图像 blit */
    lv_obj_set_hidden(s_time_label, true);
    lv_obj_set_hidden(s_date_label, true);
    const int32_t no_text = bench_ms(3);

    /* 再去掉底图：纯色 screen + 抽屉（抽屉在屏外，基本不计） */
    lv_obj_set_hidden(s_bg_img, true);
    const int32_t no_bg = bench_ms(3);

    /* 抽屉展开态：转场时子页从右侧滑入、抽屉仍停在 x=0，
     * 每帧都要重画 4 个圆角 + OPA_70 半透明按钮（底下还要铺底图）。
     * 这一档就是转场单帧渲染成本的真实来源，和「全」的差值即为抽屉代价。 */
    lv_obj_t *dl = drawer_left_obj();
    const int32_t dl_x = lv_obj_get_x(dl);
    lv_obj_set_hidden(s_bg_img, false);
    lv_obj_set_pos(dl, 0, 0);
    const int32_t drawer_open = bench_ms(3);
    lv_obj_set_pos(dl, dl_x, 0);
    lv_obj_set_hidden(s_bg_img, true);

    lv_obj_set_hidden(s_bg_img, false);
    lv_obj_set_hidden(s_pill, false);
    lv_obj_set_hidden(s_time_label, false);
    lv_obj_set_hidden(s_date_label, false);

    lvgl_port_flush_bypass(false);
    lv_obj_invalidate(s_scr);               /* 让真实画面落屏 */

    printf("[RPF] 全=%ldms 去pill=%ldms 去文字=%ldms 去底图=%ldms 抽屉展开=%ldms\n",
           (long)full, (long)no_pill, (long)no_text, (long)no_bg, (long)drawer_open);
}
#endif
