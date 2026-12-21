# pjproject for the Raspberry Pi Pico SDK, on FreeRTOS with lwIP sockets.
#
# include() this file from a Pico SDK project after pico_sdk_init(). It
# defines INTERFACE libraries, as the Pico SDK does for its own: their
# sources are compiled as part of the application target, so they see its
# FreeRTOSConfig.h, lwipopts.h and pj/config_site.h. These must be in an
# include directory of the application target, which comes before
# pjproject's own on the compiler command line.
#
#   pjproject_pjlib        PJLIB
#   pjproject_pjlib_test   PJLIB test suite, without its main()
#
# The application also links a FreeRTOS kernel, an lwIP running on FreeRTOS
# (e.g. pico_cyw43_arch_lwip_sys_freertos) and pico_stdlib. See
# pjsip-apps/src/pico for an example and the settings these need.

get_filename_component(PJPROJECT_PATH "${CMAKE_CURRENT_LIST_DIR}/../.."
  ABSOLUTE)

if(NOT TARGET pjproject_pjlib)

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
target_compile_definitions(pjproject_pjlib INTERFACE
  PJ_FREERTOS=1
  PJ_FREERTOS_TIMESTAMP_US_FUNC=time_us_64
  "PJ_FREERTOS_TIMESTAMP_US_HEADER=\"pico/time.h\""
)
target_link_libraries(pjproject_pjlib INTERFACE pico_time)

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

unset(_pj)
unset(_pjt)

endif()
