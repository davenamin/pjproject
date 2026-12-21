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
#ifndef __PJ_COMPAT_OS_FREERTOS_H__
#define __PJ_COMPAT_OS_FREERTOS_H__

/**
 * @file os_freertos.h
 * @brief Describes FreeRTOS, with lwIP providing the socket API.
 *
 * Selected by defining PJ_FREERTOS to 1, e.g. on the compiler command line.
 * The C library is assumed to be newlib (or picolibc).
 *
 * The application's lwipopts.h must enable the lwIP socket API with real
 * function names and without the POSIX I/O names, as these would otherwise
 * become macros visible to all code including <pj/sock.h>:
 *
 *  - LWIP_SOCKET                   1
 *  - LWIP_COMPAT_SOCKETS           2
 *  - LWIP_POSIX_SOCKETS_IO_NAMES   0
 *  - LWIP_SOCKET_SELECT            1
 *  - LWIP_TIMEVAL_PRIVATE          0
 *  - LWIP_ERRNO_STDINCLUDE         1
 *
 * The FreeRTOSConfig.h must provide recursive mutexes, counting semaphores,
 * vTaskDelete(), and at least one thread local storage pointer for PJLIB
 * (see PJ_FREERTOS_TLS_INDEX).
 */

#define PJ_OS_NAME                  "freertos"

/* lwIP provides the socket API */
#define PJ_HAS_LWIP                 1

#define PJ_HAS_ARPA_INET_H          0
#define PJ_HAS_ASSERT_H             1
#define PJ_HAS_CTYPE_H              1
#define PJ_HAS_ERRNO_H              1
#define PJ_HAS_FCNTL_H              0
#define PJ_HAS_LIMITS_H             1
#define PJ_HAS_LINUX_SOCKET_H       0
#define PJ_HAS_MALLOC_H             1
#define PJ_HAS_NETDB_H              0
#define PJ_HAS_NETINET_IN_SYSTM_H   0
#define PJ_HAS_NETINET_IN_H         0
#define PJ_HAS_NETINET_IP_H         0
#define PJ_HAS_NETINET_TCP_H        0
#define PJ_HAS_NET_IF_H             0
#define PJ_HAS_IFADDRS_H            0
#define PJ_HAS_INTTYPES_H           1
#define PJ_HAS_SEMAPHORE_H          0
#define PJ_HAS_SETJMP_H             1
#define PJ_HAS_STDARG_H             1
#define PJ_HAS_STDDEF_H             1
#define PJ_HAS_STDIO_H              1
#define PJ_HAS_STDINT_H             1
#define PJ_HAS_STDLIB_H             1
#define PJ_HAS_STRING_H             1
#define PJ_HAS_STRINGS_H            1
#define PJ_HAS_SYS_IOCTL_H          0
#define PJ_HAS_SYS_SELECT_H         0
#define PJ_HAS_SYS_SOCKET_H         0
#define PJ_HAS_SYS_TIME_H           1
#define PJ_HAS_SYS_TIMEB_H          0
#define PJ_HAS_SYS_TYPES_H          1
#define PJ_HAS_SYS_FILIO_H          0
#define PJ_HAS_SYS_SOCKIO_H         0
#define PJ_HAS_SYS_UTSNAME_H        0
#define PJ_HAS_TIME_H               1
#define PJ_HAS_UNISTD_H             1
#define PJ_HAS_EXECINFO_H           0

#define PJ_HAS_MSWSOCK_H            0
#define PJ_HAS_WINSOCK_H            0
#define PJ_HAS_WINSOCK2_H           0
#define PJ_HAS_WS2TCPIP_H           0

#define PJ_SOCK_HAS_INET_ATON       1
#define PJ_SOCK_HAS_INET_PTON       1
#define PJ_SOCK_HAS_INET_NTOP       1
#define PJ_SOCK_HAS_GETADDRINFO     1
#define PJ_SOCK_HAS_SOCKETPAIR      0
#define PJ_SOCK_HAS_IPV6_V6ONLY     0

/* lwIP's sockaddr_in has sin_len */
#define PJ_SOCKADDR_HAS_LEN         1
#define PJ_HAS_SOCKLEN_T            1

#define PJ_HAS_ERRNO_VAR            1
#define PJ_HAS_SO_ERROR             1

/* lwIP's select() rejects nfds above its own socket count */
#define PJ_SELECT_NEEDS_NFDS        1

#define PJ_BLOCKING_ERROR_VAL       EWOULDBLOCK
#define PJ_BLOCKING_CONNECT_ERROR_VAL   EINPROGRESS

#ifndef PJ_HAS_THREADS
#  define PJ_HAS_THREADS            (1)
#endif

#define PJ_HAS_HIGH_RES_TIMER       1
#define PJ_HAS_MALLOC               1
#ifndef PJ_OS_HAS_CHECK_STACK
#   define PJ_OS_HAS_CHECK_STACK    0
#endif
#define PJ_HAS_LOCALTIME_R          1
#define PJ_NATIVE_STRING_IS_UNICODE 0

#define PJ_ATOMIC_VALUE_TYPE        long

#define PJ_EMULATE_RWMUTEX          1

/* Resolving our own hostname would only cost a DNS query */
#define PJ_GETHOSTIP_DISABLE_LOCAL_RESOLUTION   1

/* Stack size is passed to xTaskCreate(); FreeRTOS allocates the stack. */
#define PJ_THREAD_SET_STACK_SIZE    1
#define PJ_THREAD_ALLOCATE_STACK    0

/* Byte order, which the generic ARM detection in config.h requires */
#if !defined(PJ_IS_LITTLE_ENDIAN) && !defined(PJ_IS_BIG_ENDIAN) && \
    defined(__BYTE_ORDER__)
#   if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#       define PJ_IS_LITTLE_ENDIAN  1
#       define PJ_IS_BIG_ENDIAN     0
#   else
#       define PJ_IS_LITTLE_ENDIAN  0
#       define PJ_IS_BIG_ENDIAN     1
#   endif
#endif

/**
 * Index of the FreeRTOS thread local storage pointer that PJLIB uses to
 * find the pj_thread_t of the calling task. It must be lower than
 * configNUM_THREAD_LOCAL_STORAGE_POINTERS. lwIP uses index 0 when
 * LWIP_NETCONN_SEM_PER_THREAD is enabled, so the default is 1.
 */
#ifndef PJ_FREERTOS_TLS_INDEX
#   define PJ_FREERTOS_TLS_INDEX    1
#endif

/**
 * Maximum number of PJLIB thread local variables
 * (pj_thread_local_alloc()). They are kept in each pj_thread_t.
 */
#ifndef PJ_FREERTOS_MAX_TLS
#   define PJ_FREERTOS_MAX_TLS      16
#endif

/**
 * Optional function returning a monotonic microsecond count as an unsigned
 * 64-bit value, for pj_get_timestamp(), e.g. time_us_64 on the Raspberry
 * Pi Pico. PJ_FREERTOS_TIMESTAMP_US_HEADER may name a header declaring it.
 * Without it, the FreeRTOS tick count is used, so the timestamp resolution
 * is that of configTICK_RATE_HZ.
 */
/* #define PJ_FREERTOS_TIMESTAMP_US_FUNC        time_us_64 */
/* #define PJ_FREERTOS_TIMESTAMP_US_HEADER      "pico/time.h" */

#endif  /* __PJ_COMPAT_OS_FREERTOS_H__ */
