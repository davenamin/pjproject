/* PJPROJECT settings for the Raspberry Pi Pico W */

/* At most MEMP_NUM_NETCONN sockets exist in lwIP */
#define PJ_IOQUEUE_MAX_HANDLES          16

/* Thread stacks are allocated from the FreeRTOS heap */
#define PJ_THREAD_DEFAULT_STACK_SIZE    4096

/* pj_log() formats each message in a buffer of this size on the stack */
#define PJ_LOG_MAX_SIZE                 512

#define PJ_HAS_IPV6                     0
