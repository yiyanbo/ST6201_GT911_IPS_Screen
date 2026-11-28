/**
 * @file    heart_layer.c
 * @brief   L2 中间层：触摸爱心图层实现
 *
 * 依赖：assets（精灵）、gfx（alpha 混合）、framebuffer（画布指针）、
 *       app_config（渐隐时长与档数）。不依赖应用层与任何 UI 组件。
 *
 * 时间基准用 esp_timer_get_time()（微秒），与 FreeRTOS tick 无关，
 * 因此改动 CONFIG_FREERTOS_HZ 不会影响渐隐时长。
 */
#include <string.h>
#include "esp_timer.h"
#include "board_pins.h"
#include "app_config.h"
#include "framebuffer.h"
#include "assets.h"
#include "gfx.h"
#include "heart_layer.h"

typedef struct {
    int16_t x, y;       /* 精灵左上角（已按中心对齐并夹到屏内） */
    int8_t  step;       /* 已经应用到的渐隐档位 0..FADE_STEPS */
    int64_t t0;         /* 创建时刻，微秒 */
} heart_t;

static heart_t            s_items[HEART_LAYER_MAX];
static int                s_count;
static const uint16_t    *s_spr;
static int                s_spr_w, s_spr_h;

/* 第 step 档对应的不透明度：0 档最实（255），末档最淡 */
static uint8_t step_alpha(int step)
{
    if (step <= 0) {
        return 255;
    }
    if (step >= UI_HEART_FADE_STEPS) {
        return 0;
    }
    return (uint8_t)((UI_HEART_FADE_STEPS - step) * 255 / UI_HEART_FADE_STEPS);
}

static bool ensure_sprite(void)
{
    if (s_spr) {
        return true;
    }
    int w = 0, h = 0;
    const uint16_t *spr = assets_heart(&w, &h);
    if (!spr || w <= 0 || h <= 0) {
        return false;
    }
    s_spr   = spr;
    s_spr_w = w;
    s_spr_h = h;
    return true;
}

static void entry_rect(const heart_t *it, gfx_rect_t *r)
{
    r->x = it->x;
    r->y = it->y;
    r->w = s_spr_w;
    r->h = s_spr_h;
}

void heart_layer_reset(void)
{
    s_count = 0;
    (void)ensure_sprite();
}

bool heart_layer_add(int cx, int cy, heart_damage_t *damage)
{
    if (damage) {
        damage->n = 0;
    }
    if (!ensure_sprite()) {
        return false;
    }

    int x = cx - s_spr_w / 2;
    int y = cy - s_spr_h / 2;
    if (x < 0) {
        x = 0;
    }
    if (y < 0) {
        y = 0;
    }
    if (x + s_spr_w > BOARD_LCD_H_RES) {
        x = BOARD_LCD_H_RES - s_spr_w;
    }
    if (y + s_spr_h > BOARD_LCD_V_RES) {
        y = BOARD_LCD_V_RES - s_spr_h;
    }

    if (s_count >= HEART_LAYER_MAX) {
        /* 满了：淘汰最早的一枚。
         * 关键：被淘汰者**必须把自己的方框交回给合成器重绘**，否则它的
         * 像素（此时还是半透明的）就永久留在帧缓冲里 —— 表现为划过一片
         * 爱心后擦不掉的心形残影。 */
        if (damage && damage->n < 2) {
            entry_rect(&s_items[0], &damage->r[damage->n]);
            damage->n++;
        }
        memmove(&s_items[0], &s_items[1],
                sizeof(heart_t) * (size_t)(HEART_LAYER_MAX - 1));
        s_count = HEART_LAYER_MAX - 1;
    }

    heart_t *it = &s_items[s_count++];
    it->x    = (int16_t)x;
    it->y    = (int16_t)y;
    it->step = 0;
    it->t0   = esp_timer_get_time();

    if (damage && damage->n < 2) {
        gfx_rect_t *d = &damage->r[damage->n];
        d->x = x;
        d->y = y;
        d->w = s_spr_w;
        d->h = s_spr_h;
        damage->n++;
    }
    return true;
}

int heart_layer_tick(gfx_rect_t *out, int max_rects)
{
    if (s_count == 0 || !out || max_rects <= 0) {
        return 0;
    }

    int64_t now = esp_timer_get_time();
    int n = 0;

    for (int i = 0; i < s_count && n < max_rects; ) {
        heart_t *it = &s_items[i];
        int64_t  age_ms = (now - it->t0) / 1000;
        int      step   = (int)(age_ms * UI_HEART_FADE_STEPS / UI_HEART_FADE_MS);

        if (step >= UI_HEART_FADE_STEPS) {
            /* 生命结束：先回传这块矩形（把最后一档淡影擦掉），再删除。
             * 删除用 memmove 保持"数组顺序 = 创建顺序 = z 序"，
             * 不能用"末尾元素换过来"的 O(1) 删法 —— 那样新爱心可能排到
             * 老爱心前面，compose 时淡的会盖在实的心上，出现不该有的叠影。 */
            entry_rect(it, &out[n]);
            n++;
            memmove(&s_items[i], &s_items[i + 1],
                    sizeof(heart_t) * (size_t)(s_count - i - 1));
            s_count--;
            continue;                   /* 不 i++：后续元素已整体前移 */
        }

        if (step != it->step) {
            it->step = (int8_t)step;
            entry_rect(it, &out[n]);
            n++;
        }
        i++;
    }
    return n;
}

void heart_layer_compose(int x, int y, int w, int h)
{
    if (s_count == 0 || !s_spr || w <= 0 || h <= 0) {
        return;
    }
    uint16_t *fb = fb_get();
    if (!fb) {
        return;
    }

    int rx1 = x + w;
    int ry1 = y + h;

    for (int i = 0; i < s_count; i++) {
        const heart_t *it = &s_items[i];
        if (it->x >= rx1 || it->y >= ry1 ||
            it->x + s_spr_w <= x || it->y + s_spr_h <= y) {
            continue;
        }
        /* 必须带裁剪框：精灵与重绘矩形通常只部分相交，若不裁剪就会把
         * 矩形之外、上一帧已混合过的像素再混合一次，alpha 越叠越深。
         * 这条与 ui_drawer_compose 的约定一致：合成器给出的矩形就是
         * "本次允许改动的全部像素"。 */
        gfx_blend_sprite_clip(fb, BOARD_LCD_H_RES, it->x, it->y,
                              s_spr, s_spr_w, s_spr_h, GFX_BLACK,
                              step_alpha(it->step), x, y, w, h);
    }
}

bool heart_layer_alive(void)
{
    return s_count > 0;
}
