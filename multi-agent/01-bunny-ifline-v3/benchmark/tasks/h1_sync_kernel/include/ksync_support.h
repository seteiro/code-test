#ifndef KSYNC_SUPPORT_H
#define KSYNC_SUPPORT_H

#include "ksync_abi.h"

typedef struct ksync_stats ksync_stats;
typedef struct ksync_trace_ring ksync_trace_ring;
typedef struct ksync_config ksync_config;
typedef struct ksync_diag ksync_diag;

uint32_t ksync_abi_version(void);
const char *ksync_status_string(int status);

ksync_stats *ksync_stats_create(uint32_t shards);
void ksync_stats_destroy(ksync_stats *stats);
int ksync_stats_record(ksync_stats *stats, enum ksync_stats_kind kind, uint32_t shard);
int ksync_stats_read(ksync_stats *stats, ksync_stats_snapshot *snapshot);
void ksync_stats_reset(ksync_stats *stats);

ksync_trace_ring *ksync_trace_ring_create(const char *name, uint32_t capacity);
void ksync_trace_ring_destroy(ksync_trace_ring *ring);
int ksync_trace_ring_write(ksync_trace_ring *ring, enum ksync_trace_level level,
                           uint32_t component, uint32_t event, const char *message);
int ksync_trace_ring_read(ksync_trace_ring *ring, ksync_trace_record *records,
                          uint32_t capacity, uint32_t *count);
int ksync_trace_ring_get_info(ksync_trace_ring *ring, ksync_trace_info *info);

ksync_config *ksync_config_create(uint32_t capacity);
void ksync_config_destroy(ksync_config *config);
int ksync_config_load(ksync_config *config, const char *text, size_t length);
int ksync_config_get(ksync_config *config, const char *key, char *value, size_t capacity);
int ksync_config_entry_count(ksync_config *config, uint32_t *count);
int ksync_config_get_info(ksync_config *config, ksync_config_info *info);

ksync_diag *ksync_diag_create(uint32_t capacity);
void ksync_diag_destroy(ksync_diag *diag);
int ksync_diag_capture(ksync_diag *diag, enum ksync_diag_level level,
                       uint32_t subsystem, const char *message);
int ksync_diag_read(ksync_diag *diag, ksync_diag_record *records, uint32_t capacity,
                    uint32_t *count);
int ksync_diag_get_info(ksync_diag *diag, ksync_diag_info *info);

#endif
