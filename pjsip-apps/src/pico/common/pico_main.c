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
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/rand.h"
#include "pico/stdlib.h"
#include "FreeRTOS.h"
#include "task.h"

#include "pico_app.h"

extern char __end__;
extern char __HeapLimit;

#ifndef PICO_APP_TASK_STACK_SIZE
#   define PICO_APP_TASK_STACK_SIZE     8192
#endif
#ifndef PICO_APP_TASK_PRIORITY
#   define PICO_APP_TASK_PRIORITY       (tskIDLE_PRIORITY + 2)
#endif
#ifndef PICO_APP_ARGS_TIMEOUT_MS
#   if PICO_NET_WIFI
#       define PICO_APP_ARGS_TIMEOUT_MS 30000
#   else
#       define PICO_APP_ARGS_TIMEOUT_MS 3000
#   endif
#endif
#define MAX_ARGS    32

static char cmdline[256];
static char *args[MAX_ARGS + 1];

void pico_app_print_stats(void)
{
    struct mallinfo mi = mallinfo();
    size_t libc_total = (size_t)((uintptr_t)&__HeapLimit - (uintptr_t)&__end__);
    size_t libc_used = (size_t)mi.uordblks;
    size_t libc_peak = (size_t)mi.arena;
    size_t libc_free = libc_total > libc_used ? libc_total - libc_used : 0;
    size_t rtos_free = xPortGetFreeHeapSize();
    size_t rtos_min = xPortGetMinimumEverFreeHeapSize();
    unsigned stack_hwm_bytes =
        (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));

    printf("%s rtos_free=%u rtos_min=%u libc_total=%u libc_used=%u "
           "libc_peak=%u libc_free=%u app_stack_hwm=%u\n",
           PICO_APP_STATS_MARKER,
           (unsigned)rtos_free, (unsigned)rtos_min,
           (unsigned)libc_total, (unsigned)libc_used,
           (unsigned)libc_peak, (unsigned)libc_free,
           stack_hwm_bytes);
    fflush(stdout);
}

void pico_console_wait_ready(void)
{
#if LIB_PICO_STDIO_USB
    /* Wait for a USB CDC host terminal to connect (or any UART keypress) so
     * interactive prompts are not missed right after USB enumeration.
     */
    while (!stdio_usb_connected()) {
        int c = getchar_timeout_us(50 * 1000);
        if (c != PICO_ERROR_TIMEOUT)
            break;
    }
    vTaskDelay(pdMS_TO_TICKS(150));
#endif
}

unsigned pico_console_readline(const char *prompt, char *buf, unsigned size,
                               int echo_mode, unsigned first_timeout_ms,
                               unsigned char_timeout_ms)
{
    unsigned len = 0;
    int c;

    if (size == 0)
        return 0;

    if (prompt) {
        printf("%s", prompt);
        fflush(stdout);
    }

    for (;;) {
        if (first_timeout_ms == 0) {
            c = getchar_timeout_us(200 * 1000);
            if (c == PICO_ERROR_TIMEOUT)
                continue;
        } else {
            c = getchar_timeout_us(first_timeout_ms * 1000);
        }
        break;
    }

    while (c != PICO_ERROR_TIMEOUT && c != '\r' && c != '\n') {
        if (c == '\b' || c == 0x7f) {
            if (len > 0) {
                --len;
                if (echo_mode) {
                    printf("\b \b");
                    fflush(stdout);
                }
            }
        } else if (c >= 0x20 && c < 0x7f) {
            if (len < size - 1) {
                buf[len++] = (char)c;
                if (echo_mode == 1) {
                    putchar(c);
                    fflush(stdout);
                } else if (echo_mode == 2) {
                    putchar('*');
                    fflush(stdout);
                }
            }
        }

        if (char_timeout_ms == 0) {
            do {
                c = getchar_timeout_us(200 * 1000);
            } while (c == PICO_ERROR_TIMEOUT);
        } else {
            c = getchar_timeout_us(char_timeout_ms * 1000);
        }
    }

    /* Consume trailing '\n' of a CRLF pair if it arrives immediately */
    if (c == '\r')
        (void)getchar_timeout_us(2000);

    buf[len] = '\0';
    if (echo_mode) {
        printf("\n");
    } else {
        printf("%s\n", buf);
    }
    fflush(stdout);
    return len;
}

/* Read a command line from the console, empty if none comes in time */
static void read_cmdline(void)
{
#if PICO_NET_WIFI
    pico_console_readline("args> ", cmdline, sizeof(cmdline), 1,
                          PICO_APP_ARGS_TIMEOUT_MS, 30000);
#else
    pico_console_readline("args> ", cmdline, sizeof(cmdline), 0,
                          PICO_APP_ARGS_TIMEOUT_MS, 1000);
#endif
}

static int split_cmdline(void)
{
    int argc = 0;
    char *p = cmdline;

    args[argc++] = "app";
    while (*p && argc < MAX_ARGS) {
        while (*p == ' ')
            *p++ = '\0';
        if (!*p)
            break;
        args[argc++] = p;
        while (*p && *p != ' ')
            ++p;
    }
    if (*p) {
        *p++ = '\0';
        while (*p == ' ')
            ++p;
        if (*p)
            printf("Warning: arguments after the first %d ignored\n",
                   MAX_ARGS - 1);
    }
    args[argc] = NULL;
    return argc;
}

static void app_task(void *arg)
{
    int argc, rc;

    (void)arg;

    /* Seed C library rand() from RP2040 hardware entropy */
    srand(get_rand_32());

#if PICO_APP_CUSTOM_BOOT
#   if PICO_NET_WIFI
    args[0] = "app";
    args[1] = NULL;
    argc = 1;
    rc = app_main(argc, args);
#   else
    if (pico_net_init() != 0) {
        printf("Network initialization failed\n");
        rc = -1;
    } else {
        read_cmdline();
        argc = split_cmdline();
        rc = app_main(argc, args);
    }
#   endif
#else
    pico_console_wait_ready();

    if (pico_net_init() != 0) {
        printf("Network initialization failed\n");
        rc = -1;
    } else {
        read_cmdline();
        argc = split_cmdline();
        rc = app_main(argc, args);
    }
#endif

    pico_app_print_stats();
    printf("\n%s %d\n", PICO_APP_EXIT_MARKER, rc);
    for (;;)
        vTaskDelay(portMAX_DELAY);
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    panic("Stack overflow in task %s", name);
}

void vApplicationMallocFailedHook(void)
{
    panic("FreeRTOS heap allocation failed (free=%u)",
          (unsigned)xPortGetFreeHeapSize());
}

int main(void)
{
    stdio_init_all();

    xTaskCreate(app_task, "app",
                PICO_APP_TASK_STACK_SIZE / sizeof(StackType_t), NULL,
                PICO_APP_TASK_PRIORITY, NULL);
    vTaskStartScheduler();

    return 0;
}
