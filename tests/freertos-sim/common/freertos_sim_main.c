/*
 * FreeRTOS-Posix + lwIP runner frame for Tier 1 autonomous testing of
 * pjproject's FreeRTOS + lwIP port at native Linux speed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"

#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"

int app_main(int argc, char *argv[]);

static int g_argc;
static char **g_argv;
static SemaphoreHandle_t tcpip_ready;
static struct netif sim_netif;

static err_t sim_netif_output(struct netif *netif, struct pbuf *p,
                              const ip4_addr_t *ipaddr)
{
    /* Deliver packets addressed to our own IP via lwIP loopback; fail
     * unreachable addresses immediately so TCP connect tests don't hang.
     */
    if (ip4_addr_cmp(ipaddr, netif_ip4_addr(netif)))
        return netif_loop_output(netif, p);
    return ERR_RTE;
}

static err_t sim_netif_init(struct netif *netif)
{
    netif->name[0] = 's';
    netif->name[1] = 'i';
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    netif->output = sim_netif_output;
    return ERR_OK;
}

static void tcpip_done_cb(void *arg)
{
    (void)arg;
    xSemaphoreGive(tcpip_ready);
}

static void init_lwip_net(void)
{
    ip4_addr_t addr, mask, gw;

    tcpip_ready = xSemaphoreCreateBinary();
    tcpip_init(tcpip_done_cb, NULL);
    xSemaphoreTake(tcpip_ready, portMAX_DELAY);

    ip4addr_aton("10.0.2.15", &addr);
    ip4addr_aton("255.255.255.0", &mask);
    ip4addr_aton("10.0.2.2", &gw);

    LOCK_TCPIP_CORE();
    netif_add(&sim_netif, &addr, &mask, &gw, NULL, sim_netif_init, tcpip_input);
    netif_set_hostname(&sim_netif, "freertos-sim");
    netif_set_default(&sim_netif);
    netif_set_up(&sim_netif);
    netif_set_link_up(&sim_netif);
    UNLOCK_TCPIP_CORE();
}

#include <pthread.h>
#include <signal.h>
#include <stdarg.h>

static void unlock_mutex_cleanup(void *arg)
{
    pthread_mutex_unlock((pthread_mutex_t *)arg);
}

int __real_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);

int __wrap_pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    int r;
    pthread_cleanup_push(unlock_mutex_cleanup, mutex);
    r = __real_pthread_cond_wait(cond, mutex);
    pthread_cleanup_pop(0);
    return r;
}

static inline void sigmask_enter(sigset_t *old)
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);
    sigaddset(&mask, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &mask, old);
}

static inline void sigmask_leave(const sigset_t *old)
{
    pthread_sigmask(SIG_SETMASK, old, NULL);
}

void *__real_malloc(size_t size);
void *__real_calloc(size_t nmemb, size_t size);
void *__real_realloc(void *ptr, size_t size);
void  __real_free(void *ptr);
int   __real_puts(const char *s);
int   __real_vprintf(const char *fmt, va_list ap);
int   __real_vfprintf(FILE *stream, const char *fmt, va_list ap);
size_t __real_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream);
int   __real_fflush(FILE *stream);

void *__wrap_malloc(size_t size)
{
    sigset_t old;
    void *p;
    sigmask_enter(&old);
    p = __real_malloc(size);
    sigmask_leave(&old);
    return p;
}

void *__wrap_calloc(size_t nmemb, size_t size)
{
    sigset_t old;
    void *p;
    sigmask_enter(&old);
    p = __real_calloc(nmemb, size);
    sigmask_leave(&old);
    return p;
}

void *__wrap_realloc(void *ptr, size_t size)
{
    sigset_t old;
    void *p;
    sigmask_enter(&old);
    p = __real_realloc(ptr, size);
    sigmask_leave(&old);
    return p;
}

void __wrap_free(void *ptr)
{
    sigset_t old;
    sigmask_enter(&old);
    __real_free(ptr);
    sigmask_leave(&old);
}

int __wrap_puts(const char *s)
{
    sigset_t old;
    int r;
    sigmask_enter(&old);
    r = __real_puts(s);
    sigmask_leave(&old);
    return r;
}

int __wrap_vprintf(const char *fmt, va_list ap)
{
    sigset_t old;
    int r;
    sigmask_enter(&old);
    r = __real_vprintf(fmt, ap);
    sigmask_leave(&old);
    return r;
}

int __wrap_printf(const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __wrap_vprintf(fmt, ap);
    va_end(ap);
    return r;
}

int __wrap_vfprintf(FILE *stream, const char *fmt, va_list ap)
{
    sigset_t old;
    int r;
    sigmask_enter(&old);
    r = __real_vfprintf(stream, fmt, ap);
    sigmask_leave(&old);
    return r;
}

int __wrap_fprintf(FILE *stream, const char *fmt, ...)
{
    va_list ap;
    int r;
    va_start(ap, fmt);
    r = __wrap_vfprintf(stream, fmt, ap);
    va_end(ap);
    return r;
}

size_t __wrap_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    sigset_t old;
    size_t r;
    sigmask_enter(&old);
    r = __real_fwrite(ptr, size, nmemb, stream);
    sigmask_leave(&old);
    return r;
}

int __wrap_fflush(FILE *stream)
{
    sigset_t old;
    int r;
    sigmask_enter(&old);
    r = __real_fflush(stream);
    sigmask_leave(&old);
    return r;
}

static void main_task(void *arg)
{
    int rc;

    (void)arg;
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    init_lwip_net();
    rc = app_main(g_argc, g_argv);
    fflush(stdout);
    fflush(stderr);
    _exit(rc);
}

void vApplicationMallocFailedHook(void)
{
    fprintf(stderr, "FreeRTOS malloc failed\n");
    _exit(99);
}

int main(int argc, char *argv[])
{
    g_argc = argc;
    g_argv = argv;

    xTaskCreate(main_task, "app", 16384, NULL, tskIDLE_PRIORITY + 2, NULL);
    vTaskStartScheduler();
    return 1;
}
