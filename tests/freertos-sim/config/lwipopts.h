#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/* lwIP settings for native Linux FreeRTOS-Posix test runner */

#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1

#define LWIP_SOCKET                     1
#define LWIP_NETCONN                    1
#define LWIP_COMPAT_SOCKETS             2
#define LWIP_POSIX_SOCKETS_IO_NAMES     0
#define LWIP_SOCKET_SELECT              1
#define LWIP_SOCKET_POLL                0
#define LWIP_TIMEVAL_PRIVATE            0
#define LWIP_ERRNO_STDINCLUDE           1
#define LWIP_SO_RCVTIMEO                1
#define LWIP_SO_SNDTIMEO                1
#define LWIP_SO_RCVBUF                  1
#define SO_REUSE                        1
#define LWIP_SOCKET_OFFSET              3

#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_RAW                        0
#define LWIP_ICMP                       1
#define LWIP_DNS                        1
#define LWIP_DHCP                       0
#define LWIP_ARP                        0
#define LWIP_ETHERNET                   0

#define LWIP_NETIF_LOOPBACK             1
#define LWIP_HAVE_LOOPIF                1
#define LWIP_LOOPBACK_MAX_PBUFS         32
#define LWIP_NETIF_HOSTNAME             1
#define LWIP_CHKSUM_ALGORITHM           3

#define MEM_LIBC_MALLOC                 0
#define MEM_ALIGNMENT                   8
#define MEM_SIZE                        (256 * 1024)
#define PBUF_POOL_SIZE                  64
#define MEMP_NUM_NETCONN                64
#define MEMP_NUM_UDP_PCB                48
#define MEMP_NUM_TCP_PCB                32
#define MEMP_NUM_TCP_PCB_LISTEN         16
#define MEMP_NUM_TCP_SEG                64
#define MEMP_NUM_NETBUF                 32
#define MEMP_NUM_SYS_TIMEOUT            32

#define TCP_MSS                         1460
#define TCP_WND                         (8 * TCP_MSS)
#define TCP_SND_BUF                     (8 * TCP_MSS)
#define TCP_SND_QUEUELEN                ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))

#define TCPIP_THREAD_NAME               "tcpip"
#define TCPIP_THREAD_STACKSIZE          2048
#define TCPIP_THREAD_PRIO               24
#define TCPIP_MBOX_SIZE                 64
#define DEFAULT_THREAD_STACKSIZE        2048
#define DEFAULT_RAW_RECVMBOX_SIZE       32
#define DEFAULT_UDP_RECVMBOX_SIZE       64
#define DEFAULT_TCP_RECVMBOX_SIZE       32
#define DEFAULT_ACCEPTMBOX_SIZE         32
#define LWIP_TCPIP_CORE_LOCKING         1
#define LWIP_TCPIP_CORE_LOCKING_INPUT   1

#define LWIP_STATS                      0

#endif /* LWIPOPTS_H */
