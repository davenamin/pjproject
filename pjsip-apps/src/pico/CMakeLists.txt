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

if(NOT PICO_SDK_PATH AND DEFINED ENV{PICO_SDK_PATH})
  set(PICO_SDK_PATH $ENV{PICO_SDK_PATH} CACHE PATH "Path to the Pico SDK")
endif()
include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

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
  pico_rand
  FreeRTOS-Kernel-Heap4
)
# PJLIB handles malloc() failing, rather than the SDK's panic
target_compile_definitions(pico_app_common INTERFACE PICO_MALLOC_PANIC=0)
target_compile_options(pico_app_common INTERFACE -Os -ffunction-sections -fdata-sections)
target_link_options(pico_app_common INTERFACE -Wl,--gc-sections)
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

if(PICO_NET STREQUAL "wifi")
  set(_pico_usb_default ON)
else()
  set(_pico_usb_default OFF)
endif()
option(PICO_STDIO_USB "Enable USB CDC serial console alongside UART0" ${_pico_usb_default})

function(pico_app_target target)
  # The application's include directories come first, for its
  # FreeRTOSConfig.h, lwipopts.h and pj/config_site.h
  target_include_directories(${target} BEFORE PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/config)
  target_link_libraries(${target} pico_app_common)
  pico_enable_stdio_uart(${target} 1)
  if(PICO_STDIO_USB)
    pico_enable_stdio_usb(${target} 1)
  else()
    pico_enable_stdio_usb(${target} 0)
  endif()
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

# RP2040 PIO I2S + DMA hardware audio shim (linked into pico_ua for both
# sim and wifi builds so its flash and 5 KB static DMA buffer RAM are always
# measured in the budget)
add_library(pico_i2s_hw INTERFACE)
target_sources(pico_i2s_hw INTERFACE
  ${CMAKE_CURRENT_LIST_DIR}/common/pico_i2s_hw.c
)
target_link_libraries(pico_i2s_hw INTERFACE
  hardware_pio
  hardware_dma
  hardware_irq
  hardware_clocks
  hardware_pwm
)

# Pico W SIP + G.711 RTP + I2S audio user agent
add_executable(pico_ua pico_ua/pico_ua.c)
pico_generate_pio_header(pico_ua ${CMAKE_CURRENT_LIST_DIR}/common/pico_i2s.pio)
target_compile_definitions(pico_ua PRIVATE
  PICO_APP_TASK_STACK_SIZE=6144
  configTOTAL_HEAP_SIZE=26624
  PBUF_POOL_SIZE=8
  MEM_SIZE=8192
)
target_link_libraries(pico_ua
  pjproject_pjsip_ua
  pjproject_pjsip
  pjproject_pjmedia_codec
  pjproject_pjmedia
  pico_i2s_hw
)
pico_app_target(pico_ua)

# Standalone Toy Phone firmware (auto-STA/AP Wi-Fi, UDP discovery, Ring-All
# SIP calling, CALL/VOL buttons, WS2812B status LEDs, INMP441 + MAX98357A I2S)
set(TOY_WIFI_SSID "ToyPhoneNet" CACHE STRING "Toy phone Wi-Fi SSID to join or host")
set(TOY_WIFI_PASSWORD "toyphone123" CACHE STRING "Toy phone Wi-Fi WPA2 password (empty for open)")
set(TOY_DEFAULT_SPK_VOL "50" CACHE STRING "Toy phone default speaker volume (0-100)")
set(TOY_MIC_GAIN_DB "18" CACHE STRING "Toy phone I2S mic gain in dB (0-48)")
set(TOY_WS2812_COUNT "1" CACHE STRING "Number of WS2812B LEDs on TOY_PIN_WS2812 (1-4)")
option(TOY_VOLUME_PARENT_LOCK "Lock runtime volume changes; hold CALL at power-on to set volume" OFF)

set(TOY_PHONE_SRCS
  toy_phone/toy_phone.c
  toy_phone/toy_net.c
  toy_phone/toy_nv.c
  toy_phone/toy_ui.c
)
if(PICO_NET STREQUAL "wifi")
  list(APPEND TOY_PHONE_SRCS toy_phone/toy_dhcp.c)
endif()

add_executable(toy_phone ${TOY_PHONE_SRCS})
pico_generate_pio_header(toy_phone ${CMAKE_CURRENT_LIST_DIR}/common/pico_i2s.pio)
pico_generate_pio_header(toy_phone ${CMAKE_CURRENT_LIST_DIR}/toy_phone/ws2812.pio)
target_include_directories(toy_phone PRIVATE ${CMAKE_CURRENT_LIST_DIR}/toy_phone)
target_compile_definitions(toy_phone PRIVATE
  PICO_APP_CUSTOM_BOOT=1
  PICO_APP_TASK_STACK_SIZE=6144
  configTOTAL_HEAP_SIZE=26624
  PBUF_POOL_SIZE=8
  MEM_SIZE=8192
  TOY_WIFI_SSID=\"${TOY_WIFI_SSID}\"
  TOY_WIFI_PASSWORD=\"${TOY_WIFI_PASSWORD}\"
  TOY_DEFAULT_SPK_VOL=${TOY_DEFAULT_SPK_VOL}
  TOY_MIC_GAIN_DB=${TOY_MIC_GAIN_DB}
  TOY_WS2812_COUNT=${TOY_WS2812_COUNT}
  TOY_VOLUME_PARENT_LOCK=$<BOOL:${TOY_VOLUME_PARENT_LOCK}>
)
target_link_libraries(toy_phone
  pjproject_pjsip_ua
  pjproject_pjsip
  pjproject_pjmedia_codec
  pjproject_pjmedia
  pico_i2s_hw
  pico_unique_id
)
if(PICO_NET STREQUAL "wifi")
  target_link_libraries(toy_phone hardware_flash)
endif()
pico_app_target(toy_phone)

