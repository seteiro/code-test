#include "test_common.h"
#include "ksync_completion.h"

#define THREADS 8

typedef struct timeout_context {
    ksync_completion *completion;
    test_barrier *barrier;
    atomic_uint errors;
} timeout_context;

static void *timeout_main(void *argument)
{
    timeout_context *context = argument;
    test_barrier_wait(context->barrier);
    uint32_t reason = 0;
    int status = ksync_completion_wait(context->completion, 45, &reason);
    if (status != KSYNC_ERR_TIMEOUT || reason != KSYNC_REASON_TIMEOUT) {
        atomic_fetch_add(&context->errors, 1);
    }
    return NULL;
}

int main(void)
{
    ksync_completion *completion = ksync_completion_create("multi-timeout", KSYNC_F_NONE);
    CHECK(completion != NULL);
    test_barrier barrier;
    test_barrier_init(&barrier, THREADS);
    timeout_context context;
    context.completion = completion;
    context.barrier = &barrier;
    atomic_init(&context.errors, 0);
    pthread_t threads[THREADS];
    for (unsigned index = 0; index < THREADS; ++index) {
        CHECK(pthread_create(&threads[index], NULL, timeout_main, &context) == 0);
    }
    for (unsigned index = 0; index < THREADS; ++index) {
        CHECK(pthread_join(threads[index], NULL) == 0);
    }
    CHECK(atomic_load(&context.errors) == 0);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.timeout_count == THREADS);
    CHECK(info.waiter_count == 0);
    CHECK(ksync_completion_done(completion) == KSYNC_OK);
    CHECK(ksync_completion_reset(completion) == KSYNC_OK);
    ksync_completion_destroy(completion);
    return 0;
}
