#include "test_common.h"
#include "ksync_completion.h"

int main(void)
{
    ksync_completion *completion = ksync_completion_create("basic", KSYNC_F_NONE);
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
    CHECK(info.wait_count == 2);
    CHECK(info.generation == 3);
    CHECK(info.waiter_count == 0);
    ksync_completion_destroy(completion);
    return 0;
}
