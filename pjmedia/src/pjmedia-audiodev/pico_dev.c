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
#include <pjmedia-audiodev/audiodev_imp.h>
#include <pjmedia-audiodev/pico_audio.h>
#include <pj/assert.h>
#include <pj/log.h>
#include <pj/os.h>
#include <pj/string.h>

#if PJMEDIA_AUDIO_DEV_HAS_PICO_AUDIO

#define THIS_FILE   "pico_dev.c"

#ifndef PJMEDIA_PICO_AUDIO_THREAD_STACK_SIZE
#   define PJMEDIA_PICO_AUDIO_THREAD_STACK_SIZE     3072
#endif

static const pjmedia_pico_audio_hw_ops *g_hw_ops;
static void *g_hw_user_data;

static pjmedia_pico_audio_rx_fn g_mock_rx_cb;
static pjmedia_pico_audio_tx_fn g_mock_tx_cb;
static void *g_mock_ctx;

struct pico_audio_factory
{
    pjmedia_aud_dev_factory  base;
    pj_pool_t               *pool;
    pj_pool_factory         *pf;
    pjmedia_aud_dev_info     dev_info;
};

struct pico_audio_stream
{
    pjmedia_aud_stream       base;
    pj_pool_t               *pool;
    pjmedia_aud_param        param;

    pjmedia_aud_rec_cb       rec_cb;
    pjmedia_aud_play_cb      play_cb;
    void                    *user_data;

    const pjmedia_pico_audio_hw_ops *hw_ops;
    void                    *hw_ctx;
    pj_bool_t                hw_opened;

    pj_int16_t              *rx_buf;
    pj_int16_t              *tx_buf;
    unsigned                 frame_bytes;
    unsigned                 frame_msec;

    pj_thread_t             *thread;
    volatile pj_bool_t       running;
    volatile pj_bool_t       quit;

    pj_uint64_t              rec_ts;
    pj_uint64_t              play_ts;
    pjmedia_pico_audio_stats stats;

    volatile unsigned        output_vol;    /* 0..100% playback volume */
    volatile unsigned        input_vol;     /* 0..100% capture volume */
};

static pj_status_t pico_factory_init(pjmedia_aud_dev_factory *f);
static pj_status_t pico_factory_destroy(pjmedia_aud_dev_factory *f);
static pj_status_t pico_factory_refresh(pjmedia_aud_dev_factory *f);
static unsigned    pico_factory_get_dev_count(pjmedia_aud_dev_factory *f);
static pj_status_t pico_factory_get_dev_info(pjmedia_aud_dev_factory *f,
                                             unsigned index,
                                             pjmedia_aud_dev_info *info);
static pj_status_t pico_factory_default_param(pjmedia_aud_dev_factory *f,
                                              unsigned index,
                                              pjmedia_aud_param *param);
static pj_status_t pico_factory_create_stream(pjmedia_aud_dev_factory *f,
                                              const pjmedia_aud_param *param,
                                              pjmedia_aud_rec_cb rec_cb,
                                              pjmedia_aud_play_cb play_cb,
                                              void *user_data,
                                              pjmedia_aud_stream **p_aud_strm);

static pj_status_t pico_stream_get_param(pjmedia_aud_stream *strm,
                                         pjmedia_aud_param *param);
static pj_status_t pico_stream_get_cap(pjmedia_aud_stream *strm,
                                       pjmedia_aud_dev_cap cap,
                                       void *value);
static pj_status_t pico_stream_set_cap(pjmedia_aud_stream *strm,
                                       pjmedia_aud_dev_cap cap,
                                       const void *value);
static pj_status_t pico_stream_start(pjmedia_aud_stream *strm);
static pj_status_t pico_stream_stop(pjmedia_aud_stream *strm);
static pj_status_t pico_stream_destroy(pjmedia_aud_stream *strm);

static pjmedia_aud_dev_factory_op factory_op =
{
    &pico_factory_init,
    &pico_factory_destroy,
    &pico_factory_get_dev_count,
    &pico_factory_get_dev_info,
    &pico_factory_default_param,
    &pico_factory_create_stream,
    &pico_factory_refresh
};

static pjmedia_aud_stream_op stream_op =
{
    &pico_stream_get_param,
    &pico_stream_get_cap,
    &pico_stream_set_cap,
    &pico_stream_start,
    &pico_stream_stop,
    &pico_stream_destroy
};

PJ_DEF(void) pjmedia_pico_audio_set_hw_ops(
                    const pjmedia_pico_audio_hw_ops *ops,
                    void *user_data)
{
    g_hw_ops = ops;
    g_hw_user_data = user_data;
}

PJ_DEF(void) pjmedia_pico_audio_set_mock_io(pjmedia_pico_audio_rx_fn rx_cb,
                                             pjmedia_pico_audio_tx_fn tx_cb,
                                             void *ctx)
{
    g_mock_rx_cb = rx_cb;
    g_mock_tx_cb = tx_cb;
    g_mock_ctx = ctx;
}

PJ_DEF(pj_status_t) pjmedia_pico_audio_get_stats(
                    pjmedia_aud_stream *strm,
                    pjmedia_pico_audio_stats *stats)
{
    struct pico_audio_stream *s = (struct pico_audio_stream*)strm;

    PJ_ASSERT_RETURN(s && stats, PJ_EINVAL);
    *stats = s->stats;
    return PJ_SUCCESS;
}

pjmedia_aud_dev_factory* pjmedia_pico_audio_factory(pj_pool_factory *pf)
{
    struct pico_audio_factory *f;
    pj_pool_t *pool;

    pool = pj_pool_create(pf, "pico audio", 512, 512, NULL);
    if (!pool)
        return NULL;

    f = PJ_POOL_ZALLOC_T(pool, struct pico_audio_factory);
    f->pf = pf;
    f->pool = pool;
    f->base.op = &factory_op;

    return &f->base;
}

static pj_status_t pico_factory_init(pjmedia_aud_dev_factory *f)
{
    struct pico_audio_factory *pf = (struct pico_audio_factory*)f;

    pj_bzero(&pf->dev_info, sizeof(pf->dev_info));
    pj_ansi_strxcpy(pf->dev_info.name, "Pico I2S Audio",
                    sizeof(pf->dev_info.name));
    pj_ansi_strxcpy(pf->dev_info.driver, "pico",
                    sizeof(pf->dev_info.driver));
    pf->dev_info.input_count = 1;
    pf->dev_info.output_count = 1;
    pf->dev_info.default_samples_per_sec = 8000;
    pf->dev_info.caps = PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING |
                        PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING;

    PJ_LOG(4, (THIS_FILE, "Pico audio device initialized"));
    return PJ_SUCCESS;
}

static pj_status_t pico_factory_destroy(pjmedia_aud_dev_factory *f)
{
    struct pico_audio_factory *pf = (struct pico_audio_factory*)f;
    pj_pool_t *pool = pf->pool;

    pf->pool = NULL;
    pj_pool_release(pool);
    return PJ_SUCCESS;
}

static pj_status_t pico_factory_refresh(pjmedia_aud_dev_factory *f)
{
    PJ_UNUSED_ARG(f);
    return PJ_SUCCESS;
}

static unsigned pico_factory_get_dev_count(pjmedia_aud_dev_factory *f)
{
    PJ_UNUSED_ARG(f);
    return 1;
}

static pj_status_t pico_factory_get_dev_info(pjmedia_aud_dev_factory *f,
                                             unsigned index,
                                             pjmedia_aud_dev_info *info)
{
    struct pico_audio_factory *pf = (struct pico_audio_factory*)f;

    PJ_ASSERT_RETURN(index == 0 && info, PJMEDIA_EAUD_INVDEV);
    pj_memcpy(info, &pf->dev_info, sizeof(*info));
    return PJ_SUCCESS;
}

static pj_status_t pico_factory_default_param(pjmedia_aud_dev_factory *f,
                                              unsigned index,
                                              pjmedia_aud_param *param)
{
    struct pico_audio_factory *pf = (struct pico_audio_factory*)f;

    PJ_ASSERT_RETURN(index == 0 && param, PJMEDIA_EAUD_INVDEV);

    pj_bzero(param, sizeof(*param));
    param->dir = PJMEDIA_DIR_CAPTURE_PLAYBACK;
    param->rec_id = (pjmedia_aud_dev_index)index;
    param->play_id = (pjmedia_aud_dev_index)index;
    param->clock_rate = pf->dev_info.default_samples_per_sec;
    param->channel_count = 1;
    param->samples_per_frame = param->clock_rate / 50; /* 20 ms */
    param->bits_per_sample = 16;
    param->flags = 0;

    return PJ_SUCCESS;
}

static void scale_pcm_vol(pj_int16_t *pcm, unsigned samples, unsigned vol)
{
    pj_int32_t gain;
    unsigned i;

    if (vol >= 100)
        return;
    if (vol == 0) {
        pj_bzero(pcm, samples * sizeof(pj_int16_t));
        return;
    }

    /* Fixed-point Q15 scale factor: round(vol / 100 * 32768) */
    gain = (pj_int32_t)((vol * 32768u + 50u) / 100u);
    for (i = 0; i < samples; ++i)
        pcm[i] = (pj_int16_t)(((pj_int32_t)pcm[i] * gain) >> 15);
}

static int audio_thread_proc(void *arg)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)arg;
    pj_timestamp next_ts, now_ts, freq;
    pj_uint64_t ticks_per_frame = 0;
    pj_status_t status;

    if (strm->hw_ops && strm->hw_ops->start) {
        status = strm->hw_ops->start(strm->hw_ctx);
        if (status != PJ_SUCCESS) {
            PJ_PERROR(1, (THIS_FILE, status, "Pico audio HW start failed"));
            return 0;
        }
    } else {
        pj_get_timestamp_freq(&freq);
        ticks_per_frame = (freq.u64 * strm->frame_msec) / 1000;
        pj_get_timestamp(&next_ts);
    }

    while (!strm->quit) {
        pj_uint32_t ovr_delta = 0, udr_delta = 0;

        if (strm->hw_ops && strm->hw_ops->wait_frame) {
            status = strm->hw_ops->wait_frame(strm->hw_ctx,
                                              strm->rx_buf,
                                              strm->param.samples_per_frame,
                                              100,
                                              &ovr_delta);
            strm->stats.rx_overruns += ovr_delta;
            if (status != PJ_SUCCESS)
                continue;
        } else {
            next_ts.u64 += ticks_per_frame;
            pj_get_timestamp(&now_ts);
            if (next_ts.u64 > now_ts.u64) {
                pj_uint64_t rem = next_ts.u64 - now_ts.u64;
                unsigned sleep_ms = (unsigned)((rem * 1000) / freq.u64);
                if (sleep_ms > 0)
                    pj_thread_sleep(sleep_ms);
            } else if (now_ts.u64 - next_ts.u64 > ticks_per_frame * 4) {
                /* Resync after long pause without bursty catch-up */
                next_ts.u64 = now_ts.u64;
            }
            if (strm->quit)
                break;

            if (strm->param.dir & PJMEDIA_DIR_CAPTURE) {
                if (g_mock_rx_cb) {
                    g_mock_rx_cb(g_mock_ctx, strm->rx_buf,
                                 strm->param.samples_per_frame);
                } else {
                    pj_bzero(strm->rx_buf, strm->frame_bytes);
                }
            }
        }

        if (strm->quit)
            break;

        if ((strm->param.dir & PJMEDIA_DIR_CAPTURE) && strm->rec_cb) {
            pjmedia_frame frame;

            scale_pcm_vol(strm->rx_buf, strm->param.samples_per_frame,
                          strm->input_vol);

            pj_bzero(&frame, sizeof(frame));
            frame.type = PJMEDIA_FRAME_TYPE_AUDIO;
            frame.buf = strm->rx_buf;
            frame.size = strm->frame_bytes;
            frame.timestamp.u64 = strm->rec_ts;

            strm->rec_cb(strm->user_data, &frame);
            strm->rec_ts += strm->param.samples_per_frame;
            ++strm->stats.frames_captured;
        }

        if ((strm->param.dir & PJMEDIA_DIR_PLAYBACK) && strm->play_cb) {
            pjmedia_frame frame;

            pj_bzero(&frame, sizeof(frame));
            frame.type = PJMEDIA_FRAME_TYPE_AUDIO;
            frame.buf = strm->tx_buf;
            frame.size = strm->frame_bytes;
            frame.timestamp.u64 = strm->play_ts;

            status = strm->play_cb(strm->user_data, &frame);
            if (status != PJ_SUCCESS || frame.type != PJMEDIA_FRAME_TYPE_AUDIO ||
                frame.size == 0)
            {
                pj_bzero(strm->tx_buf, strm->frame_bytes);
                ++strm->stats.tx_underruns;
            } else {
                scale_pcm_vol(strm->tx_buf, strm->param.samples_per_frame,
                              strm->output_vol);
            }
            strm->play_ts += strm->param.samples_per_frame;
            ++strm->stats.frames_played;

            if (strm->hw_ops && strm->hw_ops->submit_tx) {
                strm->hw_ops->submit_tx(strm->hw_ctx, strm->tx_buf,
                                        strm->param.samples_per_frame,
                                        &udr_delta);
                strm->stats.tx_underruns += udr_delta;
            } else if (g_mock_tx_cb) {
                g_mock_tx_cb(g_mock_ctx, strm->tx_buf,
                             strm->param.samples_per_frame);
            }
        }
    }

    if (strm->hw_ops && strm->hw_ops->stop)
        strm->hw_ops->stop(strm->hw_ctx);

    return 0;
}

static pj_status_t pico_factory_create_stream(pjmedia_aud_dev_factory *f,
                                              const pjmedia_aud_param *param,
                                              pjmedia_aud_rec_cb rec_cb,
                                              pjmedia_aud_play_cb play_cb,
                                              void *user_data,
                                              pjmedia_aud_stream **p_aud_strm)
{
    struct pico_audio_factory *pf = (struct pico_audio_factory*)f;
    struct pico_audio_stream *strm;
    pj_pool_t *pool;
    pj_status_t status;

    PJ_ASSERT_RETURN(param && p_aud_strm, PJ_EINVAL);
    if (param->bits_per_sample != 16 || param->channel_count != 1 ||
        param->clock_rate == 0 || param->samples_per_frame == 0)
    {
        return PJMEDIA_EAUD_INVOP;
    }

    pool = pj_pool_create(pf->pf, "pico_aud_strm", 1024, 512, NULL);
    if (!pool)
        return PJ_ENOMEM;

    strm = PJ_POOL_ZALLOC_T(pool, struct pico_audio_stream);
    strm->pool = pool;
    strm->base.op = &stream_op;
    pj_memcpy(&strm->param, param, sizeof(*param));
    strm->rec_cb = rec_cb;
    strm->play_cb = play_cb;
    strm->user_data = user_data;
    strm->hw_ops = g_hw_ops;
    strm->hw_ctx = g_hw_user_data;
    strm->output_vol = 100;
    strm->input_vol = 100;

    if (param->flags & PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING) {
        pico_stream_set_cap(&strm->base,
                            PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
                            &param->output_vol);
    }
    if (param->flags & PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING) {
        pico_stream_set_cap(&strm->base,
                            PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING,
                            &param->input_vol);
    }

    strm->frame_bytes = param->samples_per_frame * param->channel_count *
                        (param->bits_per_sample / 8);
    strm->frame_msec = (param->samples_per_frame * 1000) /
                       (param->clock_rate * param->channel_count);
    if (strm->frame_msec == 0)
        strm->frame_msec = 20;

    if (param->dir & PJMEDIA_DIR_CAPTURE) {
        strm->rx_buf = (pj_int16_t*)pj_pool_zalloc(pool, strm->frame_bytes);
        if (!strm->rx_buf) {
            pj_pool_release(pool);
            return PJ_ENOMEM;
        }
    }
    if (param->dir & PJMEDIA_DIR_PLAYBACK) {
        strm->tx_buf = (pj_int16_t*)pj_pool_zalloc(pool, strm->frame_bytes);
        if (!strm->tx_buf) {
            pj_pool_release(pool);
            return PJ_ENOMEM;
        }
    }

    if (strm->hw_ops && strm->hw_ops->open) {
        status = strm->hw_ops->open(strm->hw_ctx,
                                    param->clock_rate,
                                    param->channel_count,
                                    param->samples_per_frame,
                                    param->dir);
        if (status != PJ_SUCCESS) {
            pj_pool_release(pool);
            return status;
        }
        strm->hw_opened = PJ_TRUE;
    }

    *p_aud_strm = &strm->base;
    return PJ_SUCCESS;
}

static pj_status_t pico_stream_get_param(pjmedia_aud_stream *s,
                                         pjmedia_aud_param *param)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)s;
    PJ_ASSERT_RETURN(strm && param, PJ_EINVAL);
    pj_memcpy(param, &strm->param, sizeof(*param));

    if (pico_stream_get_cap(s, PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
                            &param->output_vol) == PJ_SUCCESS)
    {
        param->flags |= PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING;
    }
    if (pico_stream_get_cap(s, PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING,
                            &param->input_vol) == PJ_SUCCESS)
    {
        param->flags |= PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING;
    }

    return PJ_SUCCESS;
}

static pj_status_t pico_stream_get_cap(pjmedia_aud_stream *s,
                                       pjmedia_aud_dev_cap cap,
                                       void *value)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)s;
    PJ_ASSERT_RETURN(strm && value, PJ_EINVAL);

    if (cap == PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING &&
        (strm->param.dir & PJMEDIA_DIR_PLAYBACK))
    {
        *(unsigned*)value = strm->output_vol;
        return PJ_SUCCESS;
    }
    if (cap == PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING &&
        (strm->param.dir & PJMEDIA_DIR_CAPTURE))
    {
        *(unsigned*)value = strm->input_vol;
        return PJ_SUCCESS;
    }
    return PJMEDIA_EAUD_INVCAP;
}

static pj_status_t pico_stream_set_cap(pjmedia_aud_stream *s,
                                       pjmedia_aud_dev_cap cap,
                                       const void *value)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)s;
    unsigned vol;

    PJ_ASSERT_RETURN(strm && value, PJ_EINVAL);

    if (cap == PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING &&
        (strm->param.dir & PJMEDIA_DIR_PLAYBACK))
    {
        vol = *(const unsigned*)value;
        if (vol > 100)
            vol = 100;
        strm->output_vol = vol;
        strm->param.output_vol = vol;
        strm->param.flags |= PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING;
        return PJ_SUCCESS;
    }
    if (cap == PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING &&
        (strm->param.dir & PJMEDIA_DIR_CAPTURE))
    {
        vol = *(const unsigned*)value;
        if (vol > 100)
            vol = 100;
        strm->input_vol = vol;
        strm->param.input_vol = vol;
        strm->param.flags |= PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING;
        return PJ_SUCCESS;
    }
    return PJMEDIA_EAUD_INVCAP;
}

static pj_status_t pico_stream_start(pjmedia_aud_stream *s)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)s;
    pj_status_t status;

    PJ_ASSERT_RETURN(strm, PJ_EINVAL);
    if (strm->running)
        return PJ_SUCCESS;

    strm->quit = PJ_FALSE;
    status = pj_thread_create(strm->pool, "pico_aud", &audio_thread_proc,
                              strm, PJMEDIA_PICO_AUDIO_THREAD_STACK_SIZE,
                              0, &strm->thread);
    if (status != PJ_SUCCESS)
        return status;

    /* Run audio thread above normal application tasks so 20 ms frames aren't
     * starved by SIP parsing, while staying below lwIP tcpip thread.
     */
    {
        int cur = pj_thread_get_prio(strm->thread);
        int max = pj_thread_get_prio_max(strm->thread);
        if (cur >= 0 && cur + 2 < max)
            pj_thread_set_prio(strm->thread, cur + 2);
    }

    strm->running = PJ_TRUE;
    PJ_LOG(4, (THIS_FILE, "Pico audio stream started (%u Hz, %u samples/frame)",
               strm->param.clock_rate, strm->param.samples_per_frame));
    return PJ_SUCCESS;
}

static pj_status_t pico_stream_stop(pjmedia_aud_stream *s)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)s;

    PJ_ASSERT_RETURN(strm, PJ_EINVAL);
    if (!strm->running)
        return PJ_SUCCESS;

    strm->quit = PJ_TRUE;
    if (strm->thread) {
        pj_thread_join(strm->thread);
        pj_thread_destroy(strm->thread);
        strm->thread = NULL;
    }
    strm->running = PJ_FALSE;
    PJ_LOG(4, (THIS_FILE, "Pico audio stream stopped (cap=%u play=%u udr=%u ovr=%u)",
               strm->stats.frames_captured, strm->stats.frames_played,
               strm->stats.tx_underruns, strm->stats.rx_overruns));
    return PJ_SUCCESS;
}

static pj_status_t pico_stream_destroy(pjmedia_aud_stream *s)
{
    struct pico_audio_stream *strm = (struct pico_audio_stream*)s;
    pj_pool_t *pool;

    PJ_ASSERT_RETURN(strm, PJ_EINVAL);
    pico_stream_stop(s);

    if (strm->hw_opened && strm->hw_ops && strm->hw_ops->close) {
        strm->hw_ops->close(strm->hw_ctx);
        strm->hw_opened = PJ_FALSE;
    }

    pool = strm->pool;
    strm->pool = NULL;
    pj_pool_release(pool);
    return PJ_SUCCESS;
}

#endif  /* PJMEDIA_AUDIO_DEV_HAS_PICO_AUDIO */
