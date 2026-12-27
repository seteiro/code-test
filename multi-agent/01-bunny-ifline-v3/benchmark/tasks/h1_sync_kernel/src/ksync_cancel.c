#include "ksync_cancel.h"
#include "ksync_internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct ksync_cancel_subscription {
    struct ksync_cancel_subscription *next;
    ksync_cancel_notify notify;
    void *context;
    void (*retain_context)(void *);
    void (*release_context)(void *);
    atomic_uint references;
    int linked;
};

struct ksync_cancel_token {
    pthread_mutex_t lock;
    pthread_cond_t drained;
    char name[KSYNC_NAME_MAX];
    ksync_cancel_subscription *head;
    uint64_t generation;
    uint64_t cancel_count;
    uint32_t active_subscriptions;
    int canceled;
    int closing;
};

static void subscription_release(ksync_cancel_subscription *subscription)
{
    if (subscription != NULL && atomic_fetch_sub_explicit(&subscription->references, 1,
                                                            memory_order_acq_rel) == 1) {
        free(subscription);
    }
}

static void token_release_subscription(ksync_cancel_token *token,
                                       ksync_cancel_subscription *subscription)
{
    int owned_context = 0;
    pthread_mutex_lock(&token->lock);
    if (subscription->linked) {
        ksync_cancel_subscription **link = &token->head;
        while (*link != NULL && *link != subscription) {
            link = &(*link)->next;
        }
        if (*link != NULL) {
            *link = subscription->next;
            subscription->next = NULL;
            subscription->linked = 0;
            token->active_subscriptions--;
            owned_context = 1;
            pthread_cond_broadcast(&token->drained);
        }
    }
    pthread_mutex_unlock(&token->lock);
    if (owned_context && subscription->release_context != NULL) {
        subscription->release_context(subscription->context);
    }
    subscription_release(subscription);
}

ksync_cancel_token *ksync_cancel_token_create(const char *name)
{
    ksync_cancel_token *token = calloc(1, sizeof(*token));
    if (token == NULL) {
        return NULL;
    }
    if (pthread_mutex_init(&token->lock, NULL) != 0) {
        free(token);
        return NULL;
    }
    if (pthread_cond_init(&token->drained, NULL) != 0) {
        pthread_mutex_destroy(&token->lock);
        free(token);
        return NULL;
    }
    ksync_copy_name(token->name, name);
    return token;
}

int ksync_cancel_token_cancel(ksync_cancel_token *token)
{
    if (token == NULL) {
        return KSYNC_ERR_INVALID;
    }
    ksync_cancel_subscription *list = NULL;
    uint64_t generation;
    pthread_mutex_lock(&token->lock);
    if (token->canceled) {
        pthread_mutex_unlock(&token->lock);
        return KSYNC_ERR_AGAIN;
    }
    token->canceled = 1;
    token->cancel_count++;
    generation = ++token->generation;
    list = token->head;
    token->head = NULL;
    for (ksync_cancel_subscription *item = list; item != NULL; item = item->next) {
        item->linked = 0;
    }
    token->active_subscriptions = 0;
    pthread_cond_broadcast(&token->drained);
    pthread_mutex_unlock(&token->lock);
    while (list != NULL) {
        ksync_cancel_subscription *next = list->next;
        list->next = NULL;
        if (list->notify != NULL) {
            list->notify(generation, list->context);
        }
        if (list->release_context != NULL) {
            list->release_context(list->context);
        }
        subscription_release(list);
        list = next;
    }
    return KSYNC_OK;
}

int ksync_cancel_token_is_canceled(ksync_cancel_token *token, uint64_t *generation)
{
    if (token == NULL) {
        return 0;
    }
    pthread_mutex_lock(&token->lock);
    int canceled = token->canceled;
    if (generation != NULL) {
        *generation = token->generation;
    }
    pthread_mutex_unlock(&token->lock);
    return canceled;
}

ksync_cancel_subscription *ksync_cancel_subscribe_managed(
    ksync_cancel_token *token, ksync_cancel_notify notify,
    void (*retain_context)(void *), void (*release_context)(void *), void *context)
{
    if (token == NULL) {
        return NULL;
    }
    ksync_cancel_subscription *subscription = calloc(1, sizeof(*subscription));
    if (subscription == NULL) {
        return NULL;
    }
    atomic_init(&subscription->references, 2);
    subscription->notify = notify;
    subscription->context = context;
    subscription->retain_context = retain_context;
    subscription->release_context = release_context;
    if (retain_context != NULL) {
        retain_context(context);
    }
    pthread_mutex_lock(&token->lock);
    if (token->closing || token->canceled) {
        pthread_mutex_unlock(&token->lock);
        if (release_context != NULL) {
            release_context(context);
        }
        subscription_release(subscription);
        subscription_release(subscription);
        return NULL;
    }
    subscription->next = token->head;
    token->head = subscription;
    subscription->linked = 1;
    token->active_subscriptions++;
    pthread_mutex_unlock(&token->lock);
    return subscription;
}

ksync_cancel_subscription *ksync_cancel_subscribe(ksync_cancel_token *token,
                                                   ksync_cancel_notify notify, void *context)
{
    return ksync_cancel_subscribe_managed(token, notify, NULL, NULL, context);
}

void ksync_cancel_unsubscribe(ksync_cancel_token *token, ksync_cancel_subscription *subscription)
{
    if (token == NULL || subscription == NULL) {
        return;
    }
    token_release_subscription(token, subscription);
}

int ksync_cancel_token_get_info(ksync_cancel_token *token, ksync_cancel_info *info)
{
    if (token == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&token->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->state = token->closing ? KSYNC_OBJECT_CLOSING : KSYNC_OBJECT_OPEN;
    info->waiter_count = token->active_subscriptions;
    info->cancel_count = token->cancel_count;
    info->generation = token->generation;
    pthread_mutex_unlock(&token->lock);
    return KSYNC_OK;
}

void ksync_cancel_token_destroy(ksync_cancel_token *token)
{
    if (token == NULL) {
        return;
    }
    (void)ksync_cancel_token_cancel(token);
    pthread_mutex_lock(&token->lock);
    token->closing = 1;
    while (token->active_subscriptions != 0) {
        pthread_cond_wait(&token->drained, &token->lock);
    }
    pthread_mutex_unlock(&token->lock);
    pthread_cond_destroy(&token->drained);
    pthread_mutex_destroy(&token->lock);
    free(token);
}
