#ifndef KSYNC_INTERNAL_H
#define KSYNC_INTERNAL_H

#include "ksync_abi.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KSYNC_GUARD_MAGIC UINT64_C(0x4b53594755415244)
#define KSYNC_NODE_WAITING 0
#define KSYNC_NODE_READY 1
#define KSYNC_NODE_TIMEOUT 2
#define KSYNC_NODE_CANCELED 3
#define KSYNC_NODE_DESTROYED 4

typedef struct ksync_wait_node {
    struct ksync_wait_node *prev;
    struct ksync_wait_node *next;
    pthread_mutex_t lock;
    pthread_cond_t condition;
    atomic_uint state;
    atomic_uint reason;
    atomic_uint references;
    uint64_t generation;
    void *owner;
    int linked;
} ksync_wait_node;

uint64_t ksync_now_monotonic_ms(void);
uint64_t ksync_now_realtime_ms(void);
int ksync_deadline_after(int64_t timeout_ms, struct timespec *deadline);
uint64_t ksync_millis_until(const struct timespec *deadline);
void ksync_copy_name(char destination[KSYNC_NAME_MAX], const char *name);

ksync_wait_node *ksync_node_create(void *owner, uint64_t generation);
void ksync_node_destroy(ksync_wait_node *node);
void ksync_node_retain(ksync_wait_node *node);
int ksync_node_wait(ksync_wait_node *node, int64_t timeout_ms, uint32_t *reason);
void ksync_node_wake(ksync_wait_node *node, uint32_t reason);

void ksync_list_push(ksync_wait_node **head, ksync_wait_node **tail, ksync_wait_node *node);
void ksync_list_remove(ksync_wait_node **head, ksync_wait_node **tail, ksync_wait_node *node);
void ksync_list_detach(ksync_wait_node **head, ksync_wait_node **tail);

#endif
