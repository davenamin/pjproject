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
#ifndef TOY_PHONE_CONFIG_H
#define TOY_PHONE_CONFIG_H

/*
 * Configuration for the Raspberry Pi Pico W Toy Phone firmware.
 *
 * Every setting below can be overridden at CMake configure time, e.g.:
 *   cmake -S pjsip-apps/src/pico -B build-pico-wifi -DPICO_BOARD=pico_w \
 *         -DTOY_WIFI_SSID="KidsPhones" -DTOY_WIFI_PASSWORD="secretpass" \
 *         -DTOY_DEFAULT_SPK_VOL=55 -DTOY_WS2812_COUNT=2
 */

/* --- Wi-Fi Auto-STA / AP Fallback ---------------------------------------- */

#ifndef TOY_WIFI_SSID
#   define TOY_WIFI_SSID                "ToyPhoneNet"
#endif

/* Set to "" for an open hotspot, or >= 8 chars for WPA2-PSK */
#ifndef TOY_WIFI_PASSWORD
#   define TOY_WIFI_PASSWORD            "toyphone123"
#endif

/* Randomized scan window before deciding to host AP (avoids simultaneous
 * boot split-brain when two phones power on together).
 */
#ifndef TOY_WIFI_STA_SCAN_MIN_MS
#   define TOY_WIFI_STA_SCAN_MIN_MS     2000
#endif
#ifndef TOY_WIFI_STA_SCAN_MAX_MS
#   define TOY_WIFI_STA_SCAN_MAX_MS     6500
#endif

#ifndef TOY_WIFI_CONNECT_TIMEOUT_MS
#   define TOY_WIFI_CONNECT_TIMEOUT_MS  9000
#endif

/* If hosting AP with zero associated clients for this long, briefly scan
 * once for an existing AP in case two phones booted simultaneously.
 */
#ifndef TOY_AP_RECHECK_IDLE_MS
#   define TOY_AP_RECHECK_IDLE_MS       25000
#endif

/* DHCP lease pool when hosting AP (base_ip + offset .. + count - 1) */
#ifndef TOY_DHCP_LEASE_OFFSET
#   define TOY_DHCP_LEASE_OFFSET        16
#endif
#ifndef TOY_DHCP_MAX_LEASES
#   define TOY_DHCP_MAX_LEASES          8
#endif

/* --- SIP / RTP / Discovery ----------------------------------------------- */

#ifndef TOY_SIP_PORT
#   define TOY_SIP_PORT                 5060
#endif
#ifndef TOY_RTP_PORT
#   define TOY_RTP_PORT                 44000
#endif
#ifndef TOY_DISCOVERY_PORT
#   define TOY_DISCOVERY_PORT           5061
#endif

#ifndef TOY_BEACON_INTERVAL_MS
#   define TOY_BEACON_INTERVAL_MS       2000
#endif
#ifndef TOY_PEER_EXPIRE_MS
#   define TOY_PEER_EXPIRE_MS           9000
#endif
#ifndef TOY_MAX_PEERS
#   define TOY_MAX_PEERS                8
#endif
/* Maximum idle peers rung simultaneously on CALL button press (Ring-All) */
#ifndef TOY_MAX_RING_PEERS
#   define TOY_MAX_RING_PEERS           4
#endif
/* Cancel unanswered outgoing call after this timeout */
#ifndef TOY_RING_TIMEOUT_MS
#   define TOY_RING_TIMEOUT_MS          25000
#endif

/* --- Audio (INMP441 I2S Mic + MAX98357A I2S Amp) ------------------------- */

/* Dedicated MAX98357A amp block on right middle (Pins 25-28):
 *   Pin 28 = GND, Pin 27 = GP21 (LRC), Pin 26 = GP20 (BCLK), Pin 25 = GP19 (DIN)
 */
#ifndef TOY_PIN_I2S_BCLK
#   define TOY_PIN_I2S_BCLK             20  /* MAX98357A BCLK; LRC = GP21 */
#endif
#ifndef TOY_PIN_I2S_DOUT
#   define TOY_PIN_I2S_DOUT             19  /* MAX98357A DIN */
#endif
/* Dedicated INMP441 mic block on left middle (Pins 10-13):
 *   Pin 10 = GP7 (SCK), Pin 11 = GP8 (WS), Pin 12 = GP9 (SD), Pin 13 = GND
 * Set TOY_PIN_I2S_MIC_BCLK to -1 to share TOY_PIN_I2S_BCLK / +1 on 1 PIO SM.
 */
#ifndef TOY_PIN_I2S_MIC_BCLK
#   define TOY_PIN_I2S_MIC_BCLK         7   /* INMP441 SCK; WS = GP8 */
#endif
#ifndef TOY_PIN_I2S_DIN
#   define TOY_PIN_I2S_DIN              9   /* INMP441 SD */
#endif
/* Set >= 0 to use PWM speaker output instead of MAX98357A I2S DOUT */
#ifndef TOY_PIN_SPK_PWM
#   define TOY_PIN_SPK_PWM              (-1)
#endif

/* INMP441 digital mic gain in dB (0..48, in 6 dB steps) */
#ifndef TOY_MIC_GAIN_DB
#   define TOY_MIC_GAIN_DB              18
#endif
/* Auto-detect Left vs Right I2S mic slot (works with L/R floating, GND, or 3V3) */
#ifndef TOY_MIC_AUTO_SLOT
#   define TOY_MIC_AUTO_SLOT            1
#endif
/* Fallback slot if both slots are non-zero (0=Left, 1=Right) */
#ifndef TOY_MIC_RIGHT
#   define TOY_MIC_RIGHT                0
#endif

/* Software speaker volume (0..100%) */
#ifndef TOY_DEFAULT_SPK_VOL
#   define TOY_DEFAULT_SPK_VOL          50
#endif
#ifndef TOY_VOL_STEP
#   define TOY_VOL_STEP                 15
#endif
#ifndef TOY_VOL_MIN
#   define TOY_VOL_MIN                  15
#endif
#ifndef TOY_VOL_MAX
#   define TOY_VOL_MAX                  100
#endif

/* Set to 1 to lock runtime volume changes ("parent-lock"):
 *   0 (default): Short-press CALL = call/answer/hangup; Long-press CALL
 *                (>= 700 ms) cycles volume 25/50/75/100% and saves to flash.
 *                Holding CALL on power-on also enters Volume Setup Mode.
 *   1 (locked) : Runtime long-press never changes volume; hold CALL while
 *                switching power ON to enter Volume Setup Mode, press to
 *                cycle 25/50/75/100%, then wait 3 s to save to flash.
 */
#ifndef TOY_VOLUME_PARENT_LOCK
#   define TOY_VOLUME_PARENT_LOCK       0
#endif

/* --- Physical Controls & WS2812B LEDs ------------------------------------ */

/* Active-low pushbuttons wired GPIO -> button -> GND (internal pull-up).
 * Only CALL is required (Pin 17 = GP13 next to Pin 18 = GND); VOL_UP/DOWN
 * are optional and may be left unwired (or set to -1).
 */
#ifndef TOY_PIN_BTN_CALL
#   define TOY_PIN_BTN_CALL             13
#endif
#ifndef TOY_PIN_BTN_VOL_UP
#   define TOY_PIN_BTN_VOL_UP           15
#endif
#ifndef TOY_PIN_BTN_VOL_DOWN
#   define TOY_PIN_BTN_VOL_DOWN         16
#endif
#ifndef TOY_BTN_DEBOUNCE_MS
#   define TOY_BTN_DEBOUNCE_MS          35
#endif
#ifndef TOY_BTN_LONG_PRESS_MS
#   define TOY_BTN_LONG_PRESS_MS        700
#endif
#ifndef TOY_BTN_LONG_REPEAT_MS
#   define TOY_BTN_LONG_REPEAT_MS       700
#endif

/* WS2812B NeoPixel data pin (Pin 24 = GP18 next to Pin 23 = GND; -1 disables),
 * LED count (1 or 2), and max brightness (0..255).
 */
#ifndef TOY_PIN_WS2812
#   define TOY_PIN_WS2812               18
#endif
#ifndef TOY_WS2812_COUNT
#   define TOY_WS2812_COUNT             1
#endif
#ifndef TOY_WS2812_BRIGHTNESS
#   define TOY_WS2812_BRIGHTNESS        48
#endif

#endif /* TOY_PHONE_CONFIG_H */
