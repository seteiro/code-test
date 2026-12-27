#ifndef MVFS_ALLOC_H
#define MVFS_ALLOC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *(*mvfs_alloc_fn)(size_t size);
typedef void (*mvfs_dealloc_fn)(void *ptr);

struct mvfs_alloc_hooks {
    mvfs_alloc_fn alloc;
    mvfs_dealloc_fn dealloc;
};

struct mvfs_alloc_stats {
    size_t allocated;
    size_t freed;
    size_t live_blocks;
    size_t live_bytes;
    size_t attempts;
    size_t failures;
};

void mvfs_alloc_install(const struct mvfs_alloc_hooks *hooks);
void mvfs_alloc_reset(void);
void mvfs_alloc_fail_after(size_t successful_allocations);
void mvfs_alloc_clear_fault(void);
void mvfs_alloc_get_stats(struct mvfs_alloc_stats *stats);

void *mvfs_malloc(size_t size);
void *mvfs_calloc(size_t count, size_t size);
void *mvfs_realloc(void *ptr, size_t size);
void mvfs_free(void *ptr);

#ifdef __cplusplus
}
#endif
#endif
