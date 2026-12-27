#include "mvfs_internal.h"

#include <stdint.h>
#include <string.h>

#define MVFS_DENTRY_CAP 32u

struct mvfs_dentry_entry {
    uint64_t epoch;
    uint64_t parent;
    uint64_t inode;
    uint64_t name_hash;
    mvfs_vnode *vp;
};

static struct mvfs_dentry_entry mvfs_dentries[MVFS_DENTRY_CAP];
static size_t mvfs_dentry_next;
static uint64_t mvfs_dentry_epoch = 1;

static uint64_t mvfs_dentry_hash(const char *name)
{
    uint64_t hash = UINT64_C(1469598103934665603);

    while (*name != '\0') {
        hash ^= (unsigned char)*name++;
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

void mvfs_dentry_invalidate(void)
{
    mvfs_dentry_epoch++;
    mvfs_dentry_next = 0;
}

mvfs_vnode *mvfs_dentry_get(mvfs_vnode *parent, const char *name)
{
    uint64_t hash = mvfs_dentry_hash(name);
    size_t i;

    for (i = 0; i < MVFS_DENTRY_CAP; i++) {
        struct mvfs_dentry_entry *entry = &mvfs_dentries[i];
        if (entry->epoch == mvfs_dentry_epoch && entry->parent == parent->ino &&
            entry->name_hash == hash && entry->vp != NULL &&
            entry->vp->parent == parent && entry->inode == entry->vp->ino &&
            strcmp(entry->vp->name, name) == 0) {
            return entry->vp;
        }
    }
    return NULL;
}

void mvfs_dentry_put(mvfs_vnode *parent, const char *name, mvfs_vnode *vp)
{
    struct mvfs_dentry_entry *entry;

    if (mvfs_dentry_get(parent, name) != NULL) {
        return;
    }
    entry = &mvfs_dentries[mvfs_dentry_next];
    mvfs_dentry_next = (mvfs_dentry_next + 1) % MVFS_DENTRY_CAP;
    entry->epoch = mvfs_dentry_epoch;
    entry->parent = parent->ino;
    entry->inode = vp->ino;
    entry->name_hash = mvfs_dentry_hash(name);
    entry->vp = vp;
}
