/**
 * @file    ws2812.c
 * @brief   L1 板级外设层：WS2812B 驱动实现（RMT）
 */
#include "driver/rmt_tx.h"
#include "board_pins.h"
#include "ws2812.h"

static rmt_channel_handle_t s_chan    = NULL;
static rmt_encoder_handle_t s_encoder = NULL;

esp_err_t ws2812_init(void)
{
    rmt_tx_channel_config_t tx_cfg = {
        .gpio_num          = (gpio_num_t)BOARD_WS2812_GPIO,
        .clk_src           = RMT_CLK_SRC_DEFAULT,
        .resolution_hz     = 10 * 1000 * 1000,   /* 1 tick = 100ns */
        .mem_block_symbols = 64,
        .trans_queue_depth = 1,
    };
    esp_err_t err = rmt_new_tx_channel(&tx_cfg, &s_chan);
    if (err != ESP_OK) {
        return err;
    }

    rmt_bytes_encoder_config_t enc_cfg = {
        .bit0 = { .duration0 = 4, .level0 = 1, .duration1 = 8, .level1 = 0 },
        .bit1 = { .duration0 = 8, .level0 = 1, .duration1 = 4, .level1 = 0 },
        .flags.msb_first = 1,
    };
    err = rmt_new_bytes_encoder(&enc_cfg, &s_encoder);
    if (err != ESP_OK) {
        return err;
    }

    return rmt_enable(s_chan);
}

esp_err_t ws2812_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_chan || !s_encoder) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t grb[3] = { g, r, b };       /* 灯珠内部顺序是 GRB */
    rmt_transmit_config_t tx_cfg = { .flags.eot_level = 0 };

    esp_err_t err = rmt_transmit(s_chan, s_encoder, grb, sizeof(grb), &tx_cfg);
    if (err != ESP_OK) {
        return err;
    }

    /* 单颗灯 24bit × 1.25us ≈ 30us，正常情况瞬间完成。
     * 用 50ms 上限而不是原来的 -1（无限等待）：本函数跑在 led 任务里，
     * 若 RMT 通道异常卡住，无限等待会把该任务永久挂起且无任何日志；
     * 给个上限至少能返回错误、让上层看见。 */
    return rmt_tx_wait_all_done(s_chan, 50);
}
