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

#include "pico/stdlib.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"

#include "pico_app.h"

#if PICO_NET_WIFI

#include "pico/cyw43_arch.h"

#ifndef WIFI_CONNECT_TIMEOUT_MS
#   define WIFI_CONNECT_TIMEOUT_MS  30000
#endif

int pico_net_init(void)
{
    char ssid[64];
    char pass[64];
    const char *use_ssid;
    const char *use_pass;
    uint32_t auth;
    int rc;

    if (cyw43_arch_init()) {
        printf("cyw43_arch_init() failed\n");
        return -1;
    }
    cyw43_arch_enable_sta_mode();

    for (;;) {
        if (WIFI_SSID[0] != '\0') {
            use_ssid = WIFI_SSID;
            use_pass = WIFI_PASSWORD;
        } else {
            do {
                pico_console_readline("wifi ssid> ", ssid, sizeof(ssid),
                                      1, 0, 0);
            } while (ssid[0] == '\0');
            pico_console_readline("wifi pass> ", pass, sizeof(pass),
                                  2, 0, 0);
            use_ssid = ssid;
            use_pass = pass;
        }

        auth = (use_pass && use_pass[0] != '\0')
                   ? CYW43_AUTH_WPA2_MIXED_PSK
                   : CYW43_AUTH_OPEN;

        printf("Connecting to Wi-Fi network %s...\n", use_ssid);
        fflush(stdout);
        rc = cyw43_arch_wifi_connect_timeout_ms(
                 use_ssid,
                 (auth == CYW43_AUTH_OPEN) ? NULL : use_pass,
                 auth, WIFI_CONNECT_TIMEOUT_MS);
        if (rc == 0)
            break;

        printf("Wi-Fi connection failed (%d)\n", rc);
        fflush(stdout);
        if (WIFI_SSID[0] != '\0')
            return -1;
    }

    printf("Connected, address %s\n",
           ip4addr_ntoa(netif_ip4_addr(netif_default)));
    fflush(stdout);
    return 0;
}

void pico_net_set_low_latency(int enable)
{
    cyw43_wifi_pm(&cyw43_state,
                  enable ? CYW43_NO_POWERSAVE_MODE : CYW43_DEFAULT_PM);
}

#else   /* PICO_NET_WIFI */

#include "pico/async_context_freertos.h"
#include "pico/lwip_freertos.h"
#include "lwip/tcpip.h"

static async_context_freertos_t lwip_context;

#if PICO_NET_SIM

#include "lwip/dns.h"
#include "netif/slipif.h"

/* The emulator's network (tests/pico-sim), as with QEMU's user mode */
#ifndef PICO_NET_SIM_ADDR
#   define PICO_NET_SIM_ADDR        "10.0.2.15"
#endif
#ifndef PICO_NET_SIM_GATEWAY
#   define PICO_NET_SIM_GATEWAY     "10.0.2.2"
#endif
#ifndef PICO_NET_SIM_DNS
#   define PICO_NET_SIM_DNS         "10.0.2.3"
#endif

static struct netif slip_netif;

/* SLIP on a UART (see pico_sio_uart.c) */
static int add_sim_netif(void)
{
    ip4_addr_t addr, mask, gw;
    ip_addr_t dns;
    struct netif *nif;

    ip4addr_aton(PICO_NET_SIM_ADDR, &addr);
    ip4addr_aton("255.255.255.0", &mask);
    ip4addr_aton(PICO_NET_SIM_GATEWAY, &gw);
    ipaddr_aton(PICO_NET_SIM_DNS, &dns);

    LOCK_TCPIP_CORE();
    nif = netif_add(&slip_netif, &addr, &mask, &gw, NULL, &slipif_init,
                    &tcpip_input);
    if (nif) {
        netif_set_hostname(nif, "pico");
        netif_set_default(nif);
        netif_set_up(nif);
        netif_set_link_up(nif);
        dns_setserver(0, &dns);
    }
    UNLOCK_TCPIP_CORE();

    if (!nif) {
        printf("Failed to add the SLIP interface\n");
        return -1;
    }
    printf("SLIP network, address %s\n", ip4addr_ntoa(&addr));
    return 0;
}

#endif  /* PICO_NET_SIM */

/* Without Wi-Fi (e.g. in an emulator) lwIP has the loopback interface,
 * and with PICO_NET_SIM a SLIP interface too.
 */
int pico_net_init(void)
{
    async_context_freertos_config_t cfg = async_context_freertos_default_config();
#if configSUPPORT_STATIC_ALLOCATION
    static StackType_t async_stack[ASYNC_CONTEXT_DEFAULT_FREERTOS_TASK_STACK_SIZE];
    cfg.task_stack = async_stack;
#endif
    if (!async_context_freertos_init(&lwip_context, &cfg)) {
        printf("async_context_freertos_init() failed\n");
        return -1;
    }
    if (!lwip_freertos_init(&lwip_context.core)) {
        printf("lwip_freertos_init() failed\n");
        return -1;
    }
#if PICO_NET_SIM
    return add_sim_netif();
#else
    return 0;
#endif
}

void pico_net_set_low_latency(int enable)
{
    (void)enable;
}

#endif  /* PICO_NET_WIFI */
