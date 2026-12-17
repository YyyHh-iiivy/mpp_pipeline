#ifndef MPP_TIME_H
#define MPP_TIME_H

#include <time.h>
#include "k_type.h"

/* 进程内的限频、显隐和耗时统计只使用单调时钟，与传感器 PTS 分开。 */
static inline k_u64 monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (k_u64)ts.tv_sec * 1000ULL + (k_u64)ts.tv_nsec / 1000000ULL;
}

#endif
