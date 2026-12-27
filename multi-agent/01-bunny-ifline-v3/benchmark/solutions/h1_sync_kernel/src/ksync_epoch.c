#include "ksync_epoch.h"
#include "ksync_internal.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum slot_state {
    SLOT_FREE = 0,
    SLOT_LIVE = 1,
    SLOT_RETIRING = 2
};

typedef struct epoch_slot {
    uint32_t state;
    uint32_t pins;
    uint64_t token;
} epoch_slot;

struct ksync_epoch_mgr {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    char name[KSYNC_NAME_MAX];
    epoch_slot *slots;
    ksync_epoch_retire_fn retire_fn;
    void *context;
    uint32_t capacity;
    uint32_t state;
    uint32_t live_count;
    uint32_t active_calls;
    uint64_t epoch;
    uint64_t retired_count;
    uint64_t collected_count;
    uint32_t pinned_count;
};

static int token_index_locked(const ksync_epoch_mgr *manager, uint64_t token, uint32_t *index)
{
    if (token == 0 || token > manager->capacity) {
        return KSYNC_ERR_NOTFOUND;
    }
    uint32_t candidate = (uint32_t)(token - 1);
    if (manager->slots[candidate].token != token) {
        return KSYNC_ERR_NOTFOUND;
    }
    *index = candidate;
    return KSYNC_OK;
}

ksync_epoch_mgr *ksync_epoch_mgr_create(const char *name, uint32_t capacity,
                                        ksync_epoch_retire_fn retire_fn, void *context)
{
    if (capacity == 0) {
        return NULL;
    }
    ksync_epoch_mgr *manager = calloc(1, sizeof(*manager));
    if (manager == NULL) {
        return NULL;
    }
    manager->slots = calloc(capacity, sizeof(*manager->slots));
    if (manager->slots == NULL) {
        free(manager);
        return NULL;
    }
    if (pthread_mutex_init(&manager->lock, NULL) != 0) {
        free(manager->slots);
        free(manager);
        return NULL;
    }
    if (pthread_cond_init(&manager->changed, NULL) != 0) {
        pthread_mutex_destroy(&manager->lock);
        free(manager->slots);
        free(manager);
        return NULL;
    }
    for (uint32_t index = 0; index < capacity; ++index) {
        manager->slots[index].token = (uint64_t)index + 1;
    }
    ksync_copy_name(manager->name, name);
    manager->capacity = capacity;
    manager->state = KSYNC_OBJECT_OPEN;
    manager->retire_fn = retire_fn;
    manager->context = context;
    return manager;
}

static uint32_t collect_locked(ksync_epoch_mgr *manager, uint64_t *tokens)
{
    uint32_t collected = 0;
    for (uint32_t index = 0; index < manager->capacity; ++index) {
        epoch_slot *slot = &manager->slots[index];
        if (slot->state == SLOT_RETIRING && slot->pins == 0) {
            slot->state = SLOT_FREE;
            manager->collected_count++;
            tokens[collected++] = slot->token;
        }
    }
    return collected;
}

static void notify_collected(ksync_epoch_mgr *manager, const uint64_t *tokens, uint32_t count)
{
    for (uint32_t index = 0; index < count; ++index) {
        if (manager->retire_fn != NULL) {
            manager->retire_fn(tokens[index], manager->context);
        }
    }
}

void ksync_epoch_mgr_destroy(ksync_epoch_mgr *manager)
{
    if (manager == NULL) {
        return;
    }
    uint64_t *tokens = calloc(manager->capacity, sizeof(*tokens));
    if (tokens == NULL) {
        return;
    }
    pthread_mutex_lock(&manager->lock);
    if (manager->state != KSYNC_OBJECT_OPEN) {
        pthread_mutex_unlock(&manager->lock);
        free(tokens);
        return;
    }
    manager->state = KSYNC_OBJECT_CLOSING;
    for (uint32_t index = 0; index < manager->capacity; ++index) {
        epoch_slot *slot = &manager->slots[index];
        if (slot->state == SLOT_LIVE) {
            slot->state = SLOT_RETIRING;
            manager->retired_count++;
        }
    }
    manager->live_count = 0;
    manager->epoch++;
    pthread_mutex_unlock(&manager->lock);

    for (;;) {
        pthread_mutex_lock(&manager->lock);
        uint32_t count = collect_locked(manager, tokens);
        if (count != 0) {
            pthread_mutex_unlock(&manager->lock);
            notify_collected(manager, tokens, count);
            continue;
        }
        if (manager->pinned_count == 0 && manager->active_calls == 0) {
            manager->state = KSYNC_OBJECT_CLOSED;
            pthread_mutex_unlock(&manager->lock);
            break;
        }
        pthread_cond_wait(&manager->changed, &manager->lock);
        pthread_mutex_unlock(&manager->lock);
    }
    free(tokens);
    free(manager->slots);
    pthread_cond_destroy(&manager->changed);
    pthread_mutex_destroy(&manager->lock);
    free(manager);
}

int ksync_epoch_mgr_alloc(ksync_epoch_mgr *manager, uint64_t *token)
{
    if (manager == NULL || token == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&manager->lock);
    if (manager->state != KSYNC_OBJECT_OPEN) {
        pthread_mutex_unlock(&manager->lock);
        return KSYNC_ERR_CLOSING;
    }
    for (uint32_t index = 0; index < manager->capacity; ++index) {
        if (manager->slots[index].state == SLOT_FREE) {
            manager->slots[index].state = SLOT_LIVE;
            manager->slots[index].pins = 0;
            manager->live_count++;
            *token = manager->slots[index].token;
            pthread_mutex_unlock(&manager->lock);
            return KSYNC_OK;
        }
    }
    pthread_mutex_unlock(&manager->lock);
    return KSYNC_ERR_FULL;
}

int ksync_epoch_mgr_retire(ksync_epoch_mgr *manager, uint64_t token)
{
    if (manager == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&manager->lock);
    if (manager->state != KSYNC_OBJECT_OPEN) {
        pthread_mutex_unlock(&manager->lock);
        return KSYNC_ERR_CLOSING;
    }
    uint32_t index;
    int status = token_index_locked(manager, token, &index);
    if (status != KSYNC_OK) {
        pthread_mutex_unlock(&manager->lock);
        return status;
    }
    if (manager->slots[index].state != SLOT_LIVE) {
        pthread_mutex_unlock(&manager->lock);
        return KSYNC_ERR_BUSY;
    }
    manager->slots[index].state = SLOT_RETIRING;
    manager->live_count--;
    manager->retired_count++;
    manager->epoch++;
    pthread_mutex_unlock(&manager->lock);
    return KSYNC_OK;
}

int ksync_epoch_mgr_enter(ksync_epoch_mgr *manager, uint64_t token, uint64_t *epoch)
{
    if (manager == NULL || epoch == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&manager->lock);
    if (manager->state != KSYNC_OBJECT_OPEN) {
        pthread_mutex_unlock(&manager->lock);
        return KSYNC_ERR_CLOSING;
    }
    uint32_t index;
    int status = token_index_locked(manager, token, &index);
    if (status != KSYNC_OK) {
        pthread_mutex_unlock(&manager->lock);
        return status;
    }
    if (manager->slots[index].state == SLOT_FREE) {
        pthread_mutex_unlock(&manager->lock);
        return KSYNC_ERR_NOTFOUND;
    }
    manager->slots[index].pins++;
    manager->pinned_count++;
    *epoch = manager->epoch;
    pthread_mutex_unlock(&manager->lock);
    return KSYNC_OK;
}

int ksync_epoch_mgr_exit(ksync_epoch_mgr *manager, uint64_t token, uint64_t epoch)
{
    if (manager == NULL) {
        return KSYNC_ERR_INVALID;
    }
    (void)epoch;
    pthread_mutex_lock(&manager->lock);
    uint32_t index;
    int status = token_index_locked(manager, token, &index);
    if (status != KSYNC_OK) {
        pthread_mutex_unlock(&manager->lock);
        return status;
    }
    if (manager->slots[index].pins == 0) {
        pthread_mutex_unlock(&manager->lock);
        return KSYNC_ERR_BUSY;
    }
    manager->slots[index].pins--;
    manager->pinned_count--;
    pthread_cond_broadcast(&manager->changed);
    pthread_mutex_unlock(&manager->lock);
    return KSYNC_OK;
}

int ksync_epoch_mgr_collect(ksync_epoch_mgr *manager, uint32_t *collected)
{
    if (manager == NULL || collected == NULL) {
        return KSYNC_ERR_INVALID;
    }
    uint64_t *tokens = calloc(manager->capacity, sizeof(*tokens));
    if (tokens == NULL) {
        return KSYNC_ERR_NOMEM;
    }
    pthread_mutex_lock(&manager->lock);
    if (manager->state == KSYNC_OBJECT_CLOSED) {
        pthread_mutex_unlock(&manager->lock);
        free(tokens);
        return KSYNC_ERR_DESTROYED;
    }
    manager->active_calls++;
    uint32_t count = collect_locked(manager, tokens);
    pthread_mutex_unlock(&manager->lock);
    notify_collected(manager, tokens, count);
    free(tokens);
    pthread_mutex_lock(&manager->lock);
    manager->active_calls--;
    pthread_cond_broadcast(&manager->changed);
    pthread_mutex_unlock(&manager->lock);
    *collected = count;
    return KSYNC_OK;
}

int ksync_epoch_mgr_get_info(ksync_epoch_mgr *manager, ksync_epoch_info *info)
{
    if (manager == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&manager->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->state = manager->state;
    info->capacity = manager->capacity;
    info->live_count = manager->live_count;
    info->epoch = manager->epoch;
    info->retired_count = manager->retired_count;
    info->collected_count = manager->collected_count;
    info->active_count = manager->active_calls;
    info->pinned_count = manager->pinned_count;
    pthread_mutex_unlock(&manager->lock);
    return KSYNC_OK;
}
