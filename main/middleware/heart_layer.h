/**
 * @file    heart_layer.h
 * @brief   L2 中间层：触摸爱心图层（多枚并存 + 3 秒渐隐）
 *
 * 职责边界：
 *   - 只负责"哪些爱心还在、当前该多不透明、在给定矩形内把它们画出来"
 *   - 不认识触摸事件、不认识抽屉、不认识帧缓冲的 flush（由应用层合成器推送）
 *   - 所有绘制都是 alpha 混合，画在调用方刚铺好底图的画布上
 *
 * 为什么需要图层而不是直接往帧缓冲写像素：
 *   爱心是"存活数秒"的动态对象。若直接写死像素，之后任何一次背景恢复
 *   （抽屉滑过、叠加层重绘）都会把它擦掉，而且渐隐也无从重算——
 *   只有保留"对象清单"，才能在任意时刻把任意矩形重新合成成正确画面。
 *
 * 渐隐曲线：alpha 随时间从 255 线性降到 0，量化为 UI_HEART_FADE_STEPS 档，
 * 只有当档位跳变时才回传一次矩形，因此 3 秒内每枚爱心只重绘十余次。
 */
#ifndef HEART_LAYER_H
#define HEART_LAYER_H

#include <stdbool.h>
#include "gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 同时存活的爱心上限（超出时淘汰最早的一枚，避免内存无界增长） */
#define HEART_LAYER_MAX 64

/**
 * @brief 一次新增可能产生的重绘矩形（最多两个）
 *
 * 平时只有 1 个（新爱心自己占的 16x16）；列表已满时是 2 个：
 * 先是被淘汰者原来的方框（必须擦掉，否则它的像素会永久留在画面上），
 * 再是新爱心自己的方框。
 */
typedef struct {
    gfx_rect_t r[2];
    int        n;
} heart_damage_t;

/** @brief 清空列表（初始化时调用一次） */
void heart_layer_reset(void);

/**
 * @brief 在 (cx, cy) 处新增一枚爱心（点击点，非左上角）
 *
 * @param damage 输出：需要重绘的矩形集合（n 为 0 表示无需重绘）
 * @return false 表示资源不可用（精灵缺失），此时不产生任何绘制
 */
bool heart_layer_add(int cx, int cy, heart_damage_t *damage);

/**
 * @brief 推进渐隐：返回本帧需要重绘的矩形（每枚跳档或消失的爱心一个）
 *
 * @param out       输出数组
 * @param max_rects 数组容量；超出部分留到下次 tick 继续处理，不会丢
 * @return 实际写入的矩形个数（0 表示本帧没有任何视觉变化）
 */
int heart_layer_tick(gfx_rect_t *out, int max_rects);

/**
 * @brief 在指定矩形内重绘所有存活爱心（画在当前画布内容之上）
 *
 * 由合成器在铺完底图之后、画完面板之前调用。**严格裁剪在矩形内**：
 * 越过矩形边界的部分一律不写，保证"恢复底图 + compose"整体幂等。
 */
void heart_layer_compose(int x, int y, int w, int h);

/** @brief 是否还有爱心未消失（应用层据此决定主循环节拍） */
bool heart_layer_alive(void);

#ifdef __cplusplus
}
#endif

#endif /* HEART_LAYER_H */
