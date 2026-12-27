#include "test_common.h"
#include "ksync_waitqueue.h"

#define PRODUCERS 4
#define CONSUMERS 2
#define PER_PRODUCER 1000
#define TOTAL (PRODUCERS * PER_PRODUCER)

typedef struct payload {
    unsigned producer;
    unsigned sequence;
} payload;

typedef struct queue_context {
    ksync_waitqueue *queue;
    atomic_uchar *seen;
    atomic_uint consumed;
    atomic_uint producers_done;
    atomic_uint errors;
} queue_context;

typedef struct producer_context {
    queue_context *shared;
    unsigned index;
} producer_context;

static void *producer_main(void *argument)
{
    producer_context *producer = argument;
    queue_context *context = producer->shared;
    unsigned producer_index = producer->index;
    for (unsigned sequence = 0; sequence < PER_PRODUCER; ++sequence) {
        payload *item = malloc(sizeof(*item));
        if (item == NULL) {
            atomic_fetch_add(&context->errors, 1);
            return NULL;
        }
        item->producer = producer_index;
        item->sequence = sequence;
        if (ksync_waitqueue_push(context->queue, item, ((uint64_t)producer_index << 32) | sequence) != KSYNC_OK) {
            atomic_fetch_add(&context->errors, 1);
            free(item);
            return NULL;
        }
    }
    return NULL;
}

static void *consumer_main(void *argument)
{
    queue_context *context = argument;
    for (;;) {
        if (atomic_load(&context->consumed) == TOTAL) {
            return NULL;
        }
        void *cookie = NULL;
        uint64_t sequence = 0;
        int status = ksync_waitqueue_pop(context->queue, &cookie, &sequence, 20);
        if (status == KSYNC_ERR_TIMEOUT) {
            if (atomic_load(&context->producers_done) &&
                atomic_load(&context->consumed) != TOTAL) {
                ksync_waitqueue_info info;
                if (ksync_waitqueue_get_info(context->queue, &info) == KSYNC_OK && info.count == 0) {
                    atomic_fetch_add(&context->errors, 1);
                    return NULL;
                }
            }
            continue;
        }
        if (status != KSYNC_OK || cookie == NULL) {
            atomic_fetch_add(&context->errors, 1);
            return NULL;
        }
        payload *item = cookie;
        if (item->producer >= PRODUCERS || item->sequence >= PER_PRODUCER ||
            sequence != (((uint64_t)item->producer << 32) | item->sequence)) {
            atomic_fetch_add(&context->errors, 1);
            free(item);
            return NULL;
        }
        unsigned index = item->producer * PER_PRODUCER + item->sequence;
        if (atomic_fetch_add(&context->seen[index], 1) != 0) {
            atomic_fetch_add(&context->errors, 1);
        }
        atomic_fetch_add(&context->consumed, 1);
        free(item);
    }
}

int main(void)
{
    queue_context context;
    memset(&context, 0, sizeof(context));
    context.queue = ksync_waitqueue_create("mpsc", TOTAL + 1);
    CHECK(context.queue != NULL);
    atomic_uchar *seen = calloc(TOTAL, sizeof(*seen));
    CHECK(seen != NULL);
    for (unsigned index = 0; index < TOTAL; ++index) {
        atomic_init(&seen[index], 0);
    }
    context.seen = seen;
    atomic_init(&context.consumed, 0);
    atomic_init(&context.producers_done, 0);
    atomic_init(&context.errors, 0);
    pthread_t producers[PRODUCERS];
    pthread_t consumers[CONSUMERS];
    producer_context producer_contexts[PRODUCERS];
    for (unsigned index = 0; index < CONSUMERS; ++index) {
        CHECK(pthread_create(&consumers[index], NULL, consumer_main, &context) == 0);
    }
    for (unsigned index = 0; index < PRODUCERS; ++index) {
        producer_contexts[index].shared = &context;
        producer_contexts[index].index = index;
        CHECK(pthread_create(&producers[index], NULL, producer_main, &producer_contexts[index]) == 0);
    }
    for (unsigned index = 0; index < PRODUCERS; ++index) {
        CHECK(pthread_join(producers[index], NULL) == 0);
    }
    atomic_store(&context.producers_done, 1);
    for (unsigned index = 0; index < CONSUMERS; ++index) {
        CHECK(pthread_join(consumers[index], NULL) == 0);
    }
    CHECK(atomic_load(&context.errors) == 0);
    CHECK(atomic_load(&context.consumed) == TOTAL);
    for (unsigned index = 0; index < TOTAL; ++index) {
        CHECK(atomic_load(&seen[index]) == 1);
    }
    ksync_waitqueue_info info;
    CHECK(ksync_waitqueue_get_info(context.queue, &info) == KSYNC_OK);
    CHECK(info.push_count == TOTAL && info.pop_count == TOTAL && info.count == 0);
    ksync_waitqueue_destroy(context.queue);
    free(seen);
    return 0;
}
