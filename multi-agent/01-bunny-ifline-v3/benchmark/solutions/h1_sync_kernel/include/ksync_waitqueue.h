#ifndef KSYNC_WAITQUEUE_H
#define KSYNC_WAITQUEUE_H

#include "ksync_abi.h"

typedef struct ksync_waitqueue ksync_waitqueue;

ksync_waitqueue *ksync_waitqueue_create(const char *name, uint32_t capacity);
void ksync_waitqueue_destroy(ksync_waitqueue *queue);
int ksync_waitqueue_push(ksync_waitqueue *queue, void *cookie, uint64_t sequence);
int ksync_waitqueue_pop(ksync_waitqueue *queue, void **cookie, uint64_t *sequence,
                        int64_t timeout_ms);
int ksync_waitqueue_remove(ksync_waitqueue *queue, const void *cookie);
int ksync_waitqueue_get_info(ksync_waitqueue *queue, ksync_waitqueue_info *info);

#endif
