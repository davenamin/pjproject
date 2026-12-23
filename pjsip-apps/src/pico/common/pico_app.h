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
#ifndef PICO_APP_H
#define PICO_APP_H

/*
 * Firmware frame shared by the Pico samples: main() starts FreeRTOS, and
 * a task brings up the network, then calls the sample's app_main() with
 * the arguments read from the console.
 */

/* Implemented by each sample */
int app_main(int argc, char *argv[]);

/* Bring up lwIP and the network interface, returns 0 on success */
int pico_net_init(void);

/* Disable/restore Wi-Fi power-save during active RTP calls (no-op on sim/none) */
void pico_net_set_low_latency(int enable);

/* Print heap and stack high-water-mark telemetry */
void pico_app_print_stats(void);

/* Wait for USB serial connection (or any UART keypress) on interactive Wi-Fi builds */
void pico_console_wait_ready(void);

/* Read a line from stdio with optional echo masking (0=none, 1=plain, 2='*').
 * first_timeout_ms == 0 waits indefinitely for the first character.
 * Returns number of characters stored (excluding NUL).
 */
unsigned pico_console_readline(const char *prompt, char *buf, unsigned size,
                               int echo_mode, unsigned first_timeout_ms,
                               unsigned char_timeout_ms);

/* Printed with the return value of app_main(), for test harnesses */
#define PICO_APP_STATS_MARKER   "PICO-STATS:"
#define PICO_APP_EXIT_MARKER    "PICO-APP-EXIT:"

#endif
