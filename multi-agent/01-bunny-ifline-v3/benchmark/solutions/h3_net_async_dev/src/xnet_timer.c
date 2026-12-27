#include "xnet_internal.h"

#include <stdlib.h>
#include <string.h>

static void bucket_remove(xnet_timer_node **head, xnet_timer_node *wanted)
{
    xnet_timer_node **link = head;
    while (*link != NULL) {
        if (*link == wanted) {
            *link = wanted->next;
            wanted->next = NULL;
            return;
        }
        link = &(*link)->next;
    }
}

static void running_remove(xnet_timer_wheel *wheel, xnet_timer_node *wanted)
{
    bucket_remove(&wheel->running, wanted);
}

static int timer_level(uint64_t delta)
{
    int level = 0;
    while (delta >= XNET_TIMER_WHEEL_SLOTS && level < XNET_TIMER_WHEEL_LAYERS - 1) {
        delta >>= 6;
        ++level;
    }
    return level;
}

static void timer_insert(xnet_timer_wheel *wheel, xnet_timer_node *node)
{
    uint64_t delta = node->deadline_tick > wheel->current_tick
                         ? node->deadline_tick - wheel->current_tick : 1;
    int level = timer_level(delta);
    size_t slot = (size_t)((node->deadline_tick >> (6 * level)) &
                           (XNET_TIMER_WHEEL_SLOTS - 1));
    node->next = wheel->buckets[level][slot];
    wheel->buckets[level][slot] = node;
}

static xnet_timer_node *timer_find(xnet_timer_wheel *wheel, uint32_t timer_id)
{
    size_t level;
    size_t slot;
    xnet_timer_node *node;
    for (level = 0; level < XNET_TIMER_WHEEL_LAYERS; ++level) {
        for (slot = 0; slot < XNET_TIMER_WHEEL_SLOTS; ++slot) {
            for (node = wheel->buckets[level][slot]; node != NULL; node = node->next) {
                if (node->timer_id == timer_id && node->state == XNET_TIMER_ACTIVE) {
                    return node;
                }
            }
        }
    }
    for (node = wheel->running; node != NULL; node = node->next) {
        if (node->timer_id == timer_id) {
            return node;
        }
    }
    return NULL;
}

xnet_timer_wheel *xnet_timer_create(size_t capacity, uint64_t tick_ms)
{
    xnet_timer_wheel *wheel;
    if (capacity == 0 || tick_ms == 0) {
        return NULL;
    }
    wheel = calloc(1, sizeof(*wheel));
    if (wheel == NULL) {
        return NULL;
    }
    if (pthread_mutex_init(&wheel->mutex, NULL) != 0) {
        free(wheel);
        return NULL;
    }
    wheel->capacity = capacity;
    wheel->tick_ms = tick_ms;
    return wheel;
}

void xnet_timer_destroy(xnet_timer_wheel *wheel)
{
    size_t level;
    size_t slot;
    xnet_timer_node *node;
    if (wheel == NULL) {
        return;
    }
    pthread_mutex_lock(&wheel->mutex);
    for (level = 0; level < XNET_TIMER_WHEEL_LAYERS; ++level) {
        for (slot = 0; slot < XNET_TIMER_WHEEL_SLOTS; ++slot) {
            node = wheel->buckets[level][slot];
            while (node != NULL) {
                xnet_timer_node *next = node->next;
                free(node);
                node = next;
            }
            wheel->buckets[level][slot] = NULL;
        }
    }
    node = wheel->running;
    while (node != NULL) {
        xnet_timer_node *next = node->next;
        free(node);
        node = next;
    }
    wheel->running = NULL;
    pthread_mutex_unlock(&wheel->mutex);
    pthread_mutex_destroy(&wheel->mutex);
    free(wheel);
}

int xnet_timer_schedule(xnet_timer_wheel *wheel, uint32_t timer_id,
                        uint64_t delay_ms, xnet_timer_callback callback,
                        void *argument)
{
    xnet_timer_node *node;
    xnet_timer_node *replacement;
    uint64_t delta;
    uint64_t deadline;
    if (wheel == NULL || callback == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    pthread_mutex_lock(&wheel->mutex);
    node = timer_find(wheel, timer_id);
    if (node != NULL && node->state == XNET_TIMER_ACTIVE) {
        delta = delay_ms / wheel->tick_ms + (delay_ms % wheel->tick_ms != 0);
        deadline = wheel->current_tick + (delta == 0 ? 1 : delta);
        for (int level = 0; level < XNET_TIMER_WHEEL_LAYERS; ++level) {
            for (size_t slot = 0; slot < XNET_TIMER_WHEEL_SLOTS; ++slot) {
                bucket_remove(&wheel->buckets[level][slot], node);
            }
        }
        node->deadline_tick = deadline;
        ++node->generation;
        timer_insert(wheel, node);
        pthread_mutex_unlock(&wheel->mutex);
        return XNET_OK;
    }
    if (node != NULL) {
        node->state = XNET_TIMER_OBSOLETE;
        ++node->generation;
        running_remove(wheel, node);
    }
    if (node == NULL && wheel->timer_count >= wheel->capacity) {
        pthread_mutex_unlock(&wheel->mutex);
        return XNET_ERR_CAPACITY;
    }
    replacement = calloc(1, sizeof(*replacement));
    if (replacement == NULL) {
        pthread_mutex_unlock(&wheel->mutex);
        return XNET_ERR_ARGUMENT;
    }
    delta = delay_ms / wheel->tick_ms + (delay_ms % wheel->tick_ms != 0);
    deadline = wheel->current_tick + (delta == 0 ? 1 : delta);
    replacement->timer_id = timer_id;
    replacement->deadline_tick = deadline;
    replacement->callback = callback;
    replacement->argument = argument;
    replacement->state = XNET_TIMER_ACTIVE;
    timer_insert(wheel, replacement);
    ++wheel->timer_count;
    pthread_mutex_unlock(&wheel->mutex);
    return XNET_OK;
}

int xnet_timer_cancel(xnet_timer_wheel *wheel, uint32_t timer_id)
{
    xnet_timer_node *node;
    if (wheel == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    pthread_mutex_lock(&wheel->mutex);
    node = timer_find(wheel, timer_id);
    if (node == NULL) {
        pthread_mutex_unlock(&wheel->mutex);
        return 0;
    }
    if (node->state == XNET_TIMER_RUNNING) {
        node->state = XNET_TIMER_CANCELLED;
        ++node->generation;
        running_remove(wheel, node);
        pthread_mutex_unlock(&wheel->mutex);
        return 1;
    }
    for (int level = 0; level < XNET_TIMER_WHEEL_LAYERS; ++level) {
        for (size_t slot = 0; slot < XNET_TIMER_WHEEL_SLOTS; ++slot) {
            bucket_remove(&wheel->buckets[level][slot], node);
        }
    }
    free(node);
    --wheel->timer_count;
    pthread_mutex_unlock(&wheel->mutex);
    return 1;
}

static void cascade(xnet_timer_wheel *wheel)
{
    for (int level = XNET_TIMER_WHEEL_LAYERS - 1; level >= 1; --level) {
        size_t slot = (size_t)(wheel->current_tick & (XNET_TIMER_WHEEL_SLOTS - 1));
        uint64_t window = UINT64_C(1) << (6 * level);
        xnet_timer_node *node = wheel->buckets[level][slot];
        wheel->buckets[level][slot] = NULL;
        while (node != NULL) {
            xnet_timer_node *next = node->next;
            uint64_t remaining = node->deadline_tick > wheel->current_tick
                                     ? node->deadline_tick - wheel->current_tick : 0;
            if (remaining < window) {
                timer_insert(wheel, node);
            } else {
                node->next = wheel->buckets[level][slot];
                wheel->buckets[level][slot] = node;
            }
            node = next;
        }
    }
}

int xnet_timer_poll(xnet_timer_wheel *wheel, uint64_t now_ms)
{
    int callbacks = 0;
    if (wheel == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    pthread_mutex_lock(&wheel->mutex);
    if (now_ms / wheel->tick_ms < wheel->current_tick) {
        pthread_mutex_unlock(&wheel->mutex);
        return 0;
    }
    while (wheel->current_tick < now_ms / wheel->tick_ms) {
        ++wheel->current_tick;
        cascade(wheel);
    }
    pthread_mutex_unlock(&wheel->mutex);

    for (;;) {
        xnet_timer_node *node = NULL;
        pthread_mutex_lock(&wheel->mutex);
        if (wheel->current_tick >= now_ms / wheel->tick_ms) {
            xnet_timer_node *candidate = wheel->buckets[0][wheel->current_tick &
                                                          (XNET_TIMER_WHEEL_SLOTS - 1)];
            while (candidate != NULL) {
                if (candidate->deadline_tick <= wheel->current_tick) {
                    node = candidate;
                    break;
                }
                candidate = candidate->next;
            }
        }
        if (node == NULL) {
            pthread_mutex_unlock(&wheel->mutex);
            break;
        }
        bucket_remove(&wheel->buckets[0][wheel->current_tick &
                                       (XNET_TIMER_WHEEL_SLOTS - 1)], node);
        node->state = XNET_TIMER_RUNNING;
        node->next = wheel->running;
        wheel->running = node;
        pthread_mutex_unlock(&wheel->mutex);

        node->callback(node->argument);
        ++callbacks;

        pthread_mutex_lock(&wheel->mutex);
        if (node->state == XNET_TIMER_RUNNING) {
            running_remove(wheel, node);
        }
        free(node);
        --wheel->timer_count;
        pthread_mutex_unlock(&wheel->mutex);
    }
    return callbacks;
}

size_t xnet_timer_count(const xnet_timer_wheel *wheel)
{
    size_t count;
    if (wheel == NULL) {
        return 0;
    }
    pthread_mutex_lock(&((xnet_timer_wheel *)wheel)->mutex);
    count = wheel->timer_count;
    pthread_mutex_unlock(&((xnet_timer_wheel *)wheel)->mutex);
    return count;
}
