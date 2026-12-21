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

#include <string.h>
#include "pico/cyw43_arch.h"
#include "FreeRTOS.h"
#include "task.h"

#ifndef WIFI_CONNECT_TIMEOUT_MS
#   define WIFI_CONNECT_TIMEOUT_MS  15000
#endif

static const char *wifi_status_name(int st)
{
    switch (st) {
    case CYW43_LINK_DOWN:    return "DOWN";
    case CYW43_LINK_JOIN:    return "JOIN";
    case CYW43_LINK_NOIP:    return "NOIP (waiting DHCP)";
    case CYW43_LINK_UP:      return "UP";
    case CYW43_LINK_FAIL:    return "FAIL";
    case CYW43_LINK_NONET:   return "NONET (SSID not found on 2.4 GHz)";
    case CYW43_LINK_BADAUTH: return "BADAUTH";
    default:                 return "UNKNOWN";
    }
}

static int scan_cb(void *env, const cyw43_ev_scan_result_t *res)
{
    int *count = (int *)env;
    if (res && res->ssid_len > 0 && *count < 12) {
        printf("  scan: %-32.*s ch=%-2u rssi=%-4d auth=0x%02x\n",
               (int)res->ssid_len, (const char *)res->ssid,
               (unsigned)res->channel, (int)res->rssi,
               (unsigned)res->auth_mode);
        fflush(stdout);
        (*count)++;
    }
    return 0;
}

static void wifi_scan_diagnostics(void)
{
    cyw43_wifi_scan_options_t opts;
    int count = 0;
    absolute_time_t end;

    memset(&opts, 0, sizeof(opts));
    printf("Scanning visible 2.4 GHz Wi-Fi networks...\n");
    fflush(stdout);
    if (cyw43_wifi_scan(&cyw43_state, &opts, &count, scan_cb) != 0)
        return;
    end = make_timeout_time_ms(4000);
    while (cyw43_wifi_scan_active(&cyw43_state) && !time_reached(end))
        vTaskDelay(pdMS_TO_TICKS(100));
    if (count == 0) {
        printf("  scan: no 2.4 GHz networks seen\n");
        fflush(stdout);
    }
}

static int connect_attempt(const char *ssid, const char *pass,
                           uint32_t auth, const char *auth_name,
                           uint32_t timeout_ms, int *last_status)
{
    absolute_time_t until;
    int prev = 999;
    int st = CYW43_LINK_DOWN;
    int rc;

    printf("Connecting to '%s' (%s)...\n", ssid, auth_name);
    fflush(stdout);
    rc = cyw43_arch_wifi_connect_async(ssid,
                                       (auth == CYW43_AUTH_OPEN) ? NULL : pass,
                                       auth);
    if (rc != 0) {
        printf("  connect_async failed (%d)\n", rc);
        fflush(stdout);
        *last_status = CYW43_LINK_FAIL;
        return rc;
    }

    until = make_timeout_time_ms(timeout_ms);
    while (!time_reached(until)) {
        st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (st != prev) {
            printf("  Wi-Fi status: %s (%d)\n", wifi_status_name(st), st);
            fflush(stdout);
            prev = st;
        }
        if (st == CYW43_LINK_UP) {
            *last_status = st;
            return 0;
        }
        if (st == CYW43_LINK_BADAUTH || st == CYW43_LINK_FAIL ||
            st == CYW43_LINK_NONET)
        {
            *last_status = st;
            return st;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }

    *last_status = st;
    return PICO_ERROR_TIMEOUT;
}

int pico_net_init(void)
{
    char ssid[64];
    char pass[64];
    const char *use_ssid;
    const char *use_pass;
    int rc, last_st = CYW43_LINK_DOWN;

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

        if (!use_pass || use_pass[0] == '\0') {
            rc = connect_attempt(use_ssid, NULL, CYW43_AUTH_OPEN, "Open",
                                 WIFI_CONNECT_TIMEOUT_MS, &last_st);
        } else {
            rc = connect_attempt(use_ssid, use_pass, CYW43_AUTH_WPA2_AES_PSK,
                                 "WPA2-PSK", WIFI_CONNECT_TIMEOUT_MS, &last_st);
            if (rc != 0 && last_st != CYW43_LINK_NOIP && last_st != CYW43_LINK_NONET) {
                /* Retry with WPA3/WPA2 transition (PMF-capable + SAE) */
                cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
                vTaskDelay(pdMS_TO_TICKS(200));
                rc = connect_attempt(use_ssid, use_pass,
                                     CYW43_AUTH_WPA3_WPA2_AES_PSK,
                                     "WPA3/WPA2", WIFI_CONNECT_TIMEOUT_MS,
                                     &last_st);
            }
        }

        if (rc == 0)
            break;

        printf("Wi-Fi connection failed (rc=%d, last_status=%s)\n",
               rc, wifi_status_name(last_st));
        fflush(stdout);
        if (last_st == CYW43_LINK_NONET || last_st == CYW43_LINK_DOWN)
            wifi_scan_diagnostics();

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
