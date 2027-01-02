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
#ifndef PICO_I2S_HW_H
#define PICO_I2S_HW_H

#include <pj/types.h>

/* Default GPIO mapping for I2S (away from UART0 GP0/1, UART1 GP4/5, and CYW43) */
#ifndef PICO_I2S_PIN_BCLK
#   define PICO_I2S_PIN_BCLK        10  /* LRCLK must be BCLK + 1 (GP11) */
#endif
#ifndef PICO_I2S_PIN_DOUT
#   define PICO_I2S_PIN_DOUT        12
#endif
#ifndef PICO_I2S_PIN_DIN
#   define PICO_I2S_PIN_DIN         13
#endif
#ifndef PICO_I2S_MAX_FRAME_SAMPLES
#   define PICO_I2S_MAX_FRAME_SAMPLES 160 /* 20 ms at 8 kHz */
#endif
/* 32-bit mic slot to 16-bit sample: 16 is unity gain */
#ifndef PICO_I2S_RX_SHIFT
#   define PICO_I2S_RX_SHIFT        16
#endif
/* PWM speaker output: 10-bit levels, 122 kHz carrier at 125 MHz */
#ifndef PICO_PWM_WRAP
#   define PICO_PWM_WRAP            1023
#endif

typedef struct pico_i2s_config
{
    unsigned  pin_bclk;     /* Speaker/shared BCLK; LRCLK = pin_bclk + 1 */
    unsigned  pin_dout;
    unsigned  pin_din;
    int       pin_mic_bclk; /* Dedicated mic SCK (WS = pin_mic_bclk + 1) on a
                             * lockstep 2nd PIO SM, or -1 to share pin_bclk */
    unsigned  rx_shift;     /* Mic slot >> rx_shift, saturated: each step
                             * below 16 adds 6 dB of gain */
    pj_bool_t rx_right;     /* Mic sends in the right slot (L/R pin high) */
    pj_bool_t rx_auto;      /* Auto-pick active L or R slot when other is 0 */
    int       pwm_pin;      /* Speaker on PWM at this GPIO instead of I2S
                             * DOUT, or -1 */
} pico_i2s_config;

/* Fill cfg with the defaults: pins below, unity gain, left slot, I2S out */
void pico_i2s_config_default(pico_i2s_config *cfg);

/* Register RP2040 PIO I2S + DMA backend with pjmedia-audiodev (pico_dev.c).
 * Pass NULL for the defaults (GP10=BCLK, GP11=LRCLK, GP12=DOUT, GP13=DIN).
 */
void pico_i2s_hw_register(const pico_i2s_config *cfg);

/* Unregister hardware backend (reverts pico_dev.c to software clock / mock I/O). */
void pico_i2s_hw_unregister(void);

/* Read most recent raw 32-bit Left and Right I2S RX slot words for diagnostics. */
void pico_i2s_hw_get_last_raw(pj_uint32_t *left_word, pj_uint32_t *right_word);

#endif /* PICO_I2S_HW_H */
