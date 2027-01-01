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
#ifndef TOY_NV_H
#define TOY_NV_H

/* Load saved speaker volume from the last 4 KB flash sector.
 * Returns 1 and writes *vol_out (15..100) if valid stored data exists,
 * otherwise returns 0.
 */
int toy_nv_load_vol(unsigned *vol_out);

/* Persist speaker volume to the last 4 KB flash sector (no-op if unchanged).
 * Must be called when I2S DMA / active audio is stopped (disables interrupts
 * briefly during RP2040 XIP flash erase/program).
 */
void toy_nv_save_vol(unsigned vol);

#endif /* TOY_NV_H */
