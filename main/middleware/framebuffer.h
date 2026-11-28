/**
 * @file    framebuffer.h
 * @brief   PSRAM 帧缓冲 + 脏矩形局部刷新（480x272 RGB565）
 *
 * 架构：
 *   应用 -> 帧缓冲绘制（fb_*）-> 脏矩形自动累积 -> fb_flush() 只把
 *   变化过的区域推到屏幕（lcd_write_region @40MHz DMA）。
 *
 * 收益：
 *   - 小改动（图标、数值、局部图案）只发几 KB 而不是整帧 255KB
 *   - 绘制顺序自由（先画背景再画前景），一次 flush 保证原子呈现
 *   - 帧缓冲内容与屏幕始终一致，可读回做合成
 *
 * 约定：
 *   - 所有 fb_* 绘制函数自动累积脏矩形；fb_flush() 发送脏区并清零；
 *     fb_clear() / fb_blit_image() 视为全屏变化
 *   - 必须在 lcd_init() 之后使用；fb_flush 系列需在任务上下文调用
 */
#ifndef FRAMEBUFFER_H
#define FRAMEBUFFER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/**
 * @brief 初始化帧缓冲：从 PSRAM 分配 480x272x2 = 255KB 并清黑
 * @return ESP_OK 成功；ESP_ERR_NO_MEM 分配失败；ESP_ERR_INVALID_STATE 重复初始化
 */
esp_err_t fb_init(void);

/** @brief 帧缓冲直接访问指针（行优先 RGB565 主机字节序），未初始化返回 NULL */
uint16_t *fb_get(void);

/** @brief 整帧填充（不标记脏区，用于上电静默准备画面） */
void fb_clear(uint16_t color);

/** @brief 画单个像素（自动标记脏区） */
void fb_draw_pixel(uint16_t x, uint16_t y, uint16_t color);

/** @brief 填充矩形（自动标记脏区） */
void fb_fill_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t color);

/**
 * @brief 整帧图像拷入（如 gen_image_asset.py 生成的图片资源）
 *
 * 内容视为全屏变化（标记整个屏幕为脏）。
 * @param img  图像数组（主机字节序 RGB565，至少 H_RES*V_RES 个像素）
 */
void fb_blit_image(const uint16_t *img, size_t npix);

/**
 * @brief 绘制带透明色的 sprite（如 16x16 爱心），等于 transparent 的像素不写
 *
 * 只把实际写入的像素范围标记为脏。透明色用 0x0000 时注意 sprite 内
 * 不能含有纯黑像素。
 */
void fb_draw_sprite(const uint16_t *spr, int w, int h,
                    int x0, int y0, uint16_t transparent);

/** @brief 手动追加脏区（供直接操作 fb_get() 的调用方使用） */
void fb_mark(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/**
 * @brief 把累积的脏矩形推到屏幕（40MHz DMA），然后清空脏区
 * @return ESP_OK 成功或无脏区；其他为 lcd_write_region 错误
 */
esp_err_t fb_flush(uint32_t stream_hz);

/**
 * @brief 推送指定矩形（不影响脏区状态）
 *
 * 供叠加层做"只推变化条带"用：例如抽屉滑动时只把新覆盖/新露出
 * 的竖条推上去，而不必重推整块 272x160。
 *
 * @param x,y,w,h 目标矩形（自动裁剪到屏幕范围）
 * @return ESP_OK 成功；越界或未初始化返回错误
 */
esp_err_t fb_flush_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                        uint32_t stream_hz);

/**
 * @brief 整帧推到屏幕（40MHz DMA），随后清空脏区
 * @return ESP_OK 成功；其他为 lcd_write_frame_stream 错误
 */
esp_err_t fb_flush_full(uint32_t stream_hz);

/** @brief 丢弃脏区（不发送）——屏幕与帧缓冲已知不一致时使用 */
void fb_dirty_discard(void);

/** @brief 查询当前脏区（闭区间坐标），has_dirty=false 表示无 */
void fb_get_dirty(uint16_t *x1, uint16_t *y1, uint16_t *x2, uint16_t *y2,
                  bool *has_dirty);

#endif /* FRAMEBUFFER_H */
