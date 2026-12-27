#include "xnet_internal.h"

#include <stdlib.h>
#include <string.h>

static void pool_push(xnet_pool *pool, xnet_block *block)
{
    block->next = pool->free_head;
    pool->free_head = block;
}

xnet_pool *xnet_pool_create(size_t block_count, size_t block_size)
{
    xnet_pool *pool;
    size_t index;

    if (block_count == 0 || block_size == 0 || block_count > 65536u) {
        return NULL;
    }
    pool = calloc(1, sizeof(*pool));
    if (pool == NULL) {
        return NULL;
    }
    pool->all_blocks = calloc(block_count, sizeof(*pool->all_blocks));
    pool->storage = malloc(block_count * block_size);
    if (pool->all_blocks == NULL || pool->storage == NULL) {
        free(pool->storage);
        free(pool->all_blocks);
        free(pool);
        return NULL;
    }
    pool->block_count = block_count;
    pool->block_size = block_size;
    for (index = 0; index < block_count; ++index) {
        xnet_block *block = &pool->all_blocks[index];
        block->data = pool->storage + index * block_size;
        block->capacity = block_size;
        block->pool = pool;
        block->serial = (unsigned)index + 1u;
        pool_push(pool, block);
    }
    return pool;
}

void xnet_pool_destroy(xnet_pool *pool)
{
    if (pool == NULL) {
        return;
    }
    free(pool->storage);
    free(pool->all_blocks);
    free(pool);
}

xnet_block *xnet_pool_acquire(xnet_pool *pool)
{
    xnet_block *block;
    if (pool == NULL || pool->free_head == NULL) {
        return NULL;
    }
    block = pool->free_head;
    pool->free_head = block->next;
    block->next = NULL;
    block->length = 0;
    block->references = 1;
    ++pool->in_use;
    ++pool->acquired_total;
    return block;
}

void xnet_block_retain(xnet_block *block)
{
    if (block != NULL && block->references != 0) {
        ++block->references;
    }
}

void xnet_block_release(xnet_block *block)
{
    xnet_pool *pool;
    if (block == NULL || block->references == 0) {
        return;
    }
    --block->references;
    if (block->references != 0) {
        return;
    }
    pool = block->pool;
    block->length = 0;
    --pool->in_use;
    ++pool->released_total;
    pool_push(pool, block);
}

size_t xnet_pool_available(const xnet_pool *pool)
{
    size_t available = 0;
    const xnet_block *block;
    if (pool == NULL) {
        return 0;
    }
    for (block = pool->free_head; block != NULL; block = block->next) {
        ++available;
    }
    return available;
}
