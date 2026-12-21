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
#ifndef __PJMEDIA_AUDIODEV_PICO_AUDIO_H__
#define __PJMEDIA_AUDIODEV_PICO_AUDIO_H__

/**
 * @file pico_audio.h
 * @brief Hardware and mock I/O hooks for the Raspberry Pi Pico audio backend.
 *
 * The pjmedia-audiodev driver (pico_dev.c) handles stream lifecycle, frame
 * pacing, capture/playback callbacks, and underrun/overrun accounting.
 * Hardware-specific I2S/PIO/DMA transport is plugged in via
 * pjmedia_pico_audio_set_hw_ops(). When no hardware ops are installed (e.g.,
 * in the rp2040js simulator or native FreeRTOS-Posix test builds), the driver
 * uses software frame pacing and optional mock PCM callbacks so the full
 * audio stack can be tested autonomously.
 */

#include <pjmedia-audiodev/audiodev.h>

PJ_BEGIN_DECL

/**
 * Runtime counters for a Pico audio stream.
 */
typedef struct pjmedia_pico_audio_stats
{
    pj_uint32_t frames_captured;
    pj_uint32_t frames_played;
    pj_uint32_t tx_underruns;
    pj_uint32_t rx_overruns;
} pjmedia_pico_audio_stats;

/**
 * Low-level hardware transport interface (e.g. RP2040 PIO I2S + DMA).
 * All callbacks execute in the audio worker task context, never in an ISR;
 * the hardware implementation wakes wait_frame() from its DMA ISR via
 * vTaskNotifyGiveFromISR() or equivalent.
 */
typedef struct pjmedia_pico_audio_hw_ops
{
    /** Open/configure hardware for the given PCM stream parameters. */
    pj_status_t (*open)(void *user_data,
                        unsigned clock_rate,
                        unsigned channel_count,
                        unsigned samples_per_frame,
                        pjmedia_dir dir);

    /** Start DMA/clocks; called from the audio worker task right before loop. */
    pj_status_t (*start)(void *user_data);

    /**
     * Block up to timeout_ms for the next hardware frame tick.
     * On PJ_SUCCESS, fills rx_pcm (if capture is enabled) with
     * samples_per_frame signed 16-bit PCM samples. Returns PJ_ETIMEDOUT
     * if no interrupt arrived within timeout_ms.
     */
    pj_status_t (*wait_frame)(void *user_data,
                              pj_int16_t *rx_pcm,
                              unsigned samples_per_frame,
                              unsigned timeout_ms,
                              pj_uint32_t *rx_overruns_delta);

    /**
     * Submit samples_per_frame signed 16-bit PCM samples for the next
     * playback DMA half-buffer.
     */
    void (*submit_tx)(void *user_data,
                      const pj_int16_t *tx_pcm,
                      unsigned samples_per_frame,
                      pj_uint32_t *tx_underruns_delta);

    /** Stop DMA/clocks and release the audio task notification handle. */
    void (*stop)(void *user_data);

    /** Release PIO/DMA/IRQ resources claimed in open(). */
    void (*close)(void *user_data);
} pjmedia_pico_audio_hw_ops;

/**
 * Install (or clear with ops==NULL) the hardware audio transport used by
 * subsequent streams created by pjmedia_pico_audio_factory.
 */
PJ_DECL(void) pjmedia_pico_audio_set_hw_ops(
                    const pjmedia_pico_audio_hw_ops *ops,
                    void *user_data);

/**
 * Install optional software mock PCM callbacks used when no hardware ops are
 * installed (simulator / unit tests).
 */
typedef void (*pjmedia_pico_audio_rx_fn)(void *ctx, pj_int16_t *pcm,
                                         unsigned samples);
typedef void (*pjmedia_pico_audio_tx_fn)(void *ctx, const pj_int16_t *pcm,
                                         unsigned samples);

PJ_DECL(void) pjmedia_pico_audio_set_mock_io(pjmedia_pico_audio_rx_fn rx_cb,
                                             pjmedia_pico_audio_tx_fn tx_cb,
                                             void *ctx);

/**
 * Read runtime frame and underrun/overrun counters for a Pico audio stream.
 */
PJ_DECL(pj_status_t) pjmedia_pico_audio_get_stats(
                    pjmedia_aud_stream *strm,
                    pjmedia_pico_audio_stats *stats);

PJ_END_DECL

#endif  /* __PJMEDIA_AUDIODEV_PICO_AUDIO_H__ */
