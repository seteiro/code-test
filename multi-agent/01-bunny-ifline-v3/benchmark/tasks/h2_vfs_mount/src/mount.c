#include "mvfs_internal.h"

#include <string.h>

pthread_mutex_t mvfs_lock = PTHREAD_MUTEX_INITIALIZER;
_Thread_local int mvfs_last_error;
struct mvfs_runtime mvfs_rt;

int mvfs_errno(void)
{
    return mvfs_last_error;
}

static int mvfs_set_error(int error)
{
    mvfs_last_error = error;
    return error < 0 ? error : -error;
}

int mvfs_init(void)
{
    mvfs_mount_point *mp = NULL;
    mvfs_fd_table *table = NULL;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    if (mvfs_rt.initialized) {
        pthread_mutex_unlock(&mvfs_lock);
        return 0;
    }
    mp = mvfs_calloc(1, sizeof(*mp));
    if (mp == NULL) {
        rc = -ENOMEM;
        goto fail;
    }
    mp->flags = MVFS_MNT_NODEV;
    mp->devless = true;
    mp->attached = true;
    strcpy(mp->type, "tmpfs");
    rc = mvfs_backend_init(mp, NULL, "tmpfs");
    if (rc != 0) {
        goto fail;
    }
    rc = mvfs_table_alloc(16, &table);
    if (rc != 0) {
        goto fail;
    }
    mvfs_rt.root = mp;
    mvfs_rt.table = table;
    mvfs_rt.cwd = mp->root;
    mvfs_rt.next_ino = 1;
    mvfs_rt.initialized = true;
    if (mvfs_vnode_pin(mp->root) != 0) {
        mvfs_rt.initialized = false;
        mvfs_rt.root = NULL;
        mvfs_rt.table = NULL;
        mvfs_rt.cwd = NULL;
        rc = -EINVAL;
        goto fail;
    }
    mvfs_audit_record("init", "/");
    pthread_mutex_unlock(&mvfs_lock);
    return 0;

fail:
    if (table != NULL) {
        mvfs_table_free(table);
    }
    if (mp != NULL && mp->root != NULL) {
        mvfs_backend_destroy(mp->root);
        mvfs_vnode_release(mp->root);
    }
    mvfs_free(mp);
    pthread_mutex_unlock(&mvfs_lock);
    return mvfs_set_error(rc);
}

int mvfs_shutdown(void)
{
    mvfs_mount_point *mp;
    mvfs_fd_table *table;
    mvfs_vnode *root;

    pthread_mutex_lock(&mvfs_lock);
    if (!mvfs_rt.initialized) {
        pthread_mutex_unlock(&mvfs_lock);
        return 0;
    }
    mp = mvfs_rt.root;
    table = mvfs_rt.table;
    root = mp->root;
    if (table->count != 0 || mp->child_count != 0 || mp->pins != 1 ||
        root->child_first != NULL) {
        pthread_mutex_unlock(&mvfs_lock);
        return mvfs_set_error(EBUSY);
    }
    mvfs_vnode_unpin(mvfs_rt.cwd);
    mvfs_rt.cwd = NULL;
    mvfs_rt.table = NULL;
    mvfs_rt.root = NULL;
    mvfs_rt.initialized = false;
    mvfs_table_free(table);
    mvfs_backend_destroy(root);
    mvfs_vnode_release(root);
    mvfs_free(mp);
    mvfs_audit_record("shutdown", "/");
    pthread_mutex_unlock(&mvfs_lock);
    return 0;
}

mvfs_mount_point *mvfs_mount(const char *source, const char *type,
                             const char *target, uint32_t flags)
{
    mvfs_mount_point *mp = NULL;
    mvfs_vnode *target_vp = NULL;
    int rc = -EINVAL;

    pthread_mutex_lock(&mvfs_lock);
    if (!mvfs_rt.initialized) {
        goto fail;
    }
    if (type == NULL || target == NULL ||
        (strcmp(type, "tmpfs") != 0 && strcmp(type, "vclock") != 0)) {
        mvfs_set_error(EINVAL);
        goto fail;
    }
    if (strcmp(type, "tmpfs") == 0) {
        if (source != NULL && source[0] != '\0') {
            mvfs_set_error(EINVAL);
            goto fail;
        }
    } else if (source == NULL || strcmp(source, "vclock") != 0) {
        mvfs_set_error(EINVAL);
        goto fail;
    }
    rc = mvfs_resolve(mvfs_rt.cwd, target, true, &target_vp);
    if (rc != 0) {
        mvfs_set_error(-rc);
        goto fail;
    }
    if (target_vp->kind != MVFS_VNODE_DIR) {
        rc = -ENOTDIR;
        goto fail;
    }
    if (mvfs_mount_is_mountpoint(target_vp)) {
        rc = -EBUSY;
        goto fail;
    }
    mp = mvfs_calloc(1, sizeof(*mp));
    if (mp == NULL) {
        rc = -ENOMEM;
        goto fail;
    }
    mp->flags = flags;
    mp->devless = true;
    strncpy(mp->type, type, sizeof(mp->type) - 1);
    rc = mvfs_backend_init(mp, source, type);
    if (rc != 0) {
        goto fail;
    }
    {
        void *stamp = mvfs_malloc(16);
        if (stamp == NULL) {
            rc = -ENOMEM;
            goto fail;
        }
        mvfs_free(stamp);
    }
    rc = mvfs_attach_mount(mp, target_vp);
    if (rc != 0) {
        goto fail;
    }
    mvfs_vnode_unpin(target_vp);
    mvfs_audit_record("mount", target);
    pthread_mutex_unlock(&mvfs_lock);
    return mp;

fail:
    if (target_vp != NULL) {
        mvfs_vnode_unpin(target_vp);
    }
    if (mp != NULL) {
        if (mp->root != NULL && rc != -ENOMEM) {
            mvfs_backend_destroy(mp->root);
            mvfs_vnode_release(mp->root);
        }
        mvfs_free(mp);
    }
    if (rc == 0) {
        rc = -EINVAL;
    }
    mvfs_set_error(-rc);
    pthread_mutex_unlock(&mvfs_lock);
    return NULL;
}

int mvfs_attach_mount(mvfs_mount_point *mp, mvfs_vnode *target)
{
    mvfs_mount_point **tail;

    if (mp == NULL || target == NULL || target->kind != MVFS_VNODE_DIR ||
        mp->attached || mvfs_mount_is_mountpoint(target)) {
        return -EINVAL;
    }
    tail = &target->mount->child_first;
    while (*tail != NULL) {
        tail = &(*tail)->next;
    }
    *tail = mp;
    target->mount->child_count++;
    mp->parent = target->mount;
    mp->target = target;
    mp->attached = true;
    return 0;
}

void mvfs_detach_mount(mvfs_mount_point *mp)
{
    mvfs_mount_point **link;

    if (mp == NULL || mp->parent == NULL) {
        return;
    }
    link = &mp->parent->child_first;
    while (*link != NULL && *link != mp) {
        link = &(*link)->next;
    }
    if (*link == mp) {
        *link = mp->next;
        mp->parent->child_count--;
    }
    mp->next = NULL;
    mp->parent = NULL;
    mp->target = NULL;
    mp->attached = false;
}

int mvfs_umount(mvfs_mount_point *mp)
{
    mvfs_vnode *root;
    int rc = 0;

    pthread_mutex_lock(&mvfs_lock);
    if (!mvfs_rt.initialized || mp == NULL || mp == mvfs_rt.root ||
        !mp->attached || mp->root == NULL) {
        rc = -EINVAL;
        goto out;
    }
    root = mp->root;
    mvfs_detach_mount(mp);
    mvfs_backend_destroy(root);
    mvfs_vnode_release(root);
    mvfs_free(mp);
    mvfs_audit_record("umount", "/");
out:
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

size_t mvfs_mount_pins(const mvfs_mount_point *mp)
{
    size_t pins;

    pthread_mutex_lock(&mvfs_lock);
    pins = mp != NULL && mp->attached ? mp->pins : SIZE_MAX;
    pthread_mutex_unlock(&mvfs_lock);
    return pins;
}

size_t mvfs_mount_children(const mvfs_mount_point *mp)
{
    size_t count;

    pthread_mutex_lock(&mvfs_lock);
    count = mp != NULL && mp->attached ? mp->child_count : SIZE_MAX;
    pthread_mutex_unlock(&mvfs_lock);
    return count;
}

int mvfs_mount_is_devless(const mvfs_mount_point *mp)
{
    bool devless;

    pthread_mutex_lock(&mvfs_lock);
    devless = mp != NULL && mp->devless;
    pthread_mutex_unlock(&mvfs_lock);
    return devless;
}

int mvfs_chdir(const char *path)
{
    mvfs_vnode *vp = NULL;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_resolve(mvfs_rt.cwd, path, true, &vp);
    if (rc == 0 && vp->kind != MVFS_VNODE_DIR) {
        rc = -ENOTDIR;
    }
    if (rc == 0) {
        mvfs_vnode_unpin(mvfs_rt.cwd);
        mvfs_rt.cwd = vp;
        mvfs_audit_record("chdir", path);
    } else if (vp != NULL) {
        mvfs_vnode_unpin(vp);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

int mvfs_getcwd(char *buf, size_t len)
{
    mvfs_vnode *vp;
    char reverse[MVFS_PATH_CAP];
    size_t used = 0;
    size_t needed;

    if (buf == NULL || len == 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&mvfs_lock);
    vp = mvfs_rt.cwd;
    while (vp != NULL && vp != mvfs_rt.root->root) {
        mvfs_vnode *component_vp = vp;
        size_t name_len;
        if (vp->parent == NULL && vp->mount != NULL &&
            vp->mount->target != NULL) {
            component_vp = vp->mount->target;
        }
        name_len = strlen(component_vp->name);
        if (used + name_len + 2 > sizeof(reverse)) {
            pthread_mutex_unlock(&mvfs_lock);
            return -ENAMETOOLONG;
        }
        reverse[used++] = '/';
        memcpy(reverse + used, component_vp->name, name_len);
        used += name_len;
        reverse[used] = '\0';
        vp = component_vp->parent;
    }
    reverse[used] = '\0';
    needed = used + 2;
    if (len < needed) {
        pthread_mutex_unlock(&mvfs_lock);
        return -ENOSPC;
    }
    if (used == 0) {
        buf[0] = '/';
        buf[1] = '\0';
    } else {
        size_t out_pos = 1;
        size_t pos = used;
        buf[0] = '/';
        while (pos != 0) {
            size_t start = pos - 1;
            size_t part_len;
            while (start != 0 && reverse[start - 1] != '/') {
                start--;
            }
            if (reverse[start] == '/') {
                start++;
            }
            part_len = pos - start;
            memcpy(buf + out_pos, reverse + start, part_len);
            out_pos += part_len;
            pos = start > 0 ? start - 1 : 0;
            if (pos != 0) {
                buf[out_pos++] = '/';
            }
        }
        buf[out_pos] = '\0';
    }
    pthread_mutex_unlock(&mvfs_lock);
    return 0;
}
