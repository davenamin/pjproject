/* PJPROJECT settings for Tier 1 FreeRTOS-Posix + lwIP tests.
 * Uses the same PJ_CONFIG_PICO preset, with extra ioqueue handles / modules
 * allowed for the full upstream test suites.
 */
#define PJ_CONFIG_PICO                  1
#ifndef PJ_IOQUEUE_MAX_HANDLES
#   define PJ_IOQUEUE_MAX_HANDLES       48
#endif
#ifndef PJSIP_MAX_MODULE
#   define PJSIP_MAX_MODULE             32
#endif
#ifndef PJSIP_MAX_RESOLVED_ADDRESSES
#   define PJSIP_MAX_RESOLVED_ADDRESSES 6
#endif
#ifndef PJ_THREAD_DEFAULT_STACK_SIZE
#   define PJ_THREAD_DEFAULT_STACK_SIZE 16384
#endif

#include <pj/config_site_sample.h>
