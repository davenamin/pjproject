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
#include "pico/rand.h"
#include "pico/unique_id.h"
#include "lwip/netif.h"
#include "lwip/ip4_addr.h"

#include "FreeRTOS.h"
#include "task.h"

#include "toy_phone_config.h"
#include "toy_net.h"

static toy_net_mode_t g_mode = TOY_NET_DOWN;

void toy_net_get_board_id(char out[17])
{
    pico_unique_board_id_t uid;
    pico_get_unique_board_id(&uid);
    snprintf(out, 17, "%02x%02x%02x%02x%02x%02x%02x%02x",
             uid.id[0], uid.id[1], uid.id[2], uid.id[3],
             uid.id[4], uid.id[5], uid.id[6], uid.id[7]);
}

toy_net_mode_t toy_net_get_mode(void)
{
    return g_mode;
}

void toy_net_get_ip_str(char *buf, unsigned size)
{
    if (!buf || size == 0)
        return;
    if (netif_default) {
        snprintf(buf, size, "%s", ip4addr_ntoa(netif_ip4_addr(netif_default)));
    } else {
        snprintf(buf, size, "0.0.0.0");
    }
}

#if PICO_NET_WIFI

#include "pico/cyw43_arch.h"
#include "toy_dhcp.h"

static int      g_radio_inited;
static uint32_t g_sta_down_since_ms;
static uint32_t g_ap_empty_since_ms;
static uint32_t g_ap_recheck_ms;

static uint32_t now_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

static void wait_with_tick(uint32_t ms, toy_net_tick_cb tick_cb)
{
    absolute_time_t end = make_timeout_time_ms(ms);
    while (!time_reached(end)) {
        if (tick_cb)
            tick_cb();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

typedef struct scan_ctx {
    const char *target_ssid;
    size_t      target_len;
    int         found;
    int         best_rssi;
} scan_ctx_t;

static int scan_result_cb(void *env, const cyw43_ev_scan_result_t *res)
{
    scan_ctx_t *ctx = (scan_ctx_t *)env;
    if (!res || !ctx)
        return 0;
    if (res->ssid_len == ctx->target_len &&
        memcmp(res->ssid, ctx->target_ssid, ctx->target_len) == 0)
    {
        if (!ctx->found || res->rssi > ctx->best_rssi)
            ctx->best_rssi = res->rssi;
        ctx->found = 1;
    }
    return 0;
}

static int scan_for_ssid(const char *ssid, toy_net_tick_cb tick_cb)
{
    cyw43_wifi_scan_options_t opts;
    scan_ctx_t ctx;
    absolute_time_t end;

    memset(&opts, 0, sizeof(opts));
    memset(&ctx, 0, sizeof(ctx));
    ctx.target_ssid = ssid;
    ctx.target_len = strlen(ssid);

    if (cyw43_wifi_scan(&cyw43_state, &opts, &ctx, scan_result_cb) != 0)
        return 0;

    end = make_timeout_time_ms(3000);
    while (cyw43_wifi_scan_active(&cyw43_state) && !time_reached(end)) {
        if (tick_cb)
            tick_cb();
        vTaskDelay(pdMS_TO_TICKS(60));
    }
    if (ctx.found) {
        printf("[net] found '%s' (rssi=%d)\n", ssid, ctx.best_rssi);
        fflush(stdout);
    }
    return ctx.found;
}

static int try_sta_connect(const char *ssid, const char *password,
                           toy_net_tick_cb tick_cb)
{
    uint32_t auth = (password && password[0] != '\0')
                        ? CYW43_AUTH_WPA2_AES_PSK
                        : CYW43_AUTH_OPEN;
    const char *pass = (auth == CYW43_AUTH_OPEN) ? NULL : password;
    absolute_time_t end;
    int rc;

    printf("[net] joining '%s' (STA)...\n", ssid);
    fflush(stdout);

    rc = cyw43_arch_wifi_connect_async(ssid, pass, auth);
    if (rc != 0)
        return rc;

    end = make_timeout_time_ms(TOY_WIFI_CONNECT_TIMEOUT_MS);
    while (!time_reached(end)) {
        int st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (st == CYW43_LINK_UP)
            return 0;
        if (st == CYW43_LINK_BADAUTH || st == CYW43_LINK_FAIL ||
            st == CYW43_LINK_NONET)
        {
            return st;
        }
        if (tick_cb)
            tick_cb();
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    return PICO_ERROR_TIMEOUT;
}

int toy_net_init(void)
{
    if (g_radio_inited)
        return 0;
    if (cyw43_arch_init() != 0) {
        printf("[net] cyw43_arch_init() failed\n");
        fflush(stdout);
        return -1;
    }
    g_radio_inited = 1;
    return 0;
}

void toy_net_disconnect(void)
{
    if (!g_radio_inited)
        return;

    if (g_mode == TOY_NET_AP) {
        toy_dhcp_stop();
        cyw43_arch_disable_ap_mode();
    } else if (g_mode == TOY_NET_STA) {
        cyw43_arch_disable_sta_mode();
    }
    g_mode = TOY_NET_DOWN;
    g_sta_down_since_ms = 0;
    g_ap_empty_since_ms = 0;
    vTaskDelay(pdMS_TO_TICKS(150));
}

toy_net_mode_t toy_net_connect_or_host(const char *ssid,
                                       const char *password,
                                       toy_net_tick_cb tick_cb)
{
    uint32_t span = (TOY_WIFI_STA_SCAN_MAX_MS > TOY_WIFI_STA_SCAN_MIN_MS)
                        ? (TOY_WIFI_STA_SCAN_MAX_MS - TOY_WIFI_STA_SCAN_MIN_MS)
                        : 1;
    uint32_t scan_budget_ms = TOY_WIFI_STA_SCAN_MIN_MS + (get_rand_32() % span);
    absolute_time_t scan_deadline;
    int found = 0;

    if (toy_net_init() != 0)
        return TOY_NET_DOWN;

    toy_net_disconnect();
    cyw43_arch_enable_sta_mode();
    vTaskDelay(pdMS_TO_TICKS(100));

    printf("[net] scanning for '%s' (window %u ms)...\n",
           ssid, (unsigned)scan_budget_ms);
    fflush(stdout);

    scan_deadline = make_timeout_time_ms(scan_budget_ms);
    while (!found) {
        found = scan_for_ssid(ssid, tick_cb);
        if (found || time_reached(scan_deadline))
            break;
        wait_with_tick(400, tick_cb);
    }

    if (found && try_sta_connect(ssid, password, tick_cb) == 0) {
        char ip[32];
        g_mode = TOY_NET_STA;
        g_sta_down_since_ms = 0;
        toy_net_get_ip_str(ip, sizeof(ip));
        printf("[net] STA connected to '%s', IP %s\n", ssid, ip);
        fflush(stdout);
        return g_mode;
    }

    /* Not found (or failed to join): host the hotspot ourselves */
    cyw43_arch_disable_sta_mode();
    vTaskDelay(pdMS_TO_TICKS(150));

    {
        uint32_t auth = (password && password[0] != '\0')
                            ? CYW43_AUTH_WPA2_AES_PSK
                            : CYW43_AUTH_OPEN;
        const char *pass = (auth == CYW43_AUTH_OPEN) ? NULL : password;
        ip4_addr_t ap_ip, mask;
        char ip[32];

        printf("[net] hosting AP '%s' (%s)...\n",
               ssid, auth == CYW43_AUTH_OPEN ? "Open" : "WPA2-PSK");
        fflush(stdout);

        cyw43_arch_enable_ap_mode(ssid, pass, auth);
        vTaskDelay(pdMS_TO_TICKS(200));

        if (netif_default) {
            ap_ip = *netif_ip4_addr(netif_default);
            mask = *netif_ip4_netmask(netif_default);
        } else {
            IP4_ADDR(&ap_ip, 192, 168, 4, 1);
            IP4_ADDR(&mask, 255, 255, 255, 0);
        }

        if (toy_dhcp_start(&ap_ip, &mask) != 0) {
            printf("[net] warning: DHCP server start failed\n");
            fflush(stdout);
        }

        g_mode = TOY_NET_AP;
        g_ap_empty_since_ms = now_ms();
        g_ap_recheck_ms = TOY_AP_RECHECK_IDLE_MS + (get_rand_32() % 7000u);
        toy_net_get_ip_str(ip, sizeof(ip));
        printf("[net] AP ready on '%s', IP %s\n", ssid, ip);
        fflush(stdout);
    }

    return g_mode;
}

int toy_net_check_health(int has_active_call)
{
    uint32_t now = now_ms();

    if (g_mode == TOY_NET_STA) {
        int st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
        if (st == CYW43_LINK_UP) {
            g_sta_down_since_ms = 0;
            return 0;
        }
        if (g_sta_down_since_ms == 0) {
            g_sta_down_since_ms = now;
        } else if (now - g_sta_down_since_ms >= 3500u) {
            printf("[net] STA link lost (status=%d), reconnecting...\n", st);
            fflush(stdout);
            return -1;
        }
        return 0;
    }

    if (g_mode == TOY_NET_AP) {
        uint8_t macs[8 * 6];
        int num_stas = 8;

        if (has_active_call) {
            g_ap_empty_since_ms = now;
            return 0;
        }

        cyw43_wifi_ap_get_stas(&cyw43_state, &num_stas, macs);
        if (num_stas > 0) {
            g_ap_empty_since_ms = now;
            return 0;
        }
        if (g_ap_empty_since_ms == 0) {
            g_ap_empty_since_ms = now;
        } else if (now - g_ap_empty_since_ms >= g_ap_recheck_ms) {
            printf("[net] AP idle with 0 clients for %u ms, checking for peer AP...\n",
                   (unsigned)(now - g_ap_empty_since_ms));
            fflush(stdout);
            return -1;
        }
        return 0;
    }

    return -1;
}

void toy_net_set_low_latency(int enable)
{
    if (!g_radio_inited)
        return;
    cyw43_wifi_pm(&cyw43_state,
                  enable ? CYW43_NO_POWERSAVE_MODE : CYW43_DEFAULT_PM);
}

void toy_net_set_onboard_led(int on)
{
    if (!g_radio_inited)
        return;
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on ? 1 : 0);
}

unsigned toy_net_get_ap_clients(ip4_addr_t *out_ips, unsigned max_ips)
{
    if (g_mode != TOY_NET_AP)
        return 0;
    return toy_dhcp_get_leases(out_ips, max_ips);
}

#else /* PICO_NET_SIM / PICO_NET_NONE */

int toy_net_init(void)
{
    return 0;
}

void toy_net_disconnect(void)
{
    g_mode = TOY_NET_DOWN;
}

toy_net_mode_t toy_net_connect_or_host(const char *ssid,
                                       const char *password,
                                       toy_net_tick_cb tick_cb)
{
    char ip[32];
    (void)ssid;
    (void)password;
    (void)tick_cb;
    g_mode = TOY_NET_SIM;
    toy_net_get_ip_str(ip, sizeof(ip));
    printf("[net] SIM mode ready, IP %s\n", ip);
    fflush(stdout);
    return g_mode;
}

int toy_net_check_health(int has_active_call)
{
    (void)has_active_call;
    return 0;
}

void toy_net_set_low_latency(int enable)
{
    (void)enable;
}

void toy_net_set_onboard_led(int on)
{
    (void)on;
}

unsigned toy_net_get_ap_clients(ip4_addr_t *out_ips, unsigned max_ips)
{
    (void)out_ips;
    (void)max_ips;
    return 0;
}

#endif /* PICO_NET_WIFI */
