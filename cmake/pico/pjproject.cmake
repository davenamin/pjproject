# pjproject for the Raspberry Pi Pico SDK, on FreeRTOS with lwIP sockets.
#
# include() this file from a Pico SDK project after pico_sdk_init(). It
# includes cmake/freertos/pjproject.cmake to define INTERFACE libraries for
# PJLIB, PJLIB-UTIL, PJNATH, PJMEDIA, PJSIP and their test suites, then adds
# the Pico SDK's 64-bit microsecond clock hook.
#
# The application target must provide FreeRTOSConfig.h, lwipopts.h and
# pj/config_site.h in an include directory placed BEFORE pjproject's own,
# and link FreeRTOS, lwIP-on-FreeRTOS and pico_stdlib.

include(${CMAKE_CURRENT_LIST_DIR}/../freertos/pjproject.cmake)

target_compile_definitions(pjproject_pjlib INTERFACE
  PJ_FREERTOS_TIMESTAMP_US_FUNC=time_us_64
  "PJ_FREERTOS_TIMESTAMP_US_HEADER=\"pico/time.h\""
)
target_link_libraries(pjproject_pjlib INTERFACE pico_time)
