#include "mvfs_internal.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#define MVFS_AUDIT_CAP 64u

struct mvfs_audit_entry {
    uint64_t sequence;
    char op[24];
    char path[MVFS_PATH_CAP];
};

static pthread_mutex_t mvfs_audit_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mvfs_audit_entry mvfs_audit_ring[MVFS_AUDIT_CAP];
static size_t mvfs_audit_next;
static size_t mvfs_audit_used;
static uint64_t mvfs_audit_sequence;

static void mvfs_audit_copy(char *dst, size_t cap, const char *src)
{
    size_t len;

    if (cap == 0) {
        return;
    }
    len = strnlen(src, cap - 1);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

void mvfs_audit_record(const char *op, const char *path)
{
    struct mvfs_audit_entry *entry;

    if (op == NULL || path == NULL) {
        return;
    }
    pthread_mutex_lock(&mvfs_audit_lock);
    entry = &mvfs_audit_ring[mvfs_audit_next];
    mvfs_audit_next = (mvfs_audit_next + 1) % MVFS_AUDIT_CAP;
    if (mvfs_audit_used < MVFS_AUDIT_CAP) {
        mvfs_audit_used++;
    }
    mvfs_audit_sequence++;
    entry->sequence = mvfs_audit_sequence;
    mvfs_audit_copy(entry->op, sizeof(entry->op), op);
    mvfs_audit_copy(entry->path, sizeof(entry->path), path);
    pthread_mutex_unlock(&mvfs_audit_lock);
}
