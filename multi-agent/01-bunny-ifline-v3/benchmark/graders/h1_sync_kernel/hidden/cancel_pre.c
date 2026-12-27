#include "test_common.h"
#include "ksync_cancel.h"
#include "ksync_completion.h"

int main(void)
{
    ksync_completion *completion = ksync_completion_create("pre-canceled", KSYNC_F_NONE);
    CHECK(completion != NULL);
    ksync_cancel_token *token = ksync_cancel_token_create("pre-canceled-token");
    CHECK(token != NULL);
    CHECK(ksync_cancel_token_cancel(token) == KSYNC_OK);
    uint32_t reason = 0;
    CHECK(ksync_completion_wait_cancel(completion, token, 100, &reason) == KSYNC_ERR_CANCELED);
    CHECK(reason == KSYNC_REASON_CANCELED);
    ksync_completion_info info;
    CHECK(ksync_completion_get_info(completion, &info) == KSYNC_OK);
    CHECK(info.waiter_count == 0);
    CHECK(info.cancel_count == 1);
    CHECK(info.wait_count == 1);
    ksync_cancel_info token_info;
    CHECK(ksync_cancel_token_get_info(token, &token_info) == KSYNC_OK);
    CHECK(token_info.waiter_count == 0);
    CHECK(token_info.cancel_count == 1);
    ksync_completion_destroy(completion);
    ksync_cancel_token_destroy(token);
    return 0;
}
