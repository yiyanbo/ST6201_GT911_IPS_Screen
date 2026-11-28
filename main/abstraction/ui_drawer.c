/**
 * @file    ui_drawer.c
 * @brief   L3 抽象层组件：侧边抽屉面板实现（左/右镜像共用一套逻辑）
 *
 * 依赖：gfx（圆角填充/描边，带裁剪）、framebuffer（画布指针）、
 *       esp_timer（动画计时）。不依赖 ui_layer、不依赖应用层。
 *
 * 左右对称的实现方式：几何全部由 open_x / closed_x 表达，
 * 算法只认"左边界 x"和"宽度"，因此同一份代码对两侧同时成立。
 * 抓取边是唯一需要区分左右的地方（左抽屉抓屏幕左侧，右抽屉抓右侧）。
 */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <inttypes.h>
#include "esp_timer.h"
#include "board_pins.h"
#include "framebuffer.h"
#include "gfx.h"
#include "ui_drawer.h"

/* ---- 几何 ---- */
#define DRW_W            160
#define DRW_H            BOARD_LCD_V_RES          /* 满高 */
#define DRW_Y            0
#define DRW_RADIUS       20
#define DRW_GRAB_W       16                       /* 边缘抓取带宽度 */

/* ---- 外观 ---- */
#define DRW_FILL         0x0000        /* 黑 */
#define DRW_FILL_ALPHA   150           /* 约 59% 不透明，背景仍可见 */
#define DRW_BORDER       0xFFFF        /* 白，仅用于勾出边界 */
#define DRW_BORDER_ALPHA 70

/* 每帧最大位移：边缘带宽度与步长成正比，限幅保证单帧绘制时间可控 */
#define DRW_MAX_STEP     48

/* 边缘带额外宽度：圆角与边框只影响两端这么多像素 */
#define DRW_EDGE_PAD     (DRW_RADIUS + 1)

static int clamp_x(const ui_drawer_t *d, int x)
{
    int lo = (d->open_x < d->closed_x) ? d->open_x : d->closed_x;
    int hi = (d->open_x < d->closed_x) ? d->closed_x : d->open_x;
    if (x < lo) {
        return lo;
    }
    if (x > hi) {
        return hi;
    }
    return x;
}

static int clip_x(int v)
{
    if (v < 0) {
        return 0;
    }
    if (v > BOARD_LCD_H_RES) {
        return BOARD_LCD_H_RES;
    }
    return v;
}

/* 首次绘制：整块可见部分 */
static int bands_full(const ui_drawer_t *d, int x, gfx_rect_t *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    int a = clip_x(x);
    int b = clip_x(x + d->w);
    if (b <= a) {
        return 0;
    }
    out[0].x = a;
    out[0].y = d->y;
    out[0].w = b - a;
    out[0].h = d->h;
    return 1;
}

/* 从 from 移到 to 的变化条带：两端各一条，裁剪到屏幕后去空。
 * 位移很大时两条会重叠（快速拖动），此时合并成一条，避免同一块像素推两遍。 */
static int bands_delta(const ui_drawer_t *d, int from, int to, gfx_rect_t *out, int max)
{
    if (!out || max <= 0 || from == to) {
        return 0;
    }

    /*
     * 为什么不能只重绘"两端窄带"：
     *
     * 抽屉里的内容并不都是平移不变的。半透明底与圆角边只取决于"该列是否被
     * 覆盖"，所以旧算法（只推 from/to 两端）对它们是对的。但按钮的圆角描边
     * 和文字是**相对抽屉固定**的图案：抽屉挪一列，这一列该显示的内容就变了。
     *
     * 按旧算法，中间的列只会在它第一次被覆盖的那一帧被画一次，画的是按钮
     * 当时所在的位置；之后它再也不会被重绘。结果是最后一帧只更新了
     * [0, to+w-PAD) 两端，而文字所在的 [40,112] 从未被画 —— 现象就是
     * 按钮框只剩滑入时的残影、文字整块空白，直到点击触发一次全区域重绘
     * 才第一次把文字画上去。
     *
     * 正确做法：把 from 与 to 两个位置的可见区**并集**整个重绘。
     * 最宽 160 列（87KB，@80MHz 单线约 8.7ms），仍能塞进 16ms 的动画节拍。
     */
    int lo = (from < to) ? from : to;
    int hi = (from < to) ? to   : from;

    int a = clip_x(lo);
    int b = clip_x(hi + d->w);
    if (b <= a) {
        return 0;
    }

    out[0].x = a;
    out[0].y = d->y;
    out[0].w = b - a;
    out[0].h = d->h;
    return 1;
}

/* 应用新位置，回传变化条带 */
static bool apply_pos(ui_drawer_t *d, int to, gfx_rect_t *bands, int *n)
{
    if (n) {
        *n = 0;
    }

    int from = d->drawn_x;
    bool first = !d->drawn_valid;

    d->x           = to;
    d->drawn_x     = to;
    d->drawn_valid = true;

    int cnt = first ? bands_full(d, to, bands, 2)
                    : bands_delta(d, from, to, bands, 2);
    if (n) {
        *n = cnt;
    }
    return cnt > 0;
}

/* ---- 对外接口 ---- */

void ui_drawer_init(ui_drawer_t *d, ui_drawer_side_t side)
{
    if (!d) {
        return;
    }
    memset(d, 0, sizeof(*d));

    d->side   = side;
    d->y      = DRW_Y;
    d->w      = DRW_W;
    d->h      = DRW_H;
    d->radius = DRW_RADIUS;

    d->fill         = DRW_FILL;
    d->fill_alpha   = DRW_FILL_ALPHA;
    d->border       = DRW_BORDER;
    d->border_alpha = DRW_BORDER_ALPHA;

    if (side == UI_DRAWER_LEFT) {
        d->open_x   = 0;
        d->closed_x = -DRW_W;
    } else {
        d->open_x   = BOARD_LCD_H_RES - DRW_W;
        d->closed_x = BOARD_LCD_H_RES;
    }

    d->x           = d->closed_x;
    d->drawn_x     = d->closed_x;
    d->drawn_valid = false;
    d->target      = d->closed_x;
    d->anim        = false;
}

bool ui_drawer_can_grab(const ui_drawer_t *d, int px, int py)
{
    if (!d) {
        return false;
    }
    if (py < d->y || py >= d->y + d->h) {
        return false;
    }
    if (ui_drawer_hit(d, px, py)) {
        return true;                     /* 已露出的面板内部：可推回 */
    }
    if (d->side == UI_DRAWER_LEFT) {
        return (px >= 0 && px < DRW_GRAB_W);
    }
    return (px >= BOARD_LCD_H_RES - DRW_GRAB_W && px < BOARD_LCD_H_RES);
}

int ui_drawer_pos(const ui_drawer_t *d)
{
    return d ? d->x : 0;
}

bool ui_drawer_drag_to(ui_drawer_t *d, int x, gfx_rect_t *bands, int *n)
{
    if (n) {
        *n = 0;
    }
    if (!d) {
        return false;
    }
    x = clamp_x(d, x);
    d->anim = false;                     /* 手指接管，取消动画 */
    if (x == d->x) {
        return false;
    }
    return apply_pos(d, x, bands, n);
}

void ui_drawer_release(ui_drawer_t *d)
{
    if (!d) {
        return;
    }
    int  mid     = (d->open_x + d->closed_x) / 2;
    bool to_open = ((d->x - mid) * (d->open_x - d->closed_x) > 0);
    int  target  = to_open ? d->open_x : d->closed_x;

    if (target == d->x) {
        d->anim = false;
        return;
    }
    d->target = target;
    d->anim   = true;
    d->frames = 0;
    d->t0     = esp_timer_get_time();
}

bool ui_drawer_tick(ui_drawer_t *d, gfx_rect_t *bands, int *n)
{
    if (n) {
        *n = 0;
    }
    if (!d || !d->anim) {
        return false;
    }

    int dist = d->target - d->x;
    if (dist == 0) {
        d->anim = false;
        return false;
    }

    int step = dist / 4;                 /* 每帧走剩余距离的 1/4：缓出 */
    if (step == 0) {
        step = (dist > 0) ? 1 : -1;
    }
    if (step >  DRW_MAX_STEP) { step =  DRW_MAX_STEP; }
    if (step < -DRW_MAX_STEP) { step = -DRW_MAX_STEP; }

    int nxt = d->x + step;
    if ((dist > 0 && nxt > d->target) || (dist < 0 && nxt < d->target)) {
        nxt = d->target;
    }

    bool changed = apply_pos(d, nxt, bands, n);
    d->frames++;

    if (d->x == d->target) {
        d->anim = false;
        printf("[DRAWER] %s %s: %d frames, %" PRId64 " ms\n",
               (d->side == UI_DRAWER_LEFT) ? "left" : "right",
               (d->target == d->open_x) ? "open" : "close",
               d->frames, (esp_timer_get_time() - d->t0) / 1000);
    }
    return changed;
}

bool ui_drawer_busy(const ui_drawer_t *d)
{
    return d ? d->anim : false;
}

bool ui_drawer_hit(const ui_drawer_t *d, int px, int py)
{
    if (!d) {
        return false;
    }
    if (py < d->y || py >= d->y + d->h) {
        return false;
    }
    int l = (d->x > 0) ? d->x : 0;
    int r = d->x + d->w;
    if (r > BOARD_LCD_H_RES) {
        r = BOARD_LCD_H_RES;
    }
    return (px >= l && px < r);
}

void ui_drawer_compose(const ui_drawer_t *d, int rx, int ry, int rw, int rh)
{
    if (!d || rw <= 0 || rh <= 0) {
        return;
    }

    /* 面板矩形与重绘矩形无交集时直接返回（绝大多数重绘属于这种情况） */
    int x0 = (d->x > rx) ? d->x : rx;
    int y0 = (d->y > ry) ? d->y : ry;
    int x1 = (d->x + d->w < rx + rw) ? (d->x + d->w) : (rx + rw);
    int y1 = (d->y + d->h < ry + rh) ? (d->y + d->h) : (ry + rh);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    if (d->fill_alpha > 0) {
        gfx_fill_round_rect_clip(fb, BOARD_LCD_H_RES, d->x, d->y, d->w, d->h,
                                 d->radius, d->fill, d->fill_alpha,
                                 rx, ry, rw, rh);
    }
    if (d->border_alpha > 0 && d->border != 0) {
        gfx_stroke_round_rect_clip(fb, BOARD_LCD_H_RES, d->x, d->y, d->w, d->h,
                                   d->radius, d->border, d->border_alpha,
                                   rx, ry, rw, rh);
    }
}
