#include "test_common.h"
#include "ksync_work_batch.h"

typedef struct cross_context {
    ksync_work_batch *other;
    atomic_uint entered;
    atomic_int peer_done;
    atomic_int result;
} cross_context;

static int cross_work(void *argument, uint64_t sequence)
{
    (void)sequence;
    cross_context *context = argument;
    atomic_store(&context->entered, 1);
    uint64_t start = test_now_ms();
    while (!atomic_load(&context->peer_done)) {
        if (test_now_ms() - start > 600) {
            atomic_store(&context->result, KSYNC_ERR_TIMEOUT);
            return KSYNC_ERR_TIMEOUT;
        }
        test_yield();
    }
    int status = ksync_work_batch_flush(context->other, 1000);
    atomic_store(&context->result, status);
    return status;
}

static int peer_work(void *argument, uint64_t sequence)
{
    (void)sequence;
    cross_context *context = argument;
    atomic_store(&context->peer_done, 1);
    return KSYNC_OK;
}

int main(void)
{
    ksync_work_batch *first = ksync_work_batch_create("cross-first", 2, 8);
    ksync_work_batch *second = ksync_work_batch_create("cross-second", 2, 8);
    CHECK(first != NULL && second != NULL);
    cross_context context;
    memset(&context, 0, sizeof(context));
    context.other = second;
    atomic_init(&context.entered, 0);
    atomic_init(&context.peer_done, 0);
    atomic_init(&context.result, KSYNC_ERR_INVALID);
    CHECK(ksync_work_batch_submit(first, cross_work, &context, NULL) == KSYNC_OK);
    CHECK(test_spin_until(&context.entered, 1, 1000));
    CHECK(ksync_work_batch_submit(second, peer_work, &context, NULL) == KSYNC_OK);
    CHECK(ksync_work_batch_flush(first, 3000) == KSYNC_OK);
    CHECK(ksync_work_batch_flush(second, 3000) == KSYNC_OK);
    CHECK(atomic_load(&context.result) == KSYNC_OK);
    ksync_work_batch_info info;
    CHECK(ksync_work_batch_get_info(first, &info) == KSYNC_OK);
    CHECK(info.failed == 0);
    ksync_work_batch_destroy(first);
    ksync_work_batch_destroy(second);
    return 0;
}
