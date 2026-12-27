#include "ksync_completion.h"
#include "ksync_cancel.h"
#include "ksync_internal.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct ksync_completion {
    pthread_mutex_t lock;
    pthread_cond_t drained;
    char name[KSYNC_NAME_MAX];
    ksync_wait_node *head;
    ksync_wait_node *tail;
    uint32_t state;
    uint64_t generation;
    uint64_t done_count;
    uint64_t wait_count;
    uint64_t timeout_count;
    uint64_t cancel_count;
    uint32_t waiter_count;
    uint32_t active_ops;
    uint32_t flags;
    uint64_t serial;
    int closing;
};

static void cancel_notify(uint64_t generation, void *context)
{
    (void)generation;
    ksync_node_wake((ksync_wait_node *)context, KSYNC_REASON_CANCELED);
}

static void retain_node(void *context)
{
    ksync_node_retain((ksync_wait_node *)context);
}

static void release_node(void *context)
{
    ksync_node_destroy((ksync_wait_node *)context);
}

ksync_completion *ksync_completion_create(const char *name, uint32_t flags)
{
    ksync_completion *completion = calloc(1, sizeof(*completion));
    if (completion == NULL) {
        return NULL;
    }
    if (pthread_mutex_init(&completion->lock, NULL) != 0) {
        free(completion);
        return NULL;
    }
    if (pthread_cond_init(&completion->drained, NULL) != 0) {
        pthread_mutex_destroy(&completion->lock);
        free(completion);
        return NULL;
    }
    ksync_copy_name(completion->name, name);
    completion->state = KSYNC_COMPLETION_WAITING;
    completion->flags = flags;
    return completion;
}

void ksync_completion_destroy(ksync_completion *completion)
{
    if (completion == NULL) {
        return;
    }
    ksync_wait_node *waiters = NULL;
    pthread_mutex_lock(&completion->lock);
    if (completion->closing) {
        pthread_mutex_unlock(&completion->lock);
        return;
    }
    completion->closing = 1;
    completion->state = KSYNC_COMPLETION_DESTROYED;
    waiters = completion->head;
    ksync_list_detach(&completion->head, &completion->tail);
    completion->waiter_count = 0;
    pthread_mutex_unlock(&completion->lock);
    while (waiters != NULL) {
        ksync_wait_node *next = waiters->next;
        ksync_node_wake(waiters, KSYNC_REASON_DESTROYED);
        ksync_node_destroy(waiters);
        waiters = next;
    }
    pthread_mutex_lock(&completion->lock);
    while (completion->active_ops != 0) {
        pthread_cond_wait(&completion->drained, &completion->lock);
    }
    pthread_mutex_unlock(&completion->lock);
    pthread_cond_destroy(&completion->drained);
    pthread_mutex_destroy(&completion->lock);
    free(completion);
}

int ksync_completion_guard_enter(ksync_completion *completion, ksync_completion_guard *guard)
{
    if (completion == NULL || guard == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&completion->lock);
    if (completion->closing) {
        pthread_mutex_unlock(&completion->lock);
        return KSYNC_ERR_DESTROYED;
    }
    completion->active_ops++;
    completion->serial++;
    guard->reserved[0] = (uint64_t)(uintptr_t)completion;
    guard->reserved[1] = KSYNC_GUARD_MAGIC;
    guard->reserved[2] = completion->serial;
    guard->reserved[3] = 0;
    pthread_mutex_unlock(&completion->lock);
    return KSYNC_OK;
}

void ksync_completion_guard_leave(ksync_completion *completion, ksync_completion_guard *guard)
{
    if (guard == NULL) {
        return;
    }
    if (completion != NULL && guard->reserved[1] == KSYNC_GUARD_MAGIC) {
        pthread_mutex_lock(&completion->lock);
        if (completion->active_ops != 0) {
            completion->active_ops--;
        }
        if (completion->closing && completion->active_ops == 0) {
            pthread_cond_broadcast(&completion->drained);
        }
        pthread_mutex_unlock(&completion->lock);
    }
    memset(guard, 0, sizeof(*guard));
}

static int completion_done_impl(ksync_completion *completion)
{
    ksync_wait_node *waiters = NULL;
    pthread_mutex_lock(&completion->lock);
    if (completion->closing) {
        pthread_mutex_unlock(&completion->lock);
        return KSYNC_ERR_DESTROYED;
    }
    if (completion->state == KSYNC_COMPLETION_DONE) {
        pthread_mutex_unlock(&completion->lock);
        return KSYNC_ERR_AGAIN;
    }
    completion->state = KSYNC_COMPLETION_DONE;
    completion->generation++;
    completion->done_count++;
    waiters = completion->head;
    ksync_list_detach(&completion->head, &completion->tail);
    completion->waiter_count = 0;
    pthread_mutex_unlock(&completion->lock);
    while (waiters != NULL) {
        ksync_wait_node *next = waiters->next;
        ksync_node_wake(waiters, KSYNC_REASON_COMPLETED);
        ksync_node_destroy(waiters);
        waiters = next;
    }
    return KSYNC_OK;
}

int ksync_completion_done_guarded(ksync_completion *completion, const ksync_completion_guard *guard)
{
    if (completion == NULL || guard == NULL || guard->reserved[0] != (uint64_t)(uintptr_t)completion ||
        guard->reserved[1] != KSYNC_GUARD_MAGIC) {
        return KSYNC_ERR_INVALID;
    }
    return completion_done_impl(completion);
}

int ksync_completion_done(ksync_completion *completion)
{
    ksync_completion_guard guard;
    int status = ksync_completion_guard_enter(completion, &guard);
    if (status != KSYNC_OK) {
        return status;
    }
    status = completion_done_impl(completion);
    ksync_completion_guard_leave(completion, &guard);
    return status;
}

int ksync_completion_reset(ksync_completion *completion)
{
    ksync_completion_guard guard;
    int status = ksync_completion_guard_enter(completion, &guard);
    if (status != KSYNC_OK) {
        return status;
    }
    pthread_mutex_lock(&completion->lock);
    if (completion->closing) {
        status = KSYNC_ERR_DESTROYED;
    } else if (completion->state != KSYNC_COMPLETION_DONE || completion->waiter_count != 0) {
        status = KSYNC_ERR_BUSY;
    } else {
        completion->state = KSYNC_COMPLETION_WAITING;
        completion->generation++;
        status = KSYNC_OK;
    }
    pthread_mutex_unlock(&completion->lock);
    ksync_completion_guard_leave(completion, &guard);
    return status;
}

static int completion_wait_impl(ksync_completion *completion, ksync_cancel_token *token,
                                int64_t timeout_ms, uint32_t *reason)
{
    if (reason != NULL) {
        *reason = KSYNC_REASON_NONE;
    }
    if (timeout_ms < KSYNC_TIMEOUT_INFINITE_MS) {
        return KSYNC_ERR_INVALID;
    }
    ksync_wait_node *node = ksync_node_create(completion, 0);
    if (node == NULL) {
        return KSYNC_ERR_NOMEM;
    }
    int token_canceled = 0;
    ksync_cancel_subscription *subscription = NULL;
    if (token != NULL) {
        token_canceled = ksync_cancel_token_is_canceled(token, NULL);
        subscription = ksync_cancel_subscribe_managed(token, cancel_notify,
                                                         retain_node, release_node, node);
        if (subscription == NULL) {
            token_canceled = ksync_cancel_token_is_canceled(token, NULL);
            if (!token_canceled) {
                ksync_node_destroy(node);
                return KSYNC_ERR_NOMEM;
            }
        }
    }

    int status = KSYNC_OK;
    pthread_mutex_lock(&completion->lock);
    completion->wait_count++;
    if (completion->closing) {
        status = KSYNC_ERR_DESTROYED;
        if (reason != NULL) {
            *reason = KSYNC_REASON_DESTROYED;
        }
        pthread_mutex_unlock(&completion->lock);
    } else if (completion->state == KSYNC_COMPLETION_DONE) {
        status = KSYNC_OK;
        if (reason != NULL) {
            *reason = KSYNC_REASON_COMPLETED;
        }
        pthread_mutex_unlock(&completion->lock);
    } else if (token_canceled) {
        completion->cancel_count++;
        status = KSYNC_ERR_CANCELED;
        if (reason != NULL) {
            *reason = KSYNC_REASON_CANCELED;
        }
        pthread_mutex_unlock(&completion->lock);
    } else if (timeout_ms == 0) {
        completion->timeout_count++;
        status = KSYNC_ERR_TIMEOUT;
        if (reason != NULL) {
            *reason = KSYNC_REASON_TIMEOUT;
        }
        pthread_mutex_unlock(&completion->lock);
    } else {
        node->generation = completion->generation;
        ksync_node_retain(node);
        ksync_list_push(&completion->head, &completion->tail, node);
        node->linked = 1;
        completion->waiter_count++;
        pthread_mutex_unlock(&completion->lock);

        status = ksync_node_wait(node, timeout_ms, reason);
        pthread_mutex_lock(&completion->lock);
        if (node->linked) {
            ksync_list_remove(&completion->head, &completion->tail, node);
            completion->waiter_count--;
            ksync_node_destroy(node);
        }
        if (status == KSYNC_ERR_TIMEOUT) {
            completion->timeout_count++;
        } else if (status == KSYNC_ERR_CANCELED) {
            completion->cancel_count++;
        }
        pthread_mutex_unlock(&completion->lock);
    }

    if (subscription != NULL) {
        ksync_cancel_unsubscribe(token, subscription);
    }
    ksync_node_destroy(node);
    return status;
}

int ksync_completion_wait_guarded(ksync_completion *completion, const ksync_completion_guard *guard,
                                  ksync_cancel_token *token, int64_t timeout_ms, uint32_t *reason)
{
    if (completion == NULL || guard == NULL || guard->reserved[0] != (uint64_t)(uintptr_t)completion ||
        guard->reserved[1] != KSYNC_GUARD_MAGIC) {
        return KSYNC_ERR_INVALID;
    }
    return completion_wait_impl(completion, token, timeout_ms, reason);
}

int ksync_completion_wait_cancel(ksync_completion *completion, ksync_cancel_token *token,
                                 int64_t timeout_ms, uint32_t *reason)
{
    ksync_completion_guard guard;
    int status = ksync_completion_guard_enter(completion, &guard);
    if (status != KSYNC_OK) {
        if (reason != NULL) {
            *reason = KSYNC_REASON_DESTROYED;
        }
        return status;
    }
    status = completion_wait_impl(completion, token, timeout_ms, reason);
    ksync_completion_guard_leave(completion, &guard);
    return status;
}

int ksync_completion_wait(ksync_completion *completion, int64_t timeout_ms, uint32_t *reason)
{
    return ksync_completion_wait_cancel(completion, NULL, timeout_ms, reason);
}

int ksync_completion_wait_timeout(ksync_completion *completion, int64_t timeout_ms, uint32_t *reason)
{
    return ksync_completion_wait(completion, timeout_ms, reason);
}

int ksync_completion_try_wait(ksync_completion *completion, uint32_t *reason)
{
    return ksync_completion_wait(completion, 0, reason);
}

int ksync_completion_get_info(ksync_completion *completion, ksync_completion_info *info)
{
    if (completion == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    ksync_completion_guard guard;
    int status = ksync_completion_guard_enter(completion, &guard);
    if (status != KSYNC_OK) {
        return status;
    }
    pthread_mutex_lock(&completion->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->state = completion->state;
    info->generation = completion->generation;
    info->done_count = completion->done_count;
    info->wait_count = completion->wait_count;
    info->timeout_count = completion->timeout_count;
    info->cancel_count = completion->cancel_count;
    info->waiter_count = completion->waiter_count;
    info->flags = completion->flags;
    pthread_mutex_unlock(&completion->lock);
    ksync_completion_guard_leave(completion, &guard);
    return KSYNC_OK;
}
