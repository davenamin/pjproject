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
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"

#include "FreeRTOS.h"
#include "task.h"

#include "ws2812.pio.h"
#include "toy_phone_config.h"
#include "toy_net.h"
#include "toy_ui.h"

#define MAX_WS2812_LEDS     4

typedef struct btn_state {
    int      pin;
    uint8_t  stable;        /* 1 = released, 0 = pressed */
    uint8_t  last_raw;
    uint32_t changed_ms;
    /* Long-press tracking (used for CALL button when unlocked) */
    uint8_t  pressed_valid; /* 1 only if press started cleanly from released */
    uint8_t  long_fired;
    uint32_t press_start_ms;
    uint32_t next_repeat_ms;
} btn_state_t;

static struct {
    btn_state_t    btn_call;
    btn_state_t    btn_vol_up;
    btn_state_t    btn_vol_down;
    int            allow_long_press_vol;

    int            ws_ready;
    PIO            ws_pio;
    uint           ws_sm;
    uint           ws_offset;
    unsigned       ws_count;
    uint8_t        ws_brightness;
    uint32_t       last_led_ms;

    toy_ui_state_t state;
    unsigned       vol_display;
    uint32_t       vol_until_ms;
    uint32_t       error_until_ms;

    char           cmd_buf[32];
    unsigned       cmd_len;
} g_ui;

static uint32_t now_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

static void btn_init(btn_state_t *b, int pin)
{
    memset(b, 0, sizeof(*b));
    b->pin = pin;
    b->stable = 1;
    b->last_raw = 1;
    if (pin >= 0 && pin < (int)NUM_BANK0_GPIOS) {
        uint8_t init_lvl;
        gpio_init((uint)pin);
        gpio_set_dir((uint)pin, GPIO_IN);
        gpio_pull_up((uint)pin);
        busy_wait_us(50);
        init_lvl = gpio_get((uint)pin) ? 1 : 0;
        b->stable = init_lvl;
        b->last_raw = init_lvl;
    }
}

static int btn_poll_pressed(btn_state_t *b, uint32_t now)
{
    uint8_t raw;

    if (b->pin < 0 || b->pin >= (int)NUM_BANK0_GPIOS)
        return 0;

    raw = gpio_get((uint)b->pin) ? 1 : 0;
    if (raw != b->last_raw) {
        b->last_raw = raw;
        b->changed_ms = now;
    } else if (raw != b->stable && (now - b->changed_ms) >= TOY_BTN_DEBOUNCE_MS) {
        b->stable = raw;
        if (raw == 0)
            return 1; /* Falling edge = button pressed */
    }
    return 0;
}

static toy_btn_event_t poll_call_btn(btn_state_t *b, uint32_t now)
{
    uint8_t raw;

    if (b->pin < 0 || b->pin >= (int)NUM_BANK0_GPIOS)
        return TOY_EVT_NONE;

    if (!g_ui.allow_long_press_vol) {
        /* Parent-locked: immediate single-press response, never cycles volume */
        return btn_poll_pressed(b, now) ? TOY_EVT_CALL : TOY_EVT_NONE;
    }

    raw = gpio_get((uint)b->pin) ? 1 : 0;
    if (raw != b->last_raw) {
        b->last_raw = raw;
        b->changed_ms = now;
    } else if (raw != b->stable && (now - b->changed_ms) >= TOY_BTN_DEBOUNCE_MS) {
        b->stable = raw;
        if (raw == 0) {
            /* Clean press down from released state */
            b->pressed_valid = 1;
            b->long_fired = 0;
            b->press_start_ms = now;
            b->next_repeat_ms = now + TOY_BTN_LONG_PRESS_MS;
        } else {
            /* Button released */
            if (b->pressed_valid) {
                uint8_t was_long = b->long_fired;
                b->pressed_valid = 0;
                b->long_fired = 0;
                return was_long ? TOY_EVT_VOL_SAVE : TOY_EVT_CALL;
            }
        }
    }

    if (b->stable == 0 && b->pressed_valid &&
        (int32_t)(now - b->next_repeat_ms) >= 0)
    {
        b->long_fired = 1;
        b->next_repeat_ms = now + TOY_BTN_LONG_REPEAT_MS;
        return TOY_EVT_VOL_CYCLE;
    }

    return TOY_EVT_NONE;
}

static uint32_t pack_grb(uint8_t r, uint8_t g, uint8_t b, uint8_t scale)
{
    uint32_t sr = ((uint32_t)r * scale) >> 8;
    uint32_t sg = ((uint32_t)g * scale) >> 8;
    uint32_t sb = ((uint32_t)b * scale) >> 8;
    return ((sg << 16) | (sr << 8) | sb) << 8;
}

/* Map speaker volume (15..100%) to a clear 1-LED color/brightness preview:
 *   <=35% : dim purple
 *   <=60% : medium magenta-purple
 *   <=85% : bright pink-white
 *   > 85% : bright white
 */
static uint32_t volume_led_color(unsigned vol, uint8_t max_br)
{
    if (vol <= 35) {
        uint8_t s = (uint8_t)(max_br / 3 + 4);
        return pack_grb(160, 0, 255, s);
    }
    if (vol <= 60) {
        uint8_t s = (uint8_t)((max_br * 2) / 3);
        return pack_grb(220, 40, 255, s);
    }
    if (vol <= 85) {
        return pack_grb(255, 130, 255, max_br);
    }
    return pack_grb(255, 255, 255, max_br);
}

static void ws2812_write(const uint32_t *grb_words, unsigned count)
{
    if (!g_ui.ws_ready || count == 0)
        return;
    for (unsigned i = 0; i < count; ++i) {
        if (pio_sm_is_tx_fifo_full(g_ui.ws_pio, g_ui.ws_sm))
            return;
        pio_sm_put(g_ui.ws_pio, g_ui.ws_sm, grb_words[i]);
    }
}

void toy_ui_init(int pin_btn_call, int pin_btn_vol_up, int pin_btn_vol_down,
                 int pin_ws2812, unsigned ws2812_count, uint8_t brightness,
                 int allow_long_press_vol)
{
    memset(&g_ui, 0, sizeof(g_ui));
    g_ui.state = TOY_UI_BOOTING;
    g_ui.vol_display = TOY_DEFAULT_SPK_VOL;
    g_ui.allow_long_press_vol = allow_long_press_vol ? 1 : 0;
    g_ui.ws_brightness = brightness ? brightness : 32;
    g_ui.ws_count = ws2812_count > MAX_WS2812_LEDS ? MAX_WS2812_LEDS : ws2812_count;

    btn_init(&g_ui.btn_call, pin_btn_call);
    btn_init(&g_ui.btn_vol_up, pin_btn_vol_up);
    btn_init(&g_ui.btn_vol_down, pin_btn_vol_down);

    if (pin_ws2812 >= 0 && pin_ws2812 < (int)NUM_BANK0_GPIOS && g_ui.ws_count > 0) {
        if (pio_claim_free_sm_and_add_program(&ws2812_program,
                                              &g_ui.ws_pio, &g_ui.ws_sm,
                                              &g_ui.ws_offset))
        {
            pio_sm_config c = ws2812_program_get_default_config(g_ui.ws_offset);
            uint32_t sys_hz = clock_get_hz(clk_sys);
            /* 800 kHz * 10 cycles/bit = 8,000,000 Hz */
            uint32_t target_hz = 8000000u;
            uint16_t div_int = (uint16_t)(sys_hz / target_hz);
            uint8_t div_frac = (uint8_t)(((uint64_t)(sys_hz % target_hz) * 256u +
                                          target_hz / 2u) / target_hz);

            pio_gpio_init(g_ui.ws_pio, (uint)pin_ws2812);
            pio_sm_set_consecutive_pindirs(g_ui.ws_pio, g_ui.ws_sm,
                                           (uint)pin_ws2812, 1, true);
            sm_config_set_sideset_pins(&c, (uint)pin_ws2812);
            sm_config_set_out_shift(&c, false, true, 24);
            sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
            sm_config_set_clkdiv_int_frac(&c, div_int, div_frac);
            pio_sm_init(g_ui.ws_pio, g_ui.ws_sm, g_ui.ws_offset, &c);
            pio_sm_set_enabled(g_ui.ws_pio, g_ui.ws_sm, true);
            g_ui.ws_ready = 1;
        }
    }

    toy_ui_tick();
}

void toy_ui_set_state(toy_ui_state_t state)
{
    g_ui.state = state;
}

void toy_ui_set_vol_display(unsigned vol)
{
    g_ui.vol_display = vol;
}

void toy_ui_flash_volume(unsigned vol, uint32_t duration_ms)
{
    g_ui.vol_display = vol;
    g_ui.vol_until_ms = now_ms() + duration_ms;
}

void toy_ui_flash_error(uint32_t duration_ms)
{
    g_ui.error_until_ms = now_ms() + duration_ms;
}

int toy_ui_call_btn_raw_pressed(void)
{
    int pin = g_ui.btn_call.pin;
    if (pin < 0 || pin >= (int)NUM_BANK0_GPIOS)
        return 0;
    return gpio_get((uint)pin) == 0 ? 1 : 0;
}

void toy_ui_wait_call_btn_release(void)
{
    int pin = g_ui.btn_call.pin;
    if (pin < 0 || pin >= (int)NUM_BANK0_GPIOS)
        return;
    while (gpio_get((uint)pin) == 0) {
        toy_ui_tick();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(TOY_BTN_DEBOUNCE_MS));
    g_ui.btn_call.stable = 1;
    g_ui.btn_call.last_raw = 1;
    g_ui.btn_call.pressed_valid = 0;
    g_ui.btn_call.long_fired = 0;
}

void toy_ui_tick(void)
{
    uint32_t now = now_ms();
    uint32_t leds[MAX_WS2812_LEDS];
    uint8_t br = g_ui.ws_brightness;
    uint32_t led0 = 0, led1 = 0;
    int onboard = 0;
    int err_active = (g_ui.error_until_ms != 0 &&
                      (int32_t)(g_ui.error_until_ms - now) > 0);
    int vol_active = (g_ui.vol_until_ms != 0 &&
                      (int32_t)(g_ui.vol_until_ms - now) > 0);

    if (now - g_ui.last_led_ms < 40)
        return;
    g_ui.last_led_ms = now;

    if (!err_active)
        g_ui.error_until_ms = 0;
    if (!vol_active)
        g_ui.vol_until_ms = 0;

    if (err_active) {
        int on = ((now / 150) & 1) == 0;
        led0 = on ? pack_grb(255, 0, 0, br) : 0;
        led1 = led0;
        onboard = on;
    } else if (vol_active) {
        led0 = volume_led_color(g_ui.vol_display, br);
        led1 = led0;
        onboard = 1;
    } else {
        switch (g_ui.state) {
        case TOY_UI_BOOTING: {
            /* Gentle amber pulse */
            uint32_t ph = (now / 20) & 63;
            uint32_t ramp = ph < 32 ? ph : (63 - ph);
            uint8_t s = (uint8_t)((br * (8 + ramp)) / 40);
            led0 = pack_grb(255, 140, 0, s);
            led1 = 0;
            onboard = ((now / 500) & 1) == 0;
            break;
        }
        case TOY_UI_VOL_SETUP: {
            /* Steady volume color preview with slow heartbeat on onboard LED */
            led0 = volume_led_color(g_ui.vol_display, br);
            led1 = led0;
            onboard = ((now / 250) & 1) == 0;
            break;
        }
        case TOY_UI_IDLE_ALONE:
            led0 = pack_grb(0, 40, 255, br);
            led1 = 0;
            onboard = ((now / 1000) & 1) == 0;
            break;
        case TOY_UI_IDLE_READY:
            led0 = pack_grb(0, 220, 20, br);
            led1 = 0;
            onboard = 1;
            break;
        case TOY_UI_OUTGOING: {
            int on = ((now / 400) & 1) == 0;
            led0 = pack_grb(0, 220, 20, br);
            led1 = on ? pack_grb(0, 255, 40, br) : 0;
            if (g_ui.ws_count == 1)
                led0 = led1;
            onboard = on;
            break;
        }
        case TOY_UI_RINGING: {
            int on = ((now / 120) & 1) == 0;
            led0 = pack_grb(0, 220, 20, br);
            led1 = on ? pack_grb(160, 255, 255, br) : 0;
            if (g_ui.ws_count == 1)
                led0 = led1;
            onboard = on;
            break;
        }
        case TOY_UI_IN_CALL:
            led0 = pack_grb(0, 220, 20, br);
            led1 = pack_grb(0, 255, 180, br);
            if (g_ui.ws_count == 1)
                led0 = led1;
            onboard = 1;
            break;
        }
    }

    leds[0] = led0;
    for (unsigned i = 1; i < g_ui.ws_count; ++i)
        leds[i] = led1;
    ws2812_write(leds, g_ui.ws_count);
    toy_net_set_onboard_led(onboard);
}

void toy_ui_run_led_test(void)
{
    static const struct { const char *name; uint8_t r, g, b; } k_colors[4] = {
        { "RED",   255,   0,   0 },
        { "GREEN",   0, 255,   0 },
        { "BLUE",    0,   0, 255 },
        { "WHITE", 255, 255, 255 },
    };
    uint32_t leds[MAX_WS2812_LEDS];

    printf("[test] WS2812B test: ready=%d pio=%u sm=%u count=%u pin=GP%d\n",
           g_ui.ws_ready, g_ui.ws_ready ? pio_get_index(g_ui.ws_pio) : 0u,
           g_ui.ws_sm, g_ui.ws_count, TOY_PIN_WS2812);
    fflush(stdout);

    for (unsigned c = 0; c < 4; ++c) {
        uint32_t w = pack_grb(k_colors[c].r, k_colors[c].g, k_colors[c].b, 128);
        for (unsigned i = 0; i < g_ui.ws_count; ++i)
            leds[i] = w;
        printf("  LED -> %s (50%% brightness)\n", k_colors[c].name);
        fflush(stdout);
        ws2812_write(leds, g_ui.ws_count);
        toy_net_set_onboard_led((c & 1u) == 0);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    g_ui.last_led_ms = 0;
    toy_ui_tick();
    printf("[test] LED test done (if RED lit but BLUE did not, power WS2812B VCC from VSYS Pin 39)\n");
    fflush(stdout);
}

static toy_btn_event_t poll_serial_cmd(void)
{
    int c;
    while ((c = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT) {
        if (c == '\r' || c == '\n') {
            g_ui.cmd_buf[g_ui.cmd_len] = '\0';
            g_ui.cmd_len = 0;
            if (strcmp(g_ui.cmd_buf, "call") == 0)
                return TOY_EVT_CALL;
            if (strcmp(g_ui.cmd_buf, "vol") == 0 ||
                strcmp(g_ui.cmd_buf, "long") == 0)
            {
                return TOY_EVT_VOL_CYCLE;
            }
            if (strcmp(g_ui.cmd_buf, "vol+") == 0)
                return TOY_EVT_VOL_UP;
            if (strcmp(g_ui.cmd_buf, "vol-") == 0)
                return TOY_EVT_VOL_DOWN;
            if (strcmp(g_ui.cmd_buf, "status") == 0)
                return TOY_EVT_STATUS;
            if (strcmp(g_ui.cmd_buf, "led") == 0)
                return TOY_EVT_TEST_LED;
            if (strcmp(g_ui.cmd_buf, "tone") == 0)
                return TOY_EVT_TEST_TONE;
            if (strcmp(g_ui.cmd_buf, "mic") == 0)
                return TOY_EVT_TEST_MIC;
            if (strcmp(g_ui.cmd_buf, "loop") == 0)
                return TOY_EVT_TEST_LOOP;
            if (strcmp(g_ui.cmd_buf, "btn") == 0)
                return TOY_EVT_TEST_BTN;
            if (strcmp(g_ui.cmd_buf, "help") == 0 ||
                strcmp(g_ui.cmd_buf, "?") == 0)
            {
                return TOY_EVT_HELP;
            }
            if (strcmp(g_ui.cmd_buf, "quit") == 0)
                return TOY_EVT_QUIT;
        } else if (c >= 0x20 && c < 0x7f &&
                   g_ui.cmd_len + 1 < sizeof(g_ui.cmd_buf))
        {
            g_ui.cmd_buf[g_ui.cmd_len++] = (char)c;
        }
    }
    return TOY_EVT_NONE;
}

toy_btn_event_t toy_ui_poll_event(void)
{
    uint32_t now = now_ms();
    toy_btn_event_t ev;

    ev = poll_call_btn(&g_ui.btn_call, now);
    if (ev != TOY_EVT_NONE)
        return ev;

    if (btn_poll_pressed(&g_ui.btn_vol_up, now))
        return TOY_EVT_VOL_UP;
    if (btn_poll_pressed(&g_ui.btn_vol_down, now))
        return TOY_EVT_VOL_DOWN;

    return poll_serial_cmd();
}

/* --- Fixed-point 8 kHz dual-tone synthesizer (zero float) ---------------- */

/* 64-entry sine table scaled to +/-12000 (two summed tones stay within int16) */
static const int16_t k_sin64[64] = {
        0,  1176,  2341,  3483,  4592,  5657,  6667,  7612,
     8485,  9276,  9978, 10583, 11087, 11483, 11769, 11942,
    12000, 11942, 11769, 11483, 11087, 10583,  9978,  9276,
     8485,  7612,  6667,  5657,  4592,  3483,  2341,  1176,
        0, -1176, -2341, -3483, -4592, -5657, -6667, -7612,
    -8485, -9276, -9978,-10583,-11087,-11483,-11769,-11942,
   -12000,-11942,-11769,-11483,-11087,-10583, -9978, -9276,
    -8485, -7612, -6667, -5657, -4592, -3483, -2341, -1176
};

#define PHASE_STEP_HZ(hz)   ((uint16_t)(((uint32_t)(hz) * 65536u + 4000u) / 8000u))

static struct {
    volatile toy_tone_kind_t kind;
    uint32_t                 sample_idx;
    uint16_t                 ph1;
    uint16_t                 ph2;
} g_tone;

void toy_tone_start(toy_tone_kind_t kind)
{
    g_tone.sample_idx = 0;
    g_tone.ph1 = 0;
    g_tone.ph2 = 0;
    g_tone.kind = kind;
}

void toy_tone_stop(void)
{
    g_tone.kind = TOY_TONE_NONE;
}

int toy_tone_is_active(void)
{
    return g_tone.kind != TOY_TONE_NONE;
}

void toy_tone_fill_pcm(int16_t *pcm, unsigned samples)
{
    toy_tone_kind_t kind = g_tone.kind;

    if (kind == TOY_TONE_NONE) {
        memset(pcm, 0, samples * sizeof(int16_t));
        return;
    }

    for (unsigned i = 0; i < samples; ++i) {
        uint32_t ms = g_tone.sample_idx / 8u; /* 8 samples/ms at 8 kHz */
        int on = 0;
        uint16_t step1 = 0, step2 = 0;

        switch (kind) {
        case TOY_TONE_RING: {
            /* Classic double-ring cadence: 400 ON, 200 OFF, 400 ON, 2000 OFF */
            uint32_t m = ms % 3000u;
            on = (m < 400u) || (m >= 600u && m < 1000u);
            if (((ms / 50u) & 1u) == 0) {
                step1 = PHASE_STEP_HZ(440);
                step2 = PHASE_STEP_HZ(480);
            } else {
                step1 = PHASE_STEP_HZ(523);
                step2 = PHASE_STEP_HZ(659);
            }
            break;
        }
        case TOY_TONE_RINGBACK: {
            uint32_t m = ms % 3500u;
            on = (m < 1000u);
            step1 = PHASE_STEP_HZ(440);
            step2 = PHASE_STEP_HZ(480);
            break;
        }
        case TOY_TONE_BUSY: {
            if (ms >= 1500u) {
                g_tone.kind = TOY_TONE_NONE;
                kind = TOY_TONE_NONE;
            } else {
                on = ((ms / 250u) & 1u) == 0;
                step1 = PHASE_STEP_HZ(480);
                step2 = PHASE_STEP_HZ(620);
            }
            break;
        }
        case TOY_TONE_CHIRP: {
            if (ms >= 80u) {
                g_tone.kind = TOY_TONE_NONE;
                kind = TOY_TONE_NONE;
            } else {
                on = 1;
                step1 = PHASE_STEP_HZ(880);
                step2 = 0;
            }
            break;
        }
        case TOY_TONE_SAVED: {
            if (ms >= 240u) {
                g_tone.kind = TOY_TONE_NONE;
                kind = TOY_TONE_NONE;
            } else if (ms < 90u) {
                on = 1;
                step1 = PHASE_STEP_HZ(880);
            } else if (ms >= 130u) {
                on = 1;
                step1 = PHASE_STEP_HZ(1175);
            }
            break;
        }
        case TOY_TONE_TEST: {
            if (ms >= 2000u) {
                g_tone.kind = TOY_TONE_NONE;
                kind = TOY_TONE_NONE;
            } else {
                on = 1;
                step1 = PHASE_STEP_HZ(440);
                step2 = PHASE_STEP_HZ(480);
            }
            break;
        }
        default:
            break;
        }

        if (on && kind != TOY_TONE_NONE) {
            int32_t s = k_sin64[g_tone.ph1 >> 10];
            g_tone.ph1 += step1;
            if (step2) {
                s = (s + k_sin64[g_tone.ph2 >> 10]) >> 1;
                g_tone.ph2 += step2;
            }
            pcm[i] = (int16_t)s;
        } else {
            pcm[i] = 0;
        }
        ++g_tone.sample_idx;
    }
}
