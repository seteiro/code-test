#include "test_common.h"
#include "ksync_work_batch.h"

#define BATCHES 8
#define WORKERS 8
#define JOBS 300
#define BUSY_US 400
#define LIMIT_MS 450

typedef struct throughput_context {
    atomic_uint completed;
} throughput_context;

static int busy_work(void *argument, uint64_t sequence)
{
    (void)sequence;
    throughput_context *context = argument;
    uint64_t start = test_now_us();
    uint64_t deadline = start + BUSY_US;
    while (test_now_us() < deadline) {
    }
    atomic_fetch_add(&context->completed, 1);
    return KSYNC_OK;
}

int main(void)
{
    ksync_work_batch *batches[BATCHES];
    throughput_context contexts[BATCHES];
    memset(contexts, 0, sizeof(contexts));
    for (unsigned index = 0; index < BATCHES; ++index) {
        atomic_init(&contexts[index].completed, 0);
        batches[index] = ksync_work_batch_create("parallel", WORKERS, JOBS + 1);
        CHECK(batches[index] != NULL);
    }
    uint64_t start = test_now_ms();
    for (unsigned batch = 0; batch < BATCHES; ++batch) {
        for (unsigned job = 0; job < JOBS; ++job) {
            CHECK(ksync_work_batch_submit(batches[batch], busy_work, &contexts[batch], NULL) == KSYNC_OK);
        }
    }
    for (unsigned batch = 0; batch < BATCHES; ++batch) {
        CHECK(ksync_work_batch_flush(batches[batch], 15000) == KSYNC_OK);
    }
    uint64_t elapsed = test_now_ms() - start;
    for (unsigned batch = 0; batch < BATCHES; ++batch) {
        CHECK(atomic_load(&contexts[batch].completed) == JOBS);
        ksync_work_batch_destroy(batches[batch]);
    }
    printf("throughput_ms=%llu limit_ms=%d\n", (unsigned long long)elapsed, LIMIT_MS);
    CHECK(elapsed < LIMIT_MS);
    return 0;
}
