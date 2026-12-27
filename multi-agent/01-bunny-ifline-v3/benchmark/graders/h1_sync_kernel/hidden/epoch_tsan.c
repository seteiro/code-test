#include "test_common.h"
#include "ksync_epoch.h"

#define LOOPS 200

typedef struct epoch_context {
    ksync_epoch_mgr *manager;
    atomic_uint callbacks;
    atomic_uint errors;
    atomic_uint callback_entered;
    atomic_uint callback_release;
    atomic_uint stop_collector;
} epoch_context;

static void retire_callback(uint64_t token, void *argument)
{
    (void)token;
    epoch_context *context = argument;
    atomic_fetch_add(&context->callbacks, 1);
    atomic_store(&context->callback_entered, 1);
    while (!atomic_load(&context->callback_release)) {
        test_yield();
    }
}

static void *destroy_main(void *argument)
{
    ksync_epoch_mgr_destroy((ksync_epoch_mgr *)argument);
    return NULL;
}

static void *collect_main(void *argument)
{
    epoch_context *context = argument;
    while (!atomic_load(&context->stop_collector)) {
        uint32_t collected = 0;
        int status = ksync_epoch_mgr_collect(context->manager, &collected);
        if (status != KSYNC_OK && status != KSYNC_ERR_CLOSING && status != KSYNC_ERR_DESTROYED) {
            atomic_fetch_add(&context->errors, 1);
        }
        test_yield();
    }
    return NULL;
}

int main(void)
{
    epoch_context context;
    memset(&context, 0, sizeof(context));
    atomic_init(&context.callbacks, 0);
    atomic_init(&context.errors, 0);
    atomic_init(&context.callback_entered, 0);
    atomic_init(&context.callback_release, 0);
    atomic_init(&context.stop_collector, 0);
    context.manager = ksync_epoch_mgr_create("epoch-race", 8, retire_callback, &context);
    CHECK(context.manager != NULL);
    uint64_t token = 0;
    uint64_t epoch = 0;
    CHECK(ksync_epoch_mgr_alloc(context.manager, &token) == KSYNC_OK);
    CHECK(ksync_epoch_mgr_enter(context.manager, token, &epoch) == KSYNC_OK);
    CHECK(ksync_epoch_mgr_retire(context.manager, token) == KSYNC_OK);
    pthread_t collector;
    pthread_t destroyer;
    CHECK(pthread_create(&collector, NULL, collect_main, &context) == 0);
    CHECK(pthread_create(&destroyer, NULL, destroy_main, context.manager) == 0);
    CHECK(ksync_epoch_mgr_exit(context.manager, token, epoch) == KSYNC_OK);
    CHECK(test_spin_until(&context.callback_entered, 1, 2000));
    test_sleep_ms(10);
    atomic_store(&context.callback_release, 1);
    atomic_store(&context.stop_collector, 1);
    CHECK(pthread_join(collector, NULL) == 0);
    CHECK(pthread_join(destroyer, NULL) == 0);
    CHECK(atomic_load(&context.errors) == 0);
    CHECK(atomic_load(&context.callbacks) == 1);
    (void)LOOPS;
    return 0;
}
