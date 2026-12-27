#include "mvfs_internal.h"

#include <string.h>

struct mvfs_rename_transaction {
    uint64_t old_ino;
    uint64_t new_parent_ino;
};

static int mvfs_rename_detach(mvfs_vnode *vp)
{
    mvfs_vnode **link = &vp->parent->child_first;

    while (*link != NULL && *link != vp) {
        link = &(*link)->next;
    }
    if (*link == NULL) {
        return -ENOENT;
    }
    *link = vp->next;
    vp->next = NULL;
    vp->parent = NULL;
    return 0;
}

static bool mvfs_rename_is_descendant(mvfs_vnode *ancestor, mvfs_vnode *vp)
{
    while (vp != NULL) {
        if (vp == ancestor) {
            return true;
        }
        vp = vp->parent;
    }
    return false;
}

int mvfs_rename(const char *oldpath, const char *newpath)
{
    struct mvfs_rename_transaction *tx;
    mvfs_vnode *old_parent = NULL;
    mvfs_vnode *new_parent = NULL;
    mvfs_vnode *source = NULL;
    mvfs_vnode *dest = NULL;
    char old_name[MVFS_NAME_CAP];
    char new_name[MVFS_NAME_CAP];
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    tx = mvfs_calloc(1, sizeof(*tx));
    if (tx == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    rc = mvfs_resolve_parent(mvfs_rt.cwd, oldpath, &old_parent, old_name,
                             sizeof(old_name));
    if (rc != 0) {
        goto out;
    }
    rc = mvfs_resolve_parent(mvfs_rt.cwd, newpath, &new_parent, new_name,
                             sizeof(new_name));
    if (rc != 0) {
        goto out;
    }
    if (old_parent->mount != new_parent->mount) {
        rc = -EXDEV;
        goto out;
    }
    rc = mvfs_perm_check(old_parent, 2, true);
    if (rc != 0) {
        goto out;
    }
    rc = mvfs_perm_check(new_parent, 2, true);
    if (rc != 0) {
        goto out;
    }
    source = mvfs_dentry_get(old_parent, old_name);
    if (source == NULL) {
        for (source = old_parent->child_first; source != NULL;
             source = source->next) {
            if (strcmp(source->name, old_name) == 0) {
                break;
            }
        }
    }
    if (source == NULL) {
        rc = -ENOENT;
        goto out;
    }
    if (mvfs_mount_is_mountpoint(source)) {
        rc = -EBUSY;
        goto out;
    }
    if (old_parent == new_parent && strcmp(old_name, new_name) == 0) {
        rc = 0;
        goto out;
    }
    dest = mvfs_dentry_get(new_parent, new_name);
    if (dest == NULL) {
        for (dest = new_parent->child_first; dest != NULL; dest = dest->next) {
            if (strcmp(dest->name, new_name) == 0) {
                break;
            }
        }
    }
    if (dest != NULL && mvfs_mount_is_mountpoint(dest)) {
        rc = -EBUSY;
        goto out;
    }
    if (source->kind == MVFS_VNODE_DIR) {
        if (mvfs_rename_is_descendant(source, new_parent)) {
            rc = -EINVAL;
            goto out;
        }
        if (dest != NULL) {
            if (dest->kind != MVFS_VNODE_DIR) {
                rc = -ENOTDIR;
                goto out;
            }
            if (dest->child_first != NULL) {
                rc = -ENOTEMPTY;
                goto out;
            }
        }
    } else if (dest != NULL && dest->kind == MVFS_VNODE_DIR) {
        rc = -EISDIR;
        goto out;
    }
    tx->old_ino = source->ino;
    tx->new_parent_ino = new_parent->ino;
    if (dest != NULL) {
        rc = mvfs_vnode_unlink(dest);
        if (rc != 0) {
            goto out;
        }
    }
    rc = mvfs_rename_detach(source);
    if (rc != 0) {
        goto out;
    }
    strcpy(source->name, new_name);
    source->parent = new_parent;
    source->next = new_parent->child_first;
    new_parent->child_first = source;
    mvfs_dentry_invalidate();
    mvfs_audit_record("rename", oldpath);
    rc = 0;
out:
    if (old_parent != NULL) {
        mvfs_vnode_unpin(old_parent);
    }
    if (new_parent != NULL) {
        mvfs_vnode_unpin(new_parent);
    }
    mvfs_free(tx);
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}
