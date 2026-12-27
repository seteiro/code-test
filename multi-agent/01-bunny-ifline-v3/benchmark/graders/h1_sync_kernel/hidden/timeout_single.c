#include "test_common.h"
#include "ksync_completion.h"

int main(void)
{
    ksync_completion *completion = ksync_completion_create("single-timeout", KSYNC_F_NONE);
    CHECK(completion != NULL);
    uint32_t reason = 0;
    uint64_t start = test_now_ms();
    CHECK(ksync_completion_wait_timeout(completion, 35, &reason) == KSYNC_ERR_TIMEOUT);
    uint64_t elapsed = test_now_ms() - start;
    CHECK(reason == KSYNC_REASON_TIMEOUT);
    CHECK(elapsed >= 25 && elapsed < 600);
    ksync_completion_destroy(completion);
    return 0;
}
