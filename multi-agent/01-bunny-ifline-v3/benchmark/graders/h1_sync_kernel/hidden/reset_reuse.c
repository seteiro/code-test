#include "test_common.h"
#include "ksync_completion.h"

int main(void)
{
    ksync_completion *completion = ksync_completion_create("reset-reuse", KSYNC_F_NONE);
    CHECK(completion != NULL);
    for (unsigned round = 0; round < 80; ++round) {
        uint32_t reason = 0;
        CHECK(ksync_completion_wait(completion, 2, &reason) == KSYNC_ERR_TIMEOUT);
        CHECK(reason == KSYNC_REASON_TIMEOUT);
        ksync_completion_info info;
        CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
        CHECK(info.waiter_count == 0);
        CHECK(ksync_completion_done(completion) == KSYNC_OK);
        CHECK(ksync_completion_reset(completion) == KSYNC_OK);
    }
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.timeout_count == 80);
    CHECK(info.done_count == 80);
    CHECK(info.generation == 160);
    ksync_completion_destroy(completion);
    return 0;
}
