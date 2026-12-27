#include "test_common.h"
#include "ksync_work_batch.h"

#define JOBS 120

typedef struct order_context {
    unsigned index;
    int mismatch;
} order_context;

static int ordered_work(void *argument, uint64_t sequence)
{
    order_context *context = argument;
    if (sequence != (uint64_t)context->index + 1) {
        context->mismatch = 1;
        return KSYNC_ERR_INVALID;
    }
    context->index++;
    return KSYNC_OK;
}

int main(void)
{
    ksync_work_batch *batch = ksync_work_batch_create("ordered", 1, JOBS + 1);
    CHECK(batch != NULL);
    order_context contexts[JOBS];
    memset(contexts, 0, sizeof(contexts));
    for (unsigned index = 0; index < JOBS; ++index) {
        contexts[index].index = index;
        CHECK(ksync_work_batch_submit(batch, ordered_work, &contexts[index], NULL) == KSYNC_OK);
    }
    CHECK(ksync_work_batch_flush(batch, 5000) == KSYNC_OK);
    for (unsigned index = 0; index < JOBS; ++index) {
        CHECK(contexts[index].mismatch == 0);
    }
    ksync_work_batch_info info;
    CHECK(ksync_work_batch_get_info(batch, &info) == KSYNC_OK);
    CHECK(info.submitted == JOBS && info.completed == JOBS && info.failed == 0);
    ksync_work_batch_destroy(batch);
    return 0;
}
