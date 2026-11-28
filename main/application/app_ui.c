/**
 * @file    app_ui.c
 * @brief   L5 应用层：产品态交互循环实现
 *
 * 本文件是产品态的**唯一渲染出口**：所有视觉变化都走 scene_repaint()，
 * 由它按固定顺序合成后再推一次 SPI：
 *
 *     底图 → 爱心图层 → 左侧面板 → 右侧面板 → 左侧抽屉内的按钮 → flush
 *
 * 为什么要统一出口：爱心是"存活 3 秒的动画对象"，抽屉是会从它上面滑过的
 * 面板。若各模块各自往帧缓冲写像素、各自 flush，抽屉滑过就会把爱心擦掉，
 * 且无法恢复。改成合成器后，任何矩形被重绘时都会把该区域**当前应有**的
 * 内容重新算一遍，两者互不干扰。
 *
 * 输入策略集中在这里：
 *   - 落在左侧抽屉按钮上 → 按钮按下/抬起，不再触发抽屉拖动
 *   - 边缘抓取带（左右各 DRW_GRAB_W）或已露出的面板内按下 → 拖动抽屉
 *   - 位移不超过 HEART_DEDUP_PX 视为"按住不动的微抖"，不重复画爱心
 *   - 抬起（UP）才清除去重基准，保证松开后点同一处仍能响应
 *   - 落在可见面板内的点直接丢弃（面板内不画爱心）
 */
#include <stdio.h>
#include <inttypes.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "board_pins.h"
#include "app_config.h"
#include "framebuffer.h"
#include "gfx.h"
#include "assets.h"
#include "touch_input.h"
#include "heart_layer.h"
#include "ui_drawer.h"
#include "app_menu.h"
#include "app_right_panel.h"
#include "app_settings.h"
#include "weather_client.h"
#include "time_service.h"
#include "gnss_pps.h"
#include "gnss_hud.h"
#include "gnss_clock.h"
#include "navscreen_page.h"
#include "app_ui.h"

#define HEART_DEDUP_PX   3          /* 位移阈值：不超过此值视为按住不动 */
#define UI_TICK_MS       250        /* 空闲时最长阻塞（此时没有任何动画） */
#define ANIM_TICK_MS     16         /* 拖动/吸附动画期间的节拍（约 60Hz） */
#define FADE_TICK_MS     100        /* 只有爱心在渐隐时的节拍（渐隐档 250ms 一档） */

#define DRAWER_COUNT     2

static ui_drawer_t     s_drw[DRAWER_COUNT];
static const uint16_t *s_base;
static int             s_base_stride;

/* ---- 合成器：任何视觉变化都从这里出去 ---- */

/* ---- 临时性能剖析：按阶段累计微秒，每 32 次重绘输出一次平均值 ----
 * 定位完成后删除（连同 scene_repaint 里的 p0..p5 计时）。 */
static uint32_t s_prof_us[5];       /* 0=底图 1=爱心 2=抽屉 3=按钮 4=推送 */
static uint32_t s_prof_n;

static void prof_report(void)
{
    if (s_prof_n < 32) {
        return;
    }
    uint32_t n = s_prof_n;
    printf("[PROF] n=%" PRIu32 " base=%" PRIu32 " heart=%" PRIu32
           " drawer=%" PRIu32 " menu=%" PRIu32 " flush=%" PRIu32 " us avg\n",
           n, s_prof_us[0] / n, s_prof_us[1] / n, s_prof_us[2] / n,
           s_prof_us[3] / n, s_prof_us[4] / n);
    for (int i = 0; i < 5; i++) {
        s_prof_us[i] = 0;
    }
    s_prof_n = 0;
}

static void scene_repaint(int x, int y, int w, int h)
{
    uint16_t *fb = fb_get();
    if (!fb || !s_base) {
        return;
    }

    gfx_rect_t r = { x, y, w, h };
    if (!gfx_rect_clip_screen(&r)) {
        return;
    }

    /* 设置界面是全屏不透明接管：底图/爱心/抽屉都不必画，直接出界面。
     * 这一分支放在最前面，也顺带解释了为什么打开它时整屏重绘只要 1 次 flush。 */
    if (app_settings_active()) {
        app_settings_compose(r.x, r.y, r.w, r.h);
        fb_flush_rect((uint16_t)r.x, (uint16_t)r.y, (uint16_t)r.w, (uint16_t)r.h,
                      BOARD_LCD_SPI_FREQ_HZ);
        return;
    }

    int64_t p0 = esp_timer_get_time();

    /* 1. 底图：既擦掉上一帧内容，也保证背景与整幅图一致 */
    gfx_copy_from(fb, BOARD_LCD_H_RES, r.x, r.y, s_base, s_base_stride, r.x, r.y,
                  r.w, r.h);
    int64_t p1 = esp_timer_get_time();

    /* 2. 爱心：面板会在它们上面做半透明叠加，因此先画 */
    heart_layer_compose(r.x, r.y, r.w, r.h);
    int64_t p2 = esp_timer_get_time();

    /* 3. 面板：左右互不重叠，顺序无影响 */
    for (int i = 0; i < DRAWER_COUNT; i++) {
        ui_drawer_compose(&s_drw[i], r.x, r.y, r.w, r.h);
    }

    int64_t p3 = esp_timer_get_time();

    /* 4. 左抽屉内的按钮：必须画在面板之上，且随面板一起滑动（内部按抽屉 x 取原点） */
    app_menu_compose(r.x, r.y, r.w, r.h);
    int64_t p4 = esp_timer_get_time();

    /* 5. 右抽屉内容（四分格 + 时钟）：同样画在面板之上 */
    app_right_panel_compose(r.x, r.y, r.w, r.h);

    fb_flush_rect((uint16_t)r.x, (uint16_t)r.y, (uint16_t)r.w, (uint16_t)r.h,
                  BOARD_LCD_SPI_FREQ_HZ);
    int64_t p5 = esp_timer_get_time();

    s_prof_us[0] += (uint32_t)(p1 - p0);
    s_prof_us[1] += (uint32_t)(p2 - p1);
    s_prof_us[2] += (uint32_t)(p3 - p2);
    s_prof_us[3] += (uint32_t)(p4 - p3);
    s_prof_us[4] += (uint32_t)(p5 - p4);
    s_prof_n++;
    prof_report();
}

static void scene_repaint_rects(const gfx_rect_t *r, int n)
{
    for (int i = 0; i < n; i++) {
        scene_repaint(r[i].x, r[i].y, r[i].w, r[i].h);
    }
}

/* ---- 叠加层（GNSS 信息，当前由 UI_SHOW_GNSS_INFO 关闭） ---- */

static bool overlay_hit(int x, int y)
{
#if UI_SHOW_GNSS_INFO
    return gnss_clock_hit(x, y) || gnss_hud_hit(x, y);
#else
    (void)x;
    (void)y;
    return false;
#endif
}

static void overlay_tick(void)
{
#if UI_SHOW_GNSS_INFO
    gnss_clock_tick();
    gnss_hud_tick();
#endif
}

/* ---- 命中测试 ---- */

static bool drawer_hit_any(int x, int y)
{
    for (int i = 0; i < DRAWER_COUNT; i++) {
        if (ui_drawer_hit(&s_drw[i], x, y)) {
            return true;
        }
    }
    return false;
}

static ui_drawer_t *drawer_grab_at(int x, int y)
{
    for (int i = 0; i < DRAWER_COUNT; i++) {
        if (ui_drawer_can_grab(&s_drw[i], x, y)) {
            return &s_drw[i];
        }
    }
    return NULL;
}

static bool drawer_busy_any(void)
{
    for (int i = 0; i < DRAWER_COUNT; i++) {
        if (ui_drawer_busy(&s_drw[i])) {
            return true;
        }
    }
    return false;
}

/* ---- 入口 ---- */

void app_ui_run(bool irq_ok, uint16_t x_max, uint16_t y_max)
{
    touch_input_start(x_max, y_max, irq_ok);

    ui_drawer_init(&s_drw[0], UI_DRAWER_LEFT);
    ui_drawer_init(&s_drw[1], UI_DRAWER_RIGHT);
    app_menu_init(&s_drw[0]);
    app_right_panel_init(&s_drw[1]);
    app_settings_init();
    /* 天气任务：内部会一直等 WiFi 连通 + 3D 定位，条件不满足时只是空转，
     * 所以放在这里启动不用管 WiFi 开关的先后 */
    weather_client_start();
    heart_layer_reset();
    navscreen_page_init();
    s_base = assets_base_image(NULL, NULL, &s_base_stride);

    int          last_x = 0, last_y = 0;
    bool         has_last = false;
    uint32_t     dup_cnt  = 0;

    /* 拖动状态：记录抓到的抽屉、按下点、按下时的面板位置 */
    ui_drawer_t *drag      = NULL;
    int          drag_x0   = 0;
    int          drag_pos  = 0;

    /* 按钮按下状态：与抽屉拖动互斥，同一时刻只可能有一个 */
    int          btn_press = -1;
    uint32_t     nav_div   = 0;     /* 推帧态的触摸轮询分频计数 */

    gfx_rect_t   bands[4];
    gfx_rect_t   fades[HEART_LAYER_MAX];

    /* PPS / 授时状态巡检：每 5 秒一条，用来判断秒脉冲到底有没有、准不准 */
    int64_t      pps_log_us  = esp_timer_get_time();
    uint32_t     pps_prev    = 0;

    printf("[BOOT] ===== product mode running =====\n");

    for (;;) {
        /* ---- 0. NavScreen 推帧接管：手机画面激活时独占整屏渲染 ---- */
        navscreen_page_ev_t nv = navscreen_page_poll();
        if (nv == NAVSCREEN_HANDLED) {
            /* 推帧期间不参与交互，但触摸队列要定期排空。
             * 原写法每帧 touch_input_wait(10ms)：无触摸时白等满 10ms 超时，
             * 直接把帧率压掉 10~20%。GT911 的信号量是二值的，不会无限堆积，
             * 因此改成每 16 帧排空一次、超时 0（立即返回，不发无效 I2C 长读）。 */
            if (++nav_div >= 16) {
                nav_div = 0;
                touch_event_t ev0;
                (void)touch_input_wait(&ev0, 0);
            }
            continue;
        }
        nav_div = 0;
        if (nv == NAVSCREEN_EXIT) {
            scene_repaint(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
        }

        /* 设置界面激活时接管整屏：抽屉与爱心都不推进，避免每帧白跑一遍
         * 合成（否则爱心渐隐会把设置界面重画几十次）。 */
        bool ui_settings = app_settings_active();

        /* ---- 1. 推进动画与渐隐，把变化区域交给合成器 ---- */
        int nb = 0;
        if (ui_settings) {
            gfx_rect_t sr[2];
            int ns = app_settings_poll(sr, 2);
            if (ns > 0) {
                scene_repaint_rects(sr, ns);
            }
        } else {
            for (int i = 0; i < DRAWER_COUNT; i++) {
                if (ui_drawer_tick(&s_drw[i], bands, &nb) && nb > 0) {
                    scene_repaint_rects(bands, nb);
                }
            }

            int nf = heart_layer_tick(fades, HEART_LAYER_MAX);
            if (nf > 0) {
                scene_repaint_rects(fades, nf);
            }

            /* 按钮标签跟随外部状态（蓝牙/WiFi 异步生效后要翻字） */
            gfx_rect_t menu_r[APP_MENU_COUNT];
            int nm = app_menu_poll(menu_r, APP_MENU_COUNT);
            if (nm > 0) {
                scene_repaint_rects(menu_r, nm);
            }

            overlay_tick();

            /* 右抽屉三层各自刷新：天气（快照变化）、时钟（跨秒）、卫星（数字变化） */
            gfx_rect_t pr[3];
            int np = app_right_panel_poll(pr, 3);
            if (np > 0) {
                scene_repaint_rects(pr, np);
            }
        }

        /* ---- PPS / 授时巡检 ---- */
        int64_t loop_us = esp_timer_get_time();
        if (loop_us - pps_log_us >= 5000 * 1000) {
            uint32_t cnt = 0, good = 0;
            int32_t  period = 0;
            time_service_pps_stats(&cnt, &period, &good);

            int64_t tsec = 0;
            int     tms  = 0;
            bool    tok  = time_service_now(&tsec, &tms);

            printf("[PPS ] cnt=%" PRIu32 " (+%" PRIu32 "/5s) period=%" PRId32
                   "us good=%" PRIu32 " lock=%d src=%s utc=%s%" PRId64 ".%03d\n",
                   cnt, cnt - pps_prev, period, good,
                   time_service_pps_locked() ? 1 : 0,
                   time_service_src_name(),
                   tok ? "" : "?", tsec, tms);

            /* 引脚电平占空比：区分"没接/未输出"(0%)、"正常"(~10%)、"接错到 3V3"(100%)。
             * 只有中断计数时，常高与没接的表现完全相同，无法判断。 */
            uint32_t ds = 0, dh = 0;
            int      dl = 0;
            gnss_pps_diag(&ds, &dh, &dl);
            if (ds > 0) {
                printf("[PPS ] GPIO%d lvl=%d high=%" PRIu32 "/%" PRIu32 " (%d%%)\n",
                       BOARD_GNSS_PPS_GPIO, dl, dh, ds, (int)(dh * 100 / ds));
            }

            pps_prev   = cnt;
            pps_log_us = loop_us;
        }

        /* ---- 2. 决定本帧的等待节拍 ---- */
        uint32_t wait_ms = UI_TICK_MS;
        if (ui_settings) {
            wait_ms = 100;          /* 设置界面要跟得上扫描/连接状态变化 */
        } else if (drag || drawer_busy_any()) {
            wait_ms = ANIM_TICK_MS;
        } else if (heart_layer_alive()) {
            wait_ms = FADE_TICK_MS;
        }

        touch_event_t ev;
        if (!touch_input_wait(&ev, wait_ms)) {
            continue;               /* 超时，或只是按住不动的重复上报 */
        }

        /* ---- 3. 设置界面最高优先级：全屏接管时独占输入 ---- */
        if (app_settings_active()) {
            gfx_rect_t sr[3];
            int ns = app_settings_touch(ev.type, ev.x, ev.y, sr, 3);
            if (ns > 0) {
                scene_repaint_rects(sr, ns);
            }
            has_last = false;
            continue;
        }

        /* ---- 4. 左抽屉按钮优先：按钮按下即接管，不再触发抽屉拖动 ---- */
        if (ev.type == TOUCH_EV_DOWN) {
            if (btn_press >= 0) {
                /* 上一次按下没等到 UP（触摸丢失）：先撤销按下态 */
                int c = app_menu_cancel();
                if (c >= 0) {
                    gfx_rect_t cr = app_menu_rect(c);
                    scene_repaint(cr.x, cr.y, cr.w, cr.h);
                }
                btn_press = -1;
            }

            int bi = app_menu_down(ev.x, ev.y);
            if (bi >= 0) {
                btn_press = bi;
                gfx_rect_t br = app_menu_rect(bi);
                scene_repaint(br.x, br.y, br.w, br.h);
                has_last = false;
                continue;
            }

            drag = drawer_grab_at(ev.x, ev.y);
            if (drag) {
                drag_x0  = ev.x;
                drag_pos = ui_drawer_pos(drag);
                has_last = false;
                continue;
            }
            has_last = false;       /* 新的一次按下，从头开始算 */
        } else if (btn_press >= 0) {
            if (ev.type == TOUCH_EV_MOVE) {
                int ch = app_menu_move(ev.x, ev.y);
                if (ch >= 0) {
                    gfx_rect_t br = app_menu_rect(ch);
                    scene_repaint(br.x, br.y, br.w, br.h);
                }
                continue;
            }
            if (ev.type == TOUCH_EV_UP) {
                int t = app_menu_up(ev.x, ev.y);
                if (t >= 0) {
                    if (app_settings_active()) {
                        /* SETTINGS 键打开的是全屏界面，只重绘按钮那块不够 */
                        scene_repaint(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES);
                    } else {
                        gfx_rect_t br = app_menu_rect(t);
                        scene_repaint(br.x, br.y, br.w, br.h);
                    }
                }
                btn_press = -1;
                has_last  = false;
                continue;
            }
        } else if (drag) {
            if (ev.type == TOUCH_EV_MOVE) {
                if (ui_drawer_drag_to(drag, drag_pos + (ev.x - drag_x0), bands, &nb) && nb > 0) {
                    scene_repaint_rects(bands, nb);
                }
                continue;
            }
            ui_drawer_release(drag);    /* UP：交给释放逻辑决定吸附方向 */
            drag = NULL;
            continue;
        }

        if (ev.type == TOUCH_EV_UP) {
            has_last = false;       /* 抬起：清除去重基准 */
            continue;
        }

        if (overlay_hit(ev.x, ev.y) || drawer_hit_any(ev.x, ev.y)) {
            continue;               /* 叠加层/面板区域不画 */
        }

        int dx = ev.x - last_x;
        int dy = ev.y - last_y;
        if (has_last && dx >= -HEART_DEDUP_PX && dx <= HEART_DEDUP_PX &&
                        dy >= -HEART_DEDUP_PX && dy <= HEART_DEDUP_PX) {
            dup_cnt++;              /* 按住不动/原地微抖，丢弃 */
            continue;
        }

        last_x   = ev.x;
        last_y   = ev.y;
        has_last = true;

        /* ---- 4. 画爱心：加入渐隐列表。列表满时会淘汰最早的一枚，
         *         此时回来的是两个矩形（被淘汰者 + 新爱心），两个都要重绘 ---- */
        int64_t t0 = esp_timer_get_time();
        heart_damage_t dmg;
        bool added = heart_layer_add(ev.x, ev.y, &dmg);
        if (added && dmg.n > 0) {
            scene_repaint_rects(dmg.r, dmg.n);
        }
        int64_t us = esp_timer_get_time() - t0;

        touch_stats_t st;
        touch_input_stats(&st);
        printf("[GT911] irq=%" PRIu32 " wake=%" PRIu32 " timeout=%" PRIu32
               " dup=%" PRIu32 " touch n=1 raw=(%d,%d) -> panel=(%d,%d)"
               " heart=%s flush=%" PRId64 "us\n",
               st.irq, st.wake, st.timeout, dup_cnt,
               ev.rx, ev.ry, ev.x, ev.y,
               added ? "add" : "skip", us);
    }
}
