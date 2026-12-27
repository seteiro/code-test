#include "ksync_support.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct ksync_stats {
    atomic_ulong *counters;
    uint32_t shards;
};

ksync_stats *ksync_stats_create(uint32_t shards)
{
    if (shards == 0 || shards > 4096) {
        return NULL;
    }
    ksync_stats *stats = calloc(1, sizeof(*stats));
    if (stats == NULL) {
        return NULL;
    }
    stats->counters = calloc((size_t)shards * 5, sizeof(*stats->counters));
    if (stats->counters == NULL) {
        free(stats);
        return NULL;
    }
    stats->shards = shards;
    for (size_t index = 0; index < (size_t)shards * 5; ++index) {
        atomic_init(&stats->counters[index], 0);
    }
    return stats;
}

void ksync_stats_destroy(ksync_stats *stats)
{
    if (stats == NULL) {
        return;
    }
    free(stats->counters);
    free(stats);
}

int ksync_stats_record(ksync_stats *stats, enum ksync_stats_kind kind, uint32_t shard)
{
    if (stats == NULL || kind < KSYNC_STATS_HIT || kind > KSYNC_STATS_DROP || shard >= stats->shards) {
        return KSYNC_ERR_INVALID;
    }
    size_t index = (size_t)shard * 5 + (size_t)kind;
    atomic_fetch_add_explicit(&stats->counters[index], 1, memory_order_relaxed);
    return KSYNC_OK;
}

int ksync_stats_read(ksync_stats *stats, ksync_stats_snapshot *snapshot)
{
    if (stats == NULL || snapshot == NULL) {
        return KSYNC_ERR_INVALID;
    }
    ksync_stats_snapshot result;
    memset(&result, 0, sizeof(result));
    result.size = (uint32_t)sizeof(result);
    result.shard_count = stats->shards;
    for (uint32_t shard = 0; shard < stats->shards; ++shard) {
        result.hits += atomic_load_explicit(&stats->counters[(size_t)shard * 5 + 0], memory_order_relaxed);
        result.misses += atomic_load_explicit(&stats->counters[(size_t)shard * 5 + 1], memory_order_relaxed);
        result.adds += atomic_load_explicit(&stats->counters[(size_t)shard * 5 + 2], memory_order_relaxed);
        result.removes += atomic_load_explicit(&stats->counters[(size_t)shard * 5 + 3], memory_order_relaxed);
        result.drops += atomic_load_explicit(&stats->counters[(size_t)shard * 5 + 4], memory_order_relaxed);
    }
    *snapshot = result;
    return KSYNC_OK;
}

void ksync_stats_reset(ksync_stats *stats)
{
    if (stats == NULL) {
        return;
    }
    for (size_t index = 0; index < (size_t)stats->shards * 5; ++index) {
        atomic_store_explicit(&stats->counters[index], 0, memory_order_relaxed);
    }
}
