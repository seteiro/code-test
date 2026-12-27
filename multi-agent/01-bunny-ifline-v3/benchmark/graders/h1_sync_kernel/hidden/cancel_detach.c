#include "test_common.h"
#include "ksync_cancel.h"
#include "ksync_completion.h"

typedef struct cancel_context {
    ksync_completion *completion;
    ksync_cancel_token *token;
    atomic_int status;
    atomic_uint reason;
} cancel_context;

static void *wait_main(void *argument)
{
    cancel_context *context = argument;
    uint32_t reason = 0;
    int status = ksync_completion_wait_cancel(context->completion, context->token,
                                              KSYNC_TIMEOUT_INFINITE_MS, &reason);
    atomic_store(&context->status, status);
    atomic_store(&context->reason, reason);
    return NULL;
}

int main(void)
{
    cancel_context context;
    memset(&context, 0, sizeof(context));
    context.completion = ksync_completion_create("cancel-detach", KSYNC_F_NONE);
    context.token = ksync_cancel_token_create("cancel-detach-token");
    CHECK(context.completion != NULL && context.token != NULL);
    atomic_init(&context.status, KSYNC_OK);
    atomic_init(&context.reason, 0);
    pthread_t waiter;
    CHECK(pthread_create(&waiter, NULL, wait_main, &context) == 0);
    CHECK(test_wait_completion_waiters(context.completion, 1, 1000));
    CHECK(ksync_cancel_token_cancel(context.token) == KSYNC_OK);
    CHECK(pthread_join(waiter, NULL) == 0);
    CHECK(atomic_load(&context.status) == KSYNC_ERR_CANCELED);
    CHECK(atomic_load(&context.reason) == KSYNC_REASON_CANCELED);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(context.completion, &info) == KSYNC_OK);
    CHECK(info.waiter_count == 0);
    CHECK(info.cancel_count == 1);
    CHECK(ksync_completion_done(context.completion) == KSYNC_OK);
    ksync_completion_destroy(context.completion);
    ksync_cancel_token_destroy(context.token);
    return 0;
}
