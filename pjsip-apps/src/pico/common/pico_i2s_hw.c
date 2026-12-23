/*
 * Copyright (C) 2026 Teluu Inc. (http://www.teluu.com)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/*
 * RP2040 PIO I2S + chained ping-pong DMA hardware transport for pico_dev.c.
 *
 * Resource-safe with CYW43 Wi-Fi (pico_cyw43_arch_lwip_sys_freertos):
 *  - Dynamically claims a free PIO state machine and program slot.
 *  - Dynamically claims unused DMA channels.
 *  - Uses a shared DMA_IRQ_1 handler (CYW43 uses DMA_IRQ_0 / polling).
 *  - Static ping-pong buffers: 2 * 160 * 2ch * 4B = 2,560 B TX + 2,560 B RX
 *    (5,120 B total SRAM) for 20 ms frames at 8 kHz.
 *  - DMA ISR lives in RAM (__not_in_flash_func) and only resets channel
 *    addresses and wakes the PJMEDIA audio task via vTaskNotifyGiveFromISR().
 */
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/pio.h"

#include "FreeRTOS.h"
#include "task.h"

#include <pj/errno.h>
#include <pjmedia-audiodev/pico_audio.h>

#include "pico_i2s.pio.h"
#include "pico_i2s_hw.h"

/* Stereo 32-bit I2S slots per 20 ms frame (left + right) */
#define I2S_WORDS_PER_FRAME (PICO_I2S_MAX_FRAME_SAMPLES * 2)

typedef struct pico_i2s_hw_state
{
    pico_i2s_config cfg;

    PIO             pio;
    uint            sm;
    uint            offset;

    int             tx_ch[2];
    int             rx_ch[2];

    unsigned        clock_rate;
    unsigned        samples_per_frame;
    pjmedia_dir     dir;
    pj_bool_t       opened;
    pj_bool_t       started;

    TaskHandle_t volatile audio_task;
    volatile uint8_t  rx_ready_idx;
    volatile uint8_t  tx_fill_idx;
    volatile uint32_t rx_overruns;
    volatile uint32_t tx_underruns;
    volatile uint8_t  frame_pending;
    volatile uint8_t  tx_submitted;

    uint32_t        tx_buf[2][I2S_WORDS_PER_FRAME];
    uint32_t        rx_buf[2][I2S_WORDS_PER_FRAME];
} pico_i2s_hw_state;

static pico_i2s_hw_state g_i2s = {
    .cfg = { PICO_I2S_PIN_BCLK, PICO_I2S_PIN_DOUT, PICO_I2S_PIN_DIN },
    .tx_ch = { -1, -1 },
    .rx_ch = { -1, -1 },
};

static void __not_in_flash_func(pico_i2s_dma_irq)(void)
{
    BaseType_t woken = pdFALSE;
    uint32_t ints = dma_hw->ints1;
    pj_bool_t notify = PJ_FALSE;

    /* Handle RX half-buffer completions */
    for (int i = 0; i < 2; ++i) {
        if (g_i2s.rx_ch[i] >= 0 && (ints & (1u << g_i2s.rx_ch[i]))) {
            dma_hw->ints1 = (1u << g_i2s.rx_ch[i]);
            /* Re-arm write address for next ping-pong turn */
            dma_channel_set_write_addr(g_i2s.rx_ch[i], g_i2s.rx_buf[i], false);
            g_i2s.rx_ready_idx = (uint8_t)i;
            if (g_i2s.frame_pending)
                ++g_i2s.rx_overruns;
            g_i2s.frame_pending = 1;
            notify = PJ_TRUE;
        }
    }

    /* Handle TX half-buffer completions */
    for (int i = 0; i < 2; ++i) {
        if (g_i2s.tx_ch[i] >= 0 && (ints & (1u << g_i2s.tx_ch[i]))) {
            dma_hw->ints1 = (1u << g_i2s.tx_ch[i]);
            /* Re-arm read address for next ping-pong turn */
            dma_channel_set_read_addr(g_i2s.tx_ch[i], g_i2s.tx_buf[i], false);
            g_i2s.tx_fill_idx = (uint8_t)i;
            if (!g_i2s.tx_submitted)
                ++g_i2s.tx_underruns;
            g_i2s.tx_submitted = 0;
            if (!(g_i2s.dir & PJMEDIA_DIR_CAPTURE)) {
                g_i2s.frame_pending = 1;
                notify = PJ_TRUE;
            }
        }
    }

    if (notify && g_i2s.audio_task)
        vTaskNotifyGiveFromISR(g_i2s.audio_task, &woken);

    portYIELD_FROM_ISR(woken);
}

static pj_status_t i2s_hw_open(void *user_data,
                               unsigned clock_rate,
                               unsigned channel_count,
                               unsigned samples_per_frame,
                               pjmedia_dir dir)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;
    pio_sm_config sm_cfg;
    uint32_t sys_hz;
    uint32_t bit_clk_x4;
    uint16_t div_int;
    uint8_t div_frac;

    if (channel_count != 1 || samples_per_frame == 0 ||
        samples_per_frame > PICO_I2S_MAX_FRAME_SAMPLES ||
        (clock_rate != 8000 && clock_rate != 16000))
    {
        return PJ_EINVAL;
    }
    if (st->opened)
        return PJ_EBUSY;

    if (!pio_claim_free_sm_and_add_program(&pico_i2s_program, &st->pio,
                                           &st->sm, &st->offset))
    {
        return PJ_ENOMEM;
    }

    st->tx_ch[0] = dma_claim_unused_channel(false);
    st->tx_ch[1] = dma_claim_unused_channel(false);
    st->rx_ch[0] = dma_claim_unused_channel(false);
    st->rx_ch[1] = dma_claim_unused_channel(false);
    if (st->tx_ch[0] < 0 || st->tx_ch[1] < 0 ||
        st->rx_ch[0] < 0 || st->rx_ch[1] < 0)
    {
        goto on_error;
    }

    st->clock_rate = clock_rate;
    st->samples_per_frame = samples_per_frame;
    st->dir = dir;
    memset(st->tx_buf, 0, sizeof(st->tx_buf));
    memset(st->rx_buf, 0, sizeof(st->rx_buf));

    /* Configure GPIO pins for PIO */
    pio_gpio_init(st->pio, st->cfg.pin_bclk);
    pio_gpio_init(st->pio, st->cfg.pin_bclk + 1);
    pio_gpio_init(st->pio, st->cfg.pin_dout);
    pio_gpio_init(st->pio, st->cfg.pin_din);

    pio_sm_set_consecutive_pindirs(st->pio, st->sm, st->cfg.pin_bclk, 2, true);
    pio_sm_set_consecutive_pindirs(st->pio, st->sm, st->cfg.pin_dout, 1, true);
    pio_sm_set_consecutive_pindirs(st->pio, st->sm, st->cfg.pin_din, 1, false);

    sm_cfg = pico_i2s_program_get_default_config(st->offset);
    sm_config_set_sideset_pins(&sm_cfg, st->cfg.pin_bclk);
    sm_config_set_out_pins(&sm_cfg, st->cfg.pin_dout, 1);
    sm_config_set_in_pins(&sm_cfg, st->cfg.pin_din);
    sm_config_set_out_shift(&sm_cfg, false, true, 32);
    sm_config_set_in_shift(&sm_cfg, false, true, 32);

    /* Exact 16.8 fixed-point PIO clock divider (no float):
     * 4 PIO cycles/BCLK * 64 BCLKs/frame = 256 PIO cycles/sample.
     */
    sys_hz = clock_get_hz(clk_sys);
    bit_clk_x4 = clock_rate * 256u;
    div_int = (uint16_t)(sys_hz / bit_clk_x4);
    div_frac = (uint8_t)(((uint64_t)(sys_hz % bit_clk_x4) * 256u +
                          bit_clk_x4 / 2u) / bit_clk_x4);
    sm_config_set_clkdiv_int_frac(&sm_cfg, div_int, div_frac);

    pio_sm_init(st->pio, st->sm, st->offset + pico_i2s_offset_entry_point,
                &sm_cfg);

    /* Configure cross-chained ping-pong TX and RX DMA channels */
    for (int i = 0; i < 2; ++i) {
        dma_channel_config c;

        c = dma_channel_get_default_config(st->tx_ch[i]);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, true);
        channel_config_set_write_increment(&c, false);
        channel_config_set_dreq(&c, pio_get_dreq(st->pio, st->sm, true));
        channel_config_set_chain_to(&c, st->tx_ch[i ^ 1]);
        dma_channel_configure(st->tx_ch[i], &c,
                              &st->pio->txf[st->sm],
                              st->tx_buf[i],
                              samples_per_frame * 2u,
                              false);

        c = dma_channel_get_default_config(st->rx_ch[i]);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, false);
        channel_config_set_write_increment(&c, true);
        channel_config_set_dreq(&c, pio_get_dreq(st->pio, st->sm, false));
        channel_config_set_chain_to(&c, st->rx_ch[i ^ 1]);
        dma_channel_configure(st->rx_ch[i], &c,
                              st->rx_buf[i],
                              &st->pio->rxf[st->sm],
                              samples_per_frame * 2u,
                              false);
    }

    irq_add_shared_handler(DMA_IRQ_1, pico_i2s_dma_irq,
                           PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
    irq_set_enabled(DMA_IRQ_1, true);

    st->opened = PJ_TRUE;
    return PJ_SUCCESS;

on_error:
    for (int i = 0; i < 2; ++i) {
        if (st->tx_ch[i] >= 0) { dma_channel_unclaim(st->tx_ch[i]); st->tx_ch[i] = -1; }
        if (st->rx_ch[i] >= 0) { dma_channel_unclaim(st->rx_ch[i]); st->rx_ch[i] = -1; }
    }
    pio_remove_program_and_unclaim_sm(&pico_i2s_program, st->pio, st->sm,
                                      st->offset);
    return PJ_ENOMEM;
}

static pj_status_t i2s_hw_start(void *user_data)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;

    if (!st->opened || st->started)
        return PJ_EINVALIDOP;

    st->audio_task = xTaskGetCurrentTaskHandle();
    st->rx_ready_idx = 0;
    st->tx_fill_idx = 0;
    st->rx_overruns = 0;
    st->tx_underruns = 0;
    st->frame_pending = 0;
    st->tx_submitted = 1;

    dma_hw->ints1 = (1u << st->tx_ch[0]) | (1u << st->tx_ch[1]) |
                    (1u << st->rx_ch[0]) | (1u << st->rx_ch[1]);
    dma_channel_set_irq1_enabled(st->tx_ch[0], true);
    dma_channel_set_irq1_enabled(st->tx_ch[1], true);
    dma_channel_set_irq1_enabled(st->rx_ch[0], true);
    dma_channel_set_irq1_enabled(st->rx_ch[1], true);

    pio_sm_clear_fifos(st->pio, st->sm);
    dma_start_channel_mask((1u << st->tx_ch[0]) | (1u << st->rx_ch[0]));
    pio_sm_set_enabled(st->pio, st->sm, true);

    st->started = PJ_TRUE;
    return PJ_SUCCESS;
}

static pj_status_t i2s_hw_wait_frame(void *user_data,
                                     pj_int16_t *rx_pcm,
                                     unsigned samples_per_frame,
                                     unsigned timeout_ms,
                                     pj_uint32_t *rx_overruns_delta)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;
    uint32_t ovr;
    uint8_t idx;

    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms)) == 0)
        return PJ_ETIMEDOUT;

    taskENTER_CRITICAL();
    idx = st->rx_ready_idx;
    st->frame_pending = 0;
    ovr = st->rx_overruns;
    st->rx_overruns = 0;
    taskEXIT_CRITICAL();

    if (rx_overruns_delta)
        *rx_overruns_delta = ovr;

    /* Unpack left channel (MSB-aligned 32-bit I2S slot -> 16-bit signed PCM) */
    if (rx_pcm) {
        const uint32_t *src = st->rx_buf[idx];
        for (unsigned i = 0; i < samples_per_frame; ++i)
            rx_pcm[i] = (pj_int16_t)((int32_t)src[i * 2] >> 16);
    }

    return PJ_SUCCESS;
}

static void i2s_hw_submit_tx(void *user_data,
                             const pj_int16_t *tx_pcm,
                             unsigned samples_per_frame,
                             pj_uint32_t *tx_underruns_delta)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;
    uint32_t udr;
    uint8_t idx;

    taskENTER_CRITICAL();
    idx = st->tx_fill_idx;
    st->tx_submitted = 1;
    udr = st->tx_underruns;
    st->tx_underruns = 0;
    taskEXIT_CRITICAL();

    if (tx_underruns_delta)
        *tx_underruns_delta = udr;

    /* Pack mono 16-bit PCM into MSB-aligned 32-bit stereo I2S slots (L=R) */
    uint32_t *dst = st->tx_buf[idx];
    for (unsigned i = 0; i < samples_per_frame; ++i) {
        uint32_t w = ((uint32_t)(uint16_t)tx_pcm[i]) << 16;
        dst[i * 2]     = w;
        dst[i * 2 + 1] = w;
    }
}

static void i2s_hw_stop(void *user_data)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;

    if (!st->started)
        return;

    pio_sm_set_enabled(st->pio, st->sm, false);
    for (int i = 0; i < 2; ++i) {
        dma_channel_set_irq1_enabled(st->tx_ch[i], false);
        dma_channel_set_irq1_enabled(st->rx_ch[i], false);
        dma_channel_abort(st->tx_ch[i]);
        dma_channel_abort(st->rx_ch[i]);
    }
    st->audio_task = NULL;
    st->started = PJ_FALSE;
}

static void i2s_hw_close(void *user_data)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;

    if (!st->opened)
        return;

    i2s_hw_stop(user_data);
    irq_remove_handler(DMA_IRQ_1, pico_i2s_dma_irq);
    for (int i = 0; i < 2; ++i) {
        if (st->tx_ch[i] >= 0) { dma_channel_unclaim(st->tx_ch[i]); st->tx_ch[i] = -1; }
        if (st->rx_ch[i] >= 0) { dma_channel_unclaim(st->rx_ch[i]); st->rx_ch[i] = -1; }
    }
    pio_remove_program_and_unclaim_sm(&pico_i2s_program, st->pio, st->sm,
                                      st->offset);
    st->opened = PJ_FALSE;
}

static const pjmedia_pico_audio_hw_ops pico_i2s_hw_ops = {
    .open       = i2s_hw_open,
    .start      = i2s_hw_start,
    .wait_frame = i2s_hw_wait_frame,
    .submit_tx  = i2s_hw_submit_tx,
    .stop       = i2s_hw_stop,
    .close      = i2s_hw_close,
};

void pico_i2s_hw_register(const pico_i2s_config *cfg)
{
    if (cfg)
        g_i2s.cfg = *cfg;
    pjmedia_pico_audio_set_hw_ops(&pico_i2s_hw_ops, &g_i2s);
}

void pico_i2s_hw_unregister(void)
{
    pjmedia_pico_audio_set_hw_ops(NULL, NULL);
}
