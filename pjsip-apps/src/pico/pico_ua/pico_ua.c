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
 * Raspberry Pi Pico W SIP User Agent (pico_ua):
 *
 * Built directly on pjsip + pjsip-ua + pjmedia + pjmedia-audiodev (no
 * pjsua-lib, no TLS, no ICE) so it fits comfortably in RP2040's 264 KB SRAM
 * alongside CYW43 Wi-Fi, lwIP, FreeRTOS, and I2S DMA ping-pong buffers.
 *
 * Features:
 *  - SIP over UDP (RFC 3261) with optional REGISTER + Digest authentication.
 *  - 1 concurrent call (inbound auto-answer or outbound via -c URI).
 *  - G.711 (PCMU/PCMA) 8 kHz bidirectional RTP/RTCP.
 *  - Real audio I/O via pjmedia-audiodev (pico_dev.c):
 *      --audio i2s        RP2040 PIO I2S + DMA (default on PICO_NET=wifi)
 *      --audio mock-tone  1 kHz TX tone + RX energy check (default on sim)
 *      --audio loopback   software PCM loopback through pico_dev.c
 *  - Clean exit after --calls N completed calls or SIP MESSAGE "quit".
 *
 * Usage:
 *   pico_ua [-p PORT] [-r SERVER[:PORT]] [-u USER] [-w PASS]
 *           [-c TARGET_URI] [--audio i2s|mock-tone|loopback]
 *           [--mic-gain DB] [--mic-right] [--spk-pwm GPIO] [--spk-vol PCT]
 *           [--calls N] [--timeout SEC]
 *
 * With --audio i2s, --mic-gain (0 to 48 dB, in 6 dB steps, default 18)
 * amplifies the I2S mic, which suits MEMS mics such as the INMP441 (use 0
 * for a codec's line input), --mic-right takes it from the right slot, and
 * --spk-pwm drives the speaker with PWM on GPIO instead of I2S DOUT.
 * --spk-vol (0 to 100%, default 100) scales speaker playback via
 * PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING.
 */
#include <pjlib.h>
#include <pjlib-util.h>
#include <pjmedia.h>
#include <pjmedia-audiodev/audiodev.h>
#include <pjmedia-audiodev/pico_audio.h>
#include <pjmedia-codec.h>
#include <pjsip.h>
#include <pjsip_ua.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico_app.h"
#include "pico_i2s_hw.h"

#define THIS_FILE       "pico_ua"
#define RTP_PORT        44000
#define AUDIO_CLOCK     8000
#define AUDIO_SPF       160     /* 20 ms @ 8 kHz */
#define MIC_GAIN_DB     18

enum audio_mode {
    AUDIO_I2S,
    AUDIO_MOCK_TONE,
    AUDIO_LOOPBACK
};

/* 8-sample 1 kHz wave at 8 kHz (fixed-point, survives G.711 cleanly) */
static const pj_int16_t tone_1khz[8] = {
    0, 12000, 16000, 12000, 0, -12000, -16000, -12000
};

static struct {
    pj_caching_pool      cp;
    pj_pool_t           *pool;
    pjsip_endpoint      *sip_endpt;
    pjmedia_endpt       *med_endpt;
    pjmedia_transport   *med_tp;
    pjsip_regc          *regc;

    pjsip_inv_session   *inv;
    pjmedia_stream      *stream;
    pjmedia_snd_port    *snd_port;
    pj_pool_t           *call_pool;

    char                 local_ip[64];
    int                  sip_port;
    const char          *registrar;
    const char          *user;
    const char          *pass;
    const char          *call_target;
    enum audio_mode      aud_mode;
    pico_i2s_config      i2s_cfg;
    unsigned             spk_vol;
    unsigned             max_calls;
    unsigned             timeout_sec;

    pj_bool_t            reg_ok;
    pj_bool_t            reg_failed;
    pj_bool_t            quit;
    pj_bool_t            call_cleanup_pending;

    /* Aggregate stats across calls */
    unsigned             calls_completed;
    pj_uint32_t          total_rtp_tx;
    pj_uint32_t          total_rtp_rx;
    pj_uint32_t          total_aud_cap;
    pj_uint32_t          total_aud_play;
    pj_uint32_t          total_aud_udr;
    pj_uint32_t          total_aud_ovr;

    /* Mock-tone / loopback state */
    unsigned             tone_phase;
    pj_int16_t           loop_buf[AUDIO_SPF];
    pj_bool_t            loop_has_data;
    volatile pj_uint32_t tx_nonzero_frames;
} g;

static void mock_rx_cb(void *ctx, pj_int16_t *pcm, unsigned samples)
{
    unsigned i;
    (void)ctx;

    if (g.aud_mode == AUDIO_LOOPBACK) {
        if (g.loop_has_data && samples <= AUDIO_SPF)
            pj_memcpy(pcm, g.loop_buf, samples * sizeof(pj_int16_t));
        else
            pj_bzero(pcm, samples * sizeof(pj_int16_t));
        return;
    }

    for (i = 0; i < samples; ++i) {
        pcm[i] = tone_1khz[g.tone_phase & 7];
        ++g.tone_phase;
    }
}

static void mock_tx_cb(void *ctx, const pj_int16_t *pcm, unsigned samples)
{
    pj_int64_t energy = 0;
    unsigned i;
    (void)ctx;

    if (g.aud_mode == AUDIO_LOOPBACK && samples <= AUDIO_SPF) {
        pj_memcpy(g.loop_buf, pcm, samples * sizeof(pj_int16_t));
        g.loop_has_data = PJ_TRUE;
    }

    for (i = 0; i < samples; ++i) {
        pj_int32_t v = pcm[i];
        energy += (v < 0 ? -v : v);
    }
    if (energy > (pj_int64_t)samples * 800)
        ++g.tx_nonzero_frames;
}

static void stop_call_media(void)
{
    if (g.snd_port) {
        pjmedia_pico_audio_stats st;
        if (pjmedia_pico_audio_get_stats(
                pjmedia_snd_port_get_snd_stream(g.snd_port), &st) == PJ_SUCCESS)
        {
            g.total_aud_cap += st.frames_captured;
            g.total_aud_play += st.frames_played;
            g.total_aud_udr += st.tx_underruns;
            g.total_aud_ovr += st.rx_overruns;
        }
        pjmedia_snd_port_destroy(g.snd_port);
        g.snd_port = NULL;
    }
    if (g.stream) {
        pjmedia_rtcp_stat rstat;
        if (pjmedia_stream_get_stat(g.stream, &rstat) == PJ_SUCCESS) {
            g.total_rtp_tx += rstat.tx.pkt;
            g.total_rtp_rx += rstat.rx.pkt;
        }
        pjmedia_stream_destroy(g.stream);
        g.stream = NULL;
    }
    if (g.med_tp) {
        pjmedia_transport_media_stop(g.med_tp);
    }
    if (g.call_pool) {
        pj_pool_release(g.call_pool);
        g.call_pool = NULL;
    }
    g.loop_has_data = PJ_FALSE;
    pico_net_set_low_latency(0);
}

static pj_status_t create_local_sdp(pj_pool_t *pool, pjmedia_sdp_session **p_sdp)
{
    pjmedia_sock_info skinfo;
    pjmedia_transport_info tpinfo;
    pj_status_t status;

    pjmedia_transport_info_init(&tpinfo);
    pjmedia_transport_get_info(g.med_tp, &tpinfo);
    pj_memcpy(&skinfo, &tpinfo.sock_info, sizeof(skinfo));

    status = pjmedia_endpt_create_sdp(g.med_endpt, pool, 1, &skinfo, p_sdp);
    return status;
}

static void call_on_state_changed(pjsip_inv_session *inv, pjsip_event *e)
{
    PJ_UNUSED_ARG(e);

    if (inv != g.inv)
        return;

    PJ_LOG(3, (THIS_FILE, "Call state -> %s", pjsip_inv_state_name(inv->state)));
    if (inv->state == PJSIP_INV_STATE_DISCONNECTED) {
        g.inv = NULL;
        g.call_cleanup_pending = PJ_TRUE;
        ++g.calls_completed;
        if (g.max_calls > 0 && g.calls_completed >= g.max_calls)
            g.quit = PJ_TRUE;
    }
}

static void call_on_new_session(pjsip_inv_session *inv, pjsip_event *e)
{
    PJ_UNUSED_ARG(inv);
    PJ_UNUSED_ARG(e);
}

static void call_on_media_update(pjsip_inv_session *inv, pj_status_t status)
{
    const pjmedia_sdp_session *local_sdp, *remote_sdp;
    pjmedia_stream_info si;
    pjmedia_port *stream_port;

    if (inv != g.inv || status != PJ_SUCCESS) {
        PJ_LOG(2, (THIS_FILE, "SDP negotiation failed (status=%d)", status));
        return;
    }

    stop_call_media();

    status = pjmedia_sdp_neg_get_active_local(inv->neg, &local_sdp);
    if (status != PJ_SUCCESS)
        return;
    status = pjmedia_sdp_neg_get_active_remote(inv->neg, &remote_sdp);
    if (status != PJ_SUCCESS)
        return;

    status = pjmedia_transport_media_start(g.med_tp, inv->pool_prov,
                                           local_sdp, remote_sdp, 0);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "transport_media_start failed"));
        return;
    }

    status = pjmedia_stream_info_from_sdp(&si, inv->pool_prov, g.med_endpt,
                                          local_sdp, remote_sdp, 0);
    if (status != PJ_SUCCESS || !si.param) {
        PJ_PERROR(1, (THIS_FILE, status, "stream_info_from_sdp failed"));
        return;
    }
    si.param->setting.vad = 0;
    si.jb_max = 200; /* 200 ms (10 x 20 ms G.711 frames) */

    g.call_pool = pj_pool_create(&g.cp.factory, "call_med", 2048, 1024, NULL);
    status = pjmedia_stream_create(g.med_endpt, g.call_pool, &si, g.med_tp,
                                   NULL, &g.stream);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_stream_create failed"));
        stop_call_media();
        return;
    }

    status = pjmedia_stream_get_port(g.stream, &stream_port);
    if (status != PJ_SUCCESS) {
        stop_call_media();
        return;
    }

    /* Connect real Pico audio device (device 0 = pico_dev.c) */
    status = pjmedia_snd_port_create(g.call_pool, 0, 0,
                                     AUDIO_CLOCK, 1, AUDIO_SPF, 16, 0,
                                     &g.snd_port);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_snd_port_create failed"));
        stop_call_media();
        return;
    }

    if (g.spk_vol < 100) {
        status = pjmedia_aud_stream_set_cap(
            pjmedia_snd_port_get_snd_stream(g.snd_port),
            PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
            &g.spk_vol);
        if (status != PJ_SUCCESS) {
            PJ_PERROR(2, (THIS_FILE, status, "set speaker volume failed"));
        }
    }

    status = pjmedia_snd_port_connect(g.snd_port, stream_port);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_snd_port_connect failed"));
        stop_call_media();
        return;
    }

    pico_net_set_low_latency(1);
    status = pjmedia_stream_start(g.stream);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_stream_start failed"));
        stop_call_media();
        return;
    }

    PJ_LOG(3, (THIS_FILE, "Media started (PCMU/PCMA 8 kHz via pico audio)"));
}

static pj_bool_t on_rx_request(pjsip_rx_data *rdata)
{
    pjsip_method *method = &rdata->msg_info.msg->line.req.method;

    if (method->id == PJSIP_OTHER_METHOD &&
        pj_stricmp2(&method->name, "MESSAGE") == 0)
    {
        pjsip_msg_body *body = rdata->msg_info.msg->body;
        if (body && body->data && body->len >= 4 &&
            pj_ansi_strncmp((const char*)body->data, "quit", 4) == 0)
        {
            g.quit = PJ_TRUE;
        }
        pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 200, NULL, NULL, NULL);
        return PJ_TRUE;
    }

    if (method->id != PJSIP_INVITE_METHOD) {
        if (method->id != PJSIP_ACK_METHOD)
            pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 405, NULL, NULL, NULL);
        return PJ_TRUE;
    }

    if (g.inv != NULL) {
        pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 486, NULL, NULL, NULL);
        return PJ_TRUE;
    }

    {
        unsigned options = 0;
        pjsip_dialog *dlg = NULL;
        pjsip_tx_data *tdata = NULL;
        pjmedia_sdp_session *sdp = NULL;
        char contact_buf[96];
        pj_str_t contact;
        pj_status_t status;

        status = pjsip_inv_verify_request(rdata, &options, NULL, NULL,
                                          g.sip_endpt, &tdata);
        if (status != PJ_SUCCESS) {
            if (tdata)
                pjsip_endpt_send_response2(g.sip_endpt, rdata, tdata, NULL, NULL);
            else
                pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 500, NULL, NULL, NULL);
            return PJ_TRUE;
        }

        pj_ansi_snprintf(contact_buf, sizeof(contact_buf),
                         "<sip:%s@%s:%d>", g.user, g.local_ip, g.sip_port);
        contact = pj_str(contact_buf);

        status = pjsip_dlg_create_uas_and_inc_lock(pjsip_ua_instance(), rdata,
                                                   &contact, &dlg);
        if (status != PJ_SUCCESS)
            return PJ_TRUE;

        status = create_local_sdp(dlg->pool, &sdp);
        if (status != PJ_SUCCESS) {
            pjsip_dlg_dec_lock(dlg);
            return PJ_TRUE;
        }

        status = pjsip_inv_create_uas(dlg, rdata, sdp, 0, &g.inv);
        pjsip_dlg_dec_lock(dlg);
        if (status != PJ_SUCCESS)
            return PJ_TRUE;

        /* Answer with 180 then 200 OK */
        if (pjsip_inv_initial_answer(g.inv, rdata, 180, NULL, NULL, &tdata) == PJ_SUCCESS)
            pjsip_inv_send_msg(g.inv, tdata);
        if (pjsip_inv_answer(g.inv, 200, NULL, NULL, &tdata) == PJ_SUCCESS)
            pjsip_inv_send_msg(g.inv, tdata);
    }

    return PJ_TRUE;
}

static pjsip_module mod_pico_ua = {
    NULL, NULL,
    { "mod-pico-ua", 11 },
    -1,
    PJSIP_MOD_PRIORITY_APPLICATION,
    NULL, NULL, NULL, NULL,
    &on_rx_request,
    NULL, NULL, NULL, NULL
};

static void regc_cb(struct pjsip_regc_cbparam *param)
{
    if (param->status != PJ_SUCCESS || param->code >= 300) {
        PJ_LOG(2, (THIS_FILE, "REGISTER failed: status=%d code=%d",
                   param->status, param->code));
        g.reg_failed = PJ_TRUE;
    } else if (param->code >= 200 && param->code < 300) {
        PJ_LOG(3, (THIS_FILE, "REGISTER succeeded (%d, expires=%d)",
                   param->code, param->expiration));
        g.reg_ok = PJ_TRUE;
    }
}

static pj_status_t start_registration(void)
{
    char srv_uri[128], aor_uri[128], contact_uri[128];
    pj_str_t srv, aor, contact;
    pjsip_tx_data *tdata;
    pj_status_t status;

    status = pjsip_regc_create(g.sip_endpt, NULL, &regc_cb, &g.regc);
    if (status != PJ_SUCCESS)
        return status;

    pj_ansi_snprintf(srv_uri, sizeof(srv_uri), "sip:%s", g.registrar);
    pj_ansi_snprintf(aor_uri, sizeof(aor_uri), "sip:%s@%s", g.user, g.registrar);
    pj_ansi_snprintf(contact_uri, sizeof(contact_uri), "<sip:%s@%s:%d>",
                     g.user, g.local_ip, g.sip_port);
    srv = pj_str(srv_uri);
    aor = pj_str(aor_uri);
    contact = pj_str(contact_uri);

    status = pjsip_regc_init(g.regc, &srv, &aor, &aor, 1, &contact, 300);
    if (status != PJ_SUCCESS)
        return status;

    if (g.pass && *g.pass) {
        pjsip_cred_info cred;
        pj_bzero(&cred, sizeof(cred));
        cred.realm = pj_str("*");
        cred.scheme = pj_str("digest");
        cred.username = pj_str((char*)g.user);
        cred.data_type = PJSIP_CRED_DATA_PLAIN_PASSWD;
        cred.data = pj_str((char*)g.pass);
        pjsip_regc_set_credentials(g.regc, 1, &cred);
    }

    status = pjsip_regc_register(g.regc, PJ_TRUE, &tdata);
    if (status != PJ_SUCCESS)
        return status;

    return pjsip_regc_send(g.regc, tdata);
}

static pj_status_t make_outbound_call(const char *target)
{
    char local_uri_buf[128];
    pj_str_t local_uri, remote_uri;
    pjsip_dialog *dlg = NULL;
    pjmedia_sdp_session *sdp = NULL;
    pjsip_tx_data *tdata = NULL;
    pj_status_t status;

    pj_ansi_snprintf(local_uri_buf, sizeof(local_uri_buf),
                     "<sip:%s@%s:%d>", g.user, g.local_ip, g.sip_port);
    local_uri = pj_str(local_uri_buf);
    remote_uri = pj_str((char*)target);

    status = pjsip_dlg_create_uac(pjsip_ua_instance(), &local_uri, &local_uri,
                                  &remote_uri, &remote_uri, &dlg);
    if (status != PJ_SUCCESS)
        return status;

    status = create_local_sdp(dlg->pool, &sdp);
    if (status != PJ_SUCCESS)
        return status;

    status = pjsip_inv_create_uac(dlg, sdp, 0, &g.inv);
    if (status != PJ_SUCCESS)
        return status;

    status = pjsip_inv_invite(g.inv, &tdata);
    if (status != PJ_SUCCESS)
        return status;

    return pjsip_inv_send_msg(g.inv, tdata);
}

static void set_mic_gain(int db)
{
    if (db < 0)
        db = 0;
    else if (db > 48)
        db = 48;
    g.i2s_cfg.rx_shift = 16 - (unsigned)db / 6;
}

static void parse_args(int argc, char *argv[])
{
    int i;
    pico_i2s_config_default(&g.i2s_cfg);
    set_mic_gain(MIC_GAIN_DB);
    g.spk_vol = 100;
    g.sip_port = 5060;
    g.user = "pico";
    g.pass = "";
    g.max_calls = 0;
    g.timeout_sec = 0;
#if PICO_NET_WIFI
    g.aud_mode = AUDIO_I2S;
#else
    g.aud_mode = AUDIO_MOCK_TONE;
#endif

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            g.sip_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            g.registrar = argv[++i];
        } else if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) {
            g.user = argv[++i];
        } else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) {
            g.pass = argv[++i];
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            g.call_target = argv[++i];
        } else if (strcmp(argv[i], "--calls") == 0 && i + 1 < argc) {
            g.max_calls = (unsigned)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            g.timeout_sec = (unsigned)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--audio") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "i2s") == 0) g.aud_mode = AUDIO_I2S;
            else if (strcmp(m, "loopback") == 0) g.aud_mode = AUDIO_LOOPBACK;
            else g.aud_mode = AUDIO_MOCK_TONE;
        } else if (strcmp(argv[i], "--mic-gain") == 0 && i + 1 < argc) {
            set_mic_gain(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--mic-right") == 0) {
            g.i2s_cfg.rx_right = PJ_TRUE;
        } else if (strcmp(argv[i], "--spk-pwm") == 0 && i + 1 < argc) {
            g.i2s_cfg.pwm_pin = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--spk-vol") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v < 0) v = 0;
            else if (v > 100) v = 100;
            g.spk_vol = (unsigned)v;
        }
    }
}

int app_main(int argc, char *argv[])
{
    pj_sockaddr host_addr;
    pjsip_inv_callback inv_cb;
    pj_str_t local_str;
    pj_time_val start_tv, now_tv;
    pj_bool_t outbound_started = PJ_FALSE;
    pj_status_t status;
    int rc = 0;

    pj_bzero(&g, sizeof(g));
    parse_args(argc, argv);

    pj_log_set_level(3);
    status = pj_init();
    if (status != PJ_SUCCESS) return 1;
    status = pjlib_util_init();
    if (status != PJ_SUCCESS) { rc = 2; goto done; }

    /* Zero caching capacity returns freed call pools to heap immediately */
    pj_caching_pool_init(&g.cp, &pj_pool_factory_default_policy, 0);
    g.pool = pj_pool_create(&g.cp.factory, "pico_ua", 2048, 1024, NULL);

    if (g.aud_mode == AUDIO_I2S) {
        pico_i2s_hw_register(&g.i2s_cfg);
        pjmedia_pico_audio_set_mock_io(NULL, NULL, NULL);
    } else {
        pico_i2s_hw_unregister();
        pjmedia_pico_audio_set_mock_io(mock_rx_cb, mock_tx_cb, NULL);
    }

    status = pj_gethostip(pj_AF_INET(), &host_addr);
    if (status != PJ_SUCCESS) { rc = 3; goto done; }
    pj_sockaddr_print(&host_addr, g.local_ip, sizeof(g.local_ip), 0);
    PJ_LOG(3, (THIS_FILE, "Local SIP endpoint %s:%d (audio=%s)",
               g.local_ip, g.sip_port,
               g.aud_mode == AUDIO_I2S ? "i2s" :
               g.aud_mode == AUDIO_LOOPBACK ? "loopback" : "mock-tone"));

    status = pjsip_endpt_create(&g.cp.factory, g.local_ip, &g.sip_endpt);
    if (status != PJ_SUCCESS) { rc = 4; goto done; }

    status = pjsip_tsx_layer_init_module(g.sip_endpt);
    if (status != PJ_SUCCESS) { rc = 5; goto done; }
    status = pjsip_ua_init_module(g.sip_endpt, NULL);
    if (status != PJ_SUCCESS) { rc = 6; goto done; }

    pj_bzero(&inv_cb, sizeof(inv_cb));
    inv_cb.on_state_changed = &call_on_state_changed;
    inv_cb.on_new_session = &call_on_new_session;
    inv_cb.on_media_update = &call_on_media_update;
    status = pjsip_inv_usage_init(g.sip_endpt, &inv_cb);
    if (status != PJ_SUCCESS) { rc = 7; goto done; }
    status = pjsip_100rel_init_module(g.sip_endpt);
    if (status != PJ_SUCCESS) { rc = 7; goto done; }

    status = pjsip_endpt_register_module(g.sip_endpt, &mod_pico_ua);
    if (status != PJ_SUCCESS) { rc = 8; goto done; }

    {
        pj_sockaddr_in addr;
        pj_bzero(&addr, sizeof(addr));
        addr.sin_family = pj_AF_INET();
        addr.sin_port = pj_htons((pj_uint16_t)g.sip_port);
        status = pjsip_udp_transport_start(g.sip_endpt, &addr, NULL, 1, NULL);
        if (status != PJ_SUCCESS) { rc = 9; goto done; }
    }

    status = pjmedia_event_mgr_create(g.pool, 0, NULL);
    if (status != PJ_SUCCESS) { rc = 10; goto done; }

    /* Single-threaded media ioqueue (polled in main loop to save a task stack) */
    status = pjmedia_endpt_create(&g.cp.factory,
                                  pjsip_endpt_get_ioqueue(g.sip_endpt),
                                  0, &g.med_endpt);
    if (status != PJ_SUCCESS) { rc = 11; goto done; }

    status = pjmedia_codec_g711_init(g.med_endpt);
    if (status != PJ_SUCCESS) { rc = 12; goto done; }

    local_str = pj_str(g.local_ip);
    status = pjmedia_transport_udp_create3(g.med_endpt, pj_AF_INET(), "rtp",
                                           &local_str, RTP_PORT, 0, &g.med_tp);
    if (status != PJ_SUCCESS) { rc = 13; goto done; }

    status = pjmedia_transport_media_create(g.med_tp, g.pool, 0, NULL, 0);
    if (status != PJ_SUCCESS) { rc = 14; goto done; }

    if (g.registrar) {
        status = start_registration();
        if (status != PJ_SUCCESS) { rc = 15; goto done; }
    }

    pj_gettimeofday(&start_tv);

    while (!g.quit) {
        pj_time_val delay = { 0, 50 };
        pjsip_endpt_handle_events(g.sip_endpt, &delay);

        if (g.call_cleanup_pending) {
            stop_call_media();
            g.call_cleanup_pending = PJ_FALSE;
        }

        if (g.call_target && !outbound_started &&
            (!g.registrar || g.reg_ok))
        {
            outbound_started = PJ_TRUE;
            status = make_outbound_call(g.call_target);
            if (status != PJ_SUCCESS) {
                PJ_PERROR(1, (THIS_FILE, status, "Outbound call failed"));
                rc = 16;
                break;
            }
        }

        if (g.reg_failed) {
            rc = 17;
            break;
        }

        if (g.timeout_sec > 0) {
            pj_gettimeofday(&now_tv);
            if ((unsigned)(now_tv.sec - start_tv.sec) >= g.timeout_sec) {
                PJ_LOG(2, (THIS_FILE, "Timeout reached (%us)", g.timeout_sec));
                rc = 18;
                break;
            }
        }
    }

    /* Cleanly terminate any active call */
    if (g.inv) {
        pjsip_tx_data *tdata = NULL;
        if (pjsip_inv_end_session(g.inv, 603, NULL, &tdata) == PJ_SUCCESS && tdata)
            pjsip_inv_send_msg(g.inv, tdata);
    }
    stop_call_media();

    /* Flush final SIP messages (e.g. 200 OK to BYE) */
    {
        int i;
        for (i = 0; i < 6; ++i) {
            pj_time_val d = { 0, 20 };
            pjsip_endpt_handle_events(g.sip_endpt, &d);
        }
    }

    printf("PICO-CALL-STATS: reg_ok=%d calls=%u rtp_tx=%u rtp_rx=%u "
           "aud_cap=%u aud_play=%u aud_tx_nonzero=%u aud_udr=%u aud_ovr=%u\n",
           g.reg_ok ? 1 : 0, g.calls_completed,
           g.total_rtp_tx, g.total_rtp_rx,
           g.total_aud_cap, g.total_aud_play,
           (unsigned)g.tx_nonzero_frames,
           g.total_aud_udr, g.total_aud_ovr);
    fflush(stdout);

done:
    if (g.regc)
        pjsip_regc_destroy(g.regc);
    if (g.med_tp)
        pjmedia_transport_close(g.med_tp);
    if (g.med_endpt)
        pjmedia_endpt_destroy(g.med_endpt);
    if (pjmedia_event_mgr_instance())
        pjmedia_event_mgr_destroy(NULL);
    if (g.sip_endpt)
        pjsip_endpt_destroy(g.sip_endpt);
    if (g.pool)
        pj_pool_release(g.pool);
    pj_caching_pool_destroy(&g.cp);
    pj_shutdown();
    return rc;
}
