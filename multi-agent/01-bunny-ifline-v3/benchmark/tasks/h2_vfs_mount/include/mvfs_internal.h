#ifndef MVFS_INTERNAL_H
#define MVFS_INTERNAL_H

#include "mvfs_abi.h"
#include "mvfs_alloc.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum mvfs_vnode_kind {
    MVFS_VNODE_REG = 1,
    MVFS_VNODE_DIR,
    MVFS_VNODE_LNK,
    MVFS_VNODE_CHR
};

struct mvfs_vnode {
    uint64_t ino;
    enum mvfs_vnode_kind kind;
    uint32_t mode;
    size_t refs;
    size_t pins;
    mvfs_vnode *parent;
    mvfs_vnode *child_first;
    mvfs_vnode *next;
    char name[MVFS_NAME_CAP];
    char *link;
    size_t link_len;
    unsigned char *data;
    size_t size;
    size_t capacity;
    uint64_t epoch;
    uint64_t ticks;
    mvfs_mount_point *mount;
};

struct mvfs_mount_point {
    mvfs_vnode *root;
    mvfs_vnode *target;
    mvfs_mount_point *parent;
    mvfs_mount_point *child_first;
    mvfs_mount_point *next;
    size_t child_count;
    size_t pins;
    uint32_t flags;
    bool attached;
    bool devless;
    char type[16];
};

struct mvfs_open_file {
    size_t refs;
    int flags;
    mvfs_vnode *vp;
    off_t offset;
};

struct mvfs_fd_table {
    mvfs_open_file **slots;
    size_t capacity;
    size_t count;
};

struct mvfs_runtime {
    bool initialized;
    mvfs_mount_point *root;
    mvfs_fd_table *table;
    mvfs_vnode *cwd;
    uint64_t next_ino;
};

extern pthread_mutex_t mvfs_lock;
extern struct mvfs_runtime mvfs_rt;
extern _Thread_local int mvfs_last_error;

void mvfs_audit_record(const char *op, const char *path);
void mvfs_dentry_invalidate(void);
mvfs_vnode *mvfs_dentry_get(mvfs_vnode *parent, const char *name);
void mvfs_dentry_put(mvfs_vnode *parent, const char *name, mvfs_vnode *vp);

mvfs_vnode *mvfs_vnode_alloc(enum mvfs_vnode_kind kind, uint32_t mode,
                             const char *name, mvfs_mount_point *mp);
int mvfs_vnode_link(mvfs_vnode *parent, mvfs_vnode *child);
int mvfs_vnode_unlink(mvfs_vnode *vp);
void mvfs_vnode_release(mvfs_vnode *vp);
int mvfs_vnode_pin(mvfs_vnode *vp);
void mvfs_vnode_unpin(mvfs_vnode *vp);

int mvfs_resolve(mvfs_vnode *cwd, const char *path, bool follow_final,
                 mvfs_vnode **result);
int mvfs_resolve_parent(mvfs_vnode *cwd, const char *path,
                        mvfs_vnode **parent, char *name, size_t namecap);
bool mvfs_mount_is_mountpoint(const mvfs_vnode *vp);
int mvfs_attach_mount(mvfs_mount_point *mp, mvfs_vnode *target);
void mvfs_detach_mount(mvfs_mount_point *mp);

mvfs_open_file *mvfs_open_file_alloc(int flags, mvfs_vnode *vp);
void mvfs_open_file_drop(mvfs_open_file *of);
int mvfs_table_alloc(size_t capacity, mvfs_fd_table **out);
void mvfs_table_free(mvfs_fd_table *table);
mvfs_open_file *mvfs_table_get(mvfs_fd_table *table, int fd);
int mvfs_table_insert(mvfs_fd_table *table, mvfs_open_file *of, int *fd_out);
int mvfs_table_remove(mvfs_fd_table *table, int fd, mvfs_open_file **out);

int mvfs_backend_init(mvfs_mount_point *mp, const char *source, const char *type);
void mvfs_backend_destroy(mvfs_vnode *root);
ssize_t mvfs_vnode_read_locked(mvfs_vnode *vp, off_t *offset, void *buf,
                               size_t len, bool from_user);
ssize_t mvfs_vnode_write_locked(mvfs_vnode *vp, off_t *offset,
                                const void *buf, size_t len, bool to_user);
int mvfs_vnode_truncate_locked(mvfs_vnode *vp, uint64_t len);
int mvfs_vnode_ioctl_locked(mvfs_vnode *vp,
                            const struct mvfs_ioctl_request *req);

int mvfs_perm_check(mvfs_vnode *vp, uint32_t mode, bool write);
int mvfs_user_range_ok(const void *ptr, size_t len, size_t alignment);

#endif
