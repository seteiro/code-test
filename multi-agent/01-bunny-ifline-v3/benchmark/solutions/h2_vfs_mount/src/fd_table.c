#include "mvfs_internal.h"

#include <limits.h>
#include <string.h>

int mvfs_table_alloc(size_t capacity, mvfs_fd_table **out)
{
    mvfs_fd_table *table;

    if (out == NULL || capacity == 0) {
        return -EINVAL;
    }
    table = mvfs_calloc(1, sizeof(*table));
    if (table == NULL) {
        return -ENOMEM;
    }
    table->slots = mvfs_calloc(capacity, sizeof(*table->slots));
    if (table->slots == NULL) {
        mvfs_free(table);
        return -ENOMEM;
    }
    table->capacity = capacity;
    *out = table;
    return 0;
}

void mvfs_table_free(mvfs_fd_table *table)
{
    if (table == NULL) {
        return;
    }
    if (table->count != 0) {
        return;
    }
    mvfs_free(table->slots);
    mvfs_free(table);
}

mvfs_open_file *mvfs_table_get(mvfs_fd_table *table, int fd)
{
    if (table == NULL || fd < 0 || (size_t)fd >= table->capacity) {
        return NULL;
    }
    return table->slots[fd];
}

int mvfs_table_insert(mvfs_fd_table *table, mvfs_open_file *of, int *fd_out)
{
    size_t slot;

    if (table == NULL || of == NULL || fd_out == NULL) {
        return -EINVAL;
    }
    for (slot = 0; slot < table->capacity; slot++) {
        if (table->slots[slot] == NULL) {
            table->slots[slot] = of;
            table->count++;
            *fd_out = (int)slot;
            return 0;
        }
    }
    if (table->capacity > (size_t)INT_MAX / 2) {
        return -EMFILE;
    }
    {
        size_t old_capacity = table->capacity;
        size_t new_capacity = old_capacity * 2;
        mvfs_open_file **slots = mvfs_calloc(new_capacity, sizeof(*slots));
        if (slots == NULL) {
            return -ENOMEM;
        }
        memcpy(slots, table->slots, old_capacity * sizeof(*slots));
        mvfs_free(table->slots);
        table->slots = slots;
        table->capacity = new_capacity;
        table->slots[old_capacity] = of;
        table->count++;
        *fd_out = (int)old_capacity;
        return 0;
    }
}

int mvfs_table_remove(mvfs_fd_table *table, int fd, mvfs_open_file **out)
{
    mvfs_open_file *of = mvfs_table_get(table, fd);

    if (of == NULL || out == NULL) {
        return -EBADF;
    }
    table->slots[fd] = NULL;
    table->count--;
    *out = of;
    return 0;
}
