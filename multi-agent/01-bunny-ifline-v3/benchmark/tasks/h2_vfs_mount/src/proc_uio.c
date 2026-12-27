#include "mvfs_internal.h"

#include <string.h>

int mvfs_copy_from_user(void *dst, const void *src, size_t len)
{
    if (!mvfs_user_range_ok(dst, len, 1) ||
        !mvfs_user_range_ok(src, len, 1)) {
        return -EFAULT;
    }
    if (len != 0) {
        memcpy(dst, src, len);
    }
    return 0;
}

int mvfs_copy_to_user(void *dst, const void *src, size_t len)
{
    return mvfs_copy_from_user(dst, src, len);
}
