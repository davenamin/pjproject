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
#ifndef TOY_DHCP_H
#define TOY_DHCP_H

#include <stdint.h>
#include "lwip/ip4_addr.h"

/* Lightweight lwIP raw-UDP DHCPv4 server for Pico W AP mode. */
int  toy_dhcp_start(const ip4_addr_t *ap_ip, const ip4_addr_t *netmask);
void toy_dhcp_stop(void);

/* Copy up to max_ips currently leased client IPv4 addresses (host/network
 * order as stored in ip4_addr_t). Returns number copied.
 */
unsigned toy_dhcp_get_leases(ip4_addr_t *out_ips, unsigned max_ips);

#endif /* TOY_DHCP_H */
