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

/*
 * Network check with PJLIB sockets:
 *
 *   HOST PORT [COUNT]   send COUNT (default 5) UDP datagrams to an echo
 *                       server and check the replies
 *   -l PORT [COUNT]     echo COUNT datagrams received on PORT
 */
#include <pjlib.h>
#include <stdio.h>
#include <stdlib.h>

#include "pico_app.h"

#define THIS_FILE   "netcheck"
#define TIMEOUT_SEC 2

static int wait_readable(pj_sock_t sock, long sec)
{
    pj_fd_set_t rset;
    pj_time_val timeout;

    timeout.sec = sec;
    timeout.msec = 0;
    PJ_FD_ZERO(&rset);
    PJ_FD_SET(sock, &rset);
    return pj_sock_select((int)sock + 1, &rset, NULL, NULL,
                          sec < 0 ? NULL : &timeout);
}

static int run_client(pj_sock_t sock, const char *host, int port,
                      unsigned count)
{
    pj_sockaddr dst;
    pj_str_t host_str;
    char addr[PJ_INET6_ADDRSTRLEN + 10];
    unsigned i, ok = 0;
    pj_status_t status;

    host_str = pj_str((char*)host);
    status = pj_sockaddr_init(pj_AF_INET(), &dst, &host_str,
                              (pj_uint16_t)port);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "Can't resolve %s", host));
        return 1;
    }
    PJ_LOG(3, (THIS_FILE, "Echo server %s",
               pj_sockaddr_print(&dst, addr, sizeof(addr), 3)));

    for (i = 0; i < count; ++i) {
        char out[32], in[64];
        pj_ssize_t len;

        len = pj_ansi_snprintf(out, sizeof(out), "netcheck %u", i);
        status = pj_sock_sendto(sock, out, &len, 0, &dst,
                                pj_sockaddr_get_len(&dst));
        if (status != PJ_SUCCESS) {
            PJ_PERROR(1, (THIS_FILE, status, "sendto() failed"));
            continue;
        }
        if (wait_readable(sock, TIMEOUT_SEC) <= 0) {
            PJ_LOG(2, (THIS_FILE, "#%u: no reply", i));
            continue;
        }
        len = sizeof(in);
        status = pj_sock_recv(sock, in, &len, 0);
        if (status == PJ_SUCCESS && len == (pj_ssize_t)pj_ansi_strlen(out) &&
            pj_memcmp(in, out, len) == 0)
        {
            ++ok;
        } else {
            PJ_LOG(2, (THIS_FILE, "#%u: bad reply", i));
        }
    }

    PJ_LOG(3, (THIS_FILE, "%u of %u datagrams echoed", ok, count));
    return ok == count ? 0 : 1;
}

static int run_server(pj_sock_t sock, int port, unsigned count)
{
    pj_sockaddr addr;
    unsigned i;
    pj_status_t status;

    pj_sockaddr_init(pj_AF_INET(), &addr, NULL, (pj_uint16_t)port);
    status = pj_sock_bind(sock, &addr, pj_sockaddr_get_len(&addr));
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "bind() failed"));
        return 1;
    }
    PJ_LOG(3, (THIS_FILE, "Echoing %u datagrams on port %d", count, port));

    for (i = 0; i < count; ++i) {
        char buf[512];
        pj_sockaddr src;
        int src_len = sizeof(src);
        pj_ssize_t len = sizeof(buf);

        wait_readable(sock, -1);
        status = pj_sock_recvfrom(sock, buf, &len, 0, &src, &src_len);
        if (status != PJ_SUCCESS) {
            PJ_PERROR(1, (THIS_FILE, status, "recvfrom() failed"));
            return 1;
        }
        status = pj_sock_sendto(sock, buf, &len, 0, &src, src_len);
        if (status != PJ_SUCCESS) {
            PJ_PERROR(1, (THIS_FILE, status, "sendto() failed"));
            return 1;
        }
    }

    PJ_LOG(3, (THIS_FILE, "Done"));
    return 0;
}

int app_main(int argc, char *argv[])
{
    pj_sock_t sock;
    pj_bool_t server;
    int port, rc;
    unsigned count = 5;
    pj_status_t status;

    if (argc < 3) {
        puts("Usage: HOST PORT [COUNT] | -l PORT [COUNT]");
        return 1;
    }
    server = (pj_ansi_strcmp(argv[1], "-l") == 0);
    port = atoi(argv[2]);
    if (argc > 3)
        count = (unsigned)atoi(argv[3]);

    status = pj_init();
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pj_init() failed"));
        return 1;
    }

    {
        pj_sockaddr local;
        char ipbuf[PJ_INET6_ADDRSTRLEN];
        if (pj_gethostip(pj_AF_INET(), &local) == PJ_SUCCESS) {
            PJ_LOG(3, (THIS_FILE, "Local IP %s",
                       pj_sockaddr_print(&local, ipbuf, sizeof(ipbuf), 0)));
        }
    }

    status = pj_sock_socket(pj_AF_INET(), pj_SOCK_DGRAM(), 0, &sock);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "socket() failed"));
        pj_shutdown();
        return 1;
    }

    if (server)
        rc = run_server(sock, port, count);
    else
        rc = run_client(sock, argv[1], port, count);

    pj_sock_close(sock);
    pj_shutdown();
    return rc;
}
