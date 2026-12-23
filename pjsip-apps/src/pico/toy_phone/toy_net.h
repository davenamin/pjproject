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
#ifndef TOY_NET_H
#define TOY_NET_H

#include <stdint.h>
#include "lwip/ip4_addr.h"

typedef enum toy_net_mode {
    TOY_NET_DOWN = 0,
    TOY_NET_STA,
    TOY_NET_AP,
    TOY_NET_SIM
} toy_net_mode_t;

typedef void (*toy_net_tick_cb)(void);

/* One-time radio initialization (safe to call before WS2812/UI loop). */
int toy_net_init(void);

/* Look for `ssid` in STA mode (with randomized jitter); if not found or
 * unreachable, host `ssid` in AP mode with the built-in DHCP server.
 * Calls tick_cb() roughly every 50-100 ms while working so LEDs animate.
 */
toy_net_mode_t toy_net_connect_or_host(const char *ssid,
                                       const char *password,
                                       toy_net_tick_cb tick_cb);

/* Stop current STA or AP mode (and DHCP server if AP) prior to reconnect. */
void toy_net_disconnect(void);

/* Periodic health check (call every ~250-500 ms while idle/active).
 * Returns 0 if healthy, or -1 if STA dropped or an empty AP should rescan.
 * Pass has_active_call=1 to suppress AP idle rescan during calls.
 */
int toy_net_check_health(int has_active_call);

toy_net_mode_t toy_net_get_mode(void);
void toy_net_get_ip_str(char *buf, unsigned size);
void toy_net_set_low_latency(int enable);
void toy_net_set_onboard_led(int on);

/* Fill out[17] with a 16-hex-char board identifier (unique per Pico W). */
void toy_net_get_board_id(char out[17]);

/* Copy up to max_ips active AP DHCP lease IPs (0 when not in AP mode). */
unsigned toy_net_get_ap_clients(ip4_addr_t *out_ips, unsigned max_ips);

#endif /* TOY_NET_H */
