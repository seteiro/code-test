#include "test_common.h"
#include "ksync_completion.h"

int main(void)
{
    ksync_completion *completion = ksync_completion_create("timeout-detach", KSYNC_F_NONE);
    CHECK(completion != NULL);
    uint32_t reason = 0;
    CHECK(ksync_completion_wait(completion, 5, &reason) == KSYNC_ERR_TIMEOUT);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.waiter_count == 0);
    CHECK(info.timeout_count == 1);
    CHECK(ksync_completion_done(completion) == KSYNC_OK);
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.done_count == 1);
    ksync_completion_destroy(completion);
    return 0;
}
