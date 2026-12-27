#include "ksync_completion.h"
#include "ksync_cancel.h"
#include "ksync_internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct ksync_completion {
    pthread_mutex_t lock;
    char name[KSYNC_NAME_MAX];
    ksync_wait_node *head;
    ksync_wait_node *tail;
    atomic_uint state;
    atomic_ulong generation;
    atomic_ulong done_count;
    atomic_ulong wait_count;
    atomic_ulong timeout_count;
    atomic_ulong cancel_count;
    atomic_uint waiter_count;
    atomic_uint serial;
    uint32_t flags;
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
    ksync_copy_name(completion->name, name);
    atomic_init(&completion->state, KSYNC_COMPLETION_WAITING);
    atomic_init(&completion->generation, 0);
    atomic_init(&completion->done_count, 0);
    atomic_init(&completion->wait_count, 0);
    atomic_init(&completion->timeout_count, 0);
    atomic_init(&completion->cancel_count, 0);
    atomic_init(&completion->waiter_count, 0);
    atomic_init(&completion->serial, 0);
    completion->flags = flags;
    return completion;
}

void ksync_completion_destroy(ksync_completion *completion)
{
    if (completion == NULL) {
        return;
    }
    pthread_mutex_destroy(&completion->lock);
    free(completion);
}

int ksync_completion_guard_enter(ksync_completion *completion, ksync_completion_guard *guard)
{
    if (completion == NULL || guard == NULL) {
        return KSYNC_ERR_INVALID;
    }
    guard->reserved[0] = (uint64_t)(uintptr_t)completion;
    guard->reserved[1] = KSYNC_GUARD_MAGIC;
    guard->reserved[2] = atomic_fetch_add_explicit(&completion->serial, 1, memory_order_relaxed) + 1;
    guard->reserved[3] = 0;
    return KSYNC_OK;
}

void ksync_completion_guard_leave(ksync_completion *completion, ksync_completion_guard *guard)
{
    (void)completion;
    if (guard != NULL) {
        memset(guard, 0, sizeof(*guard));
    }
}

static int completion_done_impl(ksync_completion *completion)
{
    if (atomic_load_explicit(&completion->state, memory_order_acquire) == KSYNC_COMPLETION_DONE) {
        return KSYNC_ERR_AGAIN;
    }
    atomic_store_explicit(&completion->state, KSYNC_COMPLETION_DONE, memory_order_release);
    pthread_mutex_lock(&completion->lock);
    atomic_fetch_add_explicit(&completion->generation, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&completion->done_count, 1, memory_order_relaxed);
    ksync_wait_node *node = completion->head;
    ksync_list_detach(&completion->head, &completion->tail);
    atomic_store_explicit(&completion->waiter_count, 0, memory_order_relaxed);
    pthread_mutex_unlock(&completion->lock);
    while (node != NULL) {
        ksync_wait_node *next = node->next;
        ksync_node_wake(node, KSYNC_REASON_COMPLETED);
        node = next;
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
    if (completion == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&completion->lock);
    if (atomic_load_explicit(&completion->state, memory_order_relaxed) != KSYNC_COMPLETION_DONE ||
        atomic_load_explicit(&completion->waiter_count, memory_order_relaxed) != 0) {
        pthread_mutex_unlock(&completion->lock);
        return KSYNC_ERR_BUSY;
    }
    atomic_store_explicit(&completion->state, KSYNC_COMPLETION_WAITING, memory_order_release);
    atomic_fetch_add_explicit(&completion->generation, 1, memory_order_relaxed);
    pthread_mutex_unlock(&completion->lock);
    return KSYNC_OK;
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
    atomic_fetch_add_explicit(&completion->wait_count, 1, memory_order_relaxed);
    if (atomic_load_explicit(&completion->state, memory_order_acquire) == KSYNC_COMPLETION_DONE) {
        if (reason != NULL) {
            *reason = KSYNC_REASON_COMPLETED;
        }
        return KSYNC_OK;
    }
    uint64_t generation = atomic_load_explicit(&completion->generation, memory_order_relaxed);
    ksync_wait_node *node = ksync_node_create(completion, generation);
    if (node == NULL) {
        return KSYNC_ERR_NOMEM;
    }
    int token_canceled = 0;
    ksync_cancel_subscription *subscription = NULL;
    if (token != NULL) {
        uint64_t token_generation = 0;
        token_canceled = ksync_cancel_token_is_canceled(token, &token_generation);
        subscription = ksync_cancel_subscribe_managed(token, cancel_notify,
                                                         retain_node, release_node, node);
        if (subscription == NULL && !token_canceled) {
            ksync_node_destroy(node);
            return KSYNC_ERR_NOMEM;
        }
    }
    pthread_mutex_lock(&completion->lock);
    ksync_list_push(&completion->head, &completion->tail, node);
    node->linked = 1;
    atomic_fetch_add_explicit(&completion->waiter_count, 1, memory_order_relaxed);
    pthread_mutex_unlock(&completion->lock);
    if (token_canceled) {
        ksync_node_wake(node, KSYNC_REASON_CANCELED);
    }
    int status = ksync_node_wait(node, timeout_ms, reason);
    if (status == KSYNC_ERR_TIMEOUT) {
        atomic_fetch_add_explicit(&completion->timeout_count, 1, memory_order_relaxed);
    } else if (status == KSYNC_ERR_CANCELED) {
        atomic_fetch_add_explicit(&completion->cancel_count, 1, memory_order_relaxed);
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
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->state = atomic_load_explicit(&completion->state, memory_order_acquire);
    info->generation = atomic_load_explicit(&completion->generation, memory_order_relaxed);
    info->done_count = atomic_load_explicit(&completion->done_count, memory_order_relaxed);
    info->wait_count = atomic_load_explicit(&completion->wait_count, memory_order_relaxed);
    info->timeout_count = atomic_load_explicit(&completion->timeout_count, memory_order_relaxed);
    info->cancel_count = atomic_load_explicit(&completion->cancel_count, memory_order_relaxed);
    info->waiter_count = atomic_load_explicit(&completion->waiter_count, memory_order_acquire);
    info->flags = completion->flags;
    return KSYNC_OK;
}
