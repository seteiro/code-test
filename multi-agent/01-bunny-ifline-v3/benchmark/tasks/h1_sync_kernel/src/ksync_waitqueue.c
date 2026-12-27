#include "ksync_internal.h"
#include "ksync_waitqueue.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct queue_node {
    void *cookie;
    uint64_t sequence;
    struct queue_node *next;
} queue_node;

struct ksync_waitqueue {
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    char name[KSYNC_NAME_MAX];
    queue_node *head;
    queue_node *tail;
    uint32_t capacity;
    uint32_t count;
    uint32_t state;
    uint64_t push_count;
    uint64_t pop_count;
    uint64_t drop_count;
    uint64_t remove_count;
};

ksync_wait_node *ksync_node_create(void *owner, uint64_t generation)
{
    ksync_wait_node *node = calloc(1, sizeof(*node));
    if (node == NULL) {
        return NULL;
    }
    if (pthread_mutex_init(&node->lock, NULL) != 0) {
        free(node);
        return NULL;
    }
    if (pthread_cond_init(&node->condition, NULL) != 0) {
        pthread_mutex_destroy(&node->lock);
        free(node);
        return NULL;
    }
    atomic_init(&node->state, KSYNC_NODE_WAITING);
    atomic_init(&node->reason, KSYNC_REASON_NONE);
    atomic_init(&node->references, 1);
    node->generation = generation;
    node->owner = owner;
    return node;
}

void ksync_node_retain(ksync_wait_node *node)
{
    atomic_fetch_add_explicit(&node->references, 1, memory_order_relaxed);
}

void ksync_node_destroy(ksync_wait_node *node)
{
    if (node == NULL) {
        return;
    }
    if (atomic_fetch_sub_explicit(&node->references, 1, memory_order_acq_rel) == 1) {
        pthread_cond_destroy(&node->condition);
        pthread_mutex_destroy(&node->lock);
        free(node);
    }
}

int ksync_node_wait(ksync_wait_node *node, int64_t timeout_ms, uint32_t *reason)
{
    struct timespec deadline;
    int has_deadline = ksync_deadline_after(timeout_ms, &deadline);
    if (has_deadline < 0) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&node->lock);
    while (atomic_load_explicit(&node->state, memory_order_acquire) == KSYNC_NODE_WAITING) {
        int result = has_deadline
            ? pthread_cond_timedwait(&node->condition, &node->lock, &deadline)
            : pthread_cond_wait(&node->condition, &node->lock);
        if (result == ETIMEDOUT &&
            atomic_load_explicit(&node->state, memory_order_acquire) == KSYNC_NODE_WAITING) {
            atomic_store_explicit(&node->state, KSYNC_NODE_TIMEOUT, memory_order_release);
            break;
        }
    }
    unsigned state = atomic_load_explicit(&node->state, memory_order_acquire);
    unsigned node_reason = atomic_load_explicit(&node->reason, memory_order_acquire);
    pthread_mutex_unlock(&node->lock);
    if (reason != NULL) {
        if (node_reason != KSYNC_REASON_NONE) {
            *reason = node_reason;
        } else if (state == KSYNC_NODE_TIMEOUT) {
            *reason = KSYNC_REASON_TIMEOUT;
        } else {
            *reason = KSYNC_REASON_NONE;
        }
    }
    switch (state) {
    case KSYNC_NODE_READY:
        return KSYNC_OK;
    case KSYNC_NODE_TIMEOUT:
        return KSYNC_ERR_TIMEOUT;
    case KSYNC_NODE_CANCELED:
        return KSYNC_ERR_CANCELED;
    case KSYNC_NODE_DESTROYED:
        return KSYNC_ERR_DESTROYED;
    default:
        return KSYNC_ERR_AGAIN;
    }
}

void ksync_node_wake(ksync_wait_node *node, uint32_t reason)
{
    pthread_mutex_lock(&node->lock);
    if (atomic_load_explicit(&node->state, memory_order_relaxed) == KSYNC_NODE_WAITING) {
        unsigned next_state = KSYNC_NODE_READY;
        if (reason == KSYNC_REASON_CANCELED) {
            next_state = KSYNC_NODE_CANCELED;
        } else if (reason == KSYNC_REASON_DESTROYED) {
            next_state = KSYNC_NODE_DESTROYED;
        }
        atomic_store_explicit(&node->reason, reason, memory_order_relaxed);
        atomic_store_explicit(&node->state, next_state, memory_order_release);
        pthread_cond_broadcast(&node->condition);
    }
    pthread_mutex_unlock(&node->lock);
}

void ksync_list_push(ksync_wait_node **head, ksync_wait_node **tail, ksync_wait_node *node)
{
    node->prev = *tail;
    node->next = NULL;
    if (*tail != NULL) {
        (*tail)->next = node;
    } else {
        *head = node;
    }
    *tail = node;
}

void ksync_list_remove(ksync_wait_node **head, ksync_wait_node **tail, ksync_wait_node *node)
{
    if (node->prev != NULL) {
        node->prev->next = node->next;
    } else {
        *head = node->next;
    }
    if (node->next != NULL) {
        node->next->prev = node->prev;
    } else {
        *tail = node->prev;
    }
    node->prev = NULL;
    node->next = NULL;
    node->linked = 0;
}

void ksync_list_detach(ksync_wait_node **head, ksync_wait_node **tail)
{
    ksync_wait_node *node = *head;
    *head = NULL;
    *tail = NULL;
    while (node != NULL) {
        node->linked = 0;
        node = node->next;
    }
}

ksync_waitqueue *ksync_waitqueue_create(const char *name, uint32_t capacity)
{
    if (capacity == 0) {
        return NULL;
    }
    ksync_waitqueue *queue = calloc(1, sizeof(*queue));
    if (queue == NULL) {
        return NULL;
    }
    if (pthread_mutex_init(&queue->lock, NULL) != 0) {
        free(queue);
        return NULL;
    }
    if (pthread_cond_init(&queue->not_empty, NULL) != 0) {
        pthread_mutex_destroy(&queue->lock);
        free(queue);
        return NULL;
    }
    ksync_copy_name(queue->name, name);
    queue->capacity = capacity;
    queue->state = KSYNC_OBJECT_OPEN;
    return queue;
}

void ksync_waitqueue_destroy(ksync_waitqueue *queue)
{
    if (queue == NULL) {
        return;
    }
    pthread_mutex_lock(&queue->lock);
    queue->state = KSYNC_OBJECT_CLOSED;
    pthread_cond_broadcast(&queue->not_empty);
    queue_node *node = queue->head;
    while (node != NULL) {
        queue_node *next = node->next;
        free(node);
        node = next;
    }
    queue->head = NULL;
    queue->tail = NULL;
    queue->count = 0;
    pthread_mutex_unlock(&queue->lock);
    pthread_cond_destroy(&queue->not_empty);
    pthread_mutex_destroy(&queue->lock);
    free(queue);
}

int ksync_waitqueue_push(ksync_waitqueue *queue, void *cookie, uint64_t sequence)
{
    if (queue == NULL) {
        return KSYNC_ERR_INVALID;
    }
    queue_node *node = malloc(sizeof(*node));
    if (node == NULL) {
        return KSYNC_ERR_NOMEM;
    }
    node->cookie = cookie;
    node->sequence = sequence;
    node->next = NULL;
    pthread_mutex_lock(&queue->lock);
    if (queue->state != KSYNC_OBJECT_OPEN) {
        queue->drop_count++;
        pthread_mutex_unlock(&queue->lock);
        free(node);
        return KSYNC_ERR_CLOSING;
    }
    if (queue->count >= queue->capacity) {
        queue->drop_count++;
        pthread_mutex_unlock(&queue->lock);
        free(node);
        return KSYNC_ERR_FULL;
    }
    if (queue->tail != NULL) {
        queue->tail->next = node;
    } else {
        queue->head = node;
    }
    queue->tail = node;
    queue->count++;
    queue->push_count++;
    pthread_cond_signal(&queue->not_empty);
    pthread_mutex_unlock(&queue->lock);
    return KSYNC_OK;
}

int ksync_waitqueue_pop(ksync_waitqueue *queue, void **cookie, uint64_t *sequence,
                        int64_t timeout_ms)
{
    if (queue == NULL || (cookie == NULL && sequence == NULL)) {
        return KSYNC_ERR_INVALID;
    }
    struct timespec deadline;
    int has_deadline = ksync_deadline_after(timeout_ms, &deadline);
    if (has_deadline < 0) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&queue->lock);
    while (queue->head == NULL && queue->state == KSYNC_OBJECT_OPEN) {
        int result = has_deadline
            ? pthread_cond_timedwait(&queue->not_empty, &queue->lock, &deadline)
            : pthread_cond_wait(&queue->not_empty, &queue->lock);
        if (result == ETIMEDOUT && queue->head == NULL) {
            break;
        }
    }
    if (queue->head == NULL) {
        int status = queue->state == KSYNC_OBJECT_OPEN ? KSYNC_ERR_TIMEOUT : KSYNC_ERR_CLOSING;
        pthread_mutex_unlock(&queue->lock);
        return status;
    }
    queue_node *node = queue->head;
    queue->head = node->next;
    if (queue->head == NULL) {
        queue->tail = NULL;
    }
    queue->count--;
    queue->pop_count++;
    if (cookie != NULL) {
        *cookie = node->cookie;
    }
    if (sequence != NULL) {
        *sequence = node->sequence;
    }
    free(node);
    pthread_mutex_unlock(&queue->lock);
    return KSYNC_OK;
}

int ksync_waitqueue_remove(ksync_waitqueue *queue, const void *cookie)
{
    if (queue == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&queue->lock);
    queue_node **link = &queue->head;
    while (*link != NULL && (*link)->cookie != cookie) {
        link = &(*link)->next;
    }
    if (*link == NULL) {
        pthread_mutex_unlock(&queue->lock);
        return KSYNC_ERR_NOTFOUND;
    }
    queue_node *node = *link;
    *link = node->next;
    if (queue->tail == node) {
        queue->tail = NULL;
        queue_node *cursor = queue->head;
        while (cursor != NULL) {
            queue->tail = cursor;
            cursor = cursor->next;
        }
    }
    queue->count--;
    queue->remove_count++;
    free(node);
    pthread_mutex_unlock(&queue->lock);
    return KSYNC_OK;
}

int ksync_waitqueue_get_info(ksync_waitqueue *queue, ksync_waitqueue_info *info)
{
    if (queue == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&queue->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->state = queue->state;
    info->capacity = queue->capacity;
    info->count = queue->count;
    info->push_count = queue->push_count;
    info->pop_count = queue->pop_count;
    info->drop_count = queue->drop_count;
    info->remove_count = queue->remove_count;
    pthread_mutex_unlock(&queue->lock);
    return KSYNC_OK;
}
