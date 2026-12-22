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
#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/* lwIP settings for pjproject on the Raspberry Pi Pico W. */

#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1

/* BSD socket API with real function names, which PJLIB requires */
#define LWIP_SOCKET                     1
#define LWIP_NETCONN                    1
#define LWIP_COMPAT_SOCKETS             2
#define LWIP_POSIX_SOCKETS_IO_NAMES     0
#define LWIP_SOCKET_SELECT              1
#define LWIP_SOCKET_POLL                0
#define LWIP_TIMEVAL_PRIVATE            0
/* pico_cyw43_arch injects -DLWIP_PROVIDE_ERRNO=1, which makes lwIP write
 * socket errors into a separate global `int errno` with lwIP-specific numbers
 * instead of newlib's per-task (*__errno()) read by PJLIB.
 */
#undef LWIP_PROVIDE_ERRNO
#define LWIP_ERRNO_STDINCLUDE           1
#define LWIP_SO_RCVTIMEO                1
#define LWIP_SO_SNDTIMEO                1
#define LWIP_SO_RCVBUF                  1
#define SO_REUSE                        1
/* Number sockets from 3, as POSIX does after stdin, stdout and stderr */
#define LWIP_SOCKET_OFFSET              3

#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_RAW                        0
#define LWIP_ICMP                       1
#define LWIP_DNS                        1
#define LWIP_DHCP                       1
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define DHCP_DOES_ARP_CHECK             0
#define LWIP_DHCP_DOES_ACD_CHECK        0

#define LWIP_NETIF_LOOPBACK             1
#define LWIP_HAVE_LOOPIF                1
#define LWIP_LOOPBACK_MAX_PBUFS         8
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_HOSTNAME             1
#define LWIP_NETIF_TX_SINGLE_PBUF       1
#define LWIP_CHKSUM_ALGORITHM           3

/* Memory: lwIP's own heap, as MEM_LIBC_MALLOC can't be used from the
 * Wi-Fi driver's interrupt-driven context.
 */
#define MEM_LIBC_MALLOC                 0
#define MEM_ALIGNMENT                   4
#ifndef MEM_SIZE
#   define MEM_SIZE                     12000
#endif
#ifndef PBUF_POOL_SIZE
#   define PBUF_POOL_SIZE               12
#endif
#define MEMP_NUM_NETCONN                20
#define MEMP_NUM_UDP_PCB                16
#define MEMP_NUM_TCP_PCB                8
#define MEMP_NUM_TCP_PCB_LISTEN         4
#define MEMP_NUM_TCP_SEG                16
#define MEMP_NUM_ARP_QUEUE              8
#define MEMP_NUM_NETBUF                 8

#define TCP_MSS                         1460
#define TCP_WND                         (4 * TCP_MSS)
#define TCP_SND_BUF                     (4 * TCP_MSS)
#define TCP_SND_QUEUELEN                ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) \
                                         / (TCP_MSS))
#define LWIP_TCP_KEEPALIVE              1

/* The tcpip thread runs above the application's tasks (stack size in bytes) */
#define TCPIP_THREAD_NAME               "tcpip"
#ifndef TCPIP_THREAD_STACKSIZE
#   define TCPIP_THREAD_STACKSIZE       2048
#endif
#define TCPIP_THREAD_PRIO               24
#define TCPIP_MBOX_SIZE                 16
#define DEFAULT_THREAD_STACKSIZE        2048
#define DEFAULT_RAW_RECVMBOX_SIZE       8
#define DEFAULT_UDP_RECVMBOX_SIZE       16
#define DEFAULT_TCP_RECVMBOX_SIZE       8
#define DEFAULT_ACCEPTMBOX_SIZE         8
#define LWIP_TCPIP_CORE_LOCKING         1
#define LWIP_TCPIP_CORE_LOCKING_INPUT   1

/* SLIP (emulator network): its RX thread also runs the input path */
#ifndef SLIPIF_THREAD_STACKSIZE
#   define SLIPIF_THREAD_STACKSIZE      2048
#endif
#define SLIPIF_THREAD_PRIO              (TCPIP_THREAD_PRIO - 1)

#define LWIP_STATS                      0
#define MEM_STATS                       0
#define SYS_STATS                       0
#define MEMP_STATS                      0
#define LINK_STATS                      0

#endif /* LWIPOPTS_H */
