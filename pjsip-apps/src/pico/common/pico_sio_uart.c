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
 * lwIP serial I/O (sio) on a UART, for the SLIP interface.
 *
 * One task reads: slipif's RX thread. When the UART's FIFO is empty it
 * enables the RX interrupt and waits, and the interrupt handler masks the
 * interrupt again and wakes it. Bytes not read yet stay in the FIFO, so a
 * sender with flow control (such as the emulator) never loses any.
 */
#include "pico/stdlib.h"
#include "hardware/irq.h"
#include "hardware/uart.h"
#include "FreeRTOS.h"
#include "task.h"

#include "lwip/sio.h"

#ifndef PICO_SIO_UART
#   define PICO_SIO_UART            uart1
#endif
#ifndef PICO_SIO_UART_IRQ
#   define PICO_SIO_UART_IRQ        UART1_IRQ
#endif
#ifndef PICO_SIO_TX_PIN
#   define PICO_SIO_TX_PIN          4
#endif
#ifndef PICO_SIO_RX_PIN
#   define PICO_SIO_RX_PIN          5
#endif
#ifndef PICO_SIO_BAUD_RATE
#   define PICO_SIO_BAUD_RATE       921600
#endif

static TaskHandle_t volatile reader;

static void uart_rx_irq(void)
{
    BaseType_t woken = pdFALSE;

    uart_set_irqs_enabled(PICO_SIO_UART, false, false);
    if (reader)
        vTaskNotifyGiveFromISR(reader, &woken);
    portYIELD_FROM_ISR(woken);
}

sio_fd_t sio_open(u8_t devnum)
{
    (void)devnum;

    uart_init(PICO_SIO_UART, PICO_SIO_BAUD_RATE);
    gpio_set_function(PICO_SIO_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(PICO_SIO_RX_PIN, GPIO_FUNC_UART);
    uart_set_fifo_enabled(PICO_SIO_UART, true);

    irq_set_exclusive_handler(PICO_SIO_UART_IRQ, uart_rx_irq);
    irq_set_enabled(PICO_SIO_UART_IRQ, true);

    return (sio_fd_t)PICO_SIO_UART;
}

void sio_send(u8_t c, sio_fd_t fd)
{
    uart_putc_raw((uart_inst_t*)fd, (char)c);
}

u32_t sio_tryread(sio_fd_t fd, u8_t *data, u32_t len)
{
    uart_inst_t *uart = (uart_inst_t*)fd;
    u32_t n = 0;

    while (n < len && uart_is_readable(uart))
        data[n++] = (u8_t)uart_getc(uart);
    return n;
}

u32_t sio_read(sio_fd_t fd, u8_t *data, u32_t len)
{
    u32_t n;

    reader = xTaskGetCurrentTaskHandle();
    while ((n = sio_tryread(fd, data, len)) == 0) {
        /* The interrupt fires at once if data came in meanwhile */
        uart_set_irqs_enabled((uart_inst_t*)fd, true, false);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    return n;
}
