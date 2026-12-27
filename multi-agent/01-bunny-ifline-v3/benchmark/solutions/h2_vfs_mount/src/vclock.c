#include "mvfs_internal.h"

#include <stdint.h>
#include <string.h>

struct mvfs_vclock_transaction {
    uint32_t cmd;
    uint64_t value;
    unsigned char echo[16];
};

static int mvfs_vclock_copy_out(const void *src, size_t len, void *dst)
{
    return mvfs_copy_to_user(dst, src, len);
}

static int mvfs_vclock_copy_in(void *dst, size_t len, const void *src)
{
    return mvfs_copy_from_user(dst, src, len);
}

int mvfs_vnode_ioctl_locked(mvfs_vnode *vp,
                            const struct mvfs_ioctl_request *req)
{
    struct mvfs_vclock_transaction *tx;
    uint32_t dir;
    size_t size;
    int rc = 0;

    if (vp == NULL || vp->kind != MVFS_VNODE_CHR || req == NULL) {
        return -ENOTTY;
    }
    tx = mvfs_calloc(1, sizeof(*tx));
    if (tx == NULL) {
        return -ENOMEM;
    }
    tx->cmd = req->cmd;
    dir = MVFS_IOC_DIR(req->cmd);
    size = MVFS_IOC_SIZE(req->cmd);
    if (size != 0 && !mvfs_user_range_ok(req->arg, size, _Alignof(max_align_t))) {
        rc = -EFAULT;
        goto out;
    }
    switch (req->cmd) {
    case MVFS_VCLOCK_GET_EPOCH:
        rc = mvfs_vclock_copy_out(&vp->epoch, sizeof(vp->epoch), req->arg);
        break;
    case MVFS_VCLOCK_SET_EPOCH:
        rc = mvfs_vclock_copy_in(&tx->value, sizeof(tx->value), req->arg);
        if (rc == 0) {
            vp->epoch = tx->value;
            vp->ticks++;
        }
        break;
    case MVFS_VCLOCK_ADVANCE:
        rc = mvfs_vclock_copy_in(&tx->value, sizeof(tx->value), req->arg);
        if (rc == 0) {
            if (tx->value > UINT64_MAX - vp->epoch) {
                rc = -EOVERFLOW;
            } else {
                vp->epoch += tx->value;
                vp->ticks++;
            }
        }
        break;
    case MVFS_VCLOCK_GET_INFO: {
        struct mvfs_vclock_info info;
        memset(&info, 0, sizeof(info));
        info.epoch = vp->epoch;
        info.ticks = vp->ticks;
        info.echo_capacity = 64;
        rc = mvfs_vclock_copy_out(&info, sizeof(info), req->arg);
        break;
    }
    case MVFS_VCLOCK_ECHO:
        rc = mvfs_vclock_copy_in(tx->echo, sizeof(tx->echo), req->arg);
        if (rc == 0) {
            vp->size = sizeof(tx->echo);
            vp->capacity = sizeof(vp->data);
            memcpy(vp->data, tx->echo, sizeof(tx->echo));
            rc = mvfs_vclock_copy_out(vp->data, sizeof(tx->echo), req->arg);
        }
        break;
    default:
        rc = -ENOTTY;
        break;
    }
    if (rc == 0 && (dir == MVFS_IOC_NONE || dir == MVFS_IOC_WRITE ||
                    dir == MVFS_IOC_READ || dir == MVFS_IOC_RW)) {
        vp->ticks++;
    }
out:
    mvfs_free(tx);
    return rc;
}
