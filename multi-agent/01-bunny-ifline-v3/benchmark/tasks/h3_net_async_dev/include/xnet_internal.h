#ifndef XNET_INTERNAL_H
#define XNET_INTERNAL_H

#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include "xnet_abi.h"

#define XNET_POOL_MAGIC UINT32_C(0x504f4f4c)
#define XNET_TIMER_MAGIC UINT32_C(0x54494d52)

typedef struct xnet_frag_slot {
    uint32_t fragment_id;
    uint32_t total_length;
    uint64_t first_seen_ms;
    xnet_block *pieces[8];
    uint32_t offsets[8];
    uint32_t lengths[8];
    unsigned char covered[256];
    unsigned piece_count;
    int final_seen;
    int occupied;
} xnet_frag_slot;

typedef struct xnet_timer_node {
    struct xnet_timer_node *next;
    uint32_t timer_id;
    uint64_t deadline_tick;
    unsigned generation;
    int state;
    xnet_timer_callback callback;
    void *argument;
} xnet_timer_node;

typedef struct xnet_metric_summary {
    size_t samples;
    size_t total;
    size_t minimum;
    size_t maximum;
    size_t average;
    size_t last;
} xnet_metric_summary;

int xnet_metrics_summarize(const size_t *values, size_t count,
                           xnet_metric_summary *summary);
size_t xnet_metrics_ring_snapshot(const size_t *values, size_t capacity,
                                 size_t position, size_t count,
                                 size_t *output, size_t output_capacity);

enum xnet_timer_state {
    XNET_TIMER_ACTIVE = 1,
    XNET_TIMER_RUNNING = 2,
    XNET_TIMER_CANCELLED = 3,
    XNET_TIMER_OBSOLETE = 4
};

static inline uint64_t xnet_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

#endif
