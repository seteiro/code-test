#include "ksync_internal.h"
#include "ksync_support.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct ksync_trace_ring {
    pthread_mutex_t lock;
    char name[KSYNC_NAME_MAX];
    ksync_trace_record *records;
    uint32_t capacity;
    uint32_t head;
    uint32_t count;
    uint64_t written;
    uint64_t dropped;
    uint64_t sequence;
};

ksync_trace_ring *ksync_trace_ring_create(const char *name, uint32_t capacity)
{
    if (capacity == 0 || capacity > (UINT32_C(1) << 20)) {
        return NULL;
    }
    ksync_trace_ring *ring = calloc(1, sizeof(*ring));
    if (ring == NULL) {
        return NULL;
    }
    ring->records = calloc(capacity, sizeof(*ring->records));
    if (ring->records == NULL) {
        free(ring);
        return NULL;
    }
    if (pthread_mutex_init(&ring->lock, NULL) != 0) {
        free(ring->records);
        free(ring);
        return NULL;
    }
    ksync_copy_name(ring->name, name);
    ring->capacity = capacity;
    return ring;
}

void ksync_trace_ring_destroy(ksync_trace_ring *ring)
{
    if (ring == NULL) {
        return;
    }
    pthread_mutex_destroy(&ring->lock);
    free(ring->records);
    free(ring);
}

int ksync_trace_ring_write(ksync_trace_ring *ring, enum ksync_trace_level level,
                           uint32_t component, uint32_t event, const char *message)
{
    if (ring == NULL || message == NULL || level < KSYNC_TRACE_VERBOSE || level > KSYNC_TRACE_ERROR) {
        return KSYNC_ERR_INVALID;
    }
    ksync_trace_record record;
    memset(&record, 0, sizeof(record));
    record.timestamp_ms = ksync_now_monotonic_ms();
    record.level = (uint32_t)level;
    record.component = component;
    record.event = event;
    size_t length = strnlen(message, sizeof(record.message) - 1);
    memcpy(record.message, message, length);
    pthread_mutex_lock(&ring->lock);
    record.sequence = ++ring->sequence;
    ring->written++;
    if (ring->count == ring->capacity) {
        ring->head = (ring->head + 1) % ring->capacity;
        ring->dropped++;
    } else {
        ring->count++;
    }
    uint32_t tail = (ring->head + ring->count - 1) % ring->capacity;
    ring->records[tail] = record;
    pthread_mutex_unlock(&ring->lock);
    return KSYNC_OK;
}

int ksync_trace_ring_read(ksync_trace_ring *ring, ksync_trace_record *records,
                          uint32_t capacity, uint32_t *count)
{
    if (ring == NULL || records == NULL || count == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&ring->lock);
    uint32_t available = ring->count < capacity ? ring->count : capacity;
    for (uint32_t index = 0; index < available; ++index) {
        records[index] = ring->records[(ring->head + index) % ring->capacity];
    }
    *count = available;
    pthread_mutex_unlock(&ring->lock);
    return KSYNC_OK;
}

int ksync_trace_ring_get_info(ksync_trace_ring *ring, ksync_trace_info *info)
{
    if (ring == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&ring->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->capacity = ring->capacity;
    info->written = ring->written;
    info->dropped = ring->dropped;
    info->sequence = ring->sequence;
    pthread_mutex_unlock(&ring->lock);
    return KSYNC_OK;
}
