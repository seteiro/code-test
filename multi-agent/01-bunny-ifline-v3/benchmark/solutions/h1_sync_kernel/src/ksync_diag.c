#include "ksync_internal.h"
#include "ksync_support.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct ksync_diag {
    pthread_mutex_t lock;
    ksync_diag_record *records;
    uint32_t capacity;
    uint32_t head;
    uint32_t count;
    uint64_t captured;
    uint64_t dropped;
};

ksync_diag *ksync_diag_create(uint32_t capacity)
{
    if (capacity == 0) {
        return NULL;
    }
    ksync_diag *diag = calloc(1, sizeof(*diag));
    if (diag == NULL) {
        return NULL;
    }
    diag->records = calloc(capacity, sizeof(*diag->records));
    if (diag->records == NULL) {
        free(diag);
        return NULL;
    }
    if (pthread_mutex_init(&diag->lock, NULL) != 0) {
        free(diag->records);
        free(diag);
        return NULL;
    }
    diag->capacity = capacity;
    return diag;
}

void ksync_diag_destroy(ksync_diag *diag)
{
    if (diag == NULL) {
        return;
    }
    pthread_mutex_destroy(&diag->lock);
    free(diag->records);
    free(diag);
}

int ksync_diag_capture(ksync_diag *diag, enum ksync_diag_level level,
                       uint32_t subsystem, const char *message)
{
    if (diag == NULL || message == NULL || level < KSYNC_DIAG_INFO || level > KSYNC_DIAG_ERROR) {
        return KSYNC_ERR_INVALID;
    }
    ksync_diag_record record;
    memset(&record, 0, sizeof(record));
    record.sequence = 0;
    record.timestamp_ms = ksync_now_monotonic_ms();
    record.level = (uint32_t)level;
    record.subsystem = subsystem;
    size_t length = strnlen(message, sizeof(record.message) - 1);
    memcpy(record.message, message, length);
    pthread_mutex_lock(&diag->lock);
    record.sequence = ++diag->captured;
    if (diag->count == diag->capacity) {
        diag->head = (diag->head + 1) % diag->capacity;
        diag->dropped++;
    } else {
        diag->count++;
    }
    uint32_t tail = (diag->head + diag->count - 1) % diag->capacity;
    diag->records[tail] = record;
    pthread_mutex_unlock(&diag->lock);
    return KSYNC_OK;
}

int ksync_diag_read(ksync_diag *diag, ksync_diag_record *records, uint32_t capacity,
                    uint32_t *count)
{
    if (diag == NULL || records == NULL || count == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&diag->lock);
    uint32_t available = diag->count < capacity ? diag->count : capacity;
    for (uint32_t index = 0; index < available; ++index) {
        records[index] = diag->records[(diag->head + index) % diag->capacity];
    }
    *count = available;
    pthread_mutex_unlock(&diag->lock);
    return KSYNC_OK;
}

int ksync_diag_get_info(ksync_diag *diag, ksync_diag_info *info)
{
    if (diag == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&diag->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->records = diag->count;
    info->captured = diag->captured;
    info->dropped = diag->dropped;
    pthread_mutex_unlock(&diag->lock);
    return KSYNC_OK;
}
