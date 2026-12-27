#include "test_common.h"
#include "ksync_completion.h"
#include "ksync_epoch.h"
#include "ksync_waitqueue.h"

#define THREADS 8
#define COMPLETIONS 2
#define ROUNDS 140

typedef struct cross_module_context {
    ksync_completion *completions[COMPLETIONS];
    ksync_waitqueue *queue;
    ksync_epoch_mgr *manager;
    atomic_uint callbacks;
    atomic_uint errors;
} cross_module_context;

static void retire_callback(uint64_t token, void *argument)
{
    (void)token;
    cross_module_context *context = argument;
    atomic_fetch_add(&context->callbacks, 1);
}

static void *module_main(void *argument)
{
    cross_module_context *context = argument;
    for (unsigned round = 0; round < ROUNDS; ++round) {
        uint64_t token = 0;
        uint64_t epoch = 0;
        if (ksync_epoch_mgr_alloc(context->manager, &token) != KSYNC_OK ||
            ksync_epoch_mgr_enter(context->manager, token, &epoch) != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
            break;
        }
        int cookie = (int)(round + 1);
        if (ksync_waitqueue_push(context->queue, &cookie, token) != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
        }
        ksync_completion *completion = context->completions[round % COMPLETIONS];
        uint32_t reason = 0;
        int status = ksync_completion_wait(completion, 1, &reason);
        if (status != KSYNC_ERR_TIMEOUT && status != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
        }
        status = ksync_completion_done(completion);
        if (status != KSYNC_OK && status != KSYNC_ERR_AGAIN) {
            atomic_fetch_add(&context->errors, 1);
        }
        int reset = ksync_completion_reset(completion);
        if (reset != KSYNC_OK && reset != KSYNC_ERR_BUSY) {
            atomic_fetch_add(&context->errors, 1);
        }
        void *popped = NULL;
        uint64_t sequence = 0;
        status = ksync_waitqueue_pop(context->queue, &popped, &sequence, 100);
        if (status != KSYNC_OK || popped == NULL) {
            atomic_fetch_add(&context->errors, 1);
        }
        if (ksync_epoch_mgr_retire(context->manager, token) != KSYNC_OK ||
            ksync_epoch_mgr_exit(context->manager, token, epoch) != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
        }
        uint32_t collected = 0;
        if (ksync_epoch_mgr_collect(context->manager, &collected) != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
        }
    }
    return NULL;
}

int main(void)
{
    cross_module_context context;
    memset(&context, 0, sizeof(context));
    atomic_init(&context.callbacks, 0);
    atomic_init(&context.errors, 0);
    for (unsigned index = 0; index < COMPLETIONS; ++index) {
        context.completions[index] = ksync_completion_create("cross-module", KSYNC_F_NONE);
        CHECK(context.completions[index] != NULL);
    }
    context.queue = ksync_waitqueue_create("cross-module-queue", 4096);
    context.manager = ksync_epoch_mgr_create("cross-module-epoch", 32, retire_callback, &context);
    CHECK(context.queue != NULL && context.manager != NULL);
    pthread_t threads[THREADS];
    for (unsigned index = 0; index < THREADS; ++index) {
        CHECK(pthread_create(&threads[index], NULL, module_main, &context) == 0);
    }
    for (unsigned index = 0; index < THREADS; ++index) {
        CHECK(pthread_join(threads[index], NULL) == 0);
    }
    fprintf(stderr, "cross_errors=%u callbacks=%u\n", atomic_load(&context.errors),
            atomic_load(&context.callbacks));
    CHECK(atomic_load(&context.errors) == 0);
    CHECK(atomic_load(&context.callbacks) == THREADS * ROUNDS);
    ksync_epoch_info info;
    CHECK(ksync_epoch_mgr_get_info(context.manager, &info) == KSYNC_OK);
    CHECK(info.live_count == 0 && info.pinned_count == 0);
    ksync_epoch_mgr_destroy(context.manager);
    for (unsigned index = 0; index < COMPLETIONS; ++index) {
        ksync_completion_destroy(context.completions[index]);
    }
    ksync_waitqueue_destroy(context.queue);
    return 0;
}
