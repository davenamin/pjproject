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
#include <pj/os.h>
#include <pj/assert.h>
#include <pj/errno.h>

#include "FreeRTOS.h"
#include "task.h"

#if defined(PJ_FREERTOS_TIMESTAMP_US_HEADER)
#   include PJ_FREERTOS_TIMESTAMP_US_HEADER
#endif

#if defined(PJ_HAS_HIGH_RES_TIMER) && PJ_HAS_HIGH_RES_TIMER != 0

#if defined(PJ_FREERTOS_TIMESTAMP_US_FUNC)

PJ_DEF(pj_status_t) pj_get_timestamp(pj_timestamp *ts)
{
    PJ_ASSERT_RETURN(ts, PJ_EINVAL);
    ts->u64 = (pj_uint64_t)PJ_FREERTOS_TIMESTAMP_US_FUNC();
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_get_timestamp_freq(pj_timestamp *freq)
{
    PJ_ASSERT_RETURN(freq, PJ_EINVAL);
    freq->u64 = 1000000;
    return PJ_SUCCESS;
}

#else

/* The tick count, extended to 64 bits. It must be read at least once per
 * wrap period of TickType_t, which PJLIB's timer polling does.
 */
PJ_DEF(pj_status_t) pj_get_timestamp(pj_timestamp *ts)
{
    static TickType_t last_tick;
    static pj_uint64_t wraps;
    TickType_t now;

    PJ_ASSERT_RETURN(ts, PJ_EINVAL);

    taskENTER_CRITICAL();
    now = xTaskGetTickCount();
    if (now < last_tick)
        wraps += (pj_uint64_t)portMAX_DELAY + 1;
    last_tick = now;
    ts->u64 = wraps + now;
    taskEXIT_CRITICAL();

    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_get_timestamp_freq(pj_timestamp *freq)
{
    PJ_ASSERT_RETURN(freq, PJ_EINVAL);
    freq->u64 = configTICK_RATE_HZ;
    return PJ_SUCCESS;
}

#endif  /* PJ_FREERTOS_TIMESTAMP_US_FUNC */

#endif  /* PJ_HAS_HIGH_RES_TIMER */
