# pjproject samples for the Raspberry Pi Pico W, on FreeRTOS and lwIP.
#
#   export PICO_SDK_PATH=... FREERTOS_KERNEL_PATH=...
#   cmake -S pjsip-apps/src/pico -B build-pico -DPICO_BOARD=pico_w \
#         -DWIFI_SSID=... -DWIFI_PASSWORD=...
#   cmake --build build-pico
#
# PICO_NET selects the network:
#   wifi   the Pico W's CYW43 Wi-Fi (default)
#   sim    SLIP on UART1 (GP4/GP5), for the emulator in tests/pico-sim
#   none   lwIP's loopback interface only
cmake_minimum_required(VERSION 3.13)

include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

if(NOT FREERTOS_KERNEL_PATH AND DEFINED ENV{FREERTOS_KERNEL_PATH})
  set(FREERTOS_KERNEL_PATH $ENV{FREERTOS_KERNEL_PATH})
endif()
if(NOT FREERTOS_KERNEL_PATH)
  message(FATAL_ERROR "Set FREERTOS_KERNEL_PATH to the FreeRTOS kernel, "
    "e.g. https://github.com/raspberrypi/FreeRTOS-Kernel")
endif()
include(${FREERTOS_KERNEL_PATH}/portable/ThirdParty/GCC/RP2040/FreeRTOS_Kernel_import.cmake)

project(pjproject_pico C CXX ASM)
set(CMAKE_C_STANDARD 11)

if(NOT PICO_BOARD STREQUAL "pico_w")
  message(FATAL_ERROR "Only PICO_BOARD=pico_w is supported")
endif()

pico_sdk_init()

include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/pico/pjproject.cmake)

set(PICO_NET wifi CACHE STRING "Network: wifi, sim or none")
set_property(CACHE PICO_NET PROPERTY STRINGS wifi sim none)

# The frame shared by the samples: FreeRTOS, network, console arguments
add_library(pico_app_common INTERFACE)
target_sources(pico_app_common INTERFACE
  ${CMAKE_CURRENT_LIST_DIR}/common/pico_main.c
  ${CMAKE_CURRENT_LIST_DIR}/common/pico_net.c
  ${CMAKE_CURRENT_LIST_DIR}/common/pico_syscalls.c
)
target_include_directories(pico_app_common INTERFACE
  ${CMAKE_CURRENT_LIST_DIR}/config
  ${CMAKE_CURRENT_LIST_DIR}/common
)
target_link_libraries(pico_app_common INTERFACE
  pico_stdlib
  FreeRTOS-Kernel-Heap4
)
# PJLIB handles malloc() failing, rather than the SDK's panic
target_compile_definitions(pico_app_common INTERFACE PICO_MALLOC_PANIC=0)
if(PICO_NET STREQUAL "wifi")
  if(NOT WIFI_SSID)
    message(WARNING "WIFI_SSID is not set")
  endif()
  target_compile_definitions(pico_app_common INTERFACE
    PICO_NET_WIFI=1
    WIFI_SSID=\"${WIFI_SSID}\"
    WIFI_PASSWORD=\"${WIFI_PASSWORD}\"
  )
  target_link_libraries(pico_app_common INTERFACE
    pico_cyw43_arch_lwip_sys_freertos)
elseif(PICO_NET STREQUAL "sim" OR PICO_NET STREQUAL "none")
  target_link_libraries(pico_app_common INTERFACE
    pico_lwip_freertos
    pico_async_context_freertos
  )
  if(PICO_NET STREQUAL "sim")
    target_sources(pico_app_common INTERFACE
      ${CMAKE_CURRENT_LIST_DIR}/common/pico_sio_uart.c)
    target_compile_definitions(pico_app_common INTERFACE PICO_NET_SIM=1)
    target_link_libraries(pico_app_common INTERFACE hardware_uart)
  endif()
else()
  message(FATAL_ERROR "Unknown PICO_NET ${PICO_NET}")
endif()

function(pico_app_target target)
  # The application's include directories come first, for its
  # FreeRTOSConfig.h, lwipopts.h and pj/config_site.h
  target_include_directories(${target} BEFORE PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/config)
  target_link_libraries(${target} pico_app_common)
  pico_enable_stdio_uart(${target} 1)
  pico_enable_stdio_usb(${target} 0)
  pico_add_extra_outputs(${target})
endfunction()

# pjlib-test
add_executable(pjlib_test
  pjlib_test/pjlib_test.c
  ${PJPROJECT_PATH}/pjlib/src/pjlib-test/main.c
)
set_source_files_properties(${PJPROJECT_PATH}/pjlib/src/pjlib-test/main.c
  PROPERTIES COMPILE_DEFINITIONS main=pjlib_test_main)
target_compile_definitions(pjlib_test PRIVATE
  configTOTAL_HEAP_SIZE=114688
  PICO_APP_TASK_STACK_SIZE=16384
  MEM_SIZE=24000
  GROUP_FILE=0
  INCLUDE_IOQUEUE_STRESS_TEST=0
  INCLUDE_RBTREE_TEST=0
  INCLUDE_TIMER_TEST=0
  PJ_EXCLUDE_BENCHMARK_TESTS=1
)
target_link_libraries(pjlib_test pjproject_pjlib_test)
pico_app_target(pjlib_test)

# UDP echo check of the network
add_executable(netcheck netcheck/netcheck.c)
target_link_libraries(netcheck pjproject_pjlib)
pico_app_target(netcheck)
