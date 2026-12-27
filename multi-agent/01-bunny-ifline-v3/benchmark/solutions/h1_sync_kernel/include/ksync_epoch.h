#ifndef KSYNC_EPOCH_H
#define KSYNC_EPOCH_H

#include "ksync_abi.h"

typedef struct ksync_epoch_mgr ksync_epoch_mgr;
typedef void (*ksync_epoch_retire_fn)(uint64_t token, void *context);

ksync_epoch_mgr *ksync_epoch_mgr_create(const char *name, uint32_t capacity,
                                        ksync_epoch_retire_fn retire_fn, void *context);
void ksync_epoch_mgr_destroy(ksync_epoch_mgr *manager);
int ksync_epoch_mgr_alloc(ksync_epoch_mgr *manager, uint64_t *token);
int ksync_epoch_mgr_retire(ksync_epoch_mgr *manager, uint64_t token);
int ksync_epoch_mgr_enter(ksync_epoch_mgr *manager, uint64_t token, uint64_t *epoch);
int ksync_epoch_mgr_exit(ksync_epoch_mgr *manager, uint64_t token, uint64_t epoch);
int ksync_epoch_mgr_collect(ksync_epoch_mgr *manager, uint32_t *collected);
int ksync_epoch_mgr_get_info(ksync_epoch_mgr *manager, ksync_epoch_info *info);

#endif
