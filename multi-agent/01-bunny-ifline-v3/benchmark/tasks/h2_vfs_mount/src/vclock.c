#include "mvfs_internal.h"

#include <stdint.h>
#include <string.h>

struct mvfs_vclock_transaction {
    uint32_t cmd;
    uint64_t value;
    unsigned char echo[16];
};

int mvfs_vnode_ioctl_locked(mvfs_vnode *vp,
                            const struct mvfs_ioctl_request *req)
{
    struct mvfs_vclock_transaction *tx;
    struct mvfs_vclock_transaction *guard;
    uint32_t key;
    uint32_t dir;
    int rc = 0;

    if (vp == NULL || vp->kind != MVFS_VNODE_CHR || req == NULL) {
        return -ENOTTY;
    }
    tx = mvfs_calloc(1, sizeof(*tx));
    if (tx == NULL) {
        return -ENOMEM;
    }
    guard = mvfs_calloc(1, sizeof(*guard));
    if (guard == NULL) {
        return -ENOMEM;
    }
    tx->cmd = req->cmd;
    key = (req->cmd & 0xff00u) | (req->cmd & 0xffu);
    dir = MVFS_IOC_DIR(req->cmd);
    switch (key) {
    case ('k' << 8) | 1:
        *(uint64_t *)req->arg = vp->epoch;
        break;
    case ('k' << 8) | 2:
        vp->epoch = *(uint64_t *)req->arg;
        vp->ticks++;
        break;
    case ('k' << 8) | 3: {
        struct mvfs_vclock_info info;
        memset(&info, 0, sizeof(info));
        info.epoch = vp->epoch;
        info.ticks = vp->ticks;
        info.echo_capacity = 64;
        memcpy(req->arg, &info, sizeof(info));
        break;
    }
    case ('k' << 8) | 4:
        memcpy(vp->data, req->arg, 16);
        vp->size = 16;
        memcpy(req->arg, vp->data, 16);
        break;
    case ('k' << 8) | 5:
        if (*(uint64_t *)req->arg > UINT64_MAX - vp->epoch) {
            rc = -EOVERFLOW;
        } else {
            vp->epoch += *(uint64_t *)req->arg;
            vp->ticks++;
        }
        break;
    default:
        rc = -ENOTTY;
        break;
    }
    if (rc == 0) {
        vp->ticks += (dir == MVFS_IOC_NONE) ? 0 : 1;
    }
    mvfs_free(guard);
    mvfs_free(tx);
    return rc;
}
