#include "test_common.h"
#include "ksync_epoch.h"

typedef struct retire_context {
    atomic_uint count;
} retire_context;

static void retire_callback(uint64_t token, void *argument)
{
    (void)token;
    retire_context *context = argument;
    atomic_fetch_add(&context->count, 1);
}

static void *destroy_main(void *argument)
{
    ksync_epoch_mgr_destroy((ksync_epoch_mgr *)argument);
    return NULL;
}

int main(void)
{
    retire_context context;
    atomic_init(&context.count, 0);
    ksync_epoch_mgr *manager = ksync_epoch_mgr_create("epoch-destroy", 4, retire_callback, &context);
    CHECK(manager != NULL);
    uint64_t token = 0;
    uint64_t epoch = 0;
    CHECK(ksync_epoch_mgr_alloc(manager, &token) == KSYNC_OK);
    CHECK(ksync_epoch_mgr_enter(manager, token, &epoch) == KSYNC_OK);
    pthread_t destroyer;
    CHECK(pthread_create(&destroyer, NULL, destroy_main, manager) == 0);
    test_sleep_ms(10);
    CHECK(ksync_epoch_mgr_exit(manager, token, epoch) == KSYNC_OK);
    CHECK(pthread_join(destroyer, NULL) == 0);
    CHECK(atomic_load(&context.count) == 1);
    return 0;
}
