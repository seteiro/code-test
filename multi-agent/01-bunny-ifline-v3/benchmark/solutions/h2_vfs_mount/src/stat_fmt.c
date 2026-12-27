#include "mvfs_internal.h"

#include <string.h>

static int mvfs_vnode_fill_stat(mvfs_vnode *vp, struct mvfs_stat *st)
{
    if (st == NULL || !mvfs_user_range_ok(st, sizeof(*st), _Alignof(max_align_t))) {
        return -EFAULT;
    }
    memset(st, 0, sizeof(*st));
    st->ino = vp->ino;
    st->nlink = vp->kind == MVFS_VNODE_DIR ? 2 : 1;
    switch (vp->kind) {
    case MVFS_VNODE_DIR:
        st->mode = MVFS_S_IFDIR | (vp->mode & 0777);
        st->size = 0;
        break;
    case MVFS_VNODE_REG:
        st->mode = MVFS_S_IFREG | (vp->mode & 0777);
        st->size = vp->size;
        break;
    case MVFS_VNODE_LNK:
        st->mode = MVFS_S_IFLNK | (vp->mode & 0777);
        st->size = vp->link_len;
        break;
    case MVFS_VNODE_CHR:
        st->mode = MVFS_S_IFCHR | (vp->mode & 0777);
        st->size = sizeof(struct mvfs_vclock_info);
        break;
    default:
        return -EIO;
    }
    return 0;
}

int mvfs_stat(const char *path, struct mvfs_stat *st)
{
    mvfs_vnode *vp = NULL;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_resolve(mvfs_rt.cwd, path, true, &vp);
    if (rc == 0) {
        rc = mvfs_vnode_fill_stat(vp, st);
    }
    if (vp != NULL) {
        mvfs_vnode_unpin(vp);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

int mvfs_fstat(int fd, struct mvfs_stat *st)
{
    mvfs_open_file *of;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    of = mvfs_table_get(mvfs_rt.table, fd);
    if (of == NULL) {
        rc = -EBADF;
    } else {
        rc = mvfs_vnode_fill_stat(of->vp, st);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}
