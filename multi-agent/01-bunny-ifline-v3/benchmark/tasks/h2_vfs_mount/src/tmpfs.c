#include "mvfs_internal.h"

#include <limits.h>
#include <string.h>

static int mvfs_tmpfs_grow(mvfs_vnode *vp, size_t need)
{
    size_t capacity = vp->capacity == 0 ? 64 : vp->capacity;
    unsigned char *data;

    if (need <= vp->capacity) {
        return 0;
    }
    while (capacity < need) {
        if (capacity > SIZE_MAX / 2) {
            capacity = need;
            break;
        }
        capacity *= 2;
    }
    data = mvfs_realloc(vp->data, capacity);
    if (data == NULL) {
        return -ENOMEM;
    }
    memset(data + vp->capacity, 0, capacity - vp->capacity);
    vp->data = data;
    vp->capacity = capacity;
    return 0;
}

ssize_t mvfs_vnode_read_locked(mvfs_vnode *vp, off_t *offset, void *buf,
                               size_t len, bool from_user)
{
    size_t start;
    size_t available;

    if (vp == NULL || offset == NULL || buf == NULL || vp->kind != MVFS_VNODE_REG) {
        return -EINVAL;
    }
    if (*offset < 0) {
        return -EINVAL;
    }
    start = (size_t)*offset;
    if (start >= vp->size) {
        return 0;
    }
    available = vp->size - start;
    if (len > available) {
        len = available;
    }
    if (from_user) {
        if (mvfs_copy_to_user(buf, vp->data + start, len) != 0) {
            return -EFAULT;
        }
    } else {
        memcpy(buf, vp->data + start, len);
    }
    *offset += (off_t)len;
    return (ssize_t)len;
}

ssize_t mvfs_vnode_write_locked(mvfs_vnode *vp, off_t *offset,
                                const void *buf, size_t len, bool to_user)
{
    size_t start;
    size_t end;
    int rc;

    if (vp == NULL || offset == NULL || buf == NULL || vp->kind != MVFS_VNODE_REG) {
        return -EINVAL;
    }
    if (*offset < 0 || (vp->mount->flags & MVFS_MNT_READONLY) != 0) {
        return *offset < 0 ? -EINVAL : -EROFS;
    }
    if (len == 0) {
        return 0;
    }
    start = (size_t)*offset;
    if (start > SIZE_MAX - len) {
        return -EOVERFLOW;
    }
    end = start + len;
    rc = mvfs_tmpfs_grow(vp, end);
    if (rc != 0) {
        return rc;
    }
    if (to_user) {
        if (mvfs_copy_from_user(vp->data + start, buf, len) != 0) {
            return -EFAULT;
        }
    } else {
        memcpy(vp->data + start, buf, len);
    }
    if (end > vp->size) {
        vp->size = end;
    }
    *offset += (off_t)len;
    return (ssize_t)len;
}

int mvfs_vnode_truncate_locked(mvfs_vnode *vp, uint64_t len)
{
    int rc;

    if (vp == NULL || vp->kind != MVFS_VNODE_REG) {
        return -EINVAL;
    }
    if ((vp->mount->flags & MVFS_MNT_READONLY) != 0) {
        return -EROFS;
    }
    if (len > SIZE_MAX) {
        return -EOVERFLOW;
    }
    rc = mvfs_tmpfs_grow(vp, (size_t)len);
    if (rc != 0) {
        return rc;
    }
    if (len > vp->size) {
        memset(vp->data + vp->size, 0, (size_t)len - vp->size);
    }
    vp->size = (size_t)len;
    return 0;
}

int mvfs_backend_init(mvfs_mount_point *mp, const char *source,
                      const char *type)
{
    mvfs_vnode *root;

    if (strcmp(type, "vclock") == 0) {
        root = mvfs_vnode_alloc(MVFS_VNODE_CHR, 0600, "vclock", mp);
        if (root != NULL) {
            root->data = mvfs_malloc(64);
            if (root->data == NULL) {
                mvfs_vnode_release(root);
                return -ENOMEM;
            }
            root->capacity = 64;
        }
    } else {
        root = mvfs_vnode_alloc(MVFS_VNODE_DIR, 0755, "/", mp);
    }
    if (root == NULL) {
        return -ENOMEM;
    }
    mp->root = root;
    (void)source;
    return 0;
}

static void mvfs_tmpfs_destroy_children(mvfs_vnode *vp)
{
    while (vp->child_first != NULL) {
        mvfs_vnode *child = vp->child_first;
        if (child->kind == MVFS_VNODE_DIR) {
            mvfs_tmpfs_destroy_children(child);
        }
        if (mvfs_vnode_unlink(child) != 0) {
            return;
        }
    }
}

void mvfs_backend_destroy(mvfs_vnode *root)
{
    if (root == NULL) {
        return;
    }
    if (root->kind == MVFS_VNODE_DIR) {
        mvfs_tmpfs_destroy_children(root);
    } else if (root->kind == MVFS_VNODE_CHR) {
        root->epoch = 0;
        root->ticks = 0;
    }
}
