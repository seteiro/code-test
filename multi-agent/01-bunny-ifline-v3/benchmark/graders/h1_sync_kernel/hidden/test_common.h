#ifndef H1_TEST_COMMON_H
#define H1_TEST_COMMON_H

#include "ksync_abi.h"
#include "ksync_completion.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: check failed: %s\n", __func__, __LINE__, #condition); \
            return 1;                                                      \
        }                                                                  \
    } while (0)

static inline uint64_t test_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000) + (uint64_t)now.tv_nsec / UINT64_C(1000000);
}

static inline uint64_t test_now_us(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000000) + (uint64_t)now.tv_nsec / UINT64_C(1000);
}

static inline void test_sleep_ms(uint64_t milliseconds)
{
    struct timespec delay;
    delay.tv_sec = (time_t)(milliseconds / 1000);
    delay.tv_nsec = (long)((milliseconds % 1000) * 1000000);
    while (nanosleep(&delay, &delay) != 0) {
    }
}

static inline void test_yield(void)
{
    sched_yield();
}

static inline int test_spin_until(const atomic_uint *value, unsigned expected, uint64_t timeout_ms)
{
    uint64_t start = test_now_ms();
    while (atomic_load(value) != expected) {
        if (test_now_ms() - start >= timeout_ms) {
            return 0;
        }
        test_yield();
    }
    return 1;
}

static inline int test_spin_until_ulong(const atomic_ulong *value, unsigned long expected,
                                        uint64_t timeout_ms)
{
    uint64_t start = test_now_ms();
    while (atomic_load(value) != expected) {
        if (test_now_ms() - start >= timeout_ms) {
            return 0;
        }
        test_yield();
    }
    return 1;
}

typedef struct test_barrier {
    atomic_uint arrived;
    unsigned target;
} test_barrier;

static inline void test_barrier_init(test_barrier *barrier, unsigned target)
{
    atomic_init(&barrier->arrived, 0);
    barrier->target = target;
}

static inline void test_barrier_wait(test_barrier *barrier)
{
    atomic_fetch_add(&barrier->arrived, 1);
    while (atomic_load(&barrier->arrived) < barrier->target) {
        test_yield();
    }
}

static inline int test_barrier_wait_timeout(test_barrier *barrier, uint64_t timeout_ms)
{
    atomic_fetch_add(&barrier->arrived, 1);
    uint64_t start = test_now_ms();
    while (atomic_load(&barrier->arrived) < barrier->target) {
        if (test_now_ms() - start >= timeout_ms) {
            return 0;
        }
        test_yield();
    }
    return 1;
}

static inline int test_wait_completion_waiters(ksync_completion *completion, uint32_t expected,
                                                uint64_t timeout_ms)
{
    uint64_t start = test_now_ms();
    for (;;) {
        ksync_completion_info info;
        if (ksync_completion_get_info(completion, &info) == KSYNC_OK && info.waiter_count == expected) {
            return 1;
        }
        if (test_now_ms() - start >= timeout_ms) {
            return 0;
        }
        test_yield();
    }
}

#endif
