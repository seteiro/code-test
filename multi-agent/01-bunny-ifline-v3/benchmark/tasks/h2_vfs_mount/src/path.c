#include "mvfs_internal.h"

#include <string.h>

static mvfs_vnode *mvfs_find_child(mvfs_vnode *parent, const char *name)
{
    mvfs_vnode *vp = mvfs_dentry_get(parent, name);

    if (vp != NULL) {
        return vp;
    }
    for (vp = parent->child_first; vp != NULL; vp = vp->next) {
        if (strcmp(vp->name, name) == 0) {
            mvfs_dentry_put(parent, name, vp);
            return vp;
        }
    }
    return NULL;
}

int mvfs_resolve(mvfs_vnode *cwd, const char *path, bool follow_final,
                 mvfs_vnode **result)
{
    char pending[MVFS_PATH_CAP];
    char *cursor;
    mvfs_vnode *current;
    unsigned int links = 0;

    if (path == NULL || result == NULL || !mvfs_rt.initialized) {
        return -EINVAL;
    }
    if (strlen(path) >= sizeof(pending)) {
        return -ENAMETOOLONG;
    }
    strcpy(pending, path);
    cursor = pending;
    current = path[0] == '/' ? mvfs_rt.root->root : cwd;
    if (current == NULL) {
        return -EINVAL;
    }
    if (mvfs_vnode_pin(current) != 0) {
        return -EINVAL;
    }
    while (*cursor != '\0') {
        char *component = cursor;
        char *rest;
        size_t component_len;
        bool final;

        while (*component == '/') {
            component++;
        }
        if (*component == '\0') {
            break;
        }
        rest = component;
        while (*rest != '\0' && *rest != '/') {
            rest++;
        }
        final = *rest == '\0';
        if (*rest != '\0') {
            *rest = '\0';
            rest++;
        }
        cursor = rest;
        component_len = strlen(component);
        if (component_len >= MVFS_NAME_CAP) {
            mvfs_vnode_unpin(current);
            return -ENAMETOOLONG;
        }
        if (strcmp(component, ".") == 0) {
            continue;
        }
        if (strcmp(component, "..") == 0) {
            mvfs_vnode *next = current->parent;
            if (next == NULL) {
                next = current;
            }
            if (mvfs_vnode_pin(next) != 0) {
                mvfs_vnode_unpin(current);
                return -EINVAL;
            }
            mvfs_vnode_unpin(current);
            current = next;
            continue;
        }
        {
            mvfs_vnode *direct = mvfs_find_child(current, component);
            mvfs_vnode *child;
            mvfs_vnode *covered;
            bool is_mountpoint = false;

            if (current->kind != MVFS_VNODE_DIR) {
                mvfs_vnode_unpin(current);
                return -ENOTDIR;
            }
            if (direct == NULL) {
                mvfs_vnode_unpin(current);
                return -ENOENT;
            }
            is_mountpoint = mvfs_mount_is_mountpoint(direct);
            child = direct;
            covered = direct;
            if (mvfs_vnode_pin(child) != 0) {
                mvfs_vnode_unpin(current);
                return -EINVAL;
            }
            if (is_mountpoint) {
                mvfs_mount_point *mp = current->mount->child_first;
                while (mp != NULL && mp->target != direct) {
                    mp = mp->next;
                }
                if (mp == NULL) {
                    mvfs_vnode_unpin(child);
                    mvfs_vnode_unpin(current);
                    return -ENOENT;
                }
                child = mp->root;
                if (mvfs_vnode_pin(child) != 0) {
                    mvfs_vnode_unpin(covered);
                    mvfs_vnode_unpin(current);
                    return -EINVAL;
                }
                mvfs_vnode_unpin(covered);
            }
            if (child->kind == MVFS_VNODE_LNK && (!final || follow_final)) {
                if (*rest == '\0') {
                    mvfs_vnode *resolved = NULL;
                    mvfs_vnode *base = child->link[0] == '/' ?
                                       mvfs_rt.root->root : current;
                    int rc = mvfs_resolve(base, child->link, follow_final,
                                          &resolved);
                    mvfs_vnode_unpin(child);
                    mvfs_vnode_unpin(current);
                    if (rc == 0) {
                        *result = resolved;
                    }
                    return rc;
                }
                size_t target_len = child->link_len;
                size_t rest_len = strlen(rest);
                char replacement[MVFS_PATH_CAP];

                links++;
                if (links > MVFS_LINK_LIMIT) {
                    mvfs_vnode_unpin(child);
                    mvfs_vnode_unpin(current);
                    return -ELOOP;
                }
                if (target_len + rest_len + 2 > sizeof(replacement)) {
                    mvfs_vnode_unpin(child);
                    mvfs_vnode_unpin(current);
                    return -ENAMETOOLONG;
                }
                memcpy(replacement, child->link, target_len);
                replacement[target_len] = '\0';
                if (rest_len != 0) {
                    replacement[target_len] = '/';
                    memcpy(replacement + target_len + 1, rest, rest_len + 1);
                }
                if (child->link[0] == '/') {
                    mvfs_vnode *root = mvfs_rt.root->root;
                    if (mvfs_vnode_pin(root) != 0) {
                        mvfs_vnode_unpin(child);
                        mvfs_vnode_unpin(current);
                        return -EINVAL;
                    }
                    mvfs_vnode_unpin(current);
                    current = root;
                }
                mvfs_vnode_unpin(child);
                strcpy(pending, replacement);
                cursor = pending;
                continue;
            }
            mvfs_vnode_unpin(current);
            current = child;
            if (final) {
                *result = current;
                return 0;
            }
        }
    }
    *result = current;
    return 0;
}

int mvfs_resolve_parent(mvfs_vnode *cwd, const char *path,
                        mvfs_vnode **parent, char *name, size_t namecap)
{
    char copy[MVFS_PATH_CAP];
    char *slash;
    char *component;
    size_t len;
    int rc;

    if (path == NULL || parent == NULL || name == NULL || namecap == 0) {
        return -EINVAL;
    }
    len = strlen(path);
    if (len == 0 || len >= sizeof(copy)) {
        return len == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    strcpy(copy, path);
    while (len > 1 && copy[len - 1] == '/') {
        copy[--len] = '\0';
    }
    slash = strrchr(copy, '/');
    if (slash == NULL) {
        component = copy;
    } else {
        component = slash + 1;
    }
    if (component[0] == '\0' || strcmp(component, ".") == 0 ||
        strcmp(component, "..") == 0 || strlen(component) >= MVFS_NAME_CAP ||
        strlen(component) >= namecap) {
        return -EINVAL;
    }
    strcpy(name, component);
    if (slash == NULL) {
        strcpy(copy, ".");
    } else if (slash == copy) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    rc = mvfs_resolve(cwd, copy, true, parent);
    if (rc != 0) {
        return rc;
    }
    if ((*parent)->kind != MVFS_VNODE_DIR) {
        mvfs_vnode_unpin(*parent);
        *parent = NULL;
        return -ENOTDIR;
    }
    return 0;
}

mvfs_vnode *mvfs_lookup(const char *path)
{
    mvfs_vnode *vp = NULL;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_resolve(mvfs_rt.cwd, path, true, &vp);
    if (rc != 0) {
        mvfs_last_error = -rc;
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc == 0 ? vp : NULL;
}

void mvfs_vnode_put(mvfs_vnode *vp)
{
    if (vp == NULL) {
        return;
    }
    pthread_mutex_lock(&mvfs_lock);
    mvfs_vnode_unpin(vp);
    pthread_mutex_unlock(&mvfs_lock);
}

size_t mvfs_vnode_pins(const mvfs_vnode *vp)
{
    size_t pins;

    pthread_mutex_lock(&mvfs_lock);
    pins = vp != NULL ? vp->pins : SIZE_MAX;
    pthread_mutex_unlock(&mvfs_lock);
    return pins;
}

int mvfs_mkdir(const char *path, uint32_t mode)
{
    mvfs_vnode *parent = NULL;
    mvfs_vnode *vp = NULL;
    char name[MVFS_NAME_CAP];
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_resolve_parent(mvfs_rt.cwd, path, &parent, name, sizeof(name));
    if (rc != 0) {
        goto out;
    }
    if (mvfs_find_child(parent, name) != NULL) {
        rc = -EEXIST;
        goto out;
    }
    rc = mvfs_perm_check(parent, 2, true);
    if (rc != 0) {
        goto out;
    }
    vp = mvfs_vnode_alloc(MVFS_VNODE_DIR, mode & 0777, name, parent->mount);
    if (vp == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    rc = mvfs_vnode_link(parent, vp);
    if (rc != 0) {
        mvfs_vnode_release(vp);
    } else {
        mvfs_audit_record("mkdir", path);
    }
out:
    if (parent != NULL) {
        mvfs_vnode_unpin(parent);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

int mvfs_symlink(const char *target, const char *linkpath)
{
    mvfs_vnode *parent = NULL;
    mvfs_vnode *vp = NULL;
    char name[MVFS_NAME_CAP];
    size_t target_len;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    if (target == NULL || target[0] == '\0') {
        rc = -EINVAL;
        goto out;
    }
    target_len = strlen(target);
    if (target_len >= MVFS_PATH_CAP) {
        rc = -ENAMETOOLONG;
        goto out;
    }
    rc = mvfs_resolve_parent(mvfs_rt.cwd, linkpath, &parent, name, sizeof(name));
    if (rc != 0) {
        goto out;
    }
    if (mvfs_find_child(parent, name) != NULL) {
        rc = -EEXIST;
        goto out;
    }
    rc = mvfs_perm_check(parent, 2, true);
    if (rc != 0) {
        goto out;
    }
    vp = mvfs_vnode_alloc(MVFS_VNODE_LNK, 0777, name, parent->mount);
    if (vp == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    vp->link = mvfs_malloc(target_len + 1);
    if (vp->link == NULL) {
        mvfs_vnode_release(vp);
        rc = -ENOMEM;
        goto out;
    }
    memcpy(vp->link, target, target_len + 1);
    vp->link_len = target_len;
    rc = mvfs_vnode_link(parent, vp);
    if (rc != 0) {
        mvfs_vnode_release(vp);
    } else {
        mvfs_audit_record("symlink", linkpath);
    }
out:
    if (parent != NULL) {
        mvfs_vnode_unpin(parent);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

ssize_t mvfs_readlink(const char *path, char *buf, size_t len)
{
    mvfs_vnode *vp = NULL;
    size_t amount;
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_resolve(mvfs_rt.cwd, path, false, &vp);
    if (rc != 0) {
        goto out;
    }
    if (vp->kind != MVFS_VNODE_LNK) {
        rc = -EINVAL;
        goto out;
    }
    amount = vp->link_len < len ? vp->link_len : len;
    rc = mvfs_copy_to_user(buf, vp->link, amount);
    if (rc == 0) {
        rc = (ssize_t)amount;
    }
out:
    if (vp != NULL) {
        mvfs_vnode_unpin(vp);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

static int mvfs_remove_entry(const char *path, bool directory)
{
    mvfs_vnode *parent = NULL;
    mvfs_vnode *vp = NULL;
    char name[MVFS_NAME_CAP];
    int rc;

    pthread_mutex_lock(&mvfs_lock);
    rc = mvfs_resolve_parent(mvfs_rt.cwd, path, &parent, name, sizeof(name));
    if (rc != 0) {
        goto out;
    }
    vp = mvfs_find_child(parent, name);
    if (vp == NULL) {
        rc = -ENOENT;
        goto out;
    }
    if (directory != (vp->kind == MVFS_VNODE_DIR)) {
        rc = directory ? -ENOTDIR : -EISDIR;
        goto out;
    }
    rc = mvfs_perm_check(parent, 2, true);
    if (rc != 0) {
        goto out;
    }
    rc = mvfs_vnode_unlink(vp);
    if (rc == 0) {
        mvfs_audit_record(directory ? "rmdir" : "unlink", path);
    }
out:
    if (parent != NULL) {
        mvfs_vnode_unpin(parent);
    }
    pthread_mutex_unlock(&mvfs_lock);
    return rc;
}

int mvfs_unlink(const char *path)
{
    return mvfs_remove_entry(path, false);
}

int mvfs_rmdir(const char *path)
{
    return mvfs_remove_entry(path, true);
}
