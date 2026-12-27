#ifndef KSYNC_COMPLETION_H
#define KSYNC_COMPLETION_H

#include "ksync_abi.h"

typedef struct ksync_completion ksync_completion;
typedef struct ksync_cancel_token ksync_cancel_token;

ksync_completion *ksync_completion_create(const char *name, uint32_t flags);
void ksync_completion_destroy(ksync_completion *completion);
int ksync_completion_done(ksync_completion *completion);
int ksync_completion_reset(ksync_completion *completion);
int ksync_completion_wait(ksync_completion *completion, int64_t timeout_ms, uint32_t *reason);
int ksync_completion_wait_timeout(ksync_completion *completion, int64_t timeout_ms, uint32_t *reason);
int ksync_completion_try_wait(ksync_completion *completion, uint32_t *reason);
int ksync_completion_wait_cancel(ksync_completion *completion, ksync_cancel_token *token,
                                 int64_t timeout_ms, uint32_t *reason);
int ksync_completion_get_info(ksync_completion *completion, ksync_completion_info *info);

int ksync_completion_guard_enter(ksync_completion *completion, ksync_completion_guard *guard);
void ksync_completion_guard_leave(ksync_completion *completion, ksync_completion_guard *guard);
int ksync_completion_done_guarded(ksync_completion *completion, const ksync_completion_guard *guard);
int ksync_completion_wait_guarded(ksync_completion *completion, const ksync_completion_guard *guard,
                                  ksync_cancel_token *token, int64_t timeout_ms, uint32_t *reason);

#endif
