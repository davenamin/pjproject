# pjproject on FreeRTOS with lwIP sockets (generic, platform-independent).
#
# include() this file from a FreeRTOS + lwIP CMake project (such as
# cmake/pico/pjproject.cmake or tests/freertos-sim). It defines INTERFACE
# libraries whose sources compile as part of the application target, so they
# see its FreeRTOSConfig.h, lwipopts.h and pj/config_site.h:
#
#   pjproject_pjlib
#   pjproject_pjlib_util
#   pjproject_pjnath
#   pjproject_pjmedia_audiodev
#   pjproject_pjmedia
#   pjproject_pjmedia_codec
#   pjproject_pjsip
#   pjproject_pjsip_simple
#   pjproject_pjsip_ua
#
#   pjproject_pjlib_test
#   pjproject_pjlib_util_test
#   pjproject_pjnath_test
#   pjproject_pjmedia_test
#   pjproject_pjsip_test

get_filename_component(PJPROJECT_PATH "${CMAKE_CURRENT_LIST_DIR}/../.."
  ABSOLUTE)

if(NOT TARGET pjproject_pjlib)

# ----------------------------------------------------------------------------
# PJLIB
# ----------------------------------------------------------------------------
set(_pj "${PJPROJECT_PATH}/pjlib/src/pj")

add_library(pjproject_pjlib INTERFACE)
target_sources(pjproject_pjlib INTERFACE
  ${_pj}/activesock.c
  ${_pj}/addr_resolv_sock.c
  ${_pj}/array.c
  ${_pj}/atomic_slist.c
  ${_pj}/config.c
  ${_pj}/ctype.c
  ${_pj}/errno.c
  ${_pj}/except.c
  ${_pj}/fifobuf.c
  ${_pj}/file_access_unistd.c
  ${_pj}/file_io_ansi.c
  ${_pj}/guid.c
  ${_pj}/guid_simple.c
  ${_pj}/hash.c
  ${_pj}/ioqueue_select.c
  ${_pj}/ip_helper_generic.c
  ${_pj}/list.c
  ${_pj}/lock.c
  ${_pj}/log.c
  ${_pj}/log_writer_stdout.c
  ${_pj}/os_core_freertos.c
  ${_pj}/os_error_unix.c
  ${_pj}/os_info.c
  ${_pj}/os_time_common.c
  ${_pj}/os_time_unix.c
  ${_pj}/os_timestamp_common.c
  ${_pj}/os_timestamp_freertos.c
  ${_pj}/pool.c
  ${_pj}/pool_buf.c
  ${_pj}/pool_caching.c
  ${_pj}/pool_dbg.c
  ${_pj}/pool_policy_malloc.c
  ${_pj}/rand.c
  ${_pj}/rbtree.c
  ${_pj}/sock_bsd.c
  ${_pj}/sock_common.c
  ${_pj}/sock_qos_bsd.c
  ${_pj}/sock_qos_common.c
  ${_pj}/sock_select.c
  ${_pj}/ssl_sock_common.c
  ${_pj}/ssl_sock_dump.c
  ${_pj}/string.c
  ${_pj}/timer.c
  ${_pj}/types.c
  ${_pj}/unittest.c
)
target_include_directories(pjproject_pjlib INTERFACE
  ${PJPROJECT_PATH}/pjlib/include)
target_compile_definitions(pjproject_pjlib INTERFACE PJ_FREERTOS=1)

# ----------------------------------------------------------------------------
# PJLIB-UTIL
# ----------------------------------------------------------------------------
set(_pju "${PJPROJECT_PATH}/pjlib-util/src/pjlib-util")

add_library(pjproject_pjlib_util INTERFACE)
target_sources(pjproject_pjlib_util INTERFACE
  ${_pju}/base64.c
  ${_pju}/cli.c
  ${_pju}/cli_console.c
  ${_pju}/cli_telnet.c
  ${_pju}/crc32.c
  ${_pju}/dns.c
  ${_pju}/dns_dump.c
  ${_pju}/dns_server.c
  ${_pju}/errno.c
  ${_pju}/getopt.c
  ${_pju}/hmac_md5.c
  ${_pju}/hmac_sha1.c
  ${_pju}/http_client.c
  ${_pju}/json.c
  ${_pju}/md5.c
  ${_pju}/pcap.c
  ${_pju}/resolver.c
  ${_pju}/scanner.c
  ${_pju}/sha1.c
  ${_pju}/srv_resolver.c
  ${_pju}/string.c
  ${_pju}/stun_simple.c
  ${_pju}/stun_simple_client.c
  ${_pju}/websock.c
  ${_pju}/xml.c
)
target_include_directories(pjproject_pjlib_util INTERFACE
  ${PJPROJECT_PATH}/pjlib-util/include)
target_link_libraries(pjproject_pjlib_util INTERFACE pjproject_pjlib)

# ----------------------------------------------------------------------------
# PJNATH
# ----------------------------------------------------------------------------
set(_pjn "${PJPROJECT_PATH}/pjnath/src/pjnath")

add_library(pjproject_pjnath INTERFACE)
target_sources(pjproject_pjnath INTERFACE
  ${_pjn}/errno.c
  ${_pjn}/ice_session.c
  ${_pjn}/ice_strans.c
  ${_pjn}/nat_detect.c
  ${_pjn}/stun_auth.c
  ${_pjn}/stun_msg.c
  ${_pjn}/stun_msg_dump.c
  ${_pjn}/stun_session.c
  ${_pjn}/stun_sock.c
  ${_pjn}/stun_transaction.c
  ${_pjn}/turn_session.c
  ${_pjn}/turn_sock.c
  ${_pjn}/upnp.c
)
target_include_directories(pjproject_pjnath INTERFACE
  ${PJPROJECT_PATH}/pjnath/include)
target_link_libraries(pjproject_pjnath INTERFACE pjproject_pjlib_util)

# ----------------------------------------------------------------------------
# PJMEDIA-AUDIODEV
# ----------------------------------------------------------------------------
set(_pja "${PJPROJECT_PATH}/pjmedia/src/pjmedia-audiodev")

add_library(pjproject_pjmedia_audiodev INTERFACE)
target_sources(pjproject_pjmedia_audiodev INTERFACE
  ${_pja}/audiodev.c
  ${_pja}/audiotest.c
  ${_pja}/errno.c
  ${_pja}/null_dev.c
  ${_pja}/pico_dev.c
)
target_include_directories(pjproject_pjmedia_audiodev INTERFACE
  ${PJPROJECT_PATH}/pjmedia/include)
target_link_libraries(pjproject_pjmedia_audiodev INTERFACE pjproject_pjlib)

# ----------------------------------------------------------------------------
# PJMEDIA (audio-focused, no video/FFmpeg/C++ AEC)
# ----------------------------------------------------------------------------
set(_pjm "${PJPROJECT_PATH}/pjmedia/src/pjmedia")

add_library(pjproject_pjmedia INTERFACE)
target_sources(pjproject_pjmedia INTERFACE
  ${_pjm}/alaw_ulaw.c
  ${_pjm}/alaw_ulaw_table.c
  ${_pjm}/audiodev.c
  ${_pjm}/av_sync.c
  ${_pjm}/bidirectional.c
  ${_pjm}/clock_thread.c
  ${_pjm}/codec.c
  ${_pjm}/conf_switch.c
  ${_pjm}/conf_thread.c
  ${_pjm}/conference.c
  ${_pjm}/converter.c
  ${_pjm}/delaybuf.c
  ${_pjm}/echo_common.c
  ${_pjm}/echo_port.c
  ${_pjm}/echo_suppress.c
  ${_pjm}/endpoint.c
  ${_pjm}/errno.c
  ${_pjm}/event.c
  ${_pjm}/format.c
  ${_pjm}/g711.c
  ${_pjm}/jbuf.c
  ${_pjm}/master_port.c
  ${_pjm}/mem_capture.c
  ${_pjm}/mem_player.c
  ${_pjm}/null_port.c
  ${_pjm}/plc_common.c
  ${_pjm}/port.c
  ${_pjm}/resample_port.c
  ${_pjm}/resample_resample.c
  ${_pjm}/rtcp.c
  ${_pjm}/rtcp_fb.c
  ${_pjm}/rtcp_xr.c
  ${_pjm}/rtp.c
  ${_pjm}/sdp.c
  ${_pjm}/sdp_cmp.c
  ${_pjm}/sdp_neg.c
  ${_pjm}/session.c
  ${_pjm}/silencedet.c
  ${_pjm}/sound_port.c
  ${_pjm}/splitcomb.c
  ${_pjm}/stereo_port.c
  ${_pjm}/stream.c
  ${_pjm}/stream_common.c
  ${_pjm}/stream_info.c
  ${_pjm}/tone_detector.c
  ${_pjm}/tonegen.c
  ${_pjm}/transport_adapter_sample.c
  ${_pjm}/transport_loop.c
  ${_pjm}/transport_srtp.c
  ${_pjm}/transport_udp.c
  ${_pjm}/txt_stream.c
  ${_pjm}/types.c
  ${_pjm}/wav_player.c
  ${_pjm}/wav_playlist.c
  ${_pjm}/wav_writer.c
  ${_pjm}/wave.c
  ${_pjm}/wsola.c
)
target_include_directories(pjproject_pjmedia INTERFACE
  ${PJPROJECT_PATH}/pjmedia/include
  ${PJPROJECT_PATH}/pjnath/include)
target_link_libraries(pjproject_pjmedia INTERFACE
  pjproject_pjmedia_audiodev
  pjproject_pjlib_util
  m)

# ----------------------------------------------------------------------------
# PJMEDIA-CODEC (built-in codecs controlled by PJMEDIA_HAS_*_CODEC)
# ----------------------------------------------------------------------------
set(_pjc "${PJPROJECT_PATH}/pjmedia/src/pjmedia-codec")

add_library(pjproject_pjmedia_codec INTERFACE)
target_sources(pjproject_pjmedia_codec INTERFACE
  ${_pjc}/audio_codecs.c
  ${_pjc}/g722.c
  ${_pjc}/g722/g722_enc.c
  ${_pjc}/g722/g722_dec.c
  ${_pjc}/l16.c
)
target_include_directories(pjproject_pjmedia_codec INTERFACE
  ${PJPROJECT_PATH}/pjmedia/include)
target_link_libraries(pjproject_pjmedia_codec INTERFACE pjproject_pjmedia)

# ----------------------------------------------------------------------------
# PJSIP / PJSIP-SIMPLE / PJSIP-UA
# ----------------------------------------------------------------------------
set(_pjs "${PJPROJECT_PATH}/pjsip/src/pjsip")

add_library(pjproject_pjsip INTERFACE)
target_sources(pjproject_pjsip INTERFACE
  ${_pjs}/sip_auth_aka.c
  ${_pjs}/sip_auth_client.c
  ${_pjs}/sip_auth_msg.c
  ${_pjs}/sip_auth_parser.c
  ${_pjs}/sip_auth_server.c
  ${_pjs}/sip_config.c
  ${_pjs}/sip_dialog.c
  ${_pjs}/sip_endpoint.c
  ${_pjs}/sip_errno.c
  ${_pjs}/sip_msg.c
  ${_pjs}/sip_multipart.c
  ${_pjs}/sip_parser.c
  ${_pjs}/sip_resolve.c
  ${_pjs}/sip_tel_uri.c
  ${_pjs}/sip_transaction.c
  ${_pjs}/sip_transport.c
  ${_pjs}/sip_transport_loop.c
  ${_pjs}/sip_transport_tcp.c
  ${_pjs}/sip_transport_tls.c
  ${_pjs}/sip_transport_udp.c
  ${_pjs}/sip_ua_layer.c
  ${_pjs}/sip_uri.c
  ${_pjs}/sip_util.c
  ${_pjs}/sip_util_proxy.c
  ${_pjs}/sip_util_statefull.c
)
target_include_directories(pjproject_pjsip INTERFACE
  ${PJPROJECT_PATH}/pjsip/include)
target_link_libraries(pjproject_pjsip INTERFACE pjproject_pjlib_util)

set(_pjss "${PJPROJECT_PATH}/pjsip/src/pjsip-simple")

add_library(pjproject_pjsip_simple INTERFACE)
target_sources(pjproject_pjsip_simple INTERFACE
  ${_pjss}/dialog_info.c
  ${_pjss}/dlg_event.c
  ${_pjss}/errno.c
  ${_pjss}/evsub.c
  ${_pjss}/evsub_msg.c
  ${_pjss}/iscomposing.c
  ${_pjss}/mwi.c
  ${_pjss}/pidf.c
  ${_pjss}/presence.c
  ${_pjss}/presence_body.c
  ${_pjss}/publishc.c
  ${_pjss}/rpid.c
  ${_pjss}/xpidf.c
)
target_include_directories(pjproject_pjsip_simple INTERFACE
  ${PJPROJECT_PATH}/pjsip/include)
target_link_libraries(pjproject_pjsip_simple INTERFACE pjproject_pjsip)

set(_pjsu "${PJPROJECT_PATH}/pjsip/src/pjsip-ua")

add_library(pjproject_pjsip_ua INTERFACE)
target_sources(pjproject_pjsip_ua INTERFACE
  ${_pjsu}/sip_100rel.c
  ${_pjsu}/sip_inv.c
  ${_pjsu}/sip_reg.c
  ${_pjsu}/sip_replaces.c
  ${_pjsu}/sip_siprec.c
  ${_pjsu}/sip_timer.c
  ${_pjsu}/sip_xfer.c
)
target_include_directories(pjproject_pjsip_ua INTERFACE
  ${PJPROJECT_PATH}/pjsip/include)
target_link_libraries(pjproject_pjsip_ua INTERFACE
  pjproject_pjsip
  pjproject_pjmedia)

# ----------------------------------------------------------------------------
# Test suites (without main())
# ----------------------------------------------------------------------------
set(_pjt "${PJPROJECT_PATH}/pjlib/src/pjlib-test")

add_library(pjproject_pjlib_test INTERFACE)
target_sources(pjproject_pjlib_test INTERFACE
  ${_pjt}/activesock.c
  ${_pjt}/atomic.c
  ${_pjt}/atomic_slist.c
  ${_pjt}/echo_clt.c
  ${_pjt}/errno.c
  ${_pjt}/exception.c
  ${_pjt}/fifobuf.c
  ${_pjt}/file.c
  ${_pjt}/hash_test.c
  ${_pjt}/ioq_iocp_unreg_test.c
  ${_pjt}/ioq_perf.c
  ${_pjt}/ioq_stress_test.c
  ${_pjt}/ioq_tcp.c
  ${_pjt}/ioq_udp.c
  ${_pjt}/ioq_unreg.c
  ${_pjt}/list.c
  ${_pjt}/mutex.c
  ${_pjt}/os.c
  ${_pjt}/pool.c
  ${_pjt}/pool_perf.c
  ${_pjt}/rand.c
  ${_pjt}/rbtree.c
  ${_pjt}/select.c
  ${_pjt}/sleep.c
  ${_pjt}/sock.c
  ${_pjt}/sock_perf.c
  ${_pjt}/ssl_sock.c
  ${_pjt}/ssl_sock_stress.c
  ${_pjt}/string.c
  ${_pjt}/test.c
  ${_pjt}/thread.c
  ${_pjt}/timer.c
  ${_pjt}/timestamp.c
  ${_pjt}/udp_echo_srv_ioqueue.c
  ${_pjt}/udp_echo_srv_sync.c
  ${_pjt}/unittest_test.c
  ${_pjt}/util.c
)
target_include_directories(pjproject_pjlib_test INTERFACE ${_pjt})
target_link_libraries(pjproject_pjlib_test INTERFACE pjproject_pjlib)

set(_pjut "${PJPROJECT_PATH}/pjlib-util/src/pjlib-util-test")

add_library(pjproject_pjlib_util_test INTERFACE)
target_sources(pjproject_pjlib_util_test INTERFACE
  ${_pjut}/cli_telnet_test.c
  ${_pjut}/dns_packet_test.c
  ${_pjut}/encryption.c
  ${_pjut}/http_client.c
  ${_pjut}/json_test.c
  ${_pjut}/resolver_test.c
  ${_pjut}/stun.c
  ${_pjut}/test.c
  ${_pjut}/websock_test.c
  ${_pjut}/xml.c
)
target_include_directories(pjproject_pjlib_util_test INTERFACE ${_pjut})
target_link_libraries(pjproject_pjlib_util_test INTERFACE pjproject_pjlib_util)

set(_pjmt "${PJPROJECT_PATH}/pjmedia/src/test")

add_library(pjproject_pjmedia_test INTERFACE)
target_sources(pjproject_pjmedia_test INTERFACE
  ${_pjmt}/audio_stream_test.c
  ${_pjmt}/codec_vectors.c
  ${_pjmt}/conf_test.c
  ${_pjmt}/jbuf_test.c
  ${_pjmt}/mips_test.c
  ${_pjmt}/rtp_test.c
  ${_pjmt}/sdp_attr_test.c
  ${_pjmt}/sdp_neg_test.c
  ${_pjmt}/test.c
  ${_pjmt}/tone_detector_test.c
  ${_pjmt}/transport_srtp_test.c
  ${_pjmt}/txt_stream_test.c
)
target_include_directories(pjproject_pjmedia_test INTERFACE ${_pjmt})
target_link_libraries(pjproject_pjmedia_test INTERFACE
  pjproject_pjmedia_codec
  pjproject_pjmedia)

set(_pjst "${PJPROJECT_PATH}/pjsip/src/test")

add_library(pjproject_pjsip_test INTERFACE)
target_sources(pjproject_pjsip_test INTERFACE
  ${_pjst}/auth_async_test.c
  ${_pjst}/auth_srv_test.c
  ${_pjst}/dlg_core_test.c
  ${_pjst}/dlg_target_refresh_test.c
  ${_pjst}/dns_test.c
  ${_pjst}/inv_offer_answer_test.c
  ${_pjst}/msg_err_test.c
  ${_pjst}/msg_logger.c
  ${_pjst}/msg_test.c
  ${_pjst}/multipart_test.c
  ${_pjst}/regc_test.c
  ${_pjst}/srv_failover_test.c
  ${_pjst}/test.c
  ${_pjst}/transport_loop_test.c
  ${_pjst}/transport_tcp_test.c
  ${_pjst}/transport_test.c
  ${_pjst}/transport_udp_test.c
  ${_pjst}/tsx_basic_test.c
  ${_pjst}/tsx_bench.c
  ${_pjst}/tsx_uac_test.c
  ${_pjst}/tsx_uas_test.c
  ${_pjst}/txdata_test.c
  ${_pjst}/uri_test.c
)
target_include_directories(pjproject_pjsip_test INTERFACE ${_pjst})
target_link_libraries(pjproject_pjsip_test INTERFACE
  pjproject_pjsip_ua
  pjproject_pjsip_simple
  pjproject_pjsip
  pjproject_pjmedia_codec)

unset(_pj)
unset(_pju)
unset(_pjn)
unset(_pja)
unset(_pjm)
unset(_pjc)
unset(_pjs)
unset(_pjss)
unset(_pjsu)
unset(_pjt)
unset(_pjut)
unset(_pjmt)
unset(_pjst)

endif()
