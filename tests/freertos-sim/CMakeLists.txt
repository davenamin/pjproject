# Tier 1 native Linux FreeRTOS-Posix + lwIP test runner for pjproject.
#
# Runs the exact same FreeRTOS + lwIP port code (os_core_freertos.c,
# os_freertos.h, sock_bsd.c, ip_helper_generic.c, pico_dev.c) natively on
# Linux with full RAM and speed, so all upstream test suites and audio/SIP
# integration tests can run autonomously.
#
#   cmake -G Ninja -S tests/freertos-sim -B build-freertos-sim \
#         -DFREERTOS_KERNEL_PATH=/path/to/FreeRTOS-Kernel \
#         -DLWIP_DIR=/path/to/lwip
#   cmake --build build-freertos-sim
cmake_minimum_required(VERSION 3.16)
project(pjproject_freertos_sim C)
set(CMAKE_C_STANDARD 11)

if(NOT FREERTOS_KERNEL_PATH AND DEFINED ENV{FREERTOS_KERNEL_PATH})
  set(FREERTOS_KERNEL_PATH $ENV{FREERTOS_KERNEL_PATH} CACHE PATH "FreeRTOS-Kernel path")
endif()
if(NOT FREERTOS_KERNEL_PATH)
  message(FATAL_ERROR "Set FREERTOS_KERNEL_PATH")
endif()

if(NOT LWIP_DIR AND DEFINED ENV{LWIP_DIR})
  set(LWIP_DIR $ENV{LWIP_DIR} CACHE PATH "lwIP root directory")
elseif(NOT LWIP_DIR AND DEFINED ENV{PICO_SDK_PATH})
  set(LWIP_DIR "$ENV{PICO_SDK_PATH}/lib/lwip" CACHE PATH "lwIP root directory")
endif()
if(NOT LWIP_DIR)
  message(FATAL_ERROR "Set LWIP_DIR (or PICO_SDK_PATH)")
endif()

# FreeRTOS-Kernel on GCC_POSIX
set(FREERTOS_PORT GCC_POSIX CACHE STRING "" FORCE)
set(FREERTOS_HEAP 4 CACHE STRING "" FORCE)
add_library(freertos_config INTERFACE)
target_include_directories(freertos_config INTERFACE
  ${CMAKE_CURRENT_LIST_DIR}/config)
add_subdirectory(${FREERTOS_KERNEL_PATH} freertos_kernel)

# lwIP + FreeRTOS sys_arch
include(${LWIP_DIR}/src/Filelists.cmake)
add_library(lwip_freertos STATIC
  ${lwipcore_SRCS}
  ${lwipcore4_SRCS}
  ${lwipapi_SRCS}
  ${LWIP_DIR}/contrib/ports/freertos/sys_arch.c
)
target_include_directories(lwip_freertos PUBLIC
  ${CMAKE_CURRENT_LIST_DIR}/config
  ${LWIP_DIR}/src/include
  ${LWIP_DIR}/contrib/ports/freertos/include
)
target_link_libraries(lwip_freertos PUBLIC freertos_kernel)

# pjproject FreeRTOS+lwIP libraries
include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/freertos/pjproject.cmake)

add_library(freertos_sim_common INTERFACE)
target_sources(freertos_sim_common INTERFACE
  ${CMAKE_CURRENT_LIST_DIR}/common/freertos_sim_main.c
)
target_compile_definitions(freertos_sim_common INTERFACE
  PJ_FREERTOS_TIMESTAMP_US_HEADER=\"freertos_sim_time.h\"
  PJ_FREERTOS_TIMESTAMP_US_FUNC=freertos_sim_time_us
)
target_link_libraries(freertos_sim_common INTERFACE
  lwip_freertos
  freertos_kernel
  pthread
)
target_link_options(freertos_sim_common INTERFACE
  -Wl,--wrap=pthread_cond_wait
  -Wl,--wrap=malloc
  -Wl,--wrap=calloc
  -Wl,--wrap=realloc
  -Wl,--wrap=free
  -Wl,--wrap=puts
  -Wl,--wrap=printf
  -Wl,--wrap=vprintf
  -Wl,--wrap=fprintf
  -Wl,--wrap=vfprintf
  -Wl,--wrap=fwrite
  -Wl,--wrap=fflush
)

function(freertos_sim_target target)
  target_include_directories(${target} BEFORE PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/config)
  target_link_libraries(${target} freertos_sim_common)
endfunction()

# 1. Dedicated Pico port unit + audio RTP loopback tests
add_executable(pico_port_tests tests/pico_port_tests.c)
target_link_libraries(pico_port_tests
  pjproject_pjmedia_codec
  pjproject_pjmedia
  pjproject_pjlib_util)
freertos_sim_target(pico_port_tests)

# 2. Upstream pjlib-test
add_executable(freertos_pjlib_test
  ${PJPROJECT_PATH}/pjlib/src/pjlib-test/main.c)
set_source_files_properties(${PJPROJECT_PATH}/pjlib/src/pjlib-test/main.c
  PROPERTIES COMPILE_DEFINITIONS main=app_main)
target_compile_definitions(freertos_pjlib_test PRIVATE
  PJ_EXCLUDE_BENCHMARK_TESTS=1
  INCLUDE_IOQUEUE_STRESS_TEST=0)
target_link_libraries(freertos_pjlib_test pjproject_pjlib_test)
freertos_sim_target(freertos_pjlib_test)

# 3. Upstream pjlib-util-test
add_executable(freertos_pjlib_util_test
  ${PJPROJECT_PATH}/pjlib-util/src/pjlib-util-test/main.c)
set_source_files_properties(${PJPROJECT_PATH}/pjlib-util/src/pjlib-util-test/main.c
  PROPERTIES COMPILE_DEFINITIONS main=app_main)
target_link_libraries(freertos_pjlib_util_test pjproject_pjlib_util_test)
freertos_sim_target(freertos_pjlib_util_test)

# 4. Upstream pjmedia-test (excluding file-backed jbuf/codec_vectors and AI port)
add_executable(freertos_pjmedia_test
  ${PJPROJECT_PATH}/pjmedia/src/test/main.c)
set_source_files_properties(${PJPROJECT_PATH}/pjmedia/src/test/main.c
  PROPERTIES COMPILE_DEFINITIONS main=app_main)
target_compile_definitions(freertos_pjmedia_test PRIVATE
  PJ_EXCLUDE_BENCHMARK_TESTS=1
  HAS_JBUF_TEST=0
  HAS_CODEC_VECTOR_TEST=0
  HAS_AI_PORT_TEST=0)
target_link_libraries(freertos_pjmedia_test pjproject_pjmedia_test)
freertos_sim_target(freertos_pjmedia_test)

# 5. Upstream pjsip-test (without pjsua-lib)
add_executable(freertos_pjsip_test
  ${PJPROJECT_PATH}/pjsip/src/test/main.c)
set_source_files_properties(${PJPROJECT_PATH}/pjsip/src/test/main.c
  PROPERTIES COMPILE_DEFINITIONS main=app_main)
target_compile_definitions(freertos_pjsip_test PRIVATE
  PJ_EXCLUDE_BENCHMARK_TESTS=1
  INCLUDE_PJSUA_AUTH_TEST=0
  INCLUDE_PJSUA_CALL_TEST=0
  INCLUDE_PJSUA_ACC_TEST=0
  INCLUDE_PJSUA_PRES_TEST=0
  INCLUDE_PJSUA_DNS_TEST=0)
target_link_libraries(freertos_pjsip_test pjproject_pjsip_test)
freertos_sim_target(freertos_pjsip_test)
