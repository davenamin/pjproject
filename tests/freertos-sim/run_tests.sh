#!/usr/bin/env bash
# Tier 1 autonomous test suite: runs pjproject's FreeRTOS + lwIP port natively
# on Linux using FreeRTOS-Posix + lwIP (same port code as Raspberry Pi Pico W).
set -euo pipefail

BUILD_DIR="${1:-/home/antigravity/pico-builds/freertos-sim}"

echo "=== [1/5] pico_port_tests (IP discovery, TLS gen-counter, manual-reset event, pico_dev RTP audio loopback) ==="
"$BUILD_DIR/pico_port_tests"

echo ""
echo "=== [2/5] freertos_pjlib_test (10 essential + core features) ==="
"$BUILD_DIR/freertos_pjlib_test" -w 0 \
  rand_test rbtree_test hash_test timestamp_test atomic_test \
  sock_test select_test udp_ioqueue_test tcp_ioqueue_test

echo ""
echo "=== [3/5] freertos_pjlib_util_test ==="
"$BUILD_DIR/freertos_pjlib_util_test" -w 0 \
  xml_test json_test encryption_test encryption_benchmark \
  stun_test dns_packet_test cli_telnet_test

echo ""
echo "=== [4/5] freertos_pjmedia_test (SDP, conference bridge, tone detector, text & audio streams) ==="
"$BUILD_DIR/freertos_pjmedia_test" -w 0

echo ""
echo "=== [5/5] freertos_pjsip_test (URI, msg, multipart, txdata, auth, dialog, INVITE offer/answer, transport, tsx) ==="
"$BUILD_DIR/freertos_pjsip_test" -w 0 \
  uri_test msg_test msg_err_test multipart_test txdata_test \
  auth_srv_test dlg_core_test dlg_ack_resolve_test \
  transport_loop_multi_test inv_offer_answer_test \
  dlg_target_refresh_test tsx_send_cb_terminate_test \
  transport_rx_overflow_test auth_async_test

echo ""
echo "ALL TIER 1 FREERTOS+LWIP TESTS PASSED!"
