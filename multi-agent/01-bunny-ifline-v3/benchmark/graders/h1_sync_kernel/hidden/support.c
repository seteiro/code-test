#include "test_common.h"
#include "ksync_support.h"

#define STATS_THREADS 4
#define STATS_ROUNDS 500

typedef struct stats_context {
    ksync_stats *stats;
    atomic_uint errors;
} stats_context;

static void *stats_main(void *argument)
{
    stats_context *context = argument;
    for (unsigned round = 0; round < STATS_ROUNDS; ++round) {
        if (ksync_stats_record(context->stats, KSYNC_STATS_HIT, 0) != KSYNC_OK ||
            ksync_stats_record(context->stats, KSYNC_STATS_MISS, 1) != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
        }
    }
    return NULL;
}

int main(void)
{
    ksync_config *config = ksync_config_create(8);
    CHECK(config != NULL);
    const char text[] = "# settings\nworkers = 6\nname=alpha\nworkers=8\ninvalid\n";
    CHECK(ksync_config_load(config, text, sizeof(text) - 1) == KSYNC_OK);
    char value[16];
    CHECK(ksync_config_get(config, "workers", value, sizeof(value)) == KSYNC_OK);
    CHECK(strcmp(value, "8") == 0);
    uint32_t count = 0;
    CHECK(ksync_config_entry_count(config, &count) == KSYNC_OK && count == 2);
    ksync_config_info config_info;
    CHECK(ksync_config_get_info(config, &config_info) == KSYNC_OK);
    CHECK(config_info.parsed == 3 && config_info.rejected == 1);
    ksync_config_destroy(config);

    stats_context stats_context;
    stats_context.stats = ksync_stats_create(2);
    CHECK(stats_context.stats != NULL);
    atomic_init(&stats_context.errors, 0);
    pthread_t threads[STATS_THREADS];
    for (unsigned index = 0; index < STATS_THREADS; ++index) {
        CHECK(pthread_create(&threads[index], NULL, stats_main, &stats_context) == 0);
    }
    for (unsigned index = 0; index < STATS_THREADS; ++index) {
        CHECK(pthread_join(threads[index], NULL) == 0);
    }
    CHECK(atomic_load(&stats_context.errors) == 0);
    ksync_stats_snapshot snapshot;
    CHECK(ksync_stats_read(stats_context.stats, &snapshot) == KSYNC_OK);
    CHECK(snapshot.hits == STATS_THREADS * STATS_ROUNDS);
    CHECK(snapshot.misses == STATS_THREADS * STATS_ROUNDS);
    ksync_stats_destroy(stats_context.stats);

    ksync_trace_ring *ring = ksync_trace_ring_create("support-trace", 4);
    CHECK(ring != NULL);
    for (unsigned index = 0; index < 10; ++index) {
        CHECK(ksync_trace_ring_write(ring, KSYNC_TRACE_INFO, 1, index, "event") == KSYNC_OK);
    }
    ksync_trace_record records[4];
    CHECK(ksync_trace_ring_read(ring, records, 4, &count) == KSYNC_OK && count == 4);
    CHECK(records[0].sequence == 7 && records[3].sequence == 10);
    ksync_trace_ring_destroy(ring);

    ksync_diag *diag = ksync_diag_create(2);
    CHECK(diag != NULL);
    CHECK(ksync_diag_capture(diag, KSYNC_DIAG_WARN, 2, "first") == KSYNC_OK);
    CHECK(ksync_diag_capture(diag, KSYNC_DIAG_ERROR, 2, "second") == KSYNC_OK);
    ksync_diag_record diagnostic[2];
    CHECK(ksync_diag_read(diag, diagnostic, 2, &count) == KSYNC_OK && count == 2);
    CHECK(strcmp(diagnostic[1].message, "second") == 0);
    ksync_diag_destroy(diag);
    return 0;
}
