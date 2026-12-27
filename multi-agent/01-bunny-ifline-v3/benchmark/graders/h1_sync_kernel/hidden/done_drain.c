#include "test_common.h"
#include "ksync_completion.h"

#define ROUNDS 180
#define WAITERS 4
#define DONERS 4

typedef struct drain_shared {
    ksync_completion *completion;
    atomic_int go;
    atomic_uint waiter_errors;
    int doner_status[DONERS];
} drain_shared;

typedef struct drain_waiter {
    drain_shared *shared;
} drain_waiter;

typedef struct drain_doner {
    drain_shared *shared;
    unsigned index;
} drain_doner;

static void *waiter_main(void *argument)
{
    drain_waiter *worker = argument;
    uint32_t reason = 0;
    int status = ksync_completion_wait(worker->shared->completion, 1000, &reason);
    if (status != KSYNC_OK || reason != KSYNC_REASON_COMPLETED) {
        atomic_fetch_add(&worker->shared->waiter_errors, 1);
    }
    return NULL;
}

static void *doner_main(void *argument)
{
    drain_doner *worker = argument;
    while (!atomic_load(&worker->shared->go)) {
        test_yield();
    }
    worker->shared->doner_status[worker->index] = ksync_completion_done(worker->shared->completion);
    return NULL;
}

int main(void)
{
    ksync_completion *completion = ksync_completion_create("done-drain", KSYNC_F_NONE);
    CHECK(completion != NULL);
    for (unsigned round = 0; round < ROUNDS; ++round) {
        drain_shared shared;
        memset(&shared, 0, sizeof(shared));
        shared.completion = completion;
        atomic_init(&shared.go, 0);
        atomic_init(&shared.waiter_errors, 0);
        pthread_t waiters[WAITERS];
        pthread_t doners[DONERS];
        drain_waiter waiter_context[WAITERS];
        drain_doner doner_context[DONERS];
        for (unsigned index = 0; index < WAITERS; ++index) {
            waiter_context[index].shared = &shared;
            CHECK(pthread_create(&waiters[index], NULL, waiter_main, &waiter_context[index]) == 0);
        }
        CHECK(test_wait_completion_waiters(completion, WAITERS, 1000));
        for (unsigned index = 0; index < DONERS; ++index) {
            doner_context[index].shared = &shared;
            doner_context[index].index = index;
            CHECK(pthread_create(&doners[index], NULL, doner_main, &doner_context[index]) == 0);
        }
        atomic_store(&shared.go, 1);
        for (unsigned index = 0; index < WAITERS; ++index) {
            CHECK(pthread_join(waiters[index], NULL) == 0);
        }
        for (unsigned index = 0; index < DONERS; ++index) {
            CHECK(pthread_join(doners[index], NULL) == 0);
        }
        CHECK(atomic_load(&shared.waiter_errors) == 0);
        unsigned transitions = 0;
        for (unsigned index = 0; index < DONERS; ++index) {
            CHECK(shared.doner_status[index] == KSYNC_OK || shared.doner_status[index] == KSYNC_ERR_AGAIN);
            transitions += shared.doner_status[index] == KSYNC_OK ? 1U : 0U;
        }
        CHECK(transitions == 1);
        ksync_completion_info info;
        CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
        CHECK(info.done_count == round + 1);
        CHECK(info.generation == round * 2 + 1);
        CHECK(info.waiter_count == 0);
        CHECK(ksync_completion_reset(completion) == KSYNC_OK);
    }
    ksync_completion_destroy(completion);
    return 0;
}
