#include "mvfs_internal.h"

#include <limits.h>
#include <string.h>

static int mvfs_open_common(int dirfd, const char *path, int flags, uint32_t mode)
{
    mvfs_vnode *vp = NULL;
    mvfs_vnode *parent = NULL;
    mvfs_vnode *created = NULL;
    mvfs_open_file *of = NULL;
    mvfs_vnode *base = mvfs_rt.cwd;
    char name[MVFS_NAME_CAP];
    bool vp_pinned = false;
    int fd = -1;
    int rc = 0;

    pthread_mutex_lock(&mvfs_lock);
    if (path[0] != '/' && dirfd >= 0) {
        mvfs_open_file *dir = mvfs_table_get(mvfs_rt.table, dirfd);
        if (dir == NULL) {
            rc = -EBADF;
            goto out;
        }
        base = dir->vp;
    }
    if ((flags & MVFS_O_CREAT) != 0) {
        rc = mvfs_resolve_parent(base, path, &parent, name, sizeof(name));
        if (rc != 0) {
            goto out;
        }
        rc = mvfs_resolve(base, path, true, &vp);
        if (rc == -ENOENT) {
            rc = mvfs_perm_check(parent, 2, true);
            if (rc != 0) {
                goto out;
            }
            vp = mvfs_vnode_alloc(MVFS_VNODE_REG, mode & 0777, name,
                                  parent->mount);
            if (vp == NULL) {
                rc = -ENOMEM;
                goto out;
            }
            rc = mvfs_vnode_link(parent, vp);
            if (rc != 0) {
                mvfs_vnode_release(vp);
                vp = NULL;
                goto out;
            }
            created = vp;
            vp_pinned = true;
            mvfs_vnode_pin(vp);
            mvfs_audit_record("create", path);
        } else if (rc != 0) {
            goto out;
        } else {
            vp_pinned = true;
        }
    } else {
        rc = mvfs_resolve(base, path, true, &vp);
        if (rc != 0) {
            goto out;
        }
        vp_pinned = true;
    }
    if ((flags & MVFS_O_DIRECTORY) != 0 && vp->kind != MVFS_VNODE_DIR) {
        rc = -ENOTDIR;
        goto out;
    }
    if ((flags & MVFS_O_ACCMODE) != MVFS_O_RDONLY) {
        rc = mvfs_perm_check(vp, 2, true);
    } else {
        rc = mvfs_perm_check(vp, 4, false);
    }
    if (rc != 0) {
        goto out;
    }
    of = mvfs_open_file_alloc(flags, vp);
    if (of == NULL) {
        rc = -ENOMEM;
        if (created != NULL) {
            created = NULL;
            vp_pinned = false;
        }
        goto out;
    }
    mvfs_vnode_pin(vp);
    rc = mvfs_table_insert(mvfs_rt.table, of, &fd);
    if (rc != 0) {
        mvfs_open_file_drop(of);
        of = NULL;
        goto out;
    }
    if ((flags & MVFS_O_TRUNC) != 0) {
        rc = mvfs_vnode_truncate_locked(vp, 0);
        if (rc != 0) {
            mvfs_table_remove(mvfs_rt.table, fd, &of);
            mvfs_open_file_drop(of);
            of = NULL;
            fd = -1;
            goto out;
        }
    }
    mvfs_audit_record("open", path);
out:
    if (rc != 0 && created != NULL) {
        mvfs_vnode_unlink(created);
    }
    if (vp_pinned && vp != NULL) {
        mvfs_vnode_unpin(vp);
    }
    if (parent != NULL) {
        mvfs_vnode_unpin(parent);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc == 0 ? fd : rc;
}

int mvfs_open(const char *path, int flags, uint32_t mode)
{
    return mvfs_open_common(-1, path, flags, mode);
}

int mvfs_openat(int fd, const char *path, int flags, uint32_t mode)
{
    return mvfs_open_common(fd, path, flags, mode);
}

int mvfs_close(int fd)
{
    mvfs_open_file *of;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_table_remove(mvfs_rt.table, fd, &of);
    if (rc == 0) {
        mvfs_open_file_drop(of);
        mvfs_audit_record("close", "/");
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

int mvfs_dup(int fd)
{
    mvfs_open_file *of;
    int newfd = -1;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    of = mvfs_table_get(mvfs_rt.table, fd);
    if (of == NULL) {
        rc = -EBADF;
        goto out;
    }
    of->refs++;
    rc = mvfs_table_insert(mvfs_rt.table, of, &newfd);
    if (rc != 0) {
        of->refs--;
    }
out:
    pthread_mutex_unlock(&mvfs_lock);
    return rc == 0 ? newfd : rc;
}

ssize_t mvfs_read(int fd, void *buf, size_t len)
{
    mvfs_open_file *of;
    ssize_t result;

    pthread_mutex_lock(&mvfs_lock);
    of = mvfs_table_get(mvfs_rt.table, fd);
    if (of == NULL) {
        result = -EBADF;
    } else if ((of->flags & MVFS_O_ACCMODE) == MVFS_O_WRONLY) {
        result = -EBADF;
    } else if (len == 0) {
        result = 0;
    } else {
        result = mvfs_vnode_read_locked(of->vp, &of->offset, buf, len, true);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return result;
}

ssize_t mvfs_write(int fd, const void *buf, size_t len)
{
    mvfs_open_file *of;
    ssize_t result;

    pthread_mutex_lock(&mvfs_lock);
    of = mvfs_table_get(mvfs_rt.table, fd);
    if (of == NULL) {
        result = -EBADF;
    } else if ((of->flags & MVFS_O_ACCMODE) == MVFS_O_RDONLY) {
        result = -EBADF;
    } else if (len == 0) {
        result = 0;
    } else {
        if ((of->flags & MVFS_O_APPEND) != 0) {
            of->offset = (off_t)of->vp->size;
        }
        result = mvfs_vnode_write_locked(of->vp, &of->offset, buf, len, true);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return result;
}

off_t mvfs_lseek(int fd, off_t off, int whence)
{
    mvfs_open_file *of;
    off_t base;
    off_t result;

    pthread_mutex_lock(&mvfs_lock);
    of = mvfs_table_get(mvfs_rt.table, fd);
    if (of == NULL) {
        result = -EBADF;
        goto out;
    }
    if (whence == 0) {
        base = 0;
    } else if (whence == 1) {
        base = of->offset;
    } else if (whence == 2) {
        base = (off_t)of->vp->size;
    } else {
        result = -EINVAL;
        goto out;
    }
    if ((off > 0 && base > LLONG_MAX - off) ||
        (off < 0 && base < LLONG_MIN - off)) {
        result = -EOVERFLOW;
        goto out;
    }
    result = base + off;
    if (result < 0) {
        result = -EINVAL;
        goto out;
    }
    of->offset = result;
out:
    pthread_mutex_unlock(&mvfs_lock);
    return result;
}

int mvfs_ioctl(int fd, const struct mvfs_ioctl_request *req)
{
    struct mvfs_ioctl_request local;
    mvfs_open_file *of;
    int rc;

    if (req == NULL ||
        !mvfs_user_range_ok(req, sizeof(local), _Alignof(max_align_t))) {
        return -EFAULT;
    }
    rc = mvfs_copy_from_user(&local, req, sizeof(local));
    if (rc != 0) {
        return rc;
    }
    pthread_mutex_lock(&mvfs_lock);
    of = mvfs_table_get(mvfs_rt.table, fd);
    if (of == NULL) {
        rc = -EBADF;
    } else {
        rc = mvfs_vnode_ioctl_locked(of->vp, &local);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}
