#include "ksync_work_batch.h"
#include "ksync_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct batch_item {
    ksync_work_fn function;
    void *context;
    uint64_t sequence;
    struct batch_item *next;
} batch_item;

struct ksync_work_batch {
    pthread_mutex_t lock;
    pthread_cond_t work_ready;
    pthread_cond_t work_done;
    pthread_t *workers;
    char name[KSYNC_NAME_MAX];
    batch_item *head;
    batch_item *tail;
    uint32_t capacity;
    uint32_t worker_count;
    uint32_t workers_alive;
    uint32_t state;
    int stopping;
    uint64_t sequence;
    uint64_t submitted;
    uint64_t completed;
    uint64_t canceled;
    uint64_t failed;
    uint64_t outstanding;
};

static pthread_mutex_t execution_lock = PTHREAD_MUTEX_INITIALIZER;

static void *worker_main(void *argument)
{
    ksync_work_batch *batch = argument;
    for (;;) {
        pthread_mutex_lock(&batch->lock);
        while (batch->head == NULL && !batch->stopping) {
            pthread_cond_wait(&batch->work_ready, &batch->lock);
        }
        if (batch->head == NULL && batch->stopping) {
            pthread_mutex_unlock(&batch->lock);
            break;
        }
        batch_item *item = batch->head;
        batch->head = item->next;
        if (batch->head == NULL) {
            batch->tail = NULL;
        }
        pthread_mutex_unlock(&batch->lock);

        pthread_mutex_lock(&execution_lock);
        int result = item->function(item->context, item->sequence);
        pthread_mutex_unlock(&execution_lock);

        pthread_mutex_lock(&batch->lock);
        batch->outstanding--;
        if (result == KSYNC_OK) {
            batch->completed++;
        } else if (result == KSYNC_ERR_CANCELED) {
            batch->canceled++;
        } else {
            batch->failed++;
        }
        pthread_cond_broadcast(&batch->work_done);
        pthread_mutex_unlock(&batch->lock);
        free(item);
    }
    pthread_mutex_lock(&batch->lock);
    batch->workers_alive--;
    pthread_cond_broadcast(&batch->work_done);
    pthread_mutex_unlock(&batch->lock);
    return NULL;
}

ksync_work_batch *ksync_work_batch_create(const char *name, uint32_t workers, uint32_t queue_capacity)
{
    if (workers == 0 || workers > 64 || queue_capacity == 0) {
        return NULL;
    }
    ksync_work_batch *batch = calloc(1, sizeof(*batch));
    if (batch == NULL) {
        return NULL;
    }
    batch->workers = calloc(workers, sizeof(*batch->workers));
    if (batch->workers == NULL) {
        free(batch);
        return NULL;
    }
    if (pthread_mutex_init(&batch->lock, NULL) != 0) {
        free(batch->workers);
        free(batch);
        return NULL;
    }
    if (pthread_cond_init(&batch->work_ready, NULL) != 0) {
        pthread_mutex_destroy(&batch->lock);
        free(batch->workers);
        free(batch);
        return NULL;
    }
    if (pthread_cond_init(&batch->work_done, NULL) != 0) {
        pthread_cond_destroy(&batch->work_ready);
        pthread_mutex_destroy(&batch->lock);
        free(batch->workers);
        free(batch);
        return NULL;
    }
    ksync_copy_name(batch->name, name);
    batch->capacity = queue_capacity;
    batch->worker_count = workers;
    batch->workers_alive = workers;
    batch->state = KSYNC_OBJECT_OPEN;
    for (uint32_t index = 0; index < workers; ++index) {
        if (pthread_create(&batch->workers[index], NULL, worker_main, batch) != 0) {
            ksync_work_batch_destroy(batch);
            return NULL;
        }
    }
    return batch;
}

int ksync_work_batch_submit(ksync_work_batch *batch, ksync_work_fn function, void *context,
                            uint64_t *sequence)
{
    if (batch == NULL || function == NULL) {
        return KSYNC_ERR_INVALID;
    }
    batch_item *item = calloc(1, sizeof(*item));
    if (item == NULL) {
        return KSYNC_ERR_NOMEM;
    }
    item->function = function;
    item->context = context;
    pthread_mutex_lock(&batch->lock);
    if (batch->stopping) {
        pthread_mutex_unlock(&batch->lock);
        free(item);
        return KSYNC_ERR_CLOSING;
    }
    item->sequence = ++batch->sequence;
    batch->submitted++;
    batch->outstanding++;
    if (batch->tail != NULL) {
        batch->tail->next = item;
    } else {
        batch->head = item;
    }
    batch->tail = item;
    if (sequence != NULL) {
        *sequence = item->sequence;
    }
    pthread_cond_signal(&batch->work_ready);
    pthread_mutex_unlock(&batch->lock);
    return KSYNC_OK;
}

int ksync_work_batch_flush(ksync_work_batch *batch, int64_t timeout_ms)
{
    if (batch == NULL || timeout_ms < KSYNC_TIMEOUT_INFINITE_MS) {
        return KSYNC_ERR_INVALID;
    }
    struct timespec deadline;
    int has_deadline = ksync_deadline_after(timeout_ms, &deadline);
    if (has_deadline < 0) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&batch->lock);
    while (batch->outstanding != 0) {
        int result = has_deadline
            ? pthread_cond_timedwait(&batch->work_done, &batch->lock, &deadline)
            : pthread_cond_wait(&batch->work_done, &batch->lock);
        if (result == ETIMEDOUT && batch->outstanding != 0) {
            pthread_mutex_unlock(&batch->lock);
            return KSYNC_ERR_TIMEOUT;
        }
    }
    pthread_mutex_unlock(&batch->lock);
    return KSYNC_OK;
}

int ksync_work_batch_shutdown(ksync_work_batch *batch, int64_t timeout_ms)
{
    if (batch == NULL || timeout_ms < KSYNC_TIMEOUT_INFINITE_MS) {
        return KSYNC_ERR_INVALID;
    }
    struct timespec deadline;
    int has_deadline = ksync_deadline_after(timeout_ms, &deadline);
    if (has_deadline < 0) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&batch->lock);
    if (batch->state == KSYNC_OBJECT_CLOSED) {
        pthread_mutex_unlock(&batch->lock);
        return KSYNC_OK;
    }
    batch->stopping = 1;
    batch->state = KSYNC_OBJECT_CLOSING;
    pthread_cond_broadcast(&batch->work_ready);
    while (batch->workers_alive != 0) {
        int result = has_deadline
            ? pthread_cond_timedwait(&batch->work_done, &batch->lock, &deadline)
            : pthread_cond_wait(&batch->work_done, &batch->lock);
        if (result == ETIMEDOUT && batch->workers_alive != 0) {
            pthread_mutex_unlock(&batch->lock);
            return KSYNC_ERR_TIMEOUT;
        }
    }
    batch->state = KSYNC_OBJECT_CLOSED;
    pthread_mutex_unlock(&batch->lock);
    return KSYNC_OK;
}

void ksync_work_batch_destroy(ksync_work_batch *batch)
{
    if (batch == NULL) {
        return;
    }
    (void)ksync_work_batch_shutdown(batch, KSYNC_TIMEOUT_INFINITE_MS);
    for (uint32_t index = 0; index < batch->worker_count; ++index) {
        pthread_join(batch->workers[index], NULL);
    }
    pthread_cond_destroy(&batch->work_done);
    pthread_cond_destroy(&batch->work_ready);
    pthread_mutex_destroy(&batch->lock);
    free(batch->workers);
    free(batch);
}

int ksync_work_batch_get_info(ksync_work_batch *batch, ksync_work_batch_info *info)
{
    if (batch == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&batch->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->state = batch->state;
    info->workers = batch->worker_count;
    info->queue_depth = batch->capacity;
    info->submitted = batch->submitted;
    info->completed = batch->completed;
    info->canceled = batch->canceled;
    info->failed = batch->failed;
    pthread_mutex_unlock(&batch->lock);
    return KSYNC_OK;
}
