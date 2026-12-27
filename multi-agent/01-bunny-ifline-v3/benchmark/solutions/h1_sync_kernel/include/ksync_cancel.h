#ifndef KSYNC_CANCEL_H
#define KSYNC_CANCEL_H

#include "ksync_abi.h"

typedef struct ksync_cancel_token ksync_cancel_token;
typedef struct ksync_cancel_subscription ksync_cancel_subscription;
typedef void (*ksync_cancel_notify)(uint64_t generation, void *context);

ksync_cancel_token *ksync_cancel_token_create(const char *name);
void ksync_cancel_token_destroy(ksync_cancel_token *token);
int ksync_cancel_token_cancel(ksync_cancel_token *token);
int ksync_cancel_token_is_canceled(ksync_cancel_token *token, uint64_t *generation);
int ksync_cancel_token_get_info(ksync_cancel_token *token, ksync_cancel_info *info);
ksync_cancel_subscription *ksync_cancel_subscribe(ksync_cancel_token *token,
                                                   ksync_cancel_notify notify, void *context);
ksync_cancel_subscription *ksync_cancel_subscribe_managed(
    ksync_cancel_token *token, ksync_cancel_notify notify,
    void (*retain_context)(void *), void (*release_context)(void *), void *context);
void ksync_cancel_unsubscribe(ksync_cancel_token *token, ksync_cancel_subscription *subscription);

#endif
