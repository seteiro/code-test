#ifndef KSYNC_WORK_BATCH_H
#define KSYNC_WORK_BATCH_H

#include "ksync_abi.h"

typedef struct ksync_work_batch ksync_work_batch;
typedef int (*ksync_work_fn)(void *context, uint64_t sequence);

ksync_work_batch *ksync_work_batch_create(const char *name, uint32_t workers, uint32_t queue_capacity);
void ksync_work_batch_destroy(ksync_work_batch *batch);
int ksync_work_batch_submit(ksync_work_batch *batch, ksync_work_fn function, void *context,
                            uint64_t *sequence);
int ksync_work_batch_flush(ksync_work_batch *batch, int64_t timeout_ms);
int ksync_work_batch_shutdown(ksync_work_batch *batch, int64_t timeout_ms);
int ksync_work_batch_get_info(ksync_work_batch *batch, ksync_work_batch_info *info);

#endif
