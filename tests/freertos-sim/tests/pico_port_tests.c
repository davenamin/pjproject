/*
 * Autonomous verification suite for Pico W / FreeRTOS + lwIP port components:
 *  1. lwIP interface & route discovery (pj_gethostip, pj_enum_ip_interface,
 *     pj_enum_ip_route)
 *  2. FreeRTOS TLS slot reuse generation safety
 *  3. FreeRTOS manual-reset & pulse pj_event_t multi-thread concurrency
 *  4. pjmedia-audiodev Pico backend (pico_dev.c) end-to-end audio test:
 *     RX mock waveform -> pjmedia_snd_port -> G.711 RTP -> UDP loopback ->
 *     jitter buffer -> G.711 decode -> pjmedia_snd_port -> TX mock sink
 */
#include <pjlib.h>
#include <pjlib-util.h>
#include <pjmedia.h>
#include <pjmedia-audiodev/audiodev.h>
#include <pjmedia-audiodev/pico_audio.h>
#include <pjmedia-codec.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define THIS_FILE   "pico_port_tests"

/* -------------------------------------------------------------------------
 * 1. lwIP IP interface & route discovery
 * ------------------------------------------------------------------------- */
static int test_ip_discovery(void)
{
    pj_sockaddr hostip, ifs[4];
    pj_ip_route_entry routes[4];
    unsigned cnt;
    char buf[64];
    pj_status_t status;

    status = pj_gethostip(pj_AF_INET(), &hostip);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pj_gethostip failed"));
        return -10;
    }
    pj_sockaddr_print(&hostip, buf, sizeof(buf), 0);
    PJ_LOG(3, (THIS_FILE, "pj_gethostip -> %s", buf));
    if (strcmp(buf, "10.0.2.15") != 0) {
        PJ_LOG(1, (THIS_FILE, "Expected 10.0.2.15, got %s", buf));
        return -11;
    }

    cnt = PJ_ARRAY_SIZE(ifs);
    status = pj_enum_ip_interface(pj_AF_INET(), &cnt, ifs);
    if (status != PJ_SUCCESS || cnt < 1) {
        PJ_PERROR(1, (THIS_FILE, status, "pj_enum_ip_interface failed (cnt=%u)", cnt));
        return -12;
    }
    pj_sockaddr_print(&ifs[0], buf, sizeof(buf), 0);
    if (strcmp(buf, "10.0.2.15") != 0) {
        PJ_LOG(1, (THIS_FILE, "Expected enum[0]=10.0.2.15, got %s", buf));
        return -13;
    }

    cnt = PJ_ARRAY_SIZE(routes);
    status = pj_enum_ip_route(&cnt, routes);
    if (status != PJ_SUCCESS || cnt < 1) {
        PJ_PERROR(1, (THIS_FILE, status, "pj_enum_ip_route failed (cnt=%u)", cnt));
        return -14;
    }

    PJ_LOG(3, (THIS_FILE, "[PASS] test_ip_discovery"));
    return 0;
}

/* -------------------------------------------------------------------------
 * 2. TLS slot reuse generation safety
 * ------------------------------------------------------------------------- */
static int test_tls_reuse(void)
{
    long k1 = -1, k2 = -1;
    int sentinel = 42;
    pj_status_t status;

    status = pj_thread_local_alloc(&k1);
    if (status != PJ_SUCCESS)
        return -20;
    status = pj_thread_local_set(k1, &sentinel);
    if (status != PJ_SUCCESS || pj_thread_local_get(k1) != &sentinel)
        return -21;

    pj_thread_local_free(k1);

    status = pj_thread_local_alloc(&k2);
    if (status != PJ_SUCCESS)
        return -22;
    /* Reallocated slot must read NULL, never the stale sentinel pointer */
    if (pj_thread_local_get(k2) != NULL) {
        PJ_LOG(1, (THIS_FILE, "TLS slot reuse leaked stale value!"));
        return -23;
    }
    pj_thread_local_free(k2);

    PJ_LOG(3, (THIS_FILE, "[PASS] test_tls_reuse"));
    return 0;
}

/* -------------------------------------------------------------------------
 * 3. Manual-reset and pulse pj_event_t multi-thread test
 * ------------------------------------------------------------------------- */
struct event_test_ctx {
    pj_event_t *ev;
    pj_atomic_t *woke;
    pj_atomic_t *ready;
};

static int event_waiter_proc(void *arg)
{
    struct event_test_ctx *ctx = (struct event_test_ctx*)arg;
    pj_atomic_inc(ctx->ready);
    if (pj_event_timedwait(ctx->ev, 2000) == PJ_SUCCESS)
        pj_atomic_inc(ctx->woke);
    return 0;
}

static int test_manual_reset_event(pj_pool_t *pool)
{
    struct event_test_ctx ctx;
    pj_thread_t *thr[3];
    int i;
    pj_status_t status;

    status = pj_event_create(pool, "mrev", PJ_TRUE, PJ_FALSE, &ctx.ev);
    if (status != PJ_SUCCESS)
        return -30;
    pj_atomic_create(pool, 0, &ctx.woke);
    pj_atomic_create(pool, 0, &ctx.ready);

    for (i = 0; i < 3; ++i) {
        status = pj_thread_create(pool, "evw", event_waiter_proc, &ctx, 4096, 0, &thr[i]);
        if (status != PJ_SUCCESS)
            return -31;
    }
    while (pj_atomic_get(ctx.ready) < 3)
        pj_thread_sleep(5);
    pj_thread_sleep(20);

    /* Pulse should wake all 3 waiting threads and leave event unsignaled */
    pj_event_pulse(ctx.ev);

    for (i = 0; i < 3; ++i) {
        pj_thread_join(thr[i]);
        pj_thread_destroy(thr[i]);
    }
    if (pj_atomic_get(ctx.woke) != 3) {
        PJ_LOG(1, (THIS_FILE, "Expected 3 woken waiters, got %ld",
                   pj_atomic_get(ctx.woke)));
        return -32;
    }
    /* New waiter after pulse must NOT wake */
    if (pj_event_trywait(ctx.ev) == PJ_SUCCESS) {
        PJ_LOG(1, (THIS_FILE, "Event remained signaled after pulse!"));
        return -33;
    }

    /* Set then immediate reset must not leave stale signal for subsequent waiter */
    pj_event_set(ctx.ev);
    if (pj_event_trywait(ctx.ev) != PJ_SUCCESS)
        return -34;
    pj_event_reset(ctx.ev);
    if (pj_event_trywait(ctx.ev) == PJ_SUCCESS)
        return -35;

    pj_event_destroy(ctx.ev);
    pj_atomic_destroy(ctx.woke);
    pj_atomic_destroy(ctx.ready);

    PJ_LOG(3, (THIS_FILE, "[PASS] test_manual_reset_event"));
    return 0;
}

/* -------------------------------------------------------------------------
 * 4. End-to-end Pico audio device + G.711 RTP UDP loopback test
 * ------------------------------------------------------------------------- */
/* 8-sample period at 8 kHz = 1000 Hz square/step wave (exact fixed-point,
 * zero float required, survives G.711 mu-law quantization cleanly).
 */
static const pj_int16_t tone_1khz[8] = {
    0, 12000, 16000, 12000, 0, -12000, -16000, -12000
};

struct mock_audio_state {
    unsigned rx_phase;
    volatile unsigned rx_frames;
    volatile unsigned tx_frames;
    volatile unsigned tx_nonzero_frames;
    volatile pj_int64_t tx_energy;
};

static void mock_rx_cb(void *ctx, pj_int16_t *pcm, unsigned samples)
{
    struct mock_audio_state *st = (struct mock_audio_state*)ctx;
    unsigned i;
    for (i = 0; i < samples; ++i) {
        pcm[i] = tone_1khz[st->rx_phase & 7];
        ++st->rx_phase;
    }
    ++st->rx_frames;
}

static void mock_tx_cb(void *ctx, const pj_int16_t *pcm, unsigned samples)
{
    struct mock_audio_state *st = (struct mock_audio_state*)ctx;
    pj_int64_t e = 0;
    unsigned i;
    for (i = 0; i < samples; ++i) {
        pj_int32_t v = pcm[i];
        e += (v < 0 ? -v : v);
    }
    if (e > (pj_int64_t)samples * 1000)
        ++st->tx_nonzero_frames;
    st->tx_energy += e;
    ++st->tx_frames;
}

static int test_pico_audiodev_rtp_loopback(pj_caching_pool *cp)
{
    pj_pool_t *pool;
    pjmedia_endpt *med_endpt = NULL;
    pjmedia_transport *tp = NULL;
    pjmedia_transport_info tp_info;
    pjmedia_stream_info si;
    pjmedia_stream *stream = NULL;
    pjmedia_port *stream_port = NULL;
    pjmedia_snd_port *snd_port = NULL;
    pjmedia_aud_dev_info dev_info;
    pjmedia_pico_audio_stats aud_stats;
    struct mock_audio_state ast;
    pj_str_t lo = pj_str("127.0.0.1");
    pj_status_t status;
    int rc = 0;

    pj_bzero(&ast, sizeof(ast));
    pjmedia_pico_audio_set_hw_ops(NULL, NULL);
    pjmedia_pico_audio_set_mock_io(mock_rx_cb, mock_tx_cb, &ast);

    pool = pj_pool_create(&cp->factory, "audtest", 4096, 2048, NULL);
    status = pjmedia_event_mgr_create(pool, 0, NULL);
    if (status != PJ_SUCCESS) { rc = -39; goto done; }

    status = pjmedia_endpt_create(&cp->factory, NULL, 1, &med_endpt);
    if (status != PJ_SUCCESS) { rc = -40; goto done; }

    status = pjmedia_codec_g711_init(med_endpt);
    if (status != PJ_SUCCESS) { rc = -41; goto done; }

    /* Verify device 0 is our Pico audio backend */
    status = pjmedia_aud_dev_get_info(0, &dev_info);
    if (status != PJ_SUCCESS || strcmp(dev_info.driver, "pico") != 0) {
        PJ_LOG(1, (THIS_FILE, "Expected device 0 driver 'pico', got '%s'",
                   status == PJ_SUCCESS ? dev_info.driver : "<err>"));
        rc = -42;
        goto done;
    }

    /* Create UDP RTP transport bound to loopback, pointing to itself */
    status = pjmedia_transport_udp_create3(med_endpt, pj_AF_INET(), "rtp",
                                           &lo, 40000, 0, &tp);
    if (status != PJ_SUCCESS) { rc = -43; goto done; }

    status = pjmedia_transport_media_create(tp, pool, 0, NULL, 0);
    if (status != PJ_SUCCESS) { rc = -431; goto done; }

    status = pjmedia_transport_media_start(tp, 0, 0, 0, 0);
    if (status != PJ_SUCCESS) { rc = -432; goto done; }

    pjmedia_transport_info_init(&tp_info);
    pjmedia_transport_get_info(tp, &tp_info);

    pj_bzero(&si, sizeof(si));
    si.type = PJMEDIA_TYPE_AUDIO;
    si.dir = PJMEDIA_DIR_ENCODING_DECODING;
    si.proto = PJMEDIA_TP_PROTO_RTP_AVP;
    si.tx_pt = 0; /* PCMU */
    si.rx_pt = 0;
    si.fmt.type = PJMEDIA_TYPE_AUDIO;
    si.fmt.pt = 0;
    si.fmt.encoding_name = pj_str("PCMU");
    si.fmt.clock_rate = 8000;
    si.fmt.channel_cnt = 1;
    si.param = PJ_POOL_ZALLOC_T(pool, pjmedia_codec_param);
    pjmedia_codec_mgr_get_default_param(pjmedia_endpt_get_codec_mgr(med_endpt),
                                        &si.fmt, si.param);
    si.param->setting.vad = 0;
    pj_sockaddr_cp(&si.rem_addr, &tp_info.sock_info.rtp_addr_name);
    pj_sockaddr_cp(&si.rem_rtcp, &tp_info.sock_info.rtcp_addr_name);

    status = pjmedia_stream_create(med_endpt, pool, &si, tp, NULL, &stream);
    if (status != PJ_SUCCESS) { rc = -44; goto done; }

    status = pjmedia_stream_get_port(stream, &stream_port);
    if (status != PJ_SUCCESS) { rc = -45; goto done; }

    status = pjmedia_snd_port_create(pool, 0, 0, 8000, 1, 160, 16, 0, &snd_port);
    if (status != PJ_SUCCESS) { rc = -46; goto done; }

    status = pjmedia_snd_port_connect(snd_port, stream_port);
    if (status != PJ_SUCCESS) { rc = -47; goto done; }

    status = pjmedia_stream_start(stream);
    if (status != PJ_SUCCESS) { rc = -48; goto done; }

    /* Let ~25 frames (500 ms) flow through audio -> G.711 -> RTP -> UDP -> G.711 -> audio */
    pj_thread_sleep(600);

    {
        pjmedia_rtcp_stat rstat;
        pjmedia_stream_get_stat(stream, &rstat);
        pjmedia_pico_audio_get_stats(pjmedia_snd_port_get_snd_stream(snd_port),
                                     &aud_stats);
        PJ_LOG(3, (THIS_FILE,
                   "Pico audio RTP loopback: cap=%u play=%u rtp_tx=%u rtp_rx=%u "
                   "nonzero_tx=%u udr=%u ovr=%u",
                   aud_stats.frames_captured, aud_stats.frames_played,
                   rstat.tx.pkt, rstat.rx.pkt,
                   ast.tx_nonzero_frames, aud_stats.tx_underruns,
                   aud_stats.rx_overruns));
    }

    if (aud_stats.frames_captured < 15 || aud_stats.frames_played < 15 ||
        ast.tx_nonzero_frames < 10)
    {
        PJ_LOG(1, (THIS_FILE, "Insufficient audio frames looped back!"));
        rc = -49;
    }

done:
    if (snd_port)
        pjmedia_snd_port_destroy(snd_port);
    if (stream)
        pjmedia_stream_destroy(stream);
    if (tp)
        pjmedia_transport_close(tp);
    if (med_endpt)
        pjmedia_endpt_destroy(med_endpt);
    if (pjmedia_event_mgr_instance())
        pjmedia_event_mgr_destroy(NULL);
    if (pool)
        pj_pool_release(pool);
    pjmedia_pico_audio_set_mock_io(NULL, NULL, NULL);

    if (rc == 0)
        PJ_LOG(3, (THIS_FILE, "[PASS] test_pico_audiodev_rtp_loopback"));
    return rc;
}

typedef struct vol_test_state {
    volatile pj_int32_t max_rec_abs;
    volatile pj_int32_t max_play_abs;
    volatile unsigned   rec_frames;
    volatile unsigned   play_frames;
} vol_test_state;

static void vol_mock_rx(void *ctx, pj_int16_t *pcm, unsigned samples)
{
    unsigned i;
    PJ_UNUSED_ARG(ctx);
    for (i = 0; i < samples; ++i)
        pcm[i] = 20000;
}

static void vol_mock_tx(void *ctx, const pj_int16_t *pcm, unsigned samples)
{
    vol_test_state *st = (vol_test_state*)ctx;
    pj_int32_t peak = 0;
    unsigned i;
    for (i = 0; i < samples; ++i) {
        pj_int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak)
            peak = v;
    }
    st->max_play_abs = peak;
    ++st->play_frames;
}

static pj_status_t vol_rec_cb(void *user_data, pjmedia_frame *frame)
{
    vol_test_state *st = (vol_test_state*)user_data;
    const pj_int16_t *pcm = (const pj_int16_t*)frame->buf;
    unsigned samples = (unsigned)(frame->size / sizeof(pj_int16_t));
    pj_int32_t peak = 0;
    unsigned i;

    for (i = 0; i < samples; ++i) {
        pj_int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak)
            peak = v;
    }
    st->max_rec_abs = peak;
    ++st->rec_frames;
    return PJ_SUCCESS;
}

static pj_status_t vol_play_cb(void *user_data, pjmedia_frame *frame)
{
    pj_int16_t *pcm = (pj_int16_t*)frame->buf;
    unsigned samples = (unsigned)(frame->size / sizeof(pj_int16_t));
    unsigned i;

    PJ_UNUSED_ARG(user_data);
    for (i = 0; i < samples; ++i)
        pcm[i] = 16000;
    frame->type = PJMEDIA_FRAME_TYPE_AUDIO;
    return PJ_SUCCESS;
}

static int test_pico_audiodev_volume(pj_caching_pool *cp)
{
    pjmedia_aud_dev_info info;
    pjmedia_aud_param param, got_param;
    pjmedia_aud_stream *strm = NULL;
    vol_test_state vst;
    unsigned vol = 0, got = 0;
    pj_status_t status;
    int rc = 0;

    pj_bzero(&vst, sizeof(vst));
    status = pjmedia_aud_subsys_init(&cp->factory);
    if (status != PJ_SUCCESS)
        return -50;

    status = pjmedia_aud_dev_get_info(0, &info);
    if (status != PJ_SUCCESS ||
        !(info.caps & PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING) ||
        !(info.caps & PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING))
    {
        rc = -51;
        goto done;
    }

    pjmedia_pico_audio_set_mock_io(vol_mock_rx, vol_mock_tx, &vst);

    status = pjmedia_aud_dev_default_param(0, &param);
    if (status != PJ_SUCCESS) { rc = -52; goto done; }

    param.flags |= PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING |
                   PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING;
    param.output_vol = 50;
    param.input_vol = 25;

    status = pjmedia_aud_stream_create(&param, vol_rec_cb, vol_play_cb,
                                       &vst, &strm);
    if (status != PJ_SUCCESS) { rc = -53; goto done; }

    status = pjmedia_aud_stream_get_param(strm, &got_param);
    if (status != PJ_SUCCESS || got_param.output_vol != 50 ||
        got_param.input_vol != 25)
    {
        rc = -54;
        goto done;
    }

    status = pjmedia_aud_stream_start(strm);
    if (status != PJ_SUCCESS) { rc = -55; goto done; }

    pj_thread_sleep(100);
    /* Expect ~50% of 16000 (=8000) on playback and ~25% of 20000 (=5000) on capture */
    if (vst.play_frames < 2 || vst.rec_frames < 2 ||
        vst.max_play_abs < 7900 || vst.max_play_abs > 8100 ||
        vst.max_rec_abs < 4900 || vst.max_rec_abs > 5100)
    {
        PJ_LOG(1, (THIS_FILE, "Unexpected scaled levels: play=%d rec=%d",
                   vst.max_play_abs, vst.max_rec_abs));
        rc = -56;
        goto done;
    }

    /* Live mute (0%) + clamping (>100 -> 100) */
    vol = 0;
    status = pjmedia_aud_stream_set_cap(
        strm, PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING, &vol);
    if (status != PJ_SUCCESS) { rc = -57; goto done; }

    vol = 150;
    status = pjmedia_aud_stream_set_cap(
        strm, PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING, &vol);
    if (status != PJ_SUCCESS) { rc = -58; goto done; }

    pjmedia_aud_stream_get_cap(strm, PJMEDIA_AUD_DEV_CAP_INPUT_VOLUME_SETTING,
                               &got);
    if (got != 100) { rc = -59; goto done; }

    pj_thread_sleep(100);
    if (vst.max_play_abs != 0 || vst.max_rec_abs != 20000) {
        PJ_LOG(1, (THIS_FILE, "Unexpected muted/full levels: play=%d rec=%d",
                   vst.max_play_abs, vst.max_rec_abs));
        rc = -60;
        goto done;
    }

done:
    if (strm) {
        pjmedia_aud_stream_stop(strm);
        pjmedia_aud_stream_destroy(strm);
    }
    pjmedia_pico_audio_set_mock_io(NULL, NULL, NULL);
    pjmedia_aud_subsys_shutdown();

    if (rc == 0)
        PJ_LOG(3, (THIS_FILE, "[PASS] test_pico_audiodev_volume"));
    return rc;
}

int app_main(int argc, char *argv[])
{
    pj_caching_pool cp;
    pj_pool_t *pool;
    int rc;

    PJ_UNUSED_ARG(argc);
    PJ_UNUSED_ARG(argv);

    pj_log_set_level(3);
    if (pj_init() != PJ_SUCCESS)
        return 1;
    if (pjlib_util_init() != PJ_SUCCESS)
        return 2;

    pj_caching_pool_init(&cp, &pj_pool_factory_default_policy, 0);
    pool = pj_pool_create(&cp.factory, "tests", 4096, 2048, NULL);

    rc = test_ip_discovery();
    if (rc == 0) rc = test_tls_reuse();
    if (rc == 0) rc = test_manual_reset_event(pool);
    if (rc == 0) rc = test_pico_audiodev_rtp_loopback(&cp);
    if (rc == 0) rc = test_pico_audiodev_volume(&cp);

    pj_pool_release(pool);
    pj_caching_pool_destroy(&cp);
    pj_shutdown();

    printf("pico_port_tests result: %d\n", rc);
    return rc == 0 ? 0 : 1;
}
