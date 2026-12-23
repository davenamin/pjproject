#ifndef FREERTOS_SIM_TIME_H
#define FREERTOS_SIM_TIME_H

#include <stdint.h>
#include <time.h>

static inline uint64_t freertos_sim_time_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

#endif /* FREERTOS_SIM_TIME_H */
