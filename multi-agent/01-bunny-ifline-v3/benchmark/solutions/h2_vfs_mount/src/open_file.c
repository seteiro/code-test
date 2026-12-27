#include "mvfs_internal.h"

mvfs_open_file *mvfs_open_file_alloc(int flags, mvfs_vnode *vp)
{
    mvfs_open_file *of;

    if (vp == NULL) {
        return NULL;
    }
    of = mvfs_calloc(1, sizeof(*of));
    if (of == NULL) {
        return NULL;
    }
    of->flags = flags & MVFS_O_ACCMODE;
    of->vp = vp;
    of->refs = 1;
    return of;
}

void mvfs_open_file_drop(mvfs_open_file *of)
{
    if (of == NULL || of->refs == 0) {
        return;
    }
    of->refs--;
    if (of->refs == 0) {
        mvfs_vnode_unpin(of->vp);
        mvfs_free(of);
    }
}
