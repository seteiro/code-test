#include "mvfs_internal.h"

#include <string.h>

mvfs_vnode *mvfs_vnode_alloc(enum mvfs_vnode_kind kind, uint32_t mode,
                             const char *name, mvfs_mount_point *mp)
{
    mvfs_vnode *vp;
    size_t len;

    if (mp == NULL || name == NULL) {
        return NULL;
    }
    len = strnlen(name, MVFS_NAME_CAP);
    if (len == 0 || len >= MVFS_NAME_CAP) {
        return NULL;
    }
    vp = mvfs_calloc(1, sizeof(*vp));
    if (vp == NULL) {
        return NULL;
    }
    vp->ino = mvfs_rt.next_ino++;
    vp->kind = kind;
    vp->mode = mode;
    vp->mount = mp;
    vp->refs = 1;
    memcpy(vp->name, name, len + 1);
    return vp;
}

int mvfs_vnode_link(mvfs_vnode *parent, mvfs_vnode *child)
{
    mvfs_vnode **tail;

    if (parent == NULL || child == NULL || parent->kind != MVFS_VNODE_DIR ||
        child->parent != NULL || child->mount != parent->mount) {
        return -EINVAL;
    }
    for (tail = &parent->child_first; *tail != NULL; tail = &(*tail)->next) {
        if (strcmp((*tail)->name, child->name) == 0) {
            return -EEXIST;
        }
    }
    *tail = child;
    child->parent = parent;
    mvfs_dentry_invalidate();
    return 0;
}

int mvfs_vnode_unlink(mvfs_vnode *vp)
{
    mvfs_vnode **link;

    if (vp == NULL || vp->parent == NULL) {
        return -EINVAL;
    }
    if (vp->kind == MVFS_VNODE_DIR && vp->child_first != NULL) {
        return -ENOTEMPTY;
    }
    if (mvfs_mount_is_mountpoint(vp)) {
        return -EBUSY;
    }
    link = &vp->parent->child_first;
    while (*link != NULL && *link != vp) {
        link = &(*link)->next;
    }
    if (*link == NULL) {
        return -ENOENT;
    }
    *link = vp->next;
    vp->next = NULL;
    vp->parent = NULL;
    mvfs_dentry_invalidate();
    mvfs_vnode_release(vp);
    return 0;
}

static void mvfs_vnode_free_if_dead(mvfs_vnode *vp)
{
    if (vp->refs == 0 && vp->pins == 0) {
        mvfs_free(vp->data);
        mvfs_free(vp->link);
        mvfs_free(vp);
    }
}

void mvfs_vnode_release(mvfs_vnode *vp)
{
    if (vp == NULL || vp->refs == 0) {
        return;
    }
    vp->refs--;
    mvfs_vnode_free_if_dead(vp);
}

int mvfs_vnode_pin(mvfs_vnode *vp)
{
    if (vp == NULL) {
        return -EINVAL;
    }
    vp->pins++;
    vp->mount->pins++;
    return 0;
}

void mvfs_vnode_unpin(mvfs_vnode *vp)
{
    if (vp == NULL || vp->pins == 0) {
        return;
    }
    vp->pins--;
    vp->mount->pins--;
    mvfs_vnode_free_if_dead(vp);
}

bool mvfs_mount_is_mountpoint(const mvfs_vnode *vp)
{
    mvfs_mount_point *mp;

    if (vp == NULL || vp->mount == NULL) {
        return false;
    }
    for (mp = vp->mount->child_first; mp != NULL; mp = mp->next) {
        if (mp->target == vp) {
            return true;
        }
    }
    return false;
}
