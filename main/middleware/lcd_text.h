/**
 * @file    lcd_text.h
 * @brief   8x16 点阵文字绘制（1px 黑描边 + 整数倍放大）
 *
 * 为什么需要描边：屏幕上是"文字直接浮在图片上"的效果，没有底色块。
 * 图片有明暗层次和彩色，1px 细笔画不留描边会读不清。
 *
 * 放大采用整数倍块状放大（每 1 个点阵像素画成 scale x scale 方块），
 * 边缘保持锐利，不做插值。
 */
#ifndef LCD_TEXT_H
#define LCD_TEXT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 画一行描边文字
 *
 * 先对整串字符描边、再统一填前景，否则后一个字符的描边会盖掉前一个的笔画。
 * 超出屏幕的部分按像素块裁剪。
 *
 * @param fb    帧缓冲基址（fb_get() 返回值）
 * @param x     左上角 x
 * @param y     左上角 y
 * @param s     以 '\0' 结尾的 ASCII 字符串（>=0x20 且 <=0x7E，其余按 '?' 画）
 * @param color 前景色 RGB565
 * @param scale 放大倍数，1 = 8x16，2 = 16x32
 */
void lcd_text_draw(uint16_t *fb, int x, int y, const char *s, uint16_t color, int scale);

/**
 * @brief 带裁剪框的描边文字：只写 [cx,cx+cw) x [cy,cy+ch) 内的像素
 *
 * 用于"文字随父容器一起滑动"的场景（抽屉里的按钮）。合成器的约定是
 * 本次只允许改动传入的矩形，若文字越过该矩形写像素，就会覆盖掉矩形外
 * 已经正确的内容（且下次重绘不会覆盖回来）。
 *
 * 裁剪粒度是 scale x scale 的块：整块落在框内才画，跨界的块整块跳过。
 */
void lcd_text_draw_clip(uint16_t *fb, int x, int y, const char *s,
                        uint16_t color, int scale,
                        int cx, int cy, int cw, int ch);

/** @brief 字符串按 scale 放大后的像素宽度 */
int lcd_text_width(const char *s, int scale);

/**
 * @brief 画一行 UTF-8 混排文字（GBK 点阵字库）
 *
 * @param size  字号：16 = 16x16 点阵（该行内 ASCII 走 8x16，宽 8）；
 *              24 = 24x24 点阵（所有字符一律 24 宽）
 * @param scale 整数倍放大，1 = 原生尺寸
 *
 * 中文等非 ASCII 字符从 flash 字库分区（font_gbk）按 Unicode 码点取字，
 * 缺字画 '?'。字符串是 UTF-8 编码（源文件默认编码即 UTF-8）。
 */
void lcd_text_draw_cjk(uint16_t *fb, int x, int y, const char *utf8,
                       uint16_t color, int size, int scale);

/** @brief 带裁剪框的 CJK 版本，裁剪约定与 lcd_text_draw_clip 相同 */
void lcd_text_draw_cjk_clip(uint16_t *fb, int x, int y, const char *utf8,
                            uint16_t color, int size, int scale,
                            int cx, int cy, int cw, int ch);

/** @brief UTF-8 混排字符串按 scale 放大后的像素宽度 */
int lcd_text_width_cjk(const char *utf8, int size, int scale);

#ifdef __cplusplus
}
#endif

#endif /* LCD_TEXT_H */
