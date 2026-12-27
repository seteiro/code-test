#include "mvfs_internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

union mvfs_block_header {
    max_align_t alignment;
    struct {
        size_t size;
        uint64_t magic;
    } fields;
};

#define MVFS_BLOCK_MAGIC UINT64_C(0x4d564653424c4b31)

static void *mvfs_default_alloc(size_t size);
static void mvfs_default_dealloc(void *ptr);

static pthread_mutex_t mvfs_alloc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mvfs_alloc_hooks mvfs_hooks = {
    mvfs_default_alloc,
    mvfs_default_dealloc
};
static struct mvfs_alloc_stats mvfs_stats;
static size_t mvfs_fault_after;
static bool mvfs_fault_enabled;

static void *mvfs_default_alloc(size_t size)
{
    return malloc(size);
}

static void mvfs_default_dealloc(void *ptr)
{
    free(ptr);
}

static void *mvfs_alloc_raw(size_t size)
{
    union mvfs_block_header *block;
    size_t total;
    bool fail;

    if (size == 0) {
        size = 1;
    }
    if (size > SIZE_MAX - sizeof(*block)) {
        pthread_mutex_lock(&mvfs_alloc_lock);
        mvfs_stats.attempts++;
        mvfs_stats.failures++;
        pthread_mutex_unlock(&mvfs_alloc_lock);
        return NULL;
    }
    total = size + sizeof(*block);
    pthread_mutex_lock(&mvfs_alloc_lock);
    mvfs_stats.attempts++;
    fail = mvfs_fault_enabled && mvfs_stats.allocated >= mvfs_fault_after;
    if (fail) {
        mvfs_stats.failures++;
        pthread_mutex_unlock(&mvfs_alloc_lock);
        return NULL;
    }
    block = mvfs_hooks.alloc(total);
    if (block == NULL) {
        mvfs_stats.failures++;
        pthread_mutex_unlock(&mvfs_alloc_lock);
        return NULL;
    }
    block->fields.size = size;
    block->fields.magic = MVFS_BLOCK_MAGIC;
    mvfs_stats.allocated++;
    mvfs_stats.live_blocks++;
    mvfs_stats.live_bytes += size;
    pthread_mutex_unlock(&mvfs_alloc_lock);
    return block + 1;
}

static void mvfs_dealloc_raw(void *ptr)
{
    union mvfs_block_header *block;
    size_t size;

    if (ptr == NULL) {
        return;
    }
    block = (union mvfs_block_header *)ptr - 1;
    size = block->fields.size;
    if (block->fields.magic != MVFS_BLOCK_MAGIC) {
        abort();
    }
    pthread_mutex_lock(&mvfs_alloc_lock);
    mvfs_stats.freed++;
    mvfs_stats.live_blocks--;
    mvfs_stats.live_bytes -= size;
    pthread_mutex_unlock(&mvfs_alloc_lock);
    mvfs_hooks.dealloc(block);
}

void mvfs_alloc_install(const struct mvfs_alloc_hooks *hooks)
{
    if (hooks == NULL || hooks->alloc == NULL || hooks->dealloc == NULL) {
        return;
    }
    pthread_mutex_lock(&mvfs_alloc_lock);
    mvfs_hooks = *hooks;
    memset(&mvfs_stats, 0, sizeof(mvfs_stats));
    mvfs_fault_after = 0;
    mvfs_fault_enabled = false;
    pthread_mutex_unlock(&mvfs_alloc_lock);
}

void mvfs_alloc_reset(void)
{
    pthread_mutex_lock(&mvfs_alloc_lock);
    memset(&mvfs_stats, 0, sizeof(mvfs_stats));
    mvfs_fault_after = 0;
    mvfs_fault_enabled = false;
    pthread_mutex_unlock(&mvfs_alloc_lock);
}

void mvfs_alloc_fail_after(size_t successful_allocations)
{
    pthread_mutex_lock(&mvfs_alloc_lock);
    mvfs_fault_after = successful_allocations;
    mvfs_fault_enabled = true;
    pthread_mutex_unlock(&mvfs_alloc_lock);
}

void mvfs_alloc_clear_fault(void)
{
    pthread_mutex_lock(&mvfs_alloc_lock);
    mvfs_fault_enabled = false;
    pthread_mutex_unlock(&mvfs_alloc_lock);
}

void mvfs_alloc_get_stats(struct mvfs_alloc_stats *stats)
{
    if (stats == NULL) {
        return;
    }
    pthread_mutex_lock(&mvfs_alloc_lock);
    *stats = mvfs_stats;
    pthread_mutex_unlock(&mvfs_alloc_lock);
}

void *mvfs_malloc(size_t size)
{
    return mvfs_alloc_raw(size);
}

void *mvfs_calloc(size_t count, size_t size)
{
    void *ptr;
    size_t total;

    if (count != 0 && size > SIZE_MAX / count) {
        pthread_mutex_lock(&mvfs_alloc_lock);
        mvfs_stats.attempts++;
        mvfs_stats.failures++;
        pthread_mutex_unlock(&mvfs_alloc_lock);
        return NULL;
    }
    total = count * size;
    ptr = mvfs_alloc_raw(total);
    if (ptr != NULL) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void *mvfs_realloc(void *ptr, size_t size)
{
    union mvfs_block_header *old_block;
    void *replacement;
    size_t copy_len;

    if (ptr == NULL) {
        return mvfs_malloc(size);
    }
    if (size == 0) {
        mvfs_free(ptr);
        return NULL;
    }
    old_block = (union mvfs_block_header *)ptr - 1;
    if (old_block->fields.magic != MVFS_BLOCK_MAGIC) {
        abort();
    }
    replacement = mvfs_malloc(size);
    if (replacement == NULL) {
        return NULL;
    }
    copy_len = old_block->fields.size < size ? old_block->fields.size : size;
    memcpy(replacement, ptr, copy_len);
    mvfs_free(ptr);
    return replacement;
}

void mvfs_free(void *ptr)
{
    mvfs_dealloc_raw(ptr);
}
