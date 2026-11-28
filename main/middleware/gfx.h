/**
 * @file    gfx.h
 * @brief   L2 中间层：RGB565 画布基础图元（alpha 混合 / 圆角 / 矩形拷回）
 *
 * 本模块只认"画布基址 + 行跨度 + 坐标"，不认识帧缓冲、不认识面板、
 * 不认识任何业务。所有写操作都做屏幕裁剪（480x272）。
 *
 * alpha 语义：alpha = 0 表示"完全使用原画布内容"（不变），
 *             255 表示"完全覆盖为目标色"。alpha = 0 时函数直接返回，
 *             因此可以把 fill_alpha 当开关用。
 */
#ifndef GFX_H
#define GFX_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 常用 RGB565 颜色（面板与帧缓冲都用同一编码） ---- */
#define GFX_BLACK   0x0000
#define GFX_WHITE   0xFFFF
#define GFX_RED     0xF800
#define GFX_GREEN   0x07E0
#define GFX_BLUE    0x001F

/**
 * @brief 整数矩形（左上角 + 宽高）
 *
 * 用于模块之间回传"需要重绘的区域"：抽屉移动后回传变化条带、
 * 爱心淡出一档后回传自身方框。调用方拿到后交给合成器统一重绘。
 */
typedef struct {
    int x, y, w, h;
} gfx_rect_t;

/** @brief 把矩形裁剪到屏幕范围，返回 false 表示完全不可见（r 不变） */
bool gfx_rect_clip_screen(gfx_rect_t *r);

/**
 * @brief 矩形 alpha 混合填充：dst = dst*(1-a) + color*a
 *
 * @param canvas 画布基址（行优先 RGB565）
 * @param stride 每行像素数（通常等于屏宽 480）
 */
void gfx_blend_fill(uint16_t *canvas, int stride,
                    int x, int y, int w, int h,
                    uint16_t color, uint8_t alpha);

/**
 * @brief 圆角矩形填充（圆角外不写像素），支持 alpha
 * @param radius 圆角半径（像素），<=0 时等价于直角矩形
 */
void gfx_fill_round_rect(uint16_t *canvas, int stride,
                         int x, int y, int w, int h, int radius,
                         uint16_t color, uint8_t alpha);

/**
 * @brief 带裁剪框的圆角矩形填充：只写 [cx,cx+cw) x [cy,cy+ch) 内的像素
 *
 * 用途：滑动面板只重绘"新露出来/新盖住"的竖条，避免整块混合。
 * alpha 语义与 gfx_fill_round_rect 相同。
 */
void gfx_fill_round_rect_clip(uint16_t *canvas, int stride,
                              int x, int y, int w, int h, int radius,
                              uint16_t color, uint8_t alpha,
                              int cx, int cy, int cw, int ch);

/**
 * @brief 圆角矩形 1px 描边（画在矩形边界内侧），支持 alpha
 */
void gfx_stroke_round_rect(uint16_t *canvas, int stride,
                           int x, int y, int w, int h, int radius,
                           uint16_t color, uint8_t alpha);

/** @brief 带裁剪框的圆角矩形描边（只写裁剪框内的像素） */
void gfx_stroke_round_rect_clip(uint16_t *canvas, int stride,
                                int x, int y, int w, int h, int radius,
                                uint16_t color, uint8_t alpha,
                                int cx, int cy, int cw, int ch);

/**
 * @brief 从源图拷一块矩形到画布（用于恢复"底图"），自动裁剪越界部分
 *
 * 源矩形与目标矩形同尺寸，但**原点分别给出**：从 (src_x, src_y) 拷到 (x, y)。
 * 之所以不省掉源坐标：底图通常是整幅图，若默认"从 (x,y) 取"，每行都会从
 * 第 0 列开始读，结果就是屏幕上出现图片左上角的内容（曾经踩过这个坑）。
 *
 * @param src        源图基址（行优先 RGB565）
 * @param src_stride 源图每行像素数
 * @param src_x      源矩形左上角列号
 * @param src_y      源矩形左上角行号
 */
void gfx_copy_from(uint16_t *canvas, int stride, int x, int y,
                   const uint16_t *src, int src_stride, int src_x, int src_y,
                   int w, int h);

/**
 * @brief 带透明色与整体 alpha 的精灵绘制（用于渐隐动画）
 *
 * 与 fb_draw_sprite 的区别：那个是"相等则跳过、不等则直接写"，
 * 只有 0/1 两种状态；本函数把精灵像素按 alpha 与画布混合，
 * 因此可以做淡出。alpha=255 时结果与直接写入完全一致（逐像素相等）。
 *
 * @param transparent 透明色（该值的像素不写）
 * @param alpha       0 = 不可见（直接返回），255 = 完全覆盖
 */
void gfx_blend_sprite(uint16_t *canvas, int stride,
                      int x, int y, const uint16_t *spr, int sw, int sh,
                      uint16_t transparent, uint8_t alpha);

/**
 * @brief 带裁剪框的精灵混合：只写 [cx,cx+cw) x [cy,cy+ch) 内的像素
 *
 * 为什么必须提供这个版本：混合**不是幂等**的。同一块像素被混合两次，
 * 不透明度就会叠加（0.5 叠两次 = 0.75）。合成器的约定是"先把目标矩形
 * 从底图恢复干净，再把该矩形内应有的图元画上去"；若图元越过矩形边界
 * 往外画，那部分就是在上一帧的结果上二次混合，越叠越深，最终留下擦不掉
 * 的残影。因此凡是"在局部矩形内重画"的图元，都必须接受裁剪框。
 *
 * @param cx,cy,cw,ch 裁剪框（通常就是本次重绘的矩形）
 */
void gfx_blend_sprite_clip(uint16_t *canvas, int stride,
                           int x, int y, const uint16_t *spr, int sw, int sh,
                           uint16_t transparent, uint8_t alpha,
                           int cx, int cy, int cw, int ch);

#ifdef __cplusplus
}
#endif

#endif /* GFX_H */
