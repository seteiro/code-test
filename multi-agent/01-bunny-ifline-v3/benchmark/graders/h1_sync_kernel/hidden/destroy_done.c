#include "test_common.h"
#include "ksync_completion.h"

#define ROUNDS 40

typedef struct destroy_done_context {
    ksync_completion *completion;
    ksync_completion_guard guard;
    atomic_int go;
    atomic_int status;
} destroy_done_context;

static void *done_main(void *argument)
{
    destroy_done_context *context = argument;
    while (!atomic_load(&context->go)) {
        test_yield();
    }
    atomic_store(&context->status,
                 ksync_completion_done_guarded(context->completion, &context->guard));
    ksync_completion_guard_leave(context->completion, &context->guard);
    return NULL;
}

int main(void)
{
    for (unsigned round = 0; round < ROUNDS; ++round) {
        destroy_done_context context;
        memset(&context, 0, sizeof(context));
        context.completion = ksync_completion_create("destroy-done", KSYNC_F_NONE);
        CHECK(context.completion != NULL);
        CHECK(ksync_completion_guard_enter(context.completion, &context.guard) == KSYNC_OK);
        atomic_init(&context.go, 0);
        atomic_init(&context.status, KSYNC_ERR_INVALID);
        pthread_t done;
        CHECK(pthread_create(&done, NULL, done_main, &context) == 0);
        atomic_store(&context.go, 1);
        ksync_completion_destroy(context.completion);
        CHECK(pthread_join(done, NULL) == 0);
        int status = atomic_load(&context.status);
        CHECK(status == KSYNC_OK || status == KSYNC_ERR_AGAIN || status == KSYNC_ERR_DESTROYED);
    }
    return 0;
}
