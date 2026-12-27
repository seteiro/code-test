#include "test_common.h"
#include "ksync_completion.h"

#define WAITERS 3
#define ROUNDS 2500

typedef struct state_shared {
    ksync_completion *completion;
    atomic_int abort;
    atomic_ulong timeouts;
    atomic_ulong errors;
} state_shared;

typedef struct state_worker {
    state_shared *shared;
} state_worker;

static void *waiter_main(void *argument)
{
    state_worker *worker = argument;
    state_shared *shared = worker->shared;
    for (unsigned round = 0; round < ROUNDS && !atomic_load(&shared->abort); ++round) {
        uint32_t reason = 0;
        int status = ksync_completion_wait(shared->completion, 250, &reason);
        if (status == KSYNC_ERR_TIMEOUT) {
            atomic_fetch_add(&shared->timeouts, 1);
            atomic_store(&shared->abort, 1);
            break;
        }
        if (status != KSYNC_OK || reason != KSYNC_REASON_COMPLETED) {
            atomic_fetch_add(&shared->errors, 1);
            atomic_store(&shared->abort, 1);
            break;
        }
    }
    return NULL;
}

static void *transition_main(void *argument)
{
    state_shared *shared = argument;
    for (unsigned round = 0; round < ROUNDS && !atomic_load(&shared->abort); ++round) {
        int status = ksync_completion_done(shared->completion);
        if (status != KSYNC_OK && status != KSYNC_ERR_AGAIN) {
            atomic_fetch_add(&shared->errors, 1);
            atomic_store(&shared->abort, 1);
            break;
        }
        int reset = KSYNC_ERR_BUSY;
        for (unsigned attempt = 0; attempt < 20000; ++attempt) {
            reset = ksync_completion_reset(shared->completion);
            if (reset != KSYNC_ERR_BUSY) {
                break;
            }
            test_yield();
        }
        if (reset != KSYNC_OK) {
            atomic_fetch_add(&shared->errors, 1);
            atomic_store(&shared->abort, 1);
            break;
        }
    }
    (void)ksync_completion_done(shared->completion);
    return NULL;
}

int main(void)
{
    state_shared shared;
    memset(&shared, 0, sizeof(shared));
    shared.completion = ksync_completion_create("serialized", KSYNC_F_NONE);
    CHECK(shared.completion != NULL);
    atomic_init(&shared.abort, 0);
    atomic_init(&shared.timeouts, 0);
    atomic_init(&shared.errors, 0);
    pthread_t transitions;
    pthread_t waiters[WAITERS];
    state_worker worker[WAITERS];
    CHECK(pthread_create(&transitions, NULL, transition_main, &shared) == 0);
    for (unsigned index = 0; index < WAITERS; ++index) {
        worker[index].shared = &shared;
        CHECK(pthread_create(&waiters[index], NULL, waiter_main, &worker[index]) == 0);
    }
    CHECK(pthread_join(transitions, NULL) == 0);
    for (unsigned index = 0; index < WAITERS; ++index) {
        CHECK(pthread_join(waiters[index], NULL) == 0);
    }
    CHECK(atomic_load(&shared.timeouts) == 0);
    CHECK(atomic_load(&shared.errors) == 0);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(shared.completion, &info) == KSYNC_OK);
    CHECK(info.done_count == ROUNDS + 1);
    CHECK(info.generation == ROUNDS * 2 + 1);
    CHECK(info.waiter_count == 0);
    ksync_completion_destroy(shared.completion);
    return 0;
}
