/*
 * Copyright (C) 2026 Teluu Inc. (http://www.teluu.com)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/*
 * PJLIB OS core for FreeRTOS: threads are FreeRTOS tasks, and mutexes,
 * semaphores and events are built on FreeRTOS semaphores.
 *
 * pj_init() and every other PJLIB function must be called from a task,
 * after vTaskStartScheduler(), never from an interrupt handler.
 */
#include <pj/os.h>
#include <pj/assert.h>
#include <pj/pool.h>
#include <pj/log.h>
#include <pj/string.h>
#include <pj/guid.h>
#include <pj/except.h>
#include <pj/errno.h>
#include <pj/hash.h>

#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "event_groups.h"

#if !PJ_HAS_THREADS
#   error "os_core_freertos.c requires PJ_HAS_THREADS"
#endif

#if PJ_FREERTOS_TLS_INDEX >= configNUM_THREAD_LOCAL_STORAGE_POINTERS
#   error "PJ_FREERTOS_TLS_INDEX must be lower than " \
          "configNUM_THREAD_LOCAL_STORAGE_POINTERS"
#endif

#if !configUSE_RECURSIVE_MUTEXES || !configUSE_COUNTING_SEMAPHORES || \
    !INCLUDE_vTaskDelete
#   error "FreeRTOSConfig.h must enable configUSE_RECURSIVE_MUTEXES, " \
          "configUSE_COUNTING_SEMAPHORES and INCLUDE_vTaskDelete"
#endif

#define THIS_FILE   "os_core_freertos.c"

#define SIGNATURE1  0xDEAFBEEF
#define SIGNATURE2  0xDEADC0DE

/* Count limit of the semaphores, which like POSIX ones have no real max */
#define SEM_MAX_COUNT   ((UBaseType_t)0x7FFFFFFF)

struct pj_thread_t
{
    char                obj_name[PJ_MAX_OBJ_NAME];
    TaskHandle_t        task;
    pj_thread_proc     *proc;
    void               *arg;
    pj_uint32_t         signature1;
    pj_uint32_t         signature2;

    /* Created threads only: start gate and exit notification */
    SemaphoreHandle_t   suspended_sem;
    SemaphoreHandle_t   done_sem;

    void               *tls[PJ_FREERTOS_MAX_TLS];
    pj_uint16_t         tls_gen[PJ_FREERTOS_MAX_TLS];
};

PJ_STATIC_ASSERT(sizeof(pj_thread_desc) >= sizeof(pj_thread_t),
                 pj_thread_desc_must_hold_pj_thread_t);
PJ_STATIC_ASSERT(PJ_FREERTOS_MAX_TLS <= 32,
                 PJ_FREERTOS_MAX_TLS_must_fit_the_bitmap);

struct pj_atomic_t
{
    volatile pj_atomic_value_t  value;
};

struct pj_mutex_t
{
    SemaphoreHandle_t   sem;
#if configSUPPORT_STATIC_ALLOCATION
    StaticSemaphore_t   sem_buf;
#endif
    pj_bool_t           recursive;
    char                obj_name[PJ_MAX_OBJ_NAME];
#if PJ_DEBUG
    int                 nesting_level;
    pj_thread_t        *owner;
#endif
};

#if defined(PJ_HAS_SEMAPHORE) && PJ_HAS_SEMAPHORE != 0
struct pj_sem_t
{
    SemaphoreHandle_t   sem;
#if configSUPPORT_STATIC_ALLOCATION
    StaticSemaphore_t   sem_buf;
#endif
    char                obj_name[PJ_MAX_OBJ_NAME];
};
#endif

#if defined(PJ_HAS_EVENT_OBJ) && PJ_HAS_EVENT_OBJ != 0
/* Manual-reset events use a FreeRTOS EventGroup so set/reset/pulse wake all
 * waiting tasks atomically without token stealing. Auto-reset events use a
 * mutex + counting semaphore so exactly one waiter is released per signal.
 */
struct pj_event_t
{
    pj_bool_t           auto_reset;
    /* Manual-reset event state */
    EventGroupHandle_t  eg;
    /* Auto-reset event state */
    SemaphoreHandle_t   lock;
    SemaphoreHandle_t   wake;
    pj_bool_t           signaled;
    unsigned            waiting;
#if configSUPPORT_STATIC_ALLOCATION
    union {
        StaticEventGroup_t  eg_buf;
        struct {
            StaticSemaphore_t lock_buf;
            StaticSemaphore_t wake_buf;
        } ar;
    } storage;
#endif
};
#endif

/* Generations alternate between two semaphores, so that a thread starting
 * the next generation cannot take a token meant for the previous one.
 */
struct pj_barrier_t
{
    SemaphoreHandle_t   lock;
    SemaphoreHandle_t   gate[2];
#if configSUPPORT_STATIC_ALLOCATION
    StaticSemaphore_t   lock_buf;
    StaticSemaphore_t   gate_buf[2];
#endif
    unsigned            count;
    unsigned            trip_count;
    unsigned            generation;
};

static int initialized;
static pj_thread_desc main_thread_desc;
static pj_mutex_t critical_section;
static pj_uint32_t tls_used;
static pj_uint16_t tls_gen[PJ_FREERTOS_MAX_TLS];

static unsigned atexit_count;
static void (*atexit_func[32])(void);

static pj_status_t init_mutex(pj_mutex_t *mutex, const char *name, int type);


/* Name an object, expanding only the "%p" object-id convention */
static void set_obj_name(char *dst, const char *name, const char *def_name,
                         const void *id)
{
    const char *p;

    if (!name)
        name = def_name;

    p = pj_ansi_strchr(name, '%');
    if (p && *(p+1) == 'p' && *(p+2) == '\0')
        pj_ansi_snprintf(dst, PJ_MAX_OBJ_NAME, name, id);
    else
        pj_ansi_strxcpy(dst, name, PJ_MAX_OBJ_NAME);
}

/* Milliseconds to ticks, rounded up and plus one tick, so that a wait lasts
 * at least as long as asked even when it starts late in the current tick.
 */
static TickType_t msec_to_ticks(unsigned msec)
{
    pj_uint64_t ticks;

    ticks = ((pj_uint64_t)msec * configTICK_RATE_HZ + 999) / 1000 + 1;
    if (ticks >= (pj_uint64_t)portMAX_DELAY)
        ticks = portMAX_DELAY - 1;
    return (TickType_t)ticks;
}

static pj_thread_t *get_thread_rec(void)
{
    return (pj_thread_t*)
           pvTaskGetThreadLocalStoragePointer(NULL, PJ_FREERTOS_TLS_INDEX);
}

static void set_thread_rec(pj_thread_t *rec)
{
    vTaskSetThreadLocalStoragePointer(NULL, PJ_FREERTOS_TLS_INDEX, rec);
}

/*
 * pj_init(void).
 */
PJ_DEF(pj_status_t) pj_init(void)
{
    char dummy_guid[PJ_GUID_MAX_LENGTH];
    pj_str_t guid;
    pj_timestamp dummy_ts;
    pj_status_t rc;

#if defined(INCLUDE_xTaskGetSchedulerState) && INCLUDE_xTaskGetSchedulerState
    PJ_ASSERT_RETURN(xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED,
                     PJ_EINVALIDOP);
#endif

    if (initialized) {
        ++initialized;
        return PJ_SUCCESS;
    }

    pj_log_init();

    if ((rc=pj_thread_init()) != PJ_SUCCESS)
        return rc;

    if ((rc=init_mutex(&critical_section, "critsec", PJ_MUTEX_RECURSE)) != 0)
        return rc;

    rc = pj_exception_id_alloc("PJLIB/No memory", &PJ_NO_MEMORY_EXCEPTION);
    if (rc != PJ_SUCCESS)
        return rc;

    guid.ptr = dummy_guid;
    pj_generate_unique_string(&guid);

    if ((rc=pj_get_timestamp(&dummy_ts)) != PJ_SUCCESS)
        return rc;

    pj_hash_init_key();

    ++initialized;
    pj_assert(initialized == 1);

    PJ_LOG(4,(THIS_FILE, "pjlib %s for FreeRTOS initialized", PJ_VERSION));

    return PJ_SUCCESS;
}

/*
 * pj_atexit()
 */
PJ_DEF(pj_status_t) pj_atexit(void (*func)(void))
{
    if (atexit_count >= PJ_ARRAY_SIZE(atexit_func))
        return PJ_ETOOMANY;

    atexit_func[atexit_count++] = func;
    return PJ_SUCCESS;
}

/*
 * pj_shutdown(void)
 */
PJ_DEF(void) pj_shutdown(void)
{
    int i;

    pj_assert(initialized > 0);
    if (--initialized != 0)
        return;

    for (i=atexit_count-1; i>=0; --i) {
        (*atexit_func[i])();
    }
    atexit_count = 0;

    if (PJ_NO_MEMORY_EXCEPTION != -1) {
        pj_exception_id_free(PJ_NO_MEMORY_EXCEPTION);
        PJ_NO_MEMORY_EXCEPTION = -1;
    }

    pj_mutex_destroy(&critical_section);

    /* Allow pj_init() again, possibly from another task */
    if (get_thread_rec() == (pj_thread_t*)main_thread_desc)
        set_thread_rec(NULL);
    pj_bzero(main_thread_desc, sizeof(pj_thread_desc));

    pj_errno_clear_handlers();
}

/*
 * pj_getpid(void)
 */
PJ_DEF(pj_uint32_t) pj_getpid(void)
{
    return 1;
}

/*
 * Check if this thread has been registered to PJLIB.
 */
PJ_DEF(pj_bool_t) pj_thread_is_registered(void)
{
    return get_thread_rec() != NULL;
}

/*
 * Priorities are FreeRTOS task priorities: higher is more urgent.
 */
PJ_DEF(int) pj_thread_get_prio(pj_thread_t *thread)
{
    PJ_ASSERT_RETURN(thread && thread->task, -1);
    return (int)uxTaskPriorityGet(thread->task);
}

PJ_DEF(pj_status_t) pj_thread_set_prio(pj_thread_t *thread,  int prio)
{
    PJ_ASSERT_RETURN(thread && thread->task, PJ_EINVAL);
    PJ_ASSERT_RETURN(prio >= (int)tskIDLE_PRIORITY &&
                     prio < (int)configMAX_PRIORITIES, PJ_EINVAL);

    vTaskPrioritySet(thread->task, (UBaseType_t)prio);
    return PJ_SUCCESS;
}

PJ_DEF(int) pj_thread_get_prio_min(pj_thread_t *thread)
{
    PJ_UNUSED_ARG(thread);
    return (int)tskIDLE_PRIORITY;
}

PJ_DEF(int) pj_thread_get_prio_max(pj_thread_t *thread)
{
    PJ_UNUSED_ARG(thread);
    return (int)configMAX_PRIORITIES - 1;
}

/*
 * The task handle (TaskHandle_t).
 */
PJ_DEF(void*) pj_thread_get_os_handle(pj_thread_t *thread)
{
    PJ_ASSERT_RETURN(thread, NULL);
    return (void*)thread->task;
}

/*
 * pj_thread_register(..)
 */
PJ_DEF(pj_status_t) pj_thread_register(const char *cstr_thread_name,
                                       pj_thread_desc desc,
                                       pj_thread_t **ptr_thread)
{
    pj_thread_t *thread = (pj_thread_t *)desc;
    pj_thread_t *old = get_thread_rec();
    TaskHandle_t self = xTaskGetCurrentTaskHandle();

    PJ_ASSERT_RETURN(desc && ptr_thread, PJ_EINVAL);

    if (old != NULL) {
        PJ_LOG(4,(THIS_FILE, "Info: possibly re-registering existing "
                             "thread"));
    }

    /* Warn if the descriptor seems to be in use by another thread */
    pj_assert(thread->signature1 != SIGNATURE1 ||
              thread->signature2 != SIGNATURE2 ||
              thread->task == self);

    /* The task's own record is kept: if pj_thread_create() made it, its
     * creator still joins it.
     */
    if (thread->signature1 != SIGNATURE1 ||
        thread->signature2 != SIGNATURE2 ||
        thread->task != self)
    {
        pj_bzero(desc, sizeof(struct pj_thread_t));
        thread->task = self;
        thread->signature1 = SIGNATURE1;
        thread->signature2 = SIGNATURE2;

        /* Thread local variables belong to the task, not the record */
        if (old) {
            pj_memcpy(thread->tls, old->tls, sizeof(thread->tls));
            pj_memcpy(thread->tls_gen, old->tls_gen, sizeof(thread->tls_gen));
        }
    }

    if (cstr_thread_name &&
        pj_ansi_strlen(cstr_thread_name) < sizeof(thread->obj_name)-1)
    {
        set_obj_name(thread->obj_name, cstr_thread_name, NULL, self);
    } else {
        set_obj_name(thread->obj_name, NULL, "thr%p", self);
    }

    set_thread_rec(thread);

    *ptr_thread = thread;
    return PJ_SUCCESS;
}

/*
 * pj_thread_init(void)
 */
pj_status_t pj_thread_init(void)
{
    pj_thread_t *dummy;

    return pj_thread_register("thr%p", main_thread_desc, &dummy);
}

/*
 * Entry of every task created by pj_thread_create().
 */
static void thread_main(void *param)
{
    pj_thread_t *rec = (pj_thread_t*)param;

    rec->task = xTaskGetCurrentTaskHandle();
    set_thread_rec(rec);

    if (rec->suspended_sem)
        xSemaphoreTake(rec->suspended_sem, portMAX_DELAY);

    PJ_LOG(6,(rec->obj_name, "Thread started"));

    (*rec->proc)(rec->arg);

    PJ_LOG(6,(rec->obj_name, "Thread quitting"));

    /* rec may be freed by the joiner as soon as done_sem is given */
    set_thread_rec(NULL);
    xSemaphoreGive(rec->done_sem);

    /* Wait to be deleted by pj_thread_join() or pj_thread_destroy(). That
     * frees the task at once, while a task deleting itself is freed by the
     * idle task, which busy tasks of higher priority starve.
     */
    for (;;) {
#if defined(INCLUDE_vTaskSuspend) && INCLUDE_vTaskSuspend
        vTaskSuspend(NULL);
#else
        vTaskDelay(portMAX_DELAY);
#endif
    }
}

/* Delete the task of a created thread that has finished */
static void delete_finished_task(pj_thread_t *p)
{
    TaskHandle_t task;

    taskENTER_CRITICAL();
    task = p->task;
    p->task = NULL;
    taskEXIT_CRITICAL();

    if (task)
        vTaskDelete(task);
}

static pj_status_t create_thread(const char *thread_name,
                                 pj_thread_proc *proc,
                                 void *arg,
                                 pj_size_t stack_size,
                                 unsigned flags,
                                 pj_thread_t *rec)
{
    configSTACK_DEPTH_TYPE depth;
    BaseType_t rc;

    PJ_ASSERT_RETURN(proc && rec, PJ_EINVAL);

    set_obj_name(rec->obj_name, thread_name, "thr%p", rec);
    rec->proc = proc;
    rec->arg = arg;
    rec->signature1 = SIGNATURE1;
    rec->signature2 = SIGNATURE2;

    if (stack_size == 0)
        stack_size = PJ_THREAD_DEFAULT_STACK_SIZE;
    depth = (configSTACK_DEPTH_TYPE)
            ((stack_size + sizeof(StackType_t) - 1) / sizeof(StackType_t));

    rec->done_sem = xSemaphoreCreateBinary();
    if (!rec->done_sem)
        return PJ_ENOMEM;

    if (flags & PJ_THREAD_SUSPENDED) {
        rec->suspended_sem = xSemaphoreCreateBinary();
        if (!rec->suspended_sem) {
            vSemaphoreDelete(rec->done_sem);
            rec->done_sem = NULL;
            return PJ_ENOMEM;
        }
    }

    /* The new task starts with the priority of its creator */
    rc = xTaskCreate(&thread_main, rec->obj_name, depth, rec,
                     uxTaskPriorityGet(NULL), &rec->task);
    if (rc != pdPASS) {
        if (rec->suspended_sem) {
            vSemaphoreDelete(rec->suspended_sem);
            rec->suspended_sem = NULL;
        }
        vSemaphoreDelete(rec->done_sem);
        rec->done_sem = NULL;
        return PJ_ENOMEM;
    }

    PJ_LOG(6, (rec->obj_name, "Thread created"));
    return PJ_SUCCESS;
}

/*
 * pj_thread_create(...)
 */
PJ_DEF(pj_status_t) pj_thread_create(pj_pool_t *pool,
                                     const char *thread_name,
                                     pj_thread_proc *proc,
                                     void *arg,
                                     pj_size_t stack_size,
                                     unsigned flags,
                                     pj_thread_t **ptr_thread)
{
    pj_thread_t *rec;
    pj_status_t status;

    PJ_ASSERT_RETURN(pool && proc && ptr_thread, PJ_EINVAL);

    rec = PJ_POOL_ZALLOC_T(pool, pj_thread_t);
    PJ_ASSERT_RETURN(rec, PJ_ENOMEM);

    status = create_thread(thread_name, proc, arg, stack_size, flags, rec);
    if (status == PJ_SUCCESS)
        *ptr_thread = rec;

    return status;
}

/*
 * pj_thread_create2(...). The stack is allocated by FreeRTOS, so stack_addr
 * is not used.
 */
PJ_DEF(pj_status_t) pj_thread_create2(const char *thread_name,
                                      pj_thread_proc *proc,
                                      void *arg,
                                      pj_size_t stack_size,
                                      void *stack_addr,
                                      pj_thread_t *thread)
{
    PJ_UNUSED_ARG(stack_addr);
    PJ_ASSERT_RETURN(proc && thread, PJ_EINVAL);

    if (thread == pj_thread_this())
        return PJ_ECANCELLED;

    pj_bzero(thread, sizeof(*thread));
    return create_thread(thread_name, proc, arg, stack_size, 0, thread);
}

/*
 * pj_thread-get_name()
 */
PJ_DEF(const char*) pj_thread_get_name(pj_thread_t *p)
{
    PJ_ASSERT_RETURN(p, "");
    return p->obj_name;
}

/*
 * pj_thread_resume()
 */
PJ_DEF(pj_status_t) pj_thread_resume(pj_thread_t *p)
{
    PJ_ASSERT_RETURN(p && p->suspended_sem, PJ_EINVAL);

    xSemaphoreGive(p->suspended_sem);
    return PJ_SUCCESS;
}

/*
 * pj_thread_this()
 */
PJ_DEF(pj_thread_t*) pj_thread_this(void)
{
    pj_thread_t *rec = get_thread_rec();

    if (rec == NULL) {
        pj_assert(!"Calling pjlib from unknown/external thread. You must "
                   "register external threads with pj_thread_register() "
                   "before calling any pjlib functions.");
    }
    return rec;
}

/*
 * pj_thread_join()
 */
PJ_DEF(pj_status_t) pj_thread_join(pj_thread_t *p)
{
    PJ_ASSERT_RETURN(p, PJ_EINVAL);

    if (p == pj_thread_this())
        return PJ_ECANCELLED;

    /* A registered (not created) thread cannot be joined */
    PJ_ASSERT_RETURN(p->done_sem, PJ_EINVALIDOP);

    PJ_LOG(6, (pj_thread_this()->obj_name, "Joining thread %s",
               p->obj_name));

    xSemaphoreTake(p->done_sem, portMAX_DELAY);
    /* Leave it given, so that joining again returns at once */
    xSemaphoreGive(p->done_sem);

    delete_finished_task(p);
    return PJ_SUCCESS;
}

/*
 * pj_thread_unregister()
 */
PJ_DEF(pj_status_t) pj_thread_unregister(void)
{
    pj_thread_t *rec;

    rec = pj_thread_this();
    PJ_ASSERT_RETURN(rec, PJ_EBUG);

    /* Only detach: a record made by pj_thread_create() is still to be
     * joined and destroyed by its creator.
     */
    set_thread_rec(NULL);
    return PJ_SUCCESS;
}

/*
 * pj_thread_attach()
 */
PJ_DEF(pj_status_t) pj_thread_attach(const char *cstr_thread_name,
                                     pj_thread_desc desc,
                                     pj_thread_t **thread_ptr)
{
    return pj_thread_register(cstr_thread_name, desc, thread_ptr);
}

/*
 * pj_thread_destroy(). A created thread must have been joined first.
 */
PJ_DEF(pj_status_t) pj_thread_destroy(pj_thread_t *p)
{
    PJ_ASSERT_RETURN(p, PJ_EINVAL);

    if (p->done_sem) {
        if (xSemaphoreTake(p->done_sem, 0) != pdTRUE) {
            pj_assert(!"Destroying a thread that is still running");
            return PJ_EBUSY;
        }
        delete_finished_task(p);
        vSemaphoreDelete(p->done_sem);
        p->done_sem = NULL;
    }
    if (p->suspended_sem) {
        vSemaphoreDelete(p->suspended_sem);
        p->suspended_sem = NULL;
    }
    return PJ_SUCCESS;
}

/*
 * pj_thread_sleep()
 */
PJ_DEF(pj_status_t) pj_thread_sleep(unsigned msec)
{
    if (msec == 0)
        taskYIELD();
    else
        vTaskDelay(msec_to_ticks(msec));

    return PJ_SUCCESS;
}

/*
 * Atomics, protected by a FreeRTOS critical section, which on a multi-core
 * port also excludes the other cores.
 */
PJ_DEF(pj_status_t) pj_atomic_create(pj_pool_t *pool,
                                     pj_atomic_value_t initial,
                                     pj_atomic_t **ptr_atomic)
{
    pj_atomic_t *atomic_var;

    PJ_ASSERT_RETURN(pool && ptr_atomic, PJ_EINVAL);

    atomic_var = PJ_POOL_ZALLOC_T(pool, pj_atomic_t);
    PJ_ASSERT_RETURN(atomic_var, PJ_ENOMEM);

    atomic_var->value = initial;
    *ptr_atomic = atomic_var;
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_atomic_destroy(pj_atomic_t *atomic_var)
{
    PJ_ASSERT_RETURN(atomic_var, PJ_EINVAL);
    return PJ_SUCCESS;
}

PJ_DEF(void) pj_atomic_set(pj_atomic_t *atomic_var, pj_atomic_value_t value)
{
    PJ_ASSERT_ON_FAIL(atomic_var, return);

    taskENTER_CRITICAL();
    atomic_var->value = value;
    taskEXIT_CRITICAL();
}

PJ_DEF(pj_atomic_value_t) pj_atomic_get(pj_atomic_t *atomic_var)
{
    pj_atomic_value_t value;

    PJ_ASSERT_RETURN(atomic_var, 0);

    taskENTER_CRITICAL();
    value = atomic_var->value;
    taskEXIT_CRITICAL();
    return value;
}

PJ_DEF(pj_atomic_value_t) pj_atomic_add_and_get(pj_atomic_t *atomic_var,
                                                pj_atomic_value_t value)
{
    pj_atomic_value_t new_value;

    PJ_ASSERT_RETURN(atomic_var, 0);

    taskENTER_CRITICAL();
    new_value = (atomic_var->value += value);
    taskEXIT_CRITICAL();
    return new_value;
}

PJ_DEF(void) pj_atomic_add(pj_atomic_t *atomic_var, pj_atomic_value_t value)
{
    pj_atomic_add_and_get(atomic_var, value);
}

PJ_DEF(pj_atomic_value_t) pj_atomic_inc_and_get(pj_atomic_t *atomic_var)
{
    return pj_atomic_add_and_get(atomic_var, 1);
}

PJ_DEF(void) pj_atomic_inc(pj_atomic_t *atomic_var)
{
    pj_atomic_add_and_get(atomic_var, 1);
}

PJ_DEF(pj_atomic_value_t) pj_atomic_dec_and_get(pj_atomic_t *atomic_var)
{
    return pj_atomic_add_and_get(atomic_var, -1);
}

PJ_DEF(void) pj_atomic_dec(pj_atomic_t *atomic_var)
{
    pj_atomic_add_and_get(atomic_var, -1);
}

/*
 * Thread local storage. The values live in the calling task's pj_thread_t,
 * so only registered threads have them.
 */
PJ_DEF(pj_status_t) pj_thread_local_alloc(long *p_index)
{
    long i;

    PJ_ASSERT_RETURN(p_index, PJ_EINVAL);

    taskENTER_CRITICAL();
    for (i = 0; i < PJ_FREERTOS_MAX_TLS; ++i) {
        if ((tls_used & (1UL << i)) == 0) {
            tls_used |= (1UL << i);
            /* Advance generation (skipping 0) so existing threads read NULL */
            if (++tls_gen[i] == 0)
                ++tls_gen[i];
            break;
        }
    }
    taskEXIT_CRITICAL();

    if (i == PJ_FREERTOS_MAX_TLS)
        return PJ_ETOOMANY;

    *p_index = i;
    return PJ_SUCCESS;
}

PJ_DEF(void) pj_thread_local_free(long index)
{
    PJ_ASSERT_ON_FAIL(index >= 0 && index < PJ_FREERTOS_MAX_TLS, return);

    taskENTER_CRITICAL();
    tls_used &= ~(1UL << index);
    taskEXIT_CRITICAL();
}

PJ_DEF(pj_status_t) pj_thread_local_set(long index, void *value)
{
    pj_thread_t *rec = get_thread_rec();

    PJ_ASSERT_RETURN(index >= 0 && index < PJ_FREERTOS_MAX_TLS, PJ_EINVAL);
    if (!rec)
        return PJ_EINVALIDOP;

    rec->tls[index] = value;
    rec->tls_gen[index] = tls_gen[index];
    return PJ_SUCCESS;
}

PJ_DEF(void*) pj_thread_local_get(long index)
{
    pj_thread_t *rec = get_thread_rec();

    PJ_ASSERT_RETURN(index >= 0 && index < PJ_FREERTOS_MAX_TLS, NULL);
    if (!rec || rec->tls_gen[index] != tls_gen[index])
        return NULL;
    return rec->tls[index];
}

/*
 * Critical section, as a global recursive mutex.
 */
PJ_DEF(void) pj_enter_critical_section(void)
{
    pj_mutex_lock(&critical_section);
}

PJ_DEF(void) pj_leave_critical_section(void)
{
    pj_mutex_unlock(&critical_section);
}

/*
 * Mutexes.
 */
static pj_status_t init_mutex(pj_mutex_t *mutex, const char *name, int type)
{
    mutex->recursive = (type == PJ_MUTEX_RECURSE);
#if configSUPPORT_STATIC_ALLOCATION
    mutex->sem = mutex->recursive ?
                     xSemaphoreCreateRecursiveMutexStatic(&mutex->sem_buf) :
                     xSemaphoreCreateMutexStatic(&mutex->sem_buf);
#else
    mutex->sem = mutex->recursive ? xSemaphoreCreateRecursiveMutex() :
                                    xSemaphoreCreateMutex();
#endif
    if (!mutex->sem)
        return PJ_ENOMEM;

#if PJ_DEBUG
    mutex->nesting_level = 0;
    mutex->owner = NULL;
#endif

    set_obj_name(mutex->obj_name, name, "mtx%p", mutex);

    PJ_LOG(6, (mutex->obj_name, "Mutex created"));
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_mutex_create(pj_pool_t *pool,
                                    const char *name,
                                    int type,
                                    pj_mutex_t **ptr_mutex)
{
    pj_mutex_t *mutex;
    pj_status_t rc;

    PJ_ASSERT_RETURN(pool && ptr_mutex, PJ_EINVAL);

    mutex = PJ_POOL_ALLOC_T(pool, pj_mutex_t);
    PJ_ASSERT_RETURN(mutex, PJ_ENOMEM);

    if ((rc=init_mutex(mutex, name, type)) != PJ_SUCCESS)
        return rc;

    *ptr_mutex = mutex;
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_mutex_create_simple(pj_pool_t *pool,
                                           const char *name,
                                           pj_mutex_t **mutex)
{
    return pj_mutex_create(pool, name, PJ_MUTEX_SIMPLE, mutex);
}

PJ_DEF(pj_status_t) pj_mutex_create_recursive(pj_pool_t *pool,
                                              const char *name,
                                              pj_mutex_t **mutex)
{
    return pj_mutex_create(pool, name, PJ_MUTEX_RECURSE, mutex);
}

static pj_status_t mutex_take(pj_mutex_t *mutex, TickType_t timeout)
{
    BaseType_t rc;

    rc = mutex->recursive ? xSemaphoreTakeRecursive(mutex->sem, timeout) :
                            xSemaphoreTake(mutex->sem, timeout);
    if (rc != pdTRUE)
        return PJ_EBUSY;

#if PJ_DEBUG
    mutex->owner = pj_thread_this();
    ++mutex->nesting_level;
#endif
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_mutex_lock(pj_mutex_t *mutex)
{
    pj_status_t status;

    PJ_ASSERT_RETURN(mutex, PJ_EINVAL);

    PJ_LOG(6,(mutex->obj_name, "Mutex: thread %s is waiting",
                               pj_thread_this()->obj_name));

    status = mutex_take(mutex, portMAX_DELAY);

    PJ_LOG(6,(mutex->obj_name,
              (status==PJ_SUCCESS ? "Mutex acquired by thread %s" :
                                    "FAILED by %s"),
              pj_thread_this()->obj_name));
    return status;
}

PJ_DEF(pj_status_t) pj_mutex_trylock(pj_mutex_t *mutex)
{
    PJ_ASSERT_RETURN(mutex, PJ_EINVAL);
    return mutex_take(mutex, 0);
}

PJ_DEF(pj_status_t) pj_mutex_unlock(pj_mutex_t *mutex)
{
    BaseType_t rc;

    PJ_ASSERT_RETURN(mutex, PJ_EINVAL);

#if PJ_DEBUG
    pj_assert(mutex->owner == pj_thread_this());
    if (--mutex->nesting_level == 0)
        mutex->owner = NULL;
#endif

    PJ_LOG(6,(mutex->obj_name, "Mutex released by thread %s",
                               pj_thread_this()->obj_name));

    rc = mutex->recursive ? xSemaphoreGiveRecursive(mutex->sem) :
                            xSemaphoreGive(mutex->sem);
    return rc == pdTRUE ? PJ_SUCCESS : PJ_EINVALIDOP;
}

PJ_DEF(pj_status_t) pj_mutex_destroy(pj_mutex_t *mutex)
{
    PJ_ASSERT_RETURN(mutex, PJ_EINVAL);

    PJ_LOG(6,(mutex->obj_name, "Mutex destroyed"));

    if (mutex->sem) {
        vSemaphoreDelete(mutex->sem);
        mutex->sem = NULL;
    }
    return PJ_SUCCESS;
}

#if PJ_DEBUG
PJ_DEF(pj_bool_t) pj_mutex_is_locked(pj_mutex_t *mutex)
{
    return mutex->owner == pj_thread_this();
}
#endif

/*
 * Read/write mutex, emulated with a mutex and a semaphore.
 */
#if !defined(PJ_HAS_SEMAPHORE) || PJ_HAS_SEMAPHORE==0
#   error "Semaphore support needs to be enabled to emulate rwmutex"
#endif
#include "os_rwmutex.c"

/*
 * Semaphores.
 */
#if defined(PJ_HAS_SEMAPHORE) && PJ_HAS_SEMAPHORE != 0

PJ_DEF(pj_status_t) pj_sem_create(pj_pool_t *pool,
                                  const char *name,
                                  unsigned initial,
                                  unsigned max,
                                  pj_sem_t **ptr_sem)
{
    pj_sem_t *sem;

    PJ_ASSERT_RETURN(pool && ptr_sem, PJ_EINVAL);
    /* Like POSIX semaphores, the count is not limited by max */
    PJ_UNUSED_ARG(max);
    PJ_ASSERT_RETURN(initial <= SEM_MAX_COUNT, PJ_EINVAL);

    sem = PJ_POOL_ALLOC_T(pool, pj_sem_t);
    PJ_ASSERT_RETURN(sem, PJ_ENOMEM);

#if configSUPPORT_STATIC_ALLOCATION
    sem->sem = xSemaphoreCreateCountingStatic(SEM_MAX_COUNT, initial,
                                              &sem->sem_buf);
#else
    sem->sem = xSemaphoreCreateCounting(SEM_MAX_COUNT, initial);
#endif
    if (!sem->sem)
        return PJ_ENOMEM;

    set_obj_name(sem->obj_name, name, "sem%p", sem);

    PJ_LOG(6, (sem->obj_name, "Semaphore created"));
    *ptr_sem = sem;
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_sem_wait(pj_sem_t *sem)
{
    PJ_ASSERT_RETURN(sem, PJ_EINVAL);

    xSemaphoreTake(sem->sem, portMAX_DELAY);
    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_sem_trywait(pj_sem_t *sem)
{
    PJ_ASSERT_RETURN(sem, PJ_EINVAL);

    return xSemaphoreTake(sem->sem, 0) == pdTRUE ? PJ_SUCCESS : PJ_EBUSY;
}

PJ_DEF(pj_status_t) pj_sem_post(pj_sem_t *sem)
{
    PJ_ASSERT_RETURN(sem, PJ_EINVAL);

    return xSemaphoreGive(sem->sem) == pdTRUE ? PJ_SUCCESS : PJ_ETOOMANY;
}

PJ_DEF(pj_status_t) pj_sem_destroy(pj_sem_t *sem)
{
    PJ_ASSERT_RETURN(sem, PJ_EINVAL);

    PJ_LOG(6, (sem->obj_name, "Semaphore destroyed"));
    if (sem->sem) {
        vSemaphoreDelete(sem->sem);
        sem->sem = NULL;
    }
    return PJ_SUCCESS;
}

#endif  /* PJ_HAS_SEMAPHORE */

/*
 * Events.
 */
#if defined(PJ_HAS_EVENT_OBJ) && PJ_HAS_EVENT_OBJ != 0

#define EVENT_BIT   ((EventBits_t)1)

PJ_DEF(pj_status_t) pj_event_create(pj_pool_t *pool, const char *name,
                                    pj_bool_t manual_reset, pj_bool_t initial,
                                    pj_event_t **ptr_event)
{
    pj_event_t *event;

    PJ_UNUSED_ARG(name);
    PJ_ASSERT_RETURN(pool && ptr_event, PJ_EINVAL);

    event = PJ_POOL_ZALLOC_T(pool, pj_event_t);
    PJ_ASSERT_RETURN(event, PJ_ENOMEM);

    event->auto_reset = !manual_reset;

    if (manual_reset) {
#if configSUPPORT_STATIC_ALLOCATION
        event->eg = xEventGroupCreateStatic(&event->storage.eg_buf);
#else
        event->eg = xEventGroupCreate();
#endif
        if (!event->eg)
            return PJ_ENOMEM;
        if (initial)
            xEventGroupSetBits(event->eg, EVENT_BIT);
    } else {
#if configSUPPORT_STATIC_ALLOCATION
        event->lock = xSemaphoreCreateMutexStatic(&event->storage.ar.lock_buf);
        event->wake = xSemaphoreCreateCountingStatic(SEM_MAX_COUNT, 0,
                                                     &event->storage.ar.wake_buf);
#else
        event->lock = xSemaphoreCreateMutex();
        event->wake = xSemaphoreCreateCounting(SEM_MAX_COUNT, 0);
#endif
        if (!event->lock || !event->wake) {
            if (event->wake)
                vSemaphoreDelete(event->wake);
            if (event->lock)
                vSemaphoreDelete(event->lock);
            return PJ_ENOMEM;
        }
        event->signaled = initial;
    }

    *ptr_event = event;
    return PJ_SUCCESS;
}

/* Release up to 'max' current waiters on an auto-reset event. Called with lock held. */
static void event_release_waiters(pj_event_t *event, unsigned max)
{
    unsigned n = event->waiting < max ? event->waiting : max;

    event->waiting -= n;
    while (n--)
        xSemaphoreGive(event->wake);
}

static pj_status_t event_wait(pj_event_t *event, TickType_t timeout)
{
    pj_status_t status;

    PJ_ASSERT_RETURN(event, PJ_EINVAL);

    if (!event->auto_reset) {
        EventBits_t bits = xEventGroupWaitBits(event->eg, EVENT_BIT,
                                               pdFALSE, pdFALSE, timeout);
        return (bits & EVENT_BIT) ? PJ_SUCCESS : PJ_ETIMEDOUT;
    }

    xSemaphoreTake(event->lock, portMAX_DELAY);
    if (event->signaled) {
        event->signaled = PJ_FALSE;
        xSemaphoreGive(event->lock);
        return PJ_SUCCESS;
    }
    if (timeout == 0) {
        xSemaphoreGive(event->lock);
        return PJ_ETIMEDOUT;
    }
    ++event->waiting;
    xSemaphoreGive(event->lock);

    if (xSemaphoreTake(event->wake, timeout) == pdTRUE)
        return PJ_SUCCESS;

    /* Timed out, unless a setter released us meanwhile */
    xSemaphoreTake(event->lock, portMAX_DELAY);
    if (xSemaphoreTake(event->wake, 0) == pdTRUE) {
        status = PJ_SUCCESS;
    } else {
        --event->waiting;
        status = PJ_ETIMEDOUT;
    }
    xSemaphoreGive(event->lock);

    return status;
}

PJ_DEF(pj_status_t) pj_event_wait(pj_event_t *event)
{
    return event_wait(event, portMAX_DELAY);
}

PJ_DEF(pj_status_t) pj_event_timedwait(pj_event_t *event, unsigned timeout)
{
    return event_wait(event, timeout ? msec_to_ticks(timeout) : 0);
}

PJ_DEF(pj_status_t) pj_event_trywait(pj_event_t *event)
{
    return event_wait(event, 0) == PJ_SUCCESS ? PJ_SUCCESS : PJ_EBUSY;
}

PJ_DEF(pj_status_t) pj_event_set(pj_event_t *event)
{
    PJ_ASSERT_RETURN(event, PJ_EINVAL);

    if (!event->auto_reset) {
        xEventGroupSetBits(event->eg, EVENT_BIT);
        return PJ_SUCCESS;
    }

    xSemaphoreTake(event->lock, portMAX_DELAY);
    if (event->waiting)
        event_release_waiters(event, 1);
    else
        event->signaled = PJ_TRUE;
    xSemaphoreGive(event->lock);

    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_event_pulse(pj_event_t *event)
{
    PJ_ASSERT_RETURN(event, PJ_EINVAL);

    if (!event->auto_reset) {
        xEventGroupSetBits(event->eg, EVENT_BIT);
        xEventGroupClearBits(event->eg, EVENT_BIT);
        return PJ_SUCCESS;
    }

    xSemaphoreTake(event->lock, portMAX_DELAY);
    event_release_waiters(event, 1);
    event->signaled = PJ_FALSE;
    xSemaphoreGive(event->lock);

    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_event_reset(pj_event_t *event)
{
    PJ_ASSERT_RETURN(event, PJ_EINVAL);

    if (!event->auto_reset) {
        xEventGroupClearBits(event->eg, EVENT_BIT);
        return PJ_SUCCESS;
    }

    xSemaphoreTake(event->lock, portMAX_DELAY);
    event->signaled = PJ_FALSE;
    xSemaphoreGive(event->lock);

    return PJ_SUCCESS;
}

PJ_DEF(pj_status_t) pj_event_destroy(pj_event_t *event)
{
    PJ_ASSERT_RETURN(event, PJ_EINVAL);

    if (!event->auto_reset) {
        if (event->eg) {
            vEventGroupDelete(event->eg);
            event->eg = NULL;
        }
    } else {
        if (event->wake) {
            vSemaphoreDelete(event->wake);
            event->wake = NULL;
        }
        if (event->lock) {
            vSemaphoreDelete(event->lock);
            event->lock = NULL;
        }
    }
    return PJ_SUCCESS;
}

#endif  /* PJ_HAS_EVENT_OBJ */

/*
 * Barrier.
 */
PJ_DEF(pj_status_t) pj_barrier_create(pj_pool_t *pool, unsigned trip_count,
                                      pj_barrier_t **p_barrier)
{
    pj_barrier_t *barrier;

    PJ_ASSERT_RETURN(pool && p_barrier && trip_count, PJ_EINVAL);

    barrier = PJ_POOL_ZALLOC_T(pool, pj_barrier_t);
    PJ_ASSERT_RETURN(barrier, PJ_ENOMEM);

#if configSUPPORT_STATIC_ALLOCATION
    barrier->lock = xSemaphoreCreateMutexStatic(&barrier->lock_buf);
    barrier->gate[0] = xSemaphoreCreateCountingStatic(SEM_MAX_COUNT, 0,
                                                      &barrier->gate_buf[0]);
    barrier->gate[1] = xSemaphoreCreateCountingStatic(SEM_MAX_COUNT, 0,
                                                      &barrier->gate_buf[1]);
#else
    barrier->lock = xSemaphoreCreateMutex();
    barrier->gate[0] = xSemaphoreCreateCounting(SEM_MAX_COUNT, 0);
    barrier->gate[1] = xSemaphoreCreateCounting(SEM_MAX_COUNT, 0);
#endif
    if (!barrier->lock || !barrier->gate[0] || !barrier->gate[1]) {
        pj_barrier_destroy(barrier);
        return PJ_ENOMEM;
    }
    barrier->trip_count = trip_count;

    *p_barrier = barrier;
    return PJ_SUCCESS;
}

PJ_DEF(pj_int32_t) pj_barrier_wait(pj_barrier_t *barrier, pj_uint32_t flags)
{
    SemaphoreHandle_t gate;
    unsigned waiters;

    PJ_UNUSED_ARG(flags);
    PJ_ASSERT_RETURN(barrier, PJ_EINVAL);

    xSemaphoreTake(barrier->lock, portMAX_DELAY);
    gate = barrier->gate[barrier->generation & 1];
    if (++barrier->count < barrier->trip_count) {
        xSemaphoreGive(barrier->lock);
        xSemaphoreTake(gate, portMAX_DELAY);
        return PJ_FALSE;
    }

    waiters = barrier->count - 1;
    barrier->count = 0;
    ++barrier->generation;
    while (waiters--)
        xSemaphoreGive(gate);
    xSemaphoreGive(barrier->lock);

    return PJ_TRUE;
}

PJ_DEF(pj_status_t) pj_barrier_destroy(pj_barrier_t *barrier)
{
    PJ_ASSERT_RETURN(barrier, PJ_EINVAL);

    if (barrier->gate[1])
        vSemaphoreDelete(barrier->gate[1]);
    if (barrier->gate[0])
        vSemaphoreDelete(barrier->gate[0]);
    if (barrier->lock)
        vSemaphoreDelete(barrier->lock);
    return PJ_SUCCESS;
}

/*
 * Terminal colors, as ANSI escape sequences.
 */
#if defined(PJ_TERM_HAS_COLOR) && PJ_TERM_HAS_COLOR != 0
PJ_DEF(pj_status_t) pj_term_set_color(pj_color_t color)
{
    static const char digit[8] = { '0', '1', '2', '3', '4', '5', '6', '7' };
    char ansi_color[12] = "\033[00;3?m";
    unsigned rgb = 0;

    if (color & PJ_TERM_COLOR_BRIGHT) {
        color ^= PJ_TERM_COLOR_BRIGHT;
        ansi_color[3] = '1';
    }

    /* ANSI color numbers: bit 0 red, bit 1 green, bit 2 blue */
    if (color & PJ_TERM_COLOR_R) rgb |= 1;
    if (color & PJ_TERM_COLOR_G) rgb |= 2;
    if (color & PJ_TERM_COLOR_B) rgb |= 4;

    if (color & ~(PJ_TERM_COLOR_R | PJ_TERM_COLOR_G | PJ_TERM_COLOR_B))
        pj_ansi_strxcpy(ansi_color, "\033[00m", sizeof(ansi_color));
    else
        ansi_color[6] = digit[rgb];

    fputs(ansi_color, stdout);
    return PJ_SUCCESS;
}

PJ_DEF(pj_color_t) pj_term_get_color(void)
{
    return 0;
}
#endif  /* PJ_TERM_HAS_COLOR */

/*
 * pj_run_app()
 */
PJ_DEF(int) pj_run_app(pj_main_func_ptr main_func, int argc, char *argv[],
                       unsigned flags)
{
    PJ_UNUSED_ARG(flags);
    return (*main_func)(argc, argv);
}

/*
 * There is no exec(), so nothing to do.
 */
PJ_DEF(pj_status_t) pj_set_cloexec_flag(int fd)
{
    PJ_UNUSED_ARG(fd);
    return PJ_SUCCESS;
}
