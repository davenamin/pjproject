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
 * Raspberry Pi Pico W Toy Phone Firmware:
 *
 *  - Auto-STA / AP fallback: searches for TOY_WIFI_SSID on boot (with random
 *    jitter) and hosts it with a built-in DHCP server if not found.
 *  - Serverless UDP peer discovery (port 5061) advertising IDLE / BUSY state.
 *  - Ring-All ("house extension") SIP calling: pressing CALL rings all idle
 *    peers; the first phone to press CALL answers 1-on-1 (G.711 PCMU/PCMA
 *    over INMP441 + MAX98357A I2S) and all other ringing legs are CANCELed.
 *  - Physical controls: 1 CALL button (GP13) + optional VOL+/VOL- (GP15/GP16)
 *    + 1 or 2 WS2812B NeoPixel status LEDs (GP18) + synthesized ringtone,
 *    ringback, busy, and volume-chirp tones through the speaker.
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

#include "pico/stdlib.h"
#include "lwip/ip4_addr.h"

#include "pico_app.h"
#include "pico_i2s_hw.h"
#include "toy_phone_config.h"
#include "toy_net.h"
#include "toy_nv.h"
#include "toy_ui.h"

#define THIS_FILE       "toy_phone"
#define AUDIO_CLOCK     8000
#define AUDIO_SPF       160     /* 20 ms @ 8 kHz */

typedef struct peer_entry {
    pj_bool_t in_use;
    char      id[17];
    char      ip[32];
    int       sip_port;
    pj_bool_t busy;
    uint32_t  last_seen_ms;
} peer_entry_t;

typedef struct tone_media_port {
    pjmedia_port base;
} tone_media_port_t;

static struct {
    pj_caching_pool      cp;
    pj_pool_t           *pool;
    pjsip_endpoint      *sip_endpt;
    pjmedia_endpt       *med_endpt;
    pjmedia_transport   *med_tp;

    /* Call state: at most one active call, one incoming ringing call, or up
     * to TOY_MAX_RING_PEERS simultaneous outgoing Ring-All legs.
     */
    pjsip_inv_session   *active_inv;
    pjsip_inv_session   *ring_inv;
    pjsip_inv_session   *out_inv[TOY_MAX_RING_PEERS];
    uint32_t             outgoing_start_ms;
    pj_bool_t            outgoing_cancelled_locally;
    pj_bool_t            cancel_losing_pending;
    pj_bool_t            call_cleanup_pending;
    pj_bool_t            play_hangup_chirp;
    pj_bool_t            play_busy_error;

    /* Active call media */
    pjmedia_stream      *stream;
    pjmedia_snd_port    *snd_port;
    pj_pool_t           *call_pool;

    /* Local tone player (ringtone, ringback, busy, volume chirp) */
    pj_pool_t           *tone_pool;
    pjmedia_snd_port    *tone_snd_port;
    tone_media_port_t    tone_port;

    /* Peer discovery socket & table */
    pj_sock_t            disc_sock;
    peer_entry_t         peers[TOY_MAX_PEERS];
    uint32_t             last_beacon_ms;
    char                 beacon_dst_ip[32];
    int                  beacon_dst_port;

    /* Identity & runtime config */
    char                 board_id[17];
    char                 local_ip[64];
    char                 wifi_ssid[64];
    char                 wifi_pass[64];
    int                  sip_port;
    int                  rtp_port;
    int                  disc_port;
    pico_i2s_config      i2s_cfg;
    unsigned             spk_vol;
    pj_bool_t            spk_vol_cli_set;
    pj_bool_t            parent_lock;
    pj_bool_t            boot_vol_setup;
    uint32_t             vol_save_after_ms;
    pj_bool_t            use_i2s_hw;
    unsigned             max_calls;
    unsigned             timeout_sec;
    pj_bool_t            quit;

    /* Telemetry for automated tests / console status */
    unsigned             calls_completed;
    unsigned             out_invites_sent;
    unsigned             out_cancels_sent;
    unsigned             in_calls_rung;
    unsigned             in_calls_answered;
    pj_uint32_t          total_rtp_tx;
    pj_uint32_t          total_rtp_rx;
    pj_uint32_t          total_aud_cap;
    pj_uint32_t          total_aud_play;
    pj_uint32_t          total_aud_udr;
    pj_uint32_t          total_aud_ovr;
} g;

static uint32_t now_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

static unsigned count_outgoing_legs(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < TOY_MAX_RING_PEERS; ++i) {
        if (g.out_inv[i])
            ++n;
    }
    return n;
}

static unsigned count_peers(unsigned *idle_out)
{
    unsigned total = 0, idle = 0;
    for (unsigned i = 0; i < TOY_MAX_PEERS; ++i) {
        if (g.peers[i].in_use) {
            ++total;
            if (!g.peers[i].busy)
                ++idle;
        }
    }
    if (idle_out)
        *idle_out = idle;
    return total;
}

static pj_bool_t phone_is_busy(void)
{
    return (g.active_inv != NULL || g.ring_inv != NULL ||
            count_outgoing_legs() > 0) ? PJ_TRUE : PJ_FALSE;
}

static void update_ui_state(void)
{
    if (g.active_inv) {
        toy_ui_set_state(TOY_UI_IN_CALL);
    } else if (g.ring_inv) {
        toy_ui_set_state(TOY_UI_RINGING);
    } else if (count_outgoing_legs() > 0) {
        toy_ui_set_state(TOY_UI_OUTGOING);
    } else if (count_peers(NULL) > 0) {
        toy_ui_set_state(TOY_UI_IDLE_READY);
    } else {
        toy_ui_set_state(TOY_UI_IDLE_ALONE);
    }
}

/* --- Local Tone Player (uses real pico_dev.c + MAX98357A/PWM output) ----- */

static pj_status_t tone_port_get_frame(pjmedia_port *this_port,
                                       pjmedia_frame *frame)
{
    PJ_UNUSED_ARG(this_port);
    frame->type = PJMEDIA_FRAME_TYPE_AUDIO;
    frame->size = AUDIO_SPF * sizeof(pj_int16_t);
    toy_tone_fill_pcm((int16_t *)frame->buf, AUDIO_SPF);
    return PJ_SUCCESS;
}

static pj_status_t tone_port_put_frame(pjmedia_port *this_port,
                                       pjmedia_frame *frame)
{
    PJ_UNUSED_ARG(this_port);
    PJ_UNUSED_ARG(frame);
    return PJ_SUCCESS;
}

static void stop_tone_player(void)
{
    toy_tone_stop();
    if (g.tone_snd_port) {
        pjmedia_snd_port_destroy(g.tone_snd_port);
        g.tone_snd_port = NULL;
    }
    if (g.tone_pool) {
        pj_pool_release(g.tone_pool);
        g.tone_pool = NULL;
    }
}

static void start_tone_player(toy_tone_kind_t kind)
{
    pj_status_t status;

    /* Never steal audio hardware from an active call */
    if (g.snd_port != NULL || g.stream != NULL)
        return;

    toy_tone_start(kind);

    if (g.tone_snd_port) {
        pjmedia_aud_stream_set_cap(
            pjmedia_snd_port_get_snd_stream(g.tone_snd_port),
            PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
            &g.spk_vol);
        return;
    }

    g.tone_pool = pj_pool_create(&g.cp.factory, "tone", 1024, 512, NULL);
    if (!g.tone_pool) {
        toy_tone_stop();
        return;
    }

    pj_bzero(&g.tone_port, sizeof(g.tone_port));
    {
        pj_str_t pname = pj_str("tone");
        pjmedia_port_info_init(&g.tone_port.base.info, &pname,
                               PJMEDIA_SIG_CLASS_PORT_AUD('T', 'N'),
                               AUDIO_CLOCK, 1, 16, AUDIO_SPF);
    }
    g.tone_port.base.get_frame = &tone_port_get_frame;
    g.tone_port.base.put_frame = &tone_port_put_frame;

    status = pjmedia_snd_port_create_player(g.tone_pool, 0, AUDIO_CLOCK, 1,
                                            AUDIO_SPF, 16, 0,
                                            &g.tone_snd_port);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(2, (THIS_FILE, status, "tone player create failed"));
        stop_tone_player();
        return;
    }

    pjmedia_aud_stream_set_cap(
        pjmedia_snd_port_get_snd_stream(g.tone_snd_port),
        PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
        &g.spk_vol);

    status = pjmedia_snd_port_connect(g.tone_snd_port, &g.tone_port.base);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(2, (THIS_FILE, status, "tone player connect failed"));
        stop_tone_player();
    }
}

/* --- Call Media Lifecycle ------------------------------------------------ */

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
    if (g.med_tp)
        pjmedia_transport_media_stop(g.med_tp);
    if (g.call_pool) {
        pj_pool_release(g.call_pool);
        g.call_pool = NULL;
    }
    toy_net_set_low_latency(0);
}

static pj_status_t create_local_sdp(pj_pool_t *pool, pjmedia_sdp_session **p_sdp)
{
    pjmedia_sock_info skinfo;
    pjmedia_transport_info tpinfo;

    pjmedia_transport_info_init(&tpinfo);
    pjmedia_transport_get_info(g.med_tp, &tpinfo);
    pj_memcpy(&skinfo, &tpinfo.sock_info, sizeof(skinfo));
    return pjmedia_endpt_create_sdp(g.med_endpt, pool, 1, &skinfo, p_sdp);
}

static void end_inv_session(pjsip_inv_session *inv, int code)
{
    pjsip_tx_data *tdata = NULL;
    if (!inv)
        return;
    if (pjsip_inv_end_session(inv, code, NULL, &tdata) == PJ_SUCCESS && tdata)
        pjsip_inv_send_msg(inv, tdata);
}

static void cancel_all_outgoing(pj_bool_t count_as_cancel)
{
    for (unsigned i = 0; i < TOY_MAX_RING_PEERS; ++i) {
        pjsip_inv_session *inv = g.out_inv[i];
        if (!inv)
            continue;
        g.out_inv[i] = NULL;
        if (count_as_cancel)
            ++g.out_cancels_sent;
        end_inv_session(inv, 487);
    }
}

/* --- PJSIP Invite Session Callbacks -------------------------------------- */

static int find_outgoing_idx(pjsip_inv_session *inv)
{
    for (unsigned i = 0; i < TOY_MAX_RING_PEERS; ++i) {
        if (g.out_inv[i] == inv)
            return (int)i;
    }
    return -1;
}

static void call_on_state_changed(pjsip_inv_session *inv, pjsip_event *e)
{
    int oidx;
    PJ_UNUSED_ARG(e);

    if (inv == g.active_inv) {
        PJ_LOG(3, (THIS_FILE, "Active call -> %s",
                   pjsip_inv_state_name(inv->state)));
        if (inv->state == PJSIP_INV_STATE_DISCONNECTED) {
            g.active_inv = NULL;
            g.call_cleanup_pending = PJ_TRUE;
            g.play_hangup_chirp = PJ_TRUE;
            ++g.calls_completed;
            if (g.max_calls > 0 && g.calls_completed >= g.max_calls)
                g.quit = PJ_TRUE;
            update_ui_state();
        }
        return;
    }

    if (inv == g.ring_inv) {
        PJ_LOG(3, (THIS_FILE, "Incoming call -> %s",
                   pjsip_inv_state_name(inv->state)));
        if (inv->state == PJSIP_INV_STATE_DISCONNECTED) {
            g.ring_inv = NULL;
            toy_tone_stop();
            update_ui_state();
        }
        return;
    }

    oidx = find_outgoing_idx(inv);
    if (oidx >= 0) {
        PJ_LOG(3, (THIS_FILE, "Outgoing leg[%d] -> %s",
                   oidx, pjsip_inv_state_name(inv->state)));
        if (inv->state == PJSIP_INV_STATE_CONFIRMED) {
            if (g.active_inv == NULL) {
                g.active_inv = inv;
                g.out_inv[oidx] = NULL;
                g.cancel_losing_pending = PJ_TRUE;
                update_ui_state();
            } else {
                g.out_inv[oidx] = NULL;
                end_inv_session(inv, 487);
            }
        } else if (inv->state == PJSIP_INV_STATE_DISCONNECTED) {
            g.out_inv[oidx] = NULL;
            if (g.active_inv == NULL && count_outgoing_legs() == 0) {
                toy_tone_stop();
                if (!g.outgoing_cancelled_locally)
                    g.play_busy_error = PJ_TRUE;
                update_ui_state();
            }
        }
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
    int oidx;

    if (status != PJ_SUCCESS) {
        PJ_LOG(2, (THIS_FILE, "SDP negotiation failed (status=%d)", status));
        return;
    }

    /* For UAC Ring-All, the first peer to answer 200 OK wins the call */
    oidx = find_outgoing_idx(inv);
    if (oidx >= 0) {
        if (g.active_inv != NULL && g.active_inv != inv) {
            g.out_inv[oidx] = NULL;
            g.cancel_losing_pending = PJ_TRUE;
            end_inv_session(inv, 487);
            return;
        }
        g.active_inv = inv;
        g.out_inv[oidx] = NULL;
        g.cancel_losing_pending = PJ_TRUE;
    }

    if (inv != g.active_inv)
        return;

    /* Release tone player BEFORE opening full-duplex I2S for the call */
    stop_tone_player();
    stop_call_media();

    if (pjmedia_sdp_neg_get_active_local(inv->neg, &local_sdp) != PJ_SUCCESS ||
        pjmedia_sdp_neg_get_active_remote(inv->neg, &remote_sdp) != PJ_SUCCESS)
    {
        return;
    }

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
    si.jb_max = 200;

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

    status = pjmedia_snd_port_create(g.call_pool, 0, 0, AUDIO_CLOCK, 1,
                                     AUDIO_SPF, 16, 0, &g.snd_port);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_snd_port_create failed"));
        stop_call_media();
        return;
    }

    pjmedia_aud_stream_set_cap(
        pjmedia_snd_port_get_snd_stream(g.snd_port),
        PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
        &g.spk_vol);

    status = pjmedia_snd_port_connect(g.snd_port, stream_port);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_snd_port_connect failed"));
        stop_call_media();
        return;
    }

    toy_net_set_low_latency(1);
    status = pjmedia_stream_start(g.stream);
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "pjmedia_stream_start failed"));
        stop_call_media();
        return;
    }

    update_ui_state();
    PJ_LOG(3, (THIS_FILE, "Call audio active (G.711 8 kHz, vol=%u%%)", g.spk_vol));
}

static pj_bool_t on_rx_request(pjsip_rx_data *rdata)
{
    pjsip_method *method = &rdata->msg_info.msg->line.req.method;

    if (method->id != PJSIP_INVITE_METHOD) {
        if (method->id != PJSIP_ACK_METHOD)
            pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 405,
                                          NULL, NULL, NULL);
        return PJ_TRUE;
    }

    if (phone_is_busy()) {
        pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 486,
                                      NULL, NULL, NULL);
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
                pjsip_endpt_send_response2(g.sip_endpt, rdata, tdata,
                                           NULL, NULL);
            else
                pjsip_endpt_respond_stateless(g.sip_endpt, rdata, 500,
                                              NULL, NULL, NULL);
            return PJ_TRUE;
        }

        pj_ansi_snprintf(contact_buf, sizeof(contact_buf),
                         "<sip:phone@%s:%d>", g.local_ip, g.sip_port);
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

        status = pjsip_inv_create_uas(dlg, rdata, sdp, 0, &g.ring_inv);
        pjsip_dlg_dec_lock(dlg);
        if (status != PJ_SUCCESS)
            return PJ_TRUE;

        /* Ring the phone: send 180 Ringing and wait for user to press CALL */
        if (pjsip_inv_initial_answer(g.ring_inv, rdata, 180,
                                     NULL, NULL, &tdata) == PJ_SUCCESS)
        {
            pjsip_inv_send_msg(g.ring_inv, tdata);
        }
        ++g.in_calls_rung;
        update_ui_state();
        start_tone_player(TOY_TONE_RING);
        PJ_LOG(3, (THIS_FILE, "Ringing! Press CALL button to answer."));
    }

    return PJ_TRUE;
}

static pjsip_module mod_toy_phone = {
    NULL, NULL,
    { "mod-toy-phone", 13 },
    -1,
    PJSIP_MOD_PRIORITY_APPLICATION,
    NULL, NULL, NULL, NULL,
    &on_rx_request,
    NULL, NULL, NULL, NULL
};

/* --- User Actions (CALL / VOL+ / VOL-) ----------------------------------- */

static void start_ring_all_call(void)
{
    char local_uri_buf[96];
    pj_str_t local_uri;
    unsigned launched = 0;

    pj_ansi_snprintf(local_uri_buf, sizeof(local_uri_buf),
                     "<sip:phone@%s:%d>", g.local_ip, g.sip_port);
    local_uri = pj_str(local_uri_buf);

    g.outgoing_cancelled_locally = PJ_FALSE;

    for (unsigned i = 0; i < TOY_MAX_PEERS && launched < TOY_MAX_RING_PEERS; ++i) {
        peer_entry_t *p = &g.peers[i];
        char remote_uri_buf[96];
        pj_str_t remote_uri;
        pjsip_dialog *dlg = NULL;
        pjmedia_sdp_session *sdp = NULL;
        pjsip_inv_session *inv = NULL;
        pjsip_tx_data *tdata = NULL;

        if (!p->in_use || p->busy)
            continue;

        pj_ansi_snprintf(remote_uri_buf, sizeof(remote_uri_buf),
                         "sip:phone@%s:%d", p->ip, p->sip_port);
        remote_uri = pj_str(remote_uri_buf);

        if (pjsip_dlg_create_uac(pjsip_ua_instance(), &local_uri, &local_uri,
                                 &remote_uri, &remote_uri, &dlg) != PJ_SUCCESS)
        {
            continue;
        }
        if (create_local_sdp(dlg->pool, &sdp) != PJ_SUCCESS) {
            pjsip_dlg_terminate(dlg);
            continue;
        }
        if (pjsip_inv_create_uac(dlg, sdp, 0, &inv) != PJ_SUCCESS) {
            pjsip_dlg_terminate(dlg);
            continue;
        }
        if (pjsip_inv_invite(inv, &tdata) != PJ_SUCCESS ||
            pjsip_inv_send_msg(inv, tdata) != PJ_SUCCESS)
        {
            pjsip_inv_terminate(inv, 500, PJ_FALSE);
            continue;
        }

        g.out_inv[launched++] = inv;
        ++g.out_invites_sent;
        PJ_LOG(3, (THIS_FILE, "Ringing peer %s (%s:%d)",
                   p->id, p->ip, p->sip_port));
    }

    if (launched == 0) {
        PJ_LOG(3, (THIS_FILE, "No idle peers available to call"));
        toy_ui_flash_error(1500);
        start_tone_player(TOY_TONE_BUSY);
        return;
    }

    g.outgoing_start_ms = now_ms();
    update_ui_state();
    start_tone_player(TOY_TONE_RINGBACK);
}

static void answer_incoming_call(void)
{
    pjsip_inv_session *inv = g.ring_inv;
    pjsip_tx_data *tdata = NULL;
    pj_status_t status;

    if (!inv)
        return;

    /* Promote to active_inv and stop ringtone before sending 200 OK */
    g.ring_inv = NULL;
    g.active_inv = inv;
    stop_tone_player();

    status = pjsip_inv_answer(inv, 200, NULL, NULL, &tdata);
    if (status == PJ_SUCCESS && tdata) {
        status = pjsip_inv_send_msg(inv, tdata);
    }
    if (status != PJ_SUCCESS) {
        PJ_PERROR(1, (THIS_FILE, status, "Failed to answer incoming call"));
        g.active_inv = NULL;
        end_inv_session(inv, 500);
        update_ui_state();
        return;
    }
    ++g.in_calls_answered;
    update_ui_state();
}

static void handle_call_button(void)
{
    if (g.active_inv) {
        pjsip_inv_session *inv = g.active_inv;
        PJ_LOG(3, (THIS_FILE, "Hanging up active call"));
        g.active_inv = NULL;
        g.call_cleanup_pending = PJ_TRUE;
        g.play_hangup_chirp = PJ_TRUE;
        ++g.calls_completed;
        if (g.max_calls > 0 && g.calls_completed >= g.max_calls)
            g.quit = PJ_TRUE;
        end_inv_session(inv, 603);
        update_ui_state();
    } else if (g.ring_inv) {
        PJ_LOG(3, (THIS_FILE, "Answering incoming call"));
        answer_incoming_call();
    } else if (count_outgoing_legs() > 0) {
        PJ_LOG(3, (THIS_FILE, "Cancelling outgoing call"));
        g.outgoing_cancelled_locally = PJ_TRUE;
        cancel_all_outgoing(PJ_TRUE);
        stop_tone_player();
        update_ui_state();
    } else {
        start_ring_all_call();
    }
}

static void apply_volume(unsigned new_vol, pj_bool_t preview_led,
                         pj_bool_t schedule_save)
{
    if (new_vol < TOY_VOL_MIN)
        new_vol = TOY_VOL_MIN;
    else if (new_vol > TOY_VOL_MAX)
        new_vol = TOY_VOL_MAX;
    g.spk_vol = new_vol;

    PJ_LOG(3, (THIS_FILE, "Speaker volume -> %u%%", g.spk_vol));
    toy_ui_set_vol_display(g.spk_vol);
    if (preview_led)
        toy_ui_flash_volume(g.spk_vol, 800);
    if (schedule_save) {
        uint32_t when = now_ms() + 1500u;
        g.vol_save_after_ms = when ? when : 1u;
    }

    if (g.snd_port) {
        pjmedia_aud_stream_set_cap(
            pjmedia_snd_port_get_snd_stream(g.snd_port),
            PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
            &g.spk_vol);
    } else if (g.tone_snd_port) {
        pjmedia_aud_stream_set_cap(
            pjmedia_snd_port_get_snd_stream(g.tone_snd_port),
            PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
            &g.spk_vol);
    } else {
        start_tone_player(TOY_TONE_CHIRP);
    }
}

static void handle_volume_step(int delta)
{
    int nv;
    if (g.parent_lock)
        return;
    nv = (int)g.spk_vol + delta;
    if (nv < TOY_VOL_MIN)
        nv = TOY_VOL_MIN;
    else if (nv > TOY_VOL_MAX)
        nv = TOY_VOL_MAX;
    apply_volume((unsigned)nv, PJ_TRUE, PJ_TRUE);
}

static unsigned next_volume_preset(unsigned cur)
{
    static const unsigned k_presets[4] = { 25, 50, 75, 100 };
    for (unsigned i = 0; i < 4; ++i) {
        if (k_presets[i] > cur)
            return k_presets[i];
    }
    return k_presets[0];
}

static void handle_volume_cycle(void)
{
    if (g.parent_lock)
        return;
    apply_volume(next_volume_preset(g.spk_vol), PJ_TRUE, PJ_TRUE);
}

static void maybe_flush_vol_save(pj_bool_t force_now)
{
    /* Only write RP2040 flash while no I2S DMA / RTP audio is running */
    if (g.vol_save_after_ms != 0 &&
        !g.snd_port && !g.tone_snd_port && !phone_is_busy() &&
        (force_now || (int32_t)(now_ms() - g.vol_save_after_ms) >= 0))
    {
        g.vol_save_after_ms = 0;
        toy_nv_save_vol(g.spk_vol);
    }
}

/* --- UDP Peer Discovery (port TOY_DISCOVERY_PORT) ------------------------ */

static pj_status_t discovery_init(void)
{
    pj_sockaddr_in addr;
    int one = 1;
    pj_status_t status;

    g.disc_sock = PJ_INVALID_SOCKET;
    status = pj_sock_socket(pj_AF_INET(), pj_SOCK_DGRAM(), 0, &g.disc_sock);
    if (status != PJ_SUCCESS)
        return status;

    (void)pj_sock_setsockopt(g.disc_sock, pj_SOL_SOCKET(), pj_SO_REUSEADDR(),
                             &one, sizeof(one));
#ifdef SO_BROADCAST
    (void)pj_sock_setsockopt(g.disc_sock, pj_SOL_SOCKET(), SO_BROADCAST,
                             &one, sizeof(one));
#endif

    pj_bzero(&addr, sizeof(addr));
    addr.sin_family = pj_AF_INET();
    addr.sin_port = pj_htons((pj_uint16_t)g.disc_port);
    addr.sin_addr.s_addr = 0;

    status = pj_sock_bind(g.disc_sock, &addr, sizeof(addr));
    if (status != PJ_SUCCESS) {
        pj_sock_close(g.disc_sock);
        g.disc_sock = PJ_INVALID_SOCKET;
    }
    return status;
}

static void discovery_close(void)
{
    if (g.disc_sock != PJ_INVALID_SOCKET) {
        pj_sock_close(g.disc_sock);
        g.disc_sock = PJ_INVALID_SOCKET;
    }
    pj_bzero(g.peers, sizeof(g.peers));
}

static void discovery_send_to(const char *ip, int port,
                              const char *msg, pj_ssize_t len)
{
    pj_sockaddr_in dst;
    pj_str_t ip_s = pj_str((char *)ip);

    if (g.disc_sock == PJ_INVALID_SOCKET)
        return;

    pj_bzero(&dst, sizeof(dst));
    dst.sin_family = pj_AF_INET();
    dst.sin_port = pj_htons((pj_uint16_t)port);
    if (pj_inet_aton(&ip_s, &dst.sin_addr) == 0)
        return;

    (void)pj_sock_sendto(g.disc_sock, msg, &len, 0, &dst, sizeof(dst));
}

static void discovery_send_beacon(void)
{
    char msg[64];
    int len;

    if (g.disc_sock == PJ_INVALID_SOCKET)
        return;

    len = pj_ansi_snprintf(msg, sizeof(msg), "TOY1 %s %d %s",
                           g.board_id, g.sip_port,
                           phone_is_busy() ? "BUSY" : "IDLE");
    if (len <= 0)
        return;

    if (g.beacon_dst_ip[0] != '\0') {
        discovery_send_to(g.beacon_dst_ip, g.beacon_dst_port, msg, len);
    } else {
        discovery_send_to("255.255.255.255", g.disc_port, msg, len);
    }

    /* When hosting AP, also unicast directly to leased clients so phones in
     * Wi-Fi power-save receive beacons reliably.
     */
    {
        ip4_addr_t clients[TOY_DHCP_MAX_LEASES];
        unsigned n = toy_net_get_ap_clients(clients, TOY_DHCP_MAX_LEASES);
        for (unsigned i = 0; i < n; ++i)
            discovery_send_to(ip4addr_ntoa(&clients[i]), g.disc_port, msg, len);
    }
}

static void discovery_upsert_peer(const char *id, const char *ip,
                                  int sip_port, pj_bool_t busy, uint32_t now)
{
    int free_idx = -1;

    if (strcmp(id, g.board_id) == 0)
        return;

    for (unsigned i = 0; i < TOY_MAX_PEERS; ++i) {
        if (g.peers[i].in_use && strcmp(g.peers[i].id, id) == 0) {
            pj_ansi_strxcpy(g.peers[i].ip, ip, sizeof(g.peers[i].ip));
            g.peers[i].sip_port = sip_port;
            g.peers[i].busy = busy;
            g.peers[i].last_seen_ms = now;
            return;
        }
        if (!g.peers[i].in_use && free_idx < 0)
            free_idx = (int)i;
    }

    if (free_idx >= 0) {
        peer_entry_t *p = &g.peers[free_idx];
        p->in_use = PJ_TRUE;
        pj_ansi_strxcpy(p->id, id, sizeof(p->id));
        pj_ansi_strxcpy(p->ip, ip, sizeof(p->ip));
        p->sip_port = sip_port;
        p->busy = busy;
        p->last_seen_ms = now;
        PJ_LOG(3, (THIS_FILE, "Discovered peer %s at %s:%d (%s)",
                   p->id, p->ip, p->sip_port, p->busy ? "BUSY" : "IDLE"));
        update_ui_state();
    }
}

static void discovery_poll(void)
{
    uint32_t now = now_ms();

    if (g.disc_sock == PJ_INVALID_SOCKET)
        return;

    /* Drain any received beacons without blocking */
    for (int iter = 0; iter < 8; ++iter) {
        pj_fd_set_t rfds;
        pj_time_val tv = { 0, 0 };
        char buf[96];
        pj_ssize_t len = (pj_ssize_t)(sizeof(buf) - 1);
        pj_sockaddr_in from;
        int from_len = sizeof(from);

        PJ_FD_ZERO(&rfds);
        PJ_FD_SET(g.disc_sock, &rfds);
        if (pj_sock_select((int)g.disc_sock + 1, &rfds, NULL, NULL, &tv) <= 0)
            break;

        if (pj_sock_recvfrom(g.disc_sock, buf, &len, 0,
                             &from, &from_len) != PJ_SUCCESS || len <= 0)
        {
            break;
        }
        buf[len] = '\0';

        /* Parse "TOY1 <id> <sip_port> <IDLE|BUSY>" */
        {
            char tag[8], id[24], state[16];
            int sport = 0;
            if (sscanf(buf, "%7s %23s %d %15s", tag, id, &sport, state) == 4 &&
                strcmp(tag, "TOY1") == 0 && sport > 0 && sport < 65536)
            {
                char ipbuf[32];
                pj_inet_ntop2(pj_AF_INET(), &from.sin_addr,
                              ipbuf, sizeof(ipbuf));
                discovery_upsert_peer(id, ipbuf, sport,
                                      strcmp(state, "BUSY") == 0, now);
            }
        }
    }

    /* Expire stale peers */
    for (unsigned i = 0; i < TOY_MAX_PEERS; ++i) {
        if (g.peers[i].in_use &&
            (now - g.peers[i].last_seen_ms) > TOY_PEER_EXPIRE_MS)
        {
            PJ_LOG(3, (THIS_FILE, "Peer %s (%s) timed out",
                       g.peers[i].id, g.peers[i].ip));
            g.peers[i].in_use = PJ_FALSE;
            update_ui_state();
        }
    }

    if (now - g.last_beacon_ms >= TOY_BEACON_INTERVAL_MS) {
        g.last_beacon_ms = now;
        discovery_send_beacon();
    }
}

/* --- SIP Stack Lifecycle (rebuilt cleanly on Wi-Fi mode changes) --------- */

static pj_status_t start_sip_stack(void)
{
    pj_sockaddr host_addr;
    pjsip_inv_callback inv_cb;
    pj_str_t local_str;
    pj_sockaddr_in sip_addr;
    pj_status_t status;

    g.pool = pj_pool_create(&g.cp.factory, "toy_phone", 2048, 1024, NULL);
    if (!g.pool)
        return PJ_ENOMEM;

    status = pj_gethostip(pj_AF_INET(), &host_addr);
    if (status != PJ_SUCCESS)
        return status;
    pj_sockaddr_print(&host_addr, g.local_ip, sizeof(g.local_ip), 0);

    status = pjsip_endpt_create(&g.cp.factory, g.local_ip, &g.sip_endpt);
    if (status != PJ_SUCCESS)
        return status;

    status = pjsip_tsx_layer_init_module(g.sip_endpt);
    if (status != PJ_SUCCESS)
        return status;
    status = pjsip_ua_init_module(g.sip_endpt, NULL);
    if (status != PJ_SUCCESS)
        return status;

    pj_bzero(&inv_cb, sizeof(inv_cb));
    inv_cb.on_state_changed = &call_on_state_changed;
    inv_cb.on_new_session = &call_on_new_session;
    inv_cb.on_media_update = &call_on_media_update;
    status = pjsip_inv_usage_init(g.sip_endpt, &inv_cb);
    if (status != PJ_SUCCESS)
        return status;
    status = pjsip_100rel_init_module(g.sip_endpt);
    if (status != PJ_SUCCESS)
        return status;

    status = pjsip_endpt_register_module(g.sip_endpt, &mod_toy_phone);
    if (status != PJ_SUCCESS)
        return status;

    pj_bzero(&sip_addr, sizeof(sip_addr));
    sip_addr.sin_family = pj_AF_INET();
    sip_addr.sin_port = pj_htons((pj_uint16_t)g.sip_port);
    status = pjsip_udp_transport_start(g.sip_endpt, &sip_addr, NULL, 1, NULL);
    if (status != PJ_SUCCESS)
        return status;

    status = pjmedia_endpt_create(&g.cp.factory,
                                  pjsip_endpt_get_ioqueue(g.sip_endpt),
                                  0, &g.med_endpt);
    if (status != PJ_SUCCESS)
        return status;

    status = pjmedia_codec_g711_init(g.med_endpt);
    if (status != PJ_SUCCESS)
        return status;

    local_str = pj_str(g.local_ip);
    status = pjmedia_transport_udp_create3(g.med_endpt, pj_AF_INET(),
                                           "toy-rtp", &local_str,
                                           g.rtp_port, 0, &g.med_tp);
    if (status != PJ_SUCCESS)
        return status;

    status = discovery_init();
    if (status != PJ_SUCCESS)
        return status;

    g.last_beacon_ms = 0; /* Send first beacon immediately */
    PJ_LOG(3, (THIS_FILE, "Toy Phone %s ready at %s:%d (mode=%s, vol=%u%%)",
               g.board_id, g.local_ip, g.sip_port,
               toy_net_get_mode() == TOY_NET_AP ? "AP" :
               toy_net_get_mode() == TOY_NET_STA ? "STA" : "SIM",
               g.spk_vol));
    return PJ_SUCCESS;
}

static void stop_sip_stack(void)
{
    cancel_all_outgoing(PJ_FALSE);
    if (g.ring_inv) {
        end_inv_session(g.ring_inv, 486);
        g.ring_inv = NULL;
    }
    if (g.active_inv) {
        end_inv_session(g.active_inv, 603);
        g.active_inv = NULL;
    }

    if (g.sip_endpt) {
        pj_time_val tv = { 0, 50 };
        pjsip_endpt_handle_events(g.sip_endpt, &tv);
    }

    stop_tone_player();
    stop_call_media();
    discovery_close();

    if (g.med_tp) {
        pjmedia_transport_close(g.med_tp);
        g.med_tp = NULL;
    }
    if (g.med_endpt) {
        pjmedia_codec_g711_deinit();
        pjmedia_endpt_destroy(g.med_endpt);
        g.med_endpt = NULL;
    }
    if (g.sip_endpt) {
        pjsip_endpt_destroy(g.sip_endpt);
        g.sip_endpt = NULL;
    }
    if (g.pool) {
        pj_pool_release(g.pool);
        g.pool = NULL;
    }
}

/* --- CLI / Config Setup -------------------------------------------------- */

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
    pico_i2s_config_default(&g.i2s_cfg);
    g.i2s_cfg.pin_bclk     = TOY_PIN_I2S_BCLK;
    g.i2s_cfg.pin_dout     = TOY_PIN_I2S_DOUT;
    g.i2s_cfg.pin_din      = TOY_PIN_I2S_DIN;
    g.i2s_cfg.pin_mic_bclk = TOY_PIN_I2S_MIC_BCLK;
    g.i2s_cfg.rx_right     = TOY_MIC_RIGHT ? PJ_TRUE : PJ_FALSE;
    g.i2s_cfg.rx_auto      = TOY_MIC_AUTO_SLOT ? PJ_TRUE : PJ_FALSE;
    g.i2s_cfg.pwm_pin      = TOY_PIN_SPK_PWM;
    set_mic_gain(TOY_MIC_GAIN_DB);

    pj_ansi_strxcpy(g.wifi_ssid, TOY_WIFI_SSID, sizeof(g.wifi_ssid));
    pj_ansi_strxcpy(g.wifi_pass, TOY_WIFI_PASSWORD, sizeof(g.wifi_pass));
    g.sip_port = TOY_SIP_PORT;
    g.rtp_port = TOY_RTP_PORT;
    g.disc_port = TOY_DISCOVERY_PORT;
    g.spk_vol = TOY_DEFAULT_SPK_VOL;
    g.parent_lock = TOY_VOLUME_PARENT_LOCK ? PJ_TRUE : PJ_FALSE;
    g.use_i2s_hw = PJ_TRUE;
    g.disc_sock = PJ_INVALID_SOCKET;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--ssid") == 0 && i + 1 < argc) {
            pj_ansi_strxcpy(g.wifi_ssid, argv[++i], sizeof(g.wifi_ssid));
        } else if (strcmp(argv[i], "--pass") == 0 && i + 1 < argc) {
            pj_ansi_strxcpy(g.wifi_pass, argv[++i], sizeof(g.wifi_pass));
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            g.sip_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--disc-port") == 0 && i + 1 < argc) {
            g.disc_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--beacon-dst") == 0 && i + 1 < argc) {
            const char *s = argv[++i];
            const char *colon = strchr(s, ':');
            if (colon) {
                size_t n = (size_t)(colon - s);
                if (n >= sizeof(g.beacon_dst_ip))
                    n = sizeof(g.beacon_dst_ip) - 1;
                memcpy(g.beacon_dst_ip, s, n);
                g.beacon_dst_ip[n] = '\0';
                g.beacon_dst_port = atoi(colon + 1);
            } else {
                pj_ansi_strxcpy(g.beacon_dst_ip, s, sizeof(g.beacon_dst_ip));
                g.beacon_dst_port = g.disc_port;
            }
        } else if (strcmp(argv[i], "--spk-vol") == 0 && i + 1 < argc) {
            int v = atoi(argv[++i]);
            if (v < 0) v = 0;
            else if (v > 100) v = 100;
            g.spk_vol = (unsigned)v;
            g.spk_vol_cli_set = PJ_TRUE;
        } else if (strcmp(argv[i], "--mic-gain") == 0 && i + 1 < argc) {
            set_mic_gain(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--mic-right") == 0) {
            g.i2s_cfg.rx_right = PJ_TRUE;
        } else if (strcmp(argv[i], "--spk-pwm") == 0 && i + 1 < argc) {
            g.i2s_cfg.pwm_pin = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--parent-lock") == 0) {
            g.parent_lock = PJ_TRUE;
        } else if (strcmp(argv[i], "--no-parent-lock") == 0) {
            g.parent_lock = PJ_FALSE;
        } else if (strcmp(argv[i], "--boot-vol-setup") == 0) {
            g.boot_vol_setup = PJ_TRUE;
        } else if (strcmp(argv[i], "--calls") == 0 && i + 1 < argc) {
            g.max_calls = (unsigned)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            g.timeout_sec = (unsigned)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            pj_ansi_strxcpy(g.board_id, argv[++i], sizeof(g.board_id));
        }
    }
}

/* Parent-friendly boot Volume Setup Mode:
 * Entered by holding CALL while powering on (or --boot-vol-setup in sim).
 * Each short press steps 25 -> 50 -> 75 -> 100% with an audible chirp and
 * LED brightness/color preview. After 3.5 s of inactivity, plays a save
 * chime and persists the chosen volume to flash before starting Wi-Fi.
 */
static void run_boot_volume_setup(void)
{
    uint32_t last_activity;

    if (pjmedia_aud_subsys_init(&g.cp.factory) != PJ_SUCCESS)
        return;

    PJ_LOG(3, (THIS_FILE, "Boot Volume Setup Mode (current=%u%%) - press CALL to cycle, wait 3.5s to save",
               g.spk_vol));
    toy_ui_set_vol_display(g.spk_vol);
    toy_ui_set_state(TOY_UI_VOL_SETUP);
    toy_ui_tick();

#if PICO_NET_WIFI
    toy_ui_wait_call_btn_release();
#endif

    start_tone_player(TOY_TONE_CHIRP);
    last_activity = now_ms();

    for (;;) {
        uint32_t now = now_ms();
        toy_btn_event_t evt;

        toy_ui_tick();
        if (g.tone_snd_port && !toy_tone_is_active())
            stop_tone_player();

        evt = toy_ui_poll_event();
        if (evt == TOY_EVT_CALL || evt == TOY_EVT_VOL_CYCLE ||
            evt == TOY_EVT_VOL_UP)
        {
            g.spk_vol = next_volume_preset(g.spk_vol);
            PJ_LOG(3, (THIS_FILE, "Boot Volume Setup -> %u%%", g.spk_vol));
            toy_ui_set_vol_display(g.spk_vol);
            start_tone_player(TOY_TONE_CHIRP);
            last_activity = now;
        } else if (evt == TOY_EVT_QUIT) {
            break;
        }

        if (now - last_activity >= 3500u)
            break;

        pj_thread_sleep(20);
    }

    /* Confirm save with 2-note chime, stop I2S cleanly, then persist to flash */
    start_tone_player(TOY_TONE_SAVED);
    while (toy_tone_is_active()) {
        toy_ui_tick();
        pj_thread_sleep(20);
    }
    stop_tone_player();
    toy_nv_save_vol(g.spk_vol);
    pjmedia_aud_subsys_shutdown();
}

static void print_help(void)
{
    printf("Commands: led | tone | mic | loop | btn | vol | call | status | help\n"
           "  led    - cycle WS2812B through bright RED/GREEN/BLUE/WHITE\n"
           "  tone   - play 2s continuous 440+480 Hz test tone on MAX98357A\n"
           "  mic    - 4s live INMP441 VU meter + raw 32-bit L/R I2S hex words\n"
           "  loop   - 5s local INMP441 mic -> MAX98357A speaker loopback\n"
           "  btn    - 3s live GP%d CALL button monitor\n"
           "  vol    - cycle volume (25/50/75/100%%) | call - Ring-All / Answer / Hangup\n",
           TOY_PIN_BTN_CALL);
    fflush(stdout);
}

typedef struct hw_test_ctx {
    pj_int16_t           loop_pcm[AUDIO_SPF];
    volatile pj_bool_t   has_loop;
    volatile pj_bool_t   do_loop;
    volatile pj_int32_t  peak_abs;
    volatile pj_uint32_t frames;
} hw_test_ctx_t;

static pj_status_t hw_test_rec_cb(void *user_data, pjmedia_frame *frame)
{
    hw_test_ctx_t *ctx = (hw_test_ctx_t *)user_data;
    const pj_int16_t *pcm = (const pj_int16_t *)frame->buf;
    unsigned n = (unsigned)(frame->size / sizeof(pj_int16_t));
    pj_int32_t peak = ctx->peak_abs;

    if (ctx->do_loop && n <= AUDIO_SPF) {
        pj_memcpy(ctx->loop_pcm, pcm, n * sizeof(pj_int16_t));
        ctx->has_loop = PJ_TRUE;
    }
    for (unsigned i = 0; i < n; ++i) {
        pj_int32_t v = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (v > peak)
            peak = v;
    }
    ctx->peak_abs = peak;
    ++ctx->frames;
    return PJ_SUCCESS;
}

static pj_status_t hw_test_play_cb(void *user_data, pjmedia_frame *frame)
{
    hw_test_ctx_t *ctx = (hw_test_ctx_t *)user_data;
    frame->type = PJMEDIA_FRAME_TYPE_AUDIO;
    if (ctx->do_loop && ctx->has_loop &&
        frame->size <= AUDIO_SPF * sizeof(pj_int16_t))
    {
        pj_memcpy(frame->buf, ctx->loop_pcm, frame->size);
    } else {
        pj_bzero(frame->buf, frame->size);
    }
    return PJ_SUCCESS;
}

static void run_mic_or_loop_test(pj_bool_t do_loop)
{
    pjmedia_aud_param param;
    pjmedia_aud_stream *strm = NULL;
    hw_test_ctx_t ctx;
    unsigned vol = g.spk_vol;
    uint32_t end_ms, next_print_ms;
    pj_uint32_t any_l = 0, any_r = 0;

    if (phone_is_busy()) {
        printf("[test] Hang up active call before running hardware test\n");
        fflush(stdout);
        return;
    }
    stop_tone_player();
    pj_bzero(&ctx, sizeof(ctx));
    ctx.do_loop = do_loop;

    if (pjmedia_aud_dev_default_param(0, &param) != PJ_SUCCESS)
        return;
    param.dir = PJMEDIA_DIR_CAPTURE_PLAYBACK;
    param.clock_rate = AUDIO_CLOCK;
    param.channel_count = 1;
    param.samples_per_frame = AUDIO_SPF;
    param.bits_per_sample = 16;

    if (pjmedia_aud_stream_create(&param, hw_test_rec_cb, hw_test_play_cb,
                                  &ctx, &strm) != PJ_SUCCESS)
    {
        printf("[test] Failed to open I2S audio stream\n");
        fflush(stdout);
        return;
    }
    pjmedia_aud_stream_set_cap(strm, PJMEDIA_AUD_DEV_CAP_OUTPUT_VOLUME_SETTING,
                               &vol);
    if (pjmedia_aud_stream_start(strm) != PJ_SUCCESS) {
        pjmedia_aud_stream_destroy(strm);
        printf("[test] Failed to start I2S audio stream\n");
        fflush(stdout);
        return;
    }

    {
        unsigned mic_sck = (g.i2s_cfg.pin_mic_bclk >= 0)
                           ? (unsigned)g.i2s_cfg.pin_mic_bclk
                           : g.i2s_cfg.pin_bclk;
        printf("[test] %s (mic GP%u=SCK GP%u=WS GP%u=SD | amp GP%u=BCLK GP%u=LRC GP%u=DIN, gain_shift=%u, vol=%u%%) - speak/tap mic!\n",
               do_loop ? "5s LIVE MIC->SPEAKER LOOPBACK" : "4s INMP441 MIC VU METER",
               mic_sck, mic_sck + 1u, g.i2s_cfg.pin_din,
               g.i2s_cfg.pin_bclk, g.i2s_cfg.pin_bclk + 1u, g.i2s_cfg.pin_dout,
               g.i2s_cfg.rx_shift, vol);
    }
    fflush(stdout);

    end_ms = now_ms() + (do_loop ? 5000u : 4000u);
    next_print_ms = now_ms() + 250u;
    while ((int32_t)(end_ms - now_ms()) > 0) {
        if ((int32_t)(now_ms() - next_print_ms) >= 0) {
            pj_uint32_t raw_l = 0, raw_r = 0;
            pj_int32_t pk = ctx.peak_abs;
            char bar[25];
            unsigned bars = (unsigned)(pk / 1365); /* 0..24 */
            if (bars > 24) bars = 24;
            for (unsigned i = 0; i < 24; ++i)
                bar[i] = (i < bars) ? '#' : ' ';
            bar[24] = '\0';

            ctx.peak_abs = 0;
            pico_i2s_hw_get_last_raw(&raw_l, &raw_r);
            any_l |= raw_l;
            any_r |= raw_r;
            printf("  mic |%s| peak=%-5d rawL=0x%08lx rawR=0x%08lx frames=%u\n",
                   bar, (int)pk, (unsigned long)raw_l, (unsigned long)raw_r,
                   (unsigned)ctx.frames);
            fflush(stdout);
            next_print_ms += 250u;
        }
        pj_thread_sleep(20);
    }

    pjmedia_aud_stream_stop(strm);
    pjmedia_aud_stream_destroy(strm);

    if (any_l == 0 && any_r == 0) {
        unsigned mic_sck = (g.i2s_cfg.pin_mic_bclk >= 0)
                           ? (unsigned)g.i2s_cfg.pin_mic_bclk
                           : g.i2s_cfg.pin_bclk;
        printf("[test] HINT: Both rawL and rawR stayed 0x00000000 -> check INMP441 VDD(3V3), GND, SCK(GP%u), WS(GP%u), SD(GP%u)\n",
               mic_sck, mic_sck + 1u, g.i2s_cfg.pin_din);
    } else if (any_l == 0 && any_r != 0 && !g.i2s_cfg.rx_right && !g.i2s_cfg.rx_auto) {
        printf("[test] HINT: Audio is on rawR (Right slot) -> tie INMP441 L/R pin to GND (or build with TOY_MIC_RIGHT=1)\n");
    } else if (g.i2s_cfg.rx_auto && ((any_l == 0) != (any_r == 0))) {
        printf("[test] Mic test done (frames=%u, auto-selected %s slot)\n",
               (unsigned)ctx.frames, any_r != 0 ? "Right" : "Left");
    } else {
        printf("[test] Mic test done (frames=%u)\n", (unsigned)ctx.frames);
    }
    fflush(stdout);
}

static void run_tone_test(void)
{
    if (phone_is_busy()) {
        printf("[test] Hang up active call first\n");
        fflush(stdout);
        return;
    }
    printf("[test] Playing 2s continuous 440+480 Hz tone on MAX98357A (GP%u=BCLK GP%u=LRC GP%u=DIN, vol=%u%%)...\n",
           g.i2s_cfg.pin_bclk, g.i2s_cfg.pin_bclk + 1u, g.i2s_cfg.pin_dout,
           g.spk_vol);
    fflush(stdout);
    start_tone_player(TOY_TONE_TEST);
    while (toy_tone_is_active()) {
        toy_ui_tick();
        pj_thread_sleep(20);
    }
    stop_tone_player();
    printf("[test] Tone test done (if silent, check MAX98357A VIN->VSYS Pin 39, GND, BCLK/LRC/DIN, or tie SD->VIN)\n");
    fflush(stdout);
}

static void run_btn_test(void)
{
    uint32_t end_ms = now_ms() + 3000u;
    int last = -1;
    printf("[test] Monitoring CALL button on GP%d for 3s - press and release now...\n",
           TOY_PIN_BTN_CALL);
    fflush(stdout);
    while ((int32_t)(end_ms - now_ms()) > 0) {
        int pressed = toy_ui_call_btn_raw_pressed();
        if (pressed != last) {
            printf("  GP%d -> %s\n", TOY_PIN_BTN_CALL,
                   pressed ? "PRESSED (LOW)" : "RELEASED (HIGH)");
            fflush(stdout);
            last = pressed;
        }
        pj_thread_sleep(20);
    }
    printf("[test] Button test done\n");
    fflush(stdout);
}

static void print_status(void)
{
    unsigned idle = 0, total = count_peers(&idle);
    printf("TOY-STATUS: id=%s mode=%s ip=%s peers=%u idle_peers=%u "
           "vol=%u lock=%d active=%d ring=%d out=%u\n",
           g.board_id,
           toy_net_get_mode() == TOY_NET_AP ? "AP" :
           toy_net_get_mode() == TOY_NET_STA ? "STA" : "SIM",
           g.local_ip, total, idle, g.spk_vol, g.parent_lock ? 1 : 0,
           g.active_inv ? 1 : 0, g.ring_inv ? 1 : 0, count_outgoing_legs());
    fflush(stdout);
}

int app_main(int argc, char *argv[])
{
    pj_time_val start_tv, now_tv;
    uint32_t last_health_ms = 0;
    unsigned saved_vol = 0;
    pj_bool_t enter_boot_vol = PJ_FALSE;
    pj_status_t status;
    int rc = 0;

    pj_bzero(&g, sizeof(g));
    toy_net_get_board_id(g.board_id);
    parse_args(argc, argv);

    if (!g.spk_vol_cli_set && toy_nv_load_vol(&saved_vol)) {
        g.spk_vol = saved_vol;
    }

    toy_ui_init(TOY_PIN_BTN_CALL, TOY_PIN_BTN_VOL_UP, TOY_PIN_BTN_VOL_DOWN,
                TOY_PIN_WS2812, TOY_WS2812_COUNT, TOY_WS2812_BRIGHTNESS,
                !g.parent_lock);
    toy_ui_set_vol_display(g.spk_vol);
    toy_ui_set_state(TOY_UI_BOOTING);

    pj_log_set_level(3);
    status = pj_init();
    if (status != PJ_SUCCESS)
        return 1;
    status = pjlib_util_init();
    if (status != PJ_SUCCESS) {
        rc = 2;
        goto shutdown;
    }

    pj_caching_pool_init(&g.cp, &pj_pool_factory_default_policy, 0);

    if (g.use_i2s_hw) {
        pico_i2s_hw_register(&g.i2s_cfg);
        pjmedia_pico_audio_set_mock_io(NULL, NULL, NULL);
    }

#if PICO_NET_WIFI
    /* Enter parent-lock Volume Setup Mode if CALL is held for 250 ms at boot */
    if (toy_ui_call_btn_raw_pressed()) {
        pj_thread_sleep(250);
        if (toy_ui_call_btn_raw_pressed())
            enter_boot_vol = PJ_TRUE;
    }
#endif
    if (g.boot_vol_setup)
        enter_boot_vol = PJ_TRUE;

    if (enter_boot_vol)
        run_boot_volume_setup();

    pj_gettimeofday(&start_tv);

    while (!g.quit) {
        toy_ui_set_state(TOY_UI_BOOTING);
        if (toy_net_connect_or_host(g.wifi_ssid, g.wifi_pass,
                                    toy_ui_tick) == TOY_NET_DOWN)
        {
            toy_ui_flash_error(1000);
            pj_thread_sleep(1000);
            continue;
        }

        status = start_sip_stack();
        if (status != PJ_SUCCESS) {
            PJ_PERROR(1, (THIS_FILE, status, "SIP stack start failed"));
            stop_sip_stack();
            toy_net_disconnect();
            pj_thread_sleep(1000);
            continue;
        }

        update_ui_state();
        last_health_ms = now_ms();

        while (!g.quit) {
            pj_time_val tv = { 0, 20 };
            toy_btn_event_t evt;
            uint32_t now = now_ms();

            pjsip_endpt_handle_events(g.sip_endpt, &tv);

            if (g.cancel_losing_pending) {
                g.cancel_losing_pending = PJ_FALSE;
                cancel_all_outgoing(PJ_TRUE);
            }

            if (g.call_cleanup_pending) {
                g.call_cleanup_pending = PJ_FALSE;
                stop_call_media();
                if (g.play_hangup_chirp) {
                    g.play_hangup_chirp = PJ_FALSE;
                    if (!g.quit)
                        start_tone_player(TOY_TONE_CHIRP);
                }
                discovery_send_beacon();
            }

            if (g.play_busy_error) {
                g.play_busy_error = PJ_FALSE;
                toy_ui_flash_error(1500);
                start_tone_player(TOY_TONE_BUSY);
            }

            /* Release tone player once a one-shot tone finishes */
            if (g.tone_snd_port && !toy_tone_is_active())
                stop_tone_player();

            /* Safely persist any pending volume change once idle */
            maybe_flush_vol_save(PJ_FALSE);

            /* Outgoing Ring-All timeout */
            if (count_outgoing_legs() > 0 &&
                (now - g.outgoing_start_ms) >= TOY_RING_TIMEOUT_MS)
            {
                PJ_LOG(3, (THIS_FILE, "Outgoing call timed out"));
                g.outgoing_cancelled_locally = PJ_TRUE;
                cancel_all_outgoing(PJ_TRUE);
                stop_tone_player();
                toy_ui_flash_error(1000);
                update_ui_state();
            }

            discovery_poll();
            toy_ui_tick();

            evt = toy_ui_poll_event();
            if (evt == TOY_EVT_CALL) {
                handle_call_button();
                discovery_send_beacon();
            } else if (evt == TOY_EVT_VOL_CYCLE) {
                handle_volume_cycle();
            } else if (evt == TOY_EVT_VOL_SAVE) {
                if (!g.parent_lock) {
                    uint32_t when = now_ms() + 300u;
                    g.vol_save_after_ms = when ? when : 1u;
                }
            } else if (evt == TOY_EVT_VOL_UP) {
                handle_volume_step(TOY_VOL_STEP);
            } else if (evt == TOY_EVT_VOL_DOWN) {
                handle_volume_step(-TOY_VOL_STEP);
            } else if (evt == TOY_EVT_STATUS) {
                print_status();
            } else if (evt == TOY_EVT_TEST_LED) {
                toy_ui_run_led_test();
            } else if (evt == TOY_EVT_TEST_TONE) {
                run_tone_test();
            } else if (evt == TOY_EVT_TEST_MIC) {
                run_mic_or_loop_test(PJ_FALSE);
            } else if (evt == TOY_EVT_TEST_LOOP) {
                run_mic_or_loop_test(PJ_TRUE);
            } else if (evt == TOY_EVT_TEST_BTN) {
                run_btn_test();
            } else if (evt == TOY_EVT_HELP) {
                print_help();
            } else if (evt == TOY_EVT_QUIT) {
                g.quit = PJ_TRUE;
            }

            if (now - last_health_ms >= 500u) {
                last_health_ms = now;
                if (toy_net_check_health(phone_is_busy()) != 0)
                    break; /* Network lost or empty AP rescan -> reconnect */
            }

            if (g.timeout_sec > 0) {
                pj_gettimeofday(&now_tv);
                PJ_TIME_VAL_SUB(now_tv, start_tv);
                if ((unsigned)now_tv.sec >= g.timeout_sec)
                    g.quit = PJ_TRUE;
            }
        }

        stop_sip_stack();
        maybe_flush_vol_save(PJ_TRUE);
        if (!g.quit)
            toy_net_disconnect();
    }

    printf("TOY-CALL-STATS: calls=%u out_inv=%u out_cancel=%u in_ring=%u "
           "in_ans=%u vol=%u rtp_tx=%u rtp_rx=%u aud_cap=%u aud_play=%u "
           "aud_udr=%u aud_ovr=%u\n",
           g.calls_completed, g.out_invites_sent, g.out_cancels_sent,
           g.in_calls_rung, g.in_calls_answered, g.spk_vol,
           g.total_rtp_tx, g.total_rtp_rx, g.total_aud_cap, g.total_aud_play,
           g.total_aud_udr, g.total_aud_ovr);
    fflush(stdout);

    pj_caching_pool_destroy(&g.cp);

shutdown:
    pj_shutdown();
    return rc;
}
