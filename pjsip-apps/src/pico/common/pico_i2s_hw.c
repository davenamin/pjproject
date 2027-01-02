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
 *
 * With pwm_pin set, the speaker is driven by PWM instead of I2S DOUT: DMA
 * writes one PWM level per sample, paced by a DMA timer at the sample rate,
 * and the PIO program only clocks the mic (its OUT goes nowhere).
 */
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/pwm.h"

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
    int             rx_sm;  /* >= 0 when mic uses dedicated SCK/WS SM */
    uint            offset;

    int             tx_ch[2];
    int             rx_ch[2];
    int             dma_timer;
    uint            pwm_slice;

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
    .cfg = { PICO_I2S_PIN_BCLK, PICO_I2S_PIN_DOUT, PICO_I2S_PIN_DIN,
             -1, PICO_I2S_RX_SHIFT, PJ_FALSE, PJ_FALSE, -1 },
    .rx_sm = -1,
    .tx_ch = { -1, -1 },
    .rx_ch = { -1, -1 },
    .dma_timer = -1,
};

#define PWM_LEVEL_MID   ((PICO_PWM_WRAP + 1u) / 2u)

/* One TX word per sample: the level for both channels of the PWM slice */
static uint32_t pwm_word(pj_int16_t pcm)
{
    uint32_t level = ((uint32_t)((int32_t)pcm + 32768) *
                      (PICO_PWM_WRAP + 1u)) >> 16;
    return level | (level << 16);
}

static uint32_t gcd_u32(uint32_t a, uint32_t b)
{
    while (b) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* Pace a DMA timer at rate_hz: clk_sys * num / den */
static void set_dma_timer_rate(uint timer, uint32_t sys_hz, uint32_t rate_hz)
{
    uint32_t g = gcd_u32(sys_hz, rate_hz);
    uint32_t num = rate_hz / g, den = sys_hz / g;

    if (num > 0xFFFF || den > 0xFFFF) {
        num = 1;
        den = (sys_hz + rate_hz / 2) / rate_hz;
    }
    dma_timer_set_fraction(timer, (uint16_t)num, (uint16_t)den);
}

/* Stop a ping-pong pair without one channel restarting the other */
static void abort_pair(const int ch[2])
{
    int i;

    for (i = 0; i < 2; ++i) {
        hw_write_masked(&dma_hw->ch[ch[i]].al1_ctrl,
                        (uint)ch[i] << DMA_CH0_CTRL_TRIG_CHAIN_TO_LSB,
                        DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS);
    }
    for (i = 0; i < 2; ++i)
        dma_channel_abort(ch[i]);
}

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
            if (g_i2s.dir & PJMEDIA_DIR_CAPTURE) {
                if (g_i2s.frame_pending)
                    ++g_i2s.rx_overruns;
                g_i2s.frame_pending = 1;
                notify = PJ_TRUE;
            }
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

static pj_bool_t claim_pio_i2s(pico_i2s_hw_state *st, pj_bool_t dual_sm)
{
    /* Prefer pio1 first so pio0 stays free for CYW43 Wi-Fi / WS2812B */
    PIO pios[2] = { pio1, pio0 };
    for (unsigned i = 0; i < 2; ++i) {
        PIO p = pios[i];
        int sm1, sm2 = -1;
        if (!pio_can_add_program(p, &pico_i2s_program))
            continue;
        sm1 = pio_claim_unused_sm(p, false);
        if (sm1 < 0)
            continue;
        if (dual_sm) {
            sm2 = pio_claim_unused_sm(p, false);
            if (sm2 < 0) {
                pio_sm_unclaim(p, (uint)sm1);
                continue;
            }
        }
        st->pio = p;
        st->sm = (uint)sm1;
        st->rx_sm = sm2;
        st->offset = pio_add_program(p, &pico_i2s_program);
        return PJ_TRUE;
    }
    return PJ_FALSE;
}

static void release_pio_i2s(pico_i2s_hw_state *st)
{
    pio_remove_program(st->pio, &pico_i2s_program, st->offset);
    pio_sm_unclaim(st->pio, st->sm);
    if (st->rx_sm >= 0) {
        pio_sm_unclaim(st->pio, (uint)st->rx_sm);
        st->rx_sm = -1;
    }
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
    pj_bool_t use_pwm = (st->cfg.pwm_pin >= 0);
    pj_bool_t dual_sm = (!use_pwm && st->cfg.pin_mic_bclk >= 0 &&
                         (unsigned)st->cfg.pin_mic_bclk != st->cfg.pin_bclk);
    uint primary_bclk = (use_pwm && st->cfg.pin_mic_bclk >= 0)
                        ? (uint)st->cfg.pin_mic_bclk
                        : st->cfg.pin_bclk;
    uint rx_sm_num;

    if (channel_count != 1 || samples_per_frame == 0 ||
        samples_per_frame > PICO_I2S_MAX_FRAME_SAMPLES ||
        (clock_rate != 8000 && clock_rate != 16000) ||
        st->cfg.rx_shift > 31 ||
        primary_bclk + 1u >= NUM_BANK0_GPIOS ||
        (!use_pwm && st->cfg.pin_dout >= NUM_BANK0_GPIOS) ||
        st->cfg.pin_din >= NUM_BANK0_GPIOS ||
        (st->cfg.pin_mic_bclk >= 0 &&
         (unsigned)st->cfg.pin_mic_bclk + 1u >= NUM_BANK0_GPIOS) ||
        (dual_sm &&
         ((unsigned)st->cfg.pin_mic_bclk == st->cfg.pin_bclk + 1u ||
          st->cfg.pin_bclk == (unsigned)st->cfg.pin_mic_bclk + 1u)) ||
        (use_pwm && st->cfg.pwm_pin >= (int)NUM_BANK0_GPIOS))
    {
        return PJ_EINVAL;
    }
    if (st->opened)
        return PJ_EBUSY;

    if (!claim_pio_i2s(st, dual_sm))
        return PJ_ENOMEM;

    st->tx_ch[0] = dma_claim_unused_channel(false);
    st->tx_ch[1] = dma_claim_unused_channel(false);
    st->rx_ch[0] = dma_claim_unused_channel(false);
    st->rx_ch[1] = dma_claim_unused_channel(false);
    if (st->tx_ch[0] < 0 || st->tx_ch[1] < 0 ||
        st->rx_ch[0] < 0 || st->rx_ch[1] < 0)
    {
        goto on_error;
    }
    if (use_pwm) {
        st->dma_timer = dma_claim_unused_timer(false);
        if (st->dma_timer < 0)
            goto on_error;
    }

    st->clock_rate = clock_rate;
    st->samples_per_frame = samples_per_frame;
    st->dir = dir;
    memset(st->rx_buf, 0, sizeof(st->rx_buf));
    if (use_pwm) {
        for (unsigned i = 0; i < I2S_WORDS_PER_FRAME; ++i)
            st->tx_buf[0][i] = st->tx_buf[1][i] = pwm_word(0);
    } else {
        memset(st->tx_buf, 0, sizeof(st->tx_buf));
    }

    /* Exact 16.8 fixed-point PIO clock divider (no float):
     * 4 PIO cycles/BCLK * 64 BCLKs/frame = 256 PIO cycles/sample.
     */
    sys_hz = clock_get_hz(clk_sys);
    bit_clk_x4 = clock_rate * 256u;
    div_int = (uint16_t)(sys_hz / bit_clk_x4);
    div_frac = (uint8_t)(((uint64_t)(sys_hz % bit_clk_x4) * 256u +
                          bit_clk_x4 / 2u) / bit_clk_x4);

    /* Configure primary SM (shared TX+RX, or TX-only when dual_sm is active) */
    pio_gpio_init(st->pio, primary_bclk);
    pio_gpio_init(st->pio, primary_bclk + 1u);
    if (!use_pwm)
        pio_gpio_init(st->pio, st->cfg.pin_dout);

    pio_sm_set_consecutive_pindirs(st->pio, st->sm, primary_bclk, 2, true);
    if (!use_pwm)
        pio_sm_set_consecutive_pindirs(st->pio, st->sm, st->cfg.pin_dout, 1,
                                       true);

    sm_cfg = pico_i2s_program_get_default_config(st->offset);
    sm_config_set_sideset_pins(&sm_cfg, primary_bclk);
    /* With PWM output, OUT drives no pin and, without autopull, never
     * stalls the state machine waiting for data.
     */
    sm_config_set_out_pins(&sm_cfg, st->cfg.pin_dout, use_pwm ? 0 : 1);
    sm_config_set_out_shift(&sm_cfg, false, !use_pwm, 32);
    if (!dual_sm) {
        pio_gpio_init(st->pio, st->cfg.pin_din);
        gpio_pull_down(st->cfg.pin_din);
        pio_sm_set_consecutive_pindirs(st->pio, st->sm, st->cfg.pin_din, 1,
                                       false);
        sm_config_set_in_pins(&sm_cfg, st->cfg.pin_din);
        sm_config_set_in_shift(&sm_cfg, false, true, 32);
    } else {
        /* TX SM ignores IN (autopush=false so its RX FIFO never fills/stalls) */
        sm_config_set_in_shift(&sm_cfg, false, false, 32);
    }
    sm_config_set_clkdiv_int_frac(&sm_cfg, div_int, div_frac);
    pio_sm_init(st->pio, st->sm, st->offset + pico_i2s_offset_entry_point,
                &sm_cfg);

    /* Configure dedicated lockstep RX SM for INMP441 SCK/WS/SD when requested */
    if (dual_sm) {
        uint mic_bclk = (uint)st->cfg.pin_mic_bclk;
        pio_sm_config rx_cfg = pico_i2s_program_get_default_config(st->offset);

        pio_gpio_init(st->pio, mic_bclk);
        pio_gpio_init(st->pio, mic_bclk + 1u);
        pio_gpio_init(st->pio, st->cfg.pin_din);
        gpio_pull_down(st->cfg.pin_din);

        pio_sm_set_consecutive_pindirs(st->pio, (uint)st->rx_sm, mic_bclk, 2,
                                       true);
        pio_sm_set_consecutive_pindirs(st->pio, (uint)st->rx_sm,
                                       st->cfg.pin_din, 1, false);

        sm_config_set_sideset_pins(&rx_cfg, mic_bclk);
        /* RX SM drives no OUT pin and disables autopull so OUT never stalls */
        sm_config_set_out_pins(&rx_cfg, 0, 0);
        sm_config_set_out_shift(&rx_cfg, false, false, 32);
        sm_config_set_in_pins(&rx_cfg, st->cfg.pin_din);
        sm_config_set_in_shift(&rx_cfg, false, true, 32);
        sm_config_set_clkdiv_int_frac(&rx_cfg, div_int, div_frac);
        pio_sm_init(st->pio, (uint)st->rx_sm,
                    st->offset + pico_i2s_offset_entry_point, &rx_cfg);
    }

    if (use_pwm) {
        pwm_config pc = pwm_get_default_config();

        st->pwm_slice = pwm_gpio_to_slice_num((uint)st->cfg.pwm_pin);
        pwm_config_set_wrap(&pc, PICO_PWM_WRAP);
        pwm_init(st->pwm_slice, &pc, false);
        pwm_set_gpio_level((uint)st->cfg.pwm_pin, 0);
        gpio_set_function((uint)st->cfg.pwm_pin, GPIO_FUNC_PWM);
        set_dma_timer_rate((uint)st->dma_timer, sys_hz, clock_rate);
    }

    rx_sm_num = (st->rx_sm >= 0) ? (uint)st->rx_sm : st->sm;

    /* Configure cross-chained ping-pong TX and RX DMA channels */
    for (int i = 0; i < 2; ++i) {
        dma_channel_config c;

        c = dma_channel_get_default_config(st->tx_ch[i]);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, true);
        channel_config_set_write_increment(&c, false);
        channel_config_set_chain_to(&c, st->tx_ch[i ^ 1]);
        if (use_pwm) {
            channel_config_set_dreq(&c,
                                    dma_get_timer_dreq((uint)st->dma_timer));
            dma_channel_configure(st->tx_ch[i], &c,
                                  &pwm_hw->slice[st->pwm_slice].cc,
                                  st->tx_buf[i],
                                  samples_per_frame,
                                  false);
        } else {
            channel_config_set_dreq(&c, pio_get_dreq(st->pio, st->sm, true));
            dma_channel_configure(st->tx_ch[i], &c,
                                  &st->pio->txf[st->sm],
                                  st->tx_buf[i],
                                  samples_per_frame * 2u,
                                  false);
        }

        c = dma_channel_get_default_config(st->rx_ch[i]);
        channel_config_set_transfer_data_size(&c, DMA_SIZE_32);
        channel_config_set_read_increment(&c, false);
        channel_config_set_write_increment(&c, true);
        channel_config_set_dreq(&c, pio_get_dreq(st->pio, rx_sm_num, false));
        channel_config_set_chain_to(&c, st->rx_ch[i ^ 1]);
        dma_channel_configure(st->rx_ch[i], &c,
                              st->rx_buf[i],
                              &st->pio->rxf[rx_sm_num],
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
    if (st->dma_timer >= 0) {
        dma_timer_unclaim((uint)st->dma_timer);
        st->dma_timer = -1;
    }
    release_pio_i2s(st);
    return PJ_ENOMEM;
}

static pj_status_t i2s_hw_start(void *user_data)
{
    pico_i2s_hw_state *st = (pico_i2s_hw_state*)user_data;
    pj_bool_t use_pwm = (st->cfg.pwm_pin >= 0);
    unsigned tx_words = use_pwm ? st->samples_per_frame
                                : st->samples_per_frame * 2u;

    if (!st->opened || st->started)
        return PJ_EINVALIDOP;

    st->audio_task = xTaskGetCurrentTaskHandle();
    st->rx_ready_idx = 0;
    st->tx_fill_idx = 0;
    st->rx_overruns = 0;
    st->tx_underruns = 0;
    st->frame_pending = 0;
    st->tx_submitted = 1;

    /* Reset buffers and re-arm ping-pong DMA chains so stop()->start() works
     * cleanly on the same open stream (abort_pair() unchains both pairs).
     */
    memset(st->rx_buf, 0, sizeof(st->rx_buf));
    if (use_pwm) {
        for (unsigned i = 0; i < I2S_WORDS_PER_FRAME; ++i)
            st->tx_buf[0][i] = st->tx_buf[1][i] = pwm_word(0);
    } else {
        memset(st->tx_buf, 0, sizeof(st->tx_buf));
    }
    for (int i = 0; i < 2; ++i) {
        hw_write_masked(&dma_hw->ch[st->tx_ch[i]].al1_ctrl,
                        (uint)st->tx_ch[i ^ 1] << DMA_CH0_CTRL_TRIG_CHAIN_TO_LSB,
                        DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS);
        dma_channel_set_read_addr(st->tx_ch[i], st->tx_buf[i], false);
        dma_channel_set_trans_count(st->tx_ch[i], tx_words, false);

        hw_write_masked(&dma_hw->ch[st->rx_ch[i]].al1_ctrl,
                        (uint)st->rx_ch[i ^ 1] << DMA_CH0_CTRL_TRIG_CHAIN_TO_LSB,
                        DMA_CH0_CTRL_TRIG_CHAIN_TO_BITS);
        dma_channel_set_write_addr(st->rx_ch[i], st->rx_buf[i], false);
        dma_channel_set_trans_count(st->rx_ch[i], st->samples_per_frame * 2u,
                                    false);
    }

    dma_hw->ints1 = (1u << st->tx_ch[0]) | (1u << st->tx_ch[1]) |
                    (1u << st->rx_ch[0]) | (1u << st->rx_ch[1]);
    dma_channel_set_irq1_enabled(st->tx_ch[0], true);
    dma_channel_set_irq1_enabled(st->tx_ch[1], true);
    dma_channel_set_irq1_enabled(st->rx_ch[0], true);
    dma_channel_set_irq1_enabled(st->rx_ch[1], true);

    pio_sm_restart(st->pio, st->sm);
    pio_sm_clear_fifos(st->pio, st->sm);
    pio_sm_exec(st->pio, st->sm,
                pio_encode_jmp(st->offset + pico_i2s_offset_entry_point));
    if (st->rx_sm >= 0) {
        pio_sm_restart(st->pio, (uint)st->rx_sm);
        pio_sm_clear_fifos(st->pio, (uint)st->rx_sm);
        pio_sm_exec(st->pio, (uint)st->rx_sm,
                    pio_encode_jmp(st->offset + pico_i2s_offset_entry_point));
    }
    if (use_pwm) {
        pwm_set_gpio_level((uint)st->cfg.pwm_pin, PWM_LEVEL_MID);
        pwm_set_enabled(st->pwm_slice, true);
    }
    dma_start_channel_mask((1u << st->tx_ch[0]) | (1u << st->rx_ch[0]));
    if (st->rx_sm >= 0) {
        pio_enable_sm_mask_in_sync(st->pio,
                                   (1u << st->sm) | (1u << (uint)st->rx_sm));
    } else {
        pio_sm_set_enabled(st->pio, st->sm, true);
    }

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

    /* Unpack the mic's MSB-aligned 32-bit slot to 16-bit signed PCM */
    if (rx_pcm) {
        const uint32_t *base = st->rx_buf[idx];
        unsigned slot = st->cfg.rx_right ? 1u : 0u;
        const uint32_t *src;
        unsigned shift = st->cfg.rx_shift;

        if (st->cfg.rx_auto) {
            uint32_t any_l = 0, any_r = 0;
            uint32_t chg_l = 0, chg_r = 0;
            uint32_t prev_l = base[0], prev_r = base[1];
            for (unsigned i = 0; i < samples_per_frame; ++i) {
                uint32_t wl = base[i * 2];
                uint32_t wr = base[i * 2 + 1];
                any_l |= wl;
                any_r |= wr;
                chg_l |= wl ^ prev_l;
                chg_r |= wr ^ prev_r;
                prev_l = wl;
                prev_r = wr;
            }
            if (any_l == 0 && any_r != 0)
                slot = 1u;
            else if (any_r == 0 && any_l != 0)
                slot = 0u;
            else if (chg_l == 0 && chg_r != 0)
                slot = 1u;
            else if (chg_r == 0 && chg_l != 0)
                slot = 0u;
        }
        src = base + slot;

        for (unsigned i = 0; i < samples_per_frame; ++i) {
            int32_t v = (int32_t)src[i * 2] >> shift;

            if (v > 32767)
                v = 32767;
            else if (v < -32768)
                v = -32768;
            rx_pcm[i] = (pj_int16_t)v;
        }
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

    uint32_t *dst = st->tx_buf[idx];

    if (st->cfg.pwm_pin >= 0) {
        for (unsigned i = 0; i < samples_per_frame; ++i)
            dst[i] = pwm_word(tx_pcm[i]);
        return;
    }

    /* Pack mono 16-bit PCM into MSB-aligned 32-bit stereo I2S slots (L=R) */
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

    if (st->rx_sm >= 0) {
        pio_set_sm_mask_enabled(st->pio,
                                (1u << st->sm) | (1u << (uint)st->rx_sm),
                                false);
    } else {
        pio_sm_set_enabled(st->pio, st->sm, false);
    }
    for (int i = 0; i < 2; ++i) {
        dma_channel_set_irq1_enabled(st->tx_ch[i], false);
        dma_channel_set_irq1_enabled(st->rx_ch[i], false);
    }
    abort_pair(st->tx_ch);
    abort_pair(st->rx_ch);
    /* Abort may raise a spurious completion (RP2040-E13) */
    dma_hw->ints1 = (1u << st->tx_ch[0]) | (1u << st->tx_ch[1]) |
                    (1u << st->rx_ch[0]) | (1u << st->rx_ch[1]);
    /* Rest low, so that no current flows through the speaker. The slice
     * keeps running: a new level only takes effect when its counter wraps.
     */
    if (st->cfg.pwm_pin >= 0)
        pwm_set_gpio_level((uint)st->cfg.pwm_pin, 0);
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
    if (st->dma_timer >= 0) {
        dma_timer_unclaim((uint)st->dma_timer);
        st->dma_timer = -1;
    }
    if (st->cfg.pwm_pin >= 0) {
        gpio_init((uint)st->cfg.pwm_pin);
        gpio_set_dir((uint)st->cfg.pwm_pin, GPIO_OUT);
        pwm_set_enabled(st->pwm_slice, false);
    }
    release_pio_i2s(st);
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

void pico_i2s_config_default(pico_i2s_config *cfg)
{
    cfg->pin_bclk = PICO_I2S_PIN_BCLK;
    cfg->pin_dout = PICO_I2S_PIN_DOUT;
    cfg->pin_din = PICO_I2S_PIN_DIN;
    cfg->pin_mic_bclk = -1;
    cfg->rx_shift = PICO_I2S_RX_SHIFT;
    cfg->rx_right = PJ_FALSE;
    cfg->rx_auto = PJ_FALSE;
    cfg->pwm_pin = -1;
}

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

void pico_i2s_hw_get_last_raw(pj_uint32_t *left_word, pj_uint32_t *right_word)
{
    uint8_t idx = g_i2s.rx_ready_idx & 1u;
    if (left_word)
        *left_word = g_i2s.rx_buf[idx][0];
    if (right_word)
        *right_word = g_i2s.rx_buf[idx][1];
}
