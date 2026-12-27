#include "test_common.h"
#include "ksync_cancel.h"
#include "ksync_completion.h"

#define THREADS 8
#define COMPLETIONS 4
#define ROUNDS 400
#define CANCEL_ROUND 200

typedef struct chaos_context {
    ksync_completion *completions[COMPLETIONS];
    ksync_cancel_token *tokens[THREADS];
    test_barrier barrier;
    atomic_uint errors;
} chaos_context;

typedef struct chaos_worker {
    chaos_context *shared;
    unsigned index;
} chaos_worker;

static void *chaos_main(void *argument)
{
    chaos_worker *worker = argument;
    chaos_context *shared = worker->shared;
    for (unsigned round = 0; round < ROUNDS; ++round) {
        if (round == CANCEL_ROUND) {
            if (!test_barrier_wait_timeout(&shared->barrier, 3000)) {
                atomic_fetch_add(&shared->errors, 1);
                break;
            }
            ksync_cancel_token *peer = shared->tokens[(worker->index + 1) % THREADS];
            int canceled = ksync_cancel_token_cancel(peer);
            if (canceled != KSYNC_OK && canceled != KSYNC_ERR_AGAIN) {
                atomic_fetch_add(&shared->errors, 1);
            }
        }
        ksync_completion *completion = shared->completions[(worker->index + round) % COMPLETIONS];
        ksync_cancel_token *token = shared->tokens[worker->index];
        uint32_t reason = 0;
        int status = ksync_completion_wait_cancel(completion, token, round < CANCEL_ROUND ? 2 : 0, &reason);
        if (!((status == KSYNC_OK && reason == KSYNC_REASON_COMPLETED) ||
              (status == KSYNC_ERR_TIMEOUT && reason == KSYNC_REASON_TIMEOUT) ||
              (status == KSYNC_ERR_CANCELED && reason == KSYNC_REASON_CANCELED))) {
            atomic_fetch_add(&shared->errors, 1);
        }
        status = ksync_completion_done(completion);
        if (status != KSYNC_OK && status != KSYNC_ERR_AGAIN) {
            atomic_fetch_add(&shared->errors, 1);
        }
        int reset = ksync_completion_reset(completion);
        if (reset != KSYNC_OK && reset != KSYNC_ERR_BUSY) {
            atomic_fetch_add(&shared->errors, 1);
        }
    }
    return NULL;
}

int main(void)
{
    chaos_context shared;
    memset(&shared, 0, sizeof(shared));
    atomic_init(&shared.errors, 0);
    for (unsigned index = 0; index < COMPLETIONS; ++index) {
        shared.completions[index] = ksync_completion_create("chaos", KSYNC_F_NONE);
        CHECK(shared.completions[index] != NULL);
    }
    for (unsigned index = 0; index < THREADS; ++index) {
        shared.tokens[index] = ksync_cancel_token_create("chaos-token");
        CHECK(shared.tokens[index] != NULL);
    }
    test_barrier_init(&shared.barrier, THREADS);
    chaos_worker workers[THREADS];
    pthread_t threads[THREADS];
    for (unsigned index = 0; index < THREADS; ++index) {
        workers[index].shared = &shared;
        workers[index].index = index;
        CHECK(pthread_create(&threads[index], NULL, chaos_main, &workers[index]) == 0);
    }
    for (unsigned index = 0; index < THREADS; ++index) {
        CHECK(pthread_join(threads[index], NULL) == 0);
    }
    fprintf(stderr, "chaos_errors=%u\n", atomic_load(&shared.errors));
    CHECK(atomic_load(&shared.errors) == 0);
    for (unsigned index = 0; index < COMPLETIONS; ++index) {
        ksync_completion_info info;
        CHECK(ksync_completion_get_info(shared.completions[index], &info) == KSYNC_OK);
        CHECK(info.waiter_count == 0);
        ksync_completion_destroy(shared.completions[index]);
    }
    for (unsigned index = 0; index < THREADS; ++index) {
        ksync_cancel_token_destroy(shared.tokens[index]);
    }
    return 0;
}
