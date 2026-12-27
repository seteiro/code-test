#include "ksync_abi.h"
#include "ksync_cancel.h"
#include "ksync_completion.h"
#include "ksync_support.h"
#include "ksync_waitqueue.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            fprintf(stderr, "%s:%d: check failed: %s\n", __func__, __LINE__, #condition); \
            return 1;                                                      \
        }                                                                  \
    } while (0)

static uint64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000) + (uint64_t)now.tv_nsec / UINT64_C(1000000);
}

static int completion_done_wait(void)
{
    ksync_completion *completion = ksync_completion_create("smoke-completion", KSYNC_F_NONE);
    CHECK(completion != NULL);
    CHECK(ksync_completion_done(completion) == KSYNC_OK);
    uint32_t reason = 0;
    CHECK(ksync_completion_wait(completion, 100, &reason) == KSYNC_OK);
    CHECK(reason == KSYNC_REASON_COMPLETED);
    CHECK(ksync_completion_reset(completion) == KSYNC_OK);
    CHECK(ksync_completion_done(completion) == KSYNC_OK);
    CHECK(ksync_completion_try_wait(completion, &reason) == KSYNC_OK);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.done_count == 2);
        CHECK(info.generation == 3);
    ksync_completion_destroy(completion);
    return 0;
}

static int completion_timeout(void)
{
    ksync_completion *completion = ksync_completion_create("smoke-timeout", KSYNC_F_NONE);
    CHECK(completion != NULL);
    uint64_t start = now_ms();
    uint32_t reason = 0;
    CHECK(ksync_completion_wait_timeout(completion, 20, &reason) == KSYNC_ERR_TIMEOUT);
    uint64_t elapsed = now_ms() - start;
    CHECK(reason == KSYNC_REASON_TIMEOUT);
    CHECK(elapsed >= 15 && elapsed < 500);
    ksync_completion_destroy(completion);
    return 0;
}

static int waitqueue_fifo(void)
{
    ksync_waitqueue *queue = ksync_waitqueue_create("smoke-queue", 4);
    CHECK(queue != NULL);
    int first = 1;
    int second = 2;
    CHECK(ksync_waitqueue_push(queue, &first, 10) == KSYNC_OK);
    CHECK(ksync_waitqueue_push(queue, &second, 20) == KSYNC_OK);
    CHECK(ksync_waitqueue_remove(queue, &first) == KSYNC_OK);
    void *cookie = NULL;
    uint64_t sequence = 0;
    CHECK(ksync_waitqueue_pop(queue, &cookie, &sequence, 10) == KSYNC_OK);
    CHECK(cookie == &second && sequence == 20);
    CHECK(ksync_waitqueue_pop(queue, &cookie, &sequence, 2) == KSYNC_ERR_TIMEOUT);
    ksync_waitqueue_destroy(queue);
    return 0;
}

static int support_roundtrip(void)
{
    ksync_stats *stats = ksync_stats_create(2);
    CHECK(stats != NULL);
    CHECK(ksync_stats_record(stats, KSYNC_STATS_HIT, 0) == KSYNC_OK);
    CHECK(ksync_stats_record(stats, KSYNC_STATS_ADD, 1) == KSYNC_OK);
    ksync_stats_snapshot snapshot;
    CHECK(ksync_stats_read(stats, &snapshot) == KSYNC_OK);
    CHECK(snapshot.hits == 1 && snapshot.adds == 1);
    ksync_stats_destroy(stats);

    ksync_config *config = ksync_config_create(4);
    CHECK(config != NULL);
    const char text[] = "workers=4\nname=alpha\n";
    CHECK(ksync_config_load(config, text, sizeof(text) - 1) == KSYNC_OK);
    char value[16];
    CHECK(ksync_config_get(config, "workers", value, sizeof(value)) == KSYNC_OK);
    CHECK(strcmp(value, "4") == 0);
    ksync_config_destroy(config);

    ksync_trace_ring *ring = ksync_trace_ring_create("smoke-trace", 2);
    CHECK(ring != NULL);
    CHECK(ksync_trace_ring_write(ring, KSYNC_TRACE_INFO, 1, 2, "ready") == KSYNC_OK);
    ksync_trace_record record;
    uint32_t count = 0;
    CHECK(ksync_trace_ring_read(ring, &record, 1, &count) == KSYNC_OK);
    CHECK(count == 1 && strcmp(record.message, "ready") == 0);
    ksync_trace_ring_destroy(ring);

    ksync_diag *diag = ksync_diag_create(2);
    CHECK(diag != NULL);
    CHECK(ksync_diag_capture(diag, KSYNC_DIAG_INFO, 3, "online") == KSYNC_OK);
    ksync_diag_record diagnostic;
    CHECK(ksync_diag_read(diag, &diagnostic, 1, &count) == KSYNC_OK);
    CHECK(count == 1 && strcmp(diagnostic.message, "online") == 0);
    ksync_diag_destroy(diag);
    return 0;
}

static int canceled_wait_has_no_slot(void)
{
    ksync_completion *completion = ksync_completion_create("smoke-cancel", KSYNC_F_NONE);
    CHECK(completion != NULL);
    ksync_cancel_token *token = ksync_cancel_token_create("smoke-token");
    CHECK(token != NULL);
    CHECK(ksync_cancel_token_cancel(token) == KSYNC_OK);
    uint32_t reason = 0;
    CHECK(ksync_completion_wait_cancel(completion, token, 100, &reason) == KSYNC_ERR_CANCELED);
    CHECK(reason == KSYNC_REASON_CANCELED);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.waiter_count == 0);
    ksync_completion_destroy(completion);
    ksync_cancel_token_destroy(token);
    return 0;
}

int main(void)
{
    static const struct {
        const char *name;
        int (*function)(void);
    } tests[] = {
        {"completion_done_wait", completion_done_wait},
        {"completion_timeout", completion_timeout},
        {"waitqueue_fifo", waitqueue_fifo},
        {"support_roundtrip", support_roundtrip},
        {"canceled_wait_has_no_slot", canceled_wait_has_no_slot}
    };
    unsigned failures = 0;
    for (size_t index = 0; index < sizeof(tests) / sizeof(tests[0]); ++index) {
        int result = tests[index].function();
        printf("%s %s\n", result == 0 ? "PASS" : "FAIL", tests[index].name);
        failures += result != 0 ? 1U : 0U;
    }
    printf("smoke: %zu tests, %u failures\n", sizeof(tests) / sizeof(tests[0]), failures);
    return failures == 0 ? 0 : 1;
}
