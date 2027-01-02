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
#ifndef TOY_UI_H
#define TOY_UI_H

#include <stdint.h>

typedef enum toy_ui_state {
    TOY_UI_BOOTING = 0,     /* Pulsing amber: scanning / starting AP */
    TOY_UI_VOL_SETUP,       /* Steady purple/white: parent boot volume setup */
    TOY_UI_IDLE_ALONE,      /* Solid blue: Wi-Fi up, 0 peers seen */
    TOY_UI_IDLE_READY,      /* Solid green: 1+ peers online */
    TOY_UI_OUTGOING,        /* Slow green blink: calling peers */
    TOY_UI_RINGING,         /* Fast cyan flash: incoming call */
    TOY_UI_IN_CALL          /* Bright teal/green: active voice call */
} toy_ui_state_t;

typedef enum toy_btn_event {
    TOY_EVT_NONE = 0,
    TOY_EVT_CALL,           /* Short press (or immediate press if parent-locked) */
    TOY_EVT_VOL_CYCLE,      /* Long-press hold/repeat on CALL (steps 25/50/75/100) */
    TOY_EVT_VOL_SAVE,       /* Long-press released: persist chosen volume */
    TOY_EVT_VOL_UP,
    TOY_EVT_VOL_DOWN,
    TOY_EVT_STATUS,
    TOY_EVT_TEST_LED,
    TOY_EVT_TEST_TONE,
    TOY_EVT_TEST_MIC,
    TOY_EVT_TEST_LOOP,
    TOY_EVT_TEST_BTN,
    TOY_EVT_HELP,
    TOY_EVT_QUIT
} toy_btn_event_t;

typedef enum toy_tone_kind {
    TOY_TONE_NONE = 0,
    TOY_TONE_RING,          /* Incoming ringtone (repeats) */
    TOY_TONE_RINGBACK,      /* Outgoing ringback (repeats) */
    TOY_TONE_BUSY,          /* Busy / error 3-beep cadence (one-shot) */
    TOY_TONE_CHIRP,         /* Short 80 ms confirmation chirp (one-shot) */
    TOY_TONE_SAVED,         /* Cheerful 2-note chime confirming volume saved */
    TOY_TONE_TEST           /* Continuous 2 s 440+480 Hz speaker test tone */
} toy_tone_kind_t;

/* Initialize pushbuttons (internal pull-ups) and WS2812B PIO driver.
 * If allow_long_press_vol is 0 (parent-lock), CALL triggers immediately on
 * press and long-press never cycles volume.
 */
void toy_ui_init(int pin_btn_call, int pin_btn_vol_up, int pin_btn_vol_down,
                 int pin_ws2812, unsigned ws2812_count, uint8_t brightness,
                 int allow_long_press_vol);

/* Cycle WS2812B LEDs through bright Red/Green/Blue/White and print PIO info */
void toy_ui_run_led_test(void);

/* Set primary visual state, or trigger a temporary red/volume preview flash */
void toy_ui_set_state(toy_ui_state_t state);
void toy_ui_set_vol_display(unsigned vol);
void toy_ui_flash_volume(unsigned vol, uint32_t duration_ms);
void toy_ui_flash_error(uint32_t duration_ms);

/* Check if physical CALL button is currently held down (active-low).
 * Useful at boot for entering parent-lock Volume Setup Mode.
 */
int toy_ui_call_btn_raw_pressed(void);

/* Wait until physical CALL button is released (debounced). */
void toy_ui_wait_call_btn_release(void);

/* Update LED animations (call every ~20-50 ms) */
void toy_ui_tick(void);

/* Poll debounced pushbuttons and non-blocking serial commands */
toy_btn_event_t toy_ui_poll_event(void);

/* Pure integer 8 kHz tone synthesizer for ringtone / ringback / busy / chirp */
void toy_tone_start(toy_tone_kind_t kind);
void toy_tone_stop(void);
int  toy_tone_is_active(void);
void toy_tone_fill_pcm(int16_t *pcm, unsigned samples);

#endif /* TOY_UI_H */
