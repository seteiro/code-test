#include "test_common.h"
#include "ksync_cancel.h"
#include "ksync_completion.h"

#define ROUNDS 40

typedef struct race_context {
    ksync_completion *completion;
    ksync_cancel_token *token;
    atomic_int go;
    atomic_int done_status;
    atomic_int cancel_status;
    atomic_int wait_status;
    atomic_uint wait_reason;
} race_context;

static void *wait_main(void *argument)
{
    race_context *context = argument;
    uint32_t reason = 0;
    int status = ksync_completion_wait_cancel(context->completion, context->token,
                                              KSYNC_TIMEOUT_INFINITE_MS, &reason);
    atomic_store(&context->wait_status, status);
    atomic_store(&context->wait_reason, reason);
    return NULL;
}

static void *done_main(void *argument)
{
    race_context *context = argument;
    while (!atomic_load(&context->go)) {
        test_yield();
    }
    atomic_store(&context->done_status, ksync_completion_done(context->completion));
    return NULL;
}

static void *cancel_main(void *argument)
{
    race_context *context = argument;
    while (!atomic_load(&context->go)) {
        test_yield();
    }
    atomic_store(&context->cancel_status, ksync_cancel_token_cancel(context->token));
    return NULL;
}

int main(void)
{
    for (unsigned round = 0; round < ROUNDS; ++round) {
        race_context context;
        memset(&context, 0, sizeof(context));
        context.completion = ksync_completion_create("cancel-race", KSYNC_F_NONE);
        context.token = ksync_cancel_token_create("cancel-race-token");
        CHECK(context.completion != NULL && context.token != NULL);
        atomic_init(&context.go, 0);
        atomic_init(&context.done_status, KSYNC_OK);
        atomic_init(&context.cancel_status, KSYNC_OK);
        atomic_init(&context.wait_status, KSYNC_OK);
        atomic_init(&context.wait_reason, 0);
        pthread_t waiter;
        pthread_t done;
        pthread_t cancel;
        CHECK(pthread_create(&waiter, NULL, wait_main, &context) == 0);
        CHECK(test_wait_completion_waiters(context.completion, 1, 1000));
        CHECK(pthread_create(&done, NULL, done_main, &context) == 0);
        CHECK(pthread_create(&cancel, NULL, cancel_main, &context) == 0);
        atomic_store(&context.go, 1);
        CHECK(pthread_join(waiter, NULL) == 0);
        CHECK(pthread_join(done, NULL) == 0);
        CHECK(pthread_join(cancel, NULL) == 0);
        int done_status = atomic_load(&context.done_status);
        int cancel_status = atomic_load(&context.cancel_status);
        int wait_status = atomic_load(&context.wait_status);
        uint32_t reason = atomic_load(&context.wait_reason);
        CHECK(done_status == KSYNC_OK || done_status == KSYNC_ERR_AGAIN);
        CHECK(cancel_status == KSYNC_OK || cancel_status == KSYNC_ERR_AGAIN);
        CHECK((wait_status == KSYNC_OK && reason == KSYNC_REASON_COMPLETED) ||
              (wait_status == KSYNC_ERR_CANCELED && reason == KSYNC_REASON_CANCELED));
        ksync_completion_info info;
        CHECK(ksync_completion_get_info(context.completion, &info) == KSYNC_OK);
        CHECK(info.waiter_count == 0);
        ksync_completion_destroy(context.completion);
        ksync_cancel_token_destroy(context.token);
    }
    return 0;
}
