#include "test_common.h"
#include "ksync_completion.h"

#define ROUNDS 20

typedef struct destroy_wait_context {
    ksync_completion *completion;
    ksync_completion_guard guard;
    atomic_int status;
    atomic_uint reason;
} destroy_wait_context;

static void *wait_main(void *argument)
{
    destroy_wait_context *context = argument;
    uint32_t reason = 0;
    int status = ksync_completion_wait_guarded(context->completion, &context->guard, NULL,
                                               KSYNC_TIMEOUT_INFINITE_MS, &reason);
    atomic_store(&context->status, status);
    atomic_store(&context->reason, reason);
    ksync_completion_guard_leave(context->completion, &context->guard);
    return NULL;
}

int main(void)
{
    for (unsigned round = 0; round < ROUNDS; ++round) {
        destroy_wait_context context;
        memset(&context, 0, sizeof(context));
        context.completion = ksync_completion_create("destroy-wait", KSYNC_F_NONE);
        CHECK(context.completion != NULL);
        CHECK(ksync_completion_guard_enter(context.completion, &context.guard) == KSYNC_OK);
        atomic_init(&context.status, KSYNC_OK);
        atomic_init(&context.reason, 0);
        pthread_t waiter;
        CHECK(pthread_create(&waiter, NULL, wait_main, &context) == 0);
        CHECK(test_wait_completion_waiters(context.completion, 1, 1000));
        ksync_completion_destroy(context.completion);
        CHECK(pthread_join(waiter, NULL) == 0);
        CHECK(atomic_load(&context.status) == KSYNC_ERR_DESTROYED);
        CHECK(atomic_load(&context.reason) == KSYNC_REASON_DESTROYED);
    }
    return 0;
}
