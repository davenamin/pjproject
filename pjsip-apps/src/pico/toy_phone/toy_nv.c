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
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "toy_phone_config.h"
#include "toy_nv.h"

#define TOY_NV_MAGIC    0x544F5931u /* "TOY1" */
#define TOY_NV_VERSION  1u
#define TOY_NV_SALT     0xA5A55A5Au

typedef struct toy_nv_record {
    uint32_t magic;
    uint16_t version;
    uint16_t spk_vol;
    uint32_t checksum;
} toy_nv_record_t;

static uint32_t calc_checksum(const toy_nv_record_t *r)
{
    return r->magic ^ ((uint32_t)r->version << 16) ^ r->spk_vol ^ TOY_NV_SALT;
}

#if PICO_NET_WIFI

#include "hardware/flash.h"
#include "hardware/sync.h"

#define TOY_NV_FLASH_OFFSET (PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE)

int toy_nv_load_vol(unsigned *vol_out)
{
    const toy_nv_record_t *rec =
        (const toy_nv_record_t *)(XIP_BASE + TOY_NV_FLASH_OFFSET);

    if (rec->magic == TOY_NV_MAGIC &&
        rec->version == TOY_NV_VERSION &&
        rec->checksum == calc_checksum(rec) &&
        rec->spk_vol >= TOY_VOL_MIN &&
        rec->spk_vol <= TOY_VOL_MAX)
    {
        if (vol_out)
            *vol_out = rec->spk_vol;
        return 1;
    }
    return 0;
}

void toy_nv_save_vol(unsigned vol)
{
    unsigned cur = 0;
    uint8_t page[FLASH_PAGE_SIZE];
    toy_nv_record_t rec;
    uint32_t ints;

    if (vol < TOY_VOL_MIN)
        vol = TOY_VOL_MIN;
    else if (vol > TOY_VOL_MAX)
        vol = TOY_VOL_MAX;

    /* Avoid unnecessary flash erase/write if already stored */
    if (toy_nv_load_vol(&cur) && cur == vol)
        return;

    rec.magic = TOY_NV_MAGIC;
    rec.version = TOY_NV_VERSION;
    rec.spk_vol = (uint16_t)vol;
    rec.checksum = calc_checksum(&rec);

    memset(page, 0xFF, sizeof(page));
    memcpy(page, &rec, sizeof(rec));

    /* Safe on single-core FreeRTOS (configNUMBER_OF_CORES == 1) when idle */
    ints = save_and_disable_interrupts();
    flash_range_erase(TOY_NV_FLASH_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(TOY_NV_FLASH_OFFSET, page, FLASH_PAGE_SIZE);
    restore_interrupts(ints);

    printf("[nv] saved speaker volume %u%% to flash\n", vol);
    fflush(stdout);
}

#else /* PICO_NET_SIM / PICO_NET_NONE: in-RAM stub for emulator */

static int      g_sim_nv_valid;
static unsigned g_sim_nv_vol;

int toy_nv_load_vol(unsigned *vol_out)
{
    if (!g_sim_nv_valid)
        return 0;
    if (vol_out)
        *vol_out = g_sim_nv_vol;
    return 1;
}

void toy_nv_save_vol(unsigned vol)
{
    g_sim_nv_valid = 1;
    g_sim_nv_vol = vol;
    printf("[nv] saved speaker volume %u%% (sim)\n", vol);
    fflush(stdout);
}

#endif
