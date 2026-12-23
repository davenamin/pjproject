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
#include <string.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include "lwip/netif.h"

#include "toy_phone_config.h"
#include "toy_dhcp.h"

#define DHCP_SERVER_PORT        67
#define DHCP_CLIENT_PORT        68

#define DHCP_OP_BOOTREQUEST     1
#define DHCP_OP_BOOTREPLY       2

#define DHCP_MSG_DISCOVER       1
#define DHCP_MSG_OFFER          2
#define DHCP_MSG_REQUEST        3
#define DHCP_MSG_DECLINE        4
#define DHCP_MSG_ACK            5
#define DHCP_MSG_NAK            6
#define DHCP_MSG_RELEASE        7

#define DHCP_OPT_SUBNET_MASK    1
#define DHCP_OPT_ROUTER         3
#define DHCP_OPT_DNS            6
#define DHCP_OPT_REQUESTED_IP   50
#define DHCP_OPT_LEASE_TIME     51
#define DHCP_OPT_MSG_TYPE       53
#define DHCP_OPT_SERVER_ID      54
#define DHCP_OPT_END            255

#define DHCP_LEASE_TIME_SEC     3600u
#define DHCP_MIN_LEN            240

typedef struct __attribute__((packed)) dhcp_pkt {
    uint8_t  op;
    uint8_t  htype;
    uint8_t  hlen;
    uint8_t  hops;
    uint32_t xid;
    uint16_t secs;
    uint16_t flags;
    uint8_t  ciaddr[4];
    uint8_t  yiaddr[4];
    uint8_t  siaddr[4];
    uint8_t  giaddr[4];
    uint8_t  chaddr[16];
    uint8_t  sname[64];
    uint8_t  file[128];
    uint8_t  magic[4];
    uint8_t  options[64];
} dhcp_pkt_t;

typedef struct dhcp_lease {
    uint8_t  mac[6];
    uint8_t  in_use;
    uint32_t expiry_ms;
} dhcp_lease_t;

static struct udp_pcb *g_dhcp_pcb;
static ip4_addr_t      g_server_ip;
static ip4_addr_t      g_netmask;
static dhcp_lease_t    g_leases[TOY_DHCP_MAX_LEASES];

static const uint8_t k_dhcp_magic[4] = { 99, 130, 83, 99 };

static uint32_t now_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

static const uint8_t *find_opt(const uint8_t *opts, size_t len, uint8_t code,
                               uint8_t *opt_len)
{
    size_t i = 0;
    while (i < len) {
        uint8_t c = opts[i++];
        if (c == DHCP_OPT_END)
            break;
        if (c == 0)
            continue;
        if (i >= len)
            break;
        uint8_t l = opts[i++];
        if (i + l > len)
            break;
        if (c == code) {
            if (opt_len)
                *opt_len = l;
            return &opts[i];
        }
        i += l;
    }
    return NULL;
}

static int find_or_alloc_lease(const uint8_t mac[6])
{
    uint32_t now = now_ms();
    int free_idx = -1;
    int oldest_idx = 0;

    for (int i = 0; i < TOY_DHCP_MAX_LEASES; ++i) {
        if (g_leases[i].in_use && memcmp(g_leases[i].mac, mac, 6) == 0)
            return i;
        if (!g_leases[i].in_use || (int32_t)(g_leases[i].expiry_ms - now) <= 0) {
            if (free_idx < 0)
                free_idx = i;
        }
        if ((int32_t)(g_leases[i].expiry_ms - g_leases[oldest_idx].expiry_ms) < 0)
            oldest_idx = i;
    }

    int idx = (free_idx >= 0) ? free_idx : oldest_idx;
    memcpy(g_leases[idx].mac, mac, 6);
    g_leases[idx].in_use = 1;
    g_leases[idx].expiry_ms = now + DHCP_LEASE_TIME_SEC * 1000u;
    return idx;
}

static void lease_ip_bytes(int idx, uint8_t out[4])
{
    uint32_t ip_be = ip4_addr_get_u32(&g_server_ip);
    memcpy(out, &ip_be, 4);
    out[3] = (uint8_t)(TOY_DHCP_LEASE_OFFSET + idx);
}

static void dhcp_recv_cb(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                         const ip_addr_t *addr, u16_t port)
{
    dhcp_pkt_t req;
    dhcp_pkt_t rep;
    uint8_t opt_len = 0;
    const uint8_t *msg_type_p;
    uint8_t msg_type;
    int lease_idx;
    uint8_t yi[4];
    uint8_t *o;
    struct pbuf *out_p;
    ip_addr_t bcast;

    (void)arg;
    (void)addr;
    (void)port;

    if (!p || p->tot_len < DHCP_MIN_LEN) {
        if (p)
            pbuf_free(p);
        return;
    }

    size_t copy_len = p->tot_len < sizeof(req) ? p->tot_len : sizeof(req);
    memset(&req, 0, sizeof(req));
    pbuf_copy_partial(p, &req, (u16_t)copy_len, 0);
    pbuf_free(p);

    if (req.op != DHCP_OP_BOOTREQUEST || req.hlen != 6 ||
        memcmp(req.magic, k_dhcp_magic, 4) != 0)
    {
        return;
    }

    size_t opts_avail = copy_len > DHCP_MIN_LEN ? copy_len - DHCP_MIN_LEN : 0;
    msg_type_p = find_opt(req.options, opts_avail, DHCP_OPT_MSG_TYPE, &opt_len);
    if (!msg_type_p || opt_len < 1)
        return;
    msg_type = *msg_type_p;

    if (msg_type != DHCP_MSG_DISCOVER && msg_type != DHCP_MSG_REQUEST)
        return;

    lease_idx = find_or_alloc_lease(req.chaddr);
    g_leases[lease_idx].expiry_ms = now_ms() + DHCP_LEASE_TIME_SEC * 1000u;
    lease_ip_bytes(lease_idx, yi);

    memset(&rep, 0, sizeof(rep));
    rep.op = DHCP_OP_BOOTREPLY;
    rep.htype = 1;
    rep.hlen = 6;
    rep.xid = req.xid;
    rep.flags = req.flags;
    memcpy(rep.yiaddr, yi, 4);
    memcpy(rep.chaddr, req.chaddr, 16);
    memcpy(rep.magic, k_dhcp_magic, 4);

    o = rep.options;
    *o++ = DHCP_OPT_MSG_TYPE;
    *o++ = 1;
    *o++ = (msg_type == DHCP_MSG_DISCOVER) ? DHCP_MSG_OFFER : DHCP_MSG_ACK;

    *o++ = DHCP_OPT_SERVER_ID;
    *o++ = 4;
    memcpy(o, &g_server_ip.addr, 4);
    o += 4;

    *o++ = DHCP_OPT_SUBNET_MASK;
    *o++ = 4;
    memcpy(o, &g_netmask.addr, 4);
    o += 4;

    *o++ = DHCP_OPT_ROUTER;
    *o++ = 4;
    memcpy(o, &g_server_ip.addr, 4);
    o += 4;

    *o++ = DHCP_OPT_LEASE_TIME;
    *o++ = 4;
    *o++ = (uint8_t)(DHCP_LEASE_TIME_SEC >> 24);
    *o++ = (uint8_t)(DHCP_LEASE_TIME_SEC >> 16);
    *o++ = (uint8_t)(DHCP_LEASE_TIME_SEC >> 8);
    *o++ = (uint8_t)(DHCP_LEASE_TIME_SEC & 0xFF);

    *o++ = DHCP_OPT_END;

    size_t rep_len = (size_t)(o - (uint8_t *)&rep);
    out_p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)rep_len, PBUF_RAM);
    if (!out_p)
        return;
    memcpy(out_p->payload, &rep, rep_len);

    IP_ADDR4(&bcast, 255, 255, 255, 255);
    udp_sendto(pcb, out_p, &bcast, DHCP_CLIENT_PORT);
    pbuf_free(out_p);

    if (msg_type == DHCP_MSG_REQUEST) {
        printf("[dhcp] leased %u.%u.%u.%u to %02x:%02x:%02x:%02x:%02x:%02x\n",
               yi[0], yi[1], yi[2], yi[3],
               req.chaddr[0], req.chaddr[1], req.chaddr[2],
               req.chaddr[3], req.chaddr[4], req.chaddr[5]);
        fflush(stdout);
    }
}

int toy_dhcp_start(const ip4_addr_t *ap_ip, const ip4_addr_t *netmask)
{
    int rc = 0;

    LOCK_TCPIP_CORE();
    if (g_dhcp_pcb) {
        udp_remove(g_dhcp_pcb);
        g_dhcp_pcb = NULL;
    }
    memset(g_leases, 0, sizeof(g_leases));
    g_server_ip = *ap_ip;
    g_netmask = *netmask;

    g_dhcp_pcb = udp_new();
    if (!g_dhcp_pcb) {
        rc = -1;
    } else if (udp_bind(g_dhcp_pcb, IP_ADDR_ANY, DHCP_SERVER_PORT) != ERR_OK) {
        udp_remove(g_dhcp_pcb);
        g_dhcp_pcb = NULL;
        rc = -2;
    } else {
        udp_recv(g_dhcp_pcb, dhcp_recv_cb, NULL);
    }
    UNLOCK_TCPIP_CORE();

    return rc;
}

void toy_dhcp_stop(void)
{
    LOCK_TCPIP_CORE();
    if (g_dhcp_pcb) {
        udp_remove(g_dhcp_pcb);
        g_dhcp_pcb = NULL;
    }
    memset(g_leases, 0, sizeof(g_leases));
    UNLOCK_TCPIP_CORE();
}

unsigned toy_dhcp_get_leases(ip4_addr_t *out_ips, unsigned max_ips)
{
    unsigned count = 0;
    uint32_t now = now_ms();

    LOCK_TCPIP_CORE();
    for (int i = 0; i < TOY_DHCP_MAX_LEASES && count < max_ips; ++i) {
        if (g_leases[i].in_use && (int32_t)(g_leases[i].expiry_ms - now) > 0) {
            uint8_t ipb[4];
            lease_ip_bytes(i, ipb);
            IP4_ADDR(&out_ips[count], ipb[0], ipb[1], ipb[2], ipb[3]);
            ++count;
        }
    }
    UNLOCK_TCPIP_CORE();

    return count;
}
