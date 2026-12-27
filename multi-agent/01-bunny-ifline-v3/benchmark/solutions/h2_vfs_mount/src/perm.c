#include "mvfs_internal.h"

#include <stdint.h>

int mvfs_perm_check(mvfs_vnode *vp, uint32_t mode, bool write)
{
    uint32_t allowed;
    uint32_t shift;

    if (vp == NULL) {
        return -EINVAL;
    }
    if ((vp->mount->flags & MVFS_MNT_READONLY) != 0 && write) {
        return -EROFS;
    }
    allowed = (vp->mode >> 6) & 7u;
    shift = 6;
    if (((mode << shift) & ~(uint32_t)(allowed << shift)) != 0) {
        return -EACCES;
    }
    return 0;
}

int mvfs_user_range_ok(const void *ptr, size_t len, size_t alignment)
{
    uintptr_t address = (uintptr_t)ptr;
    uintptr_t limit = (uintptr_t)0x00007fffffffffff;

    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return 0;
    }
    if (len == 0) {
        return 1;
    }
    if (ptr == NULL || address < (uintptr_t)0x10000 ||
        address > limit || (address & (alignment - 1)) != 0) {
        return 0;
    }
    if (len > limit - address) {
        return 0;
    }
    return 1;
}
