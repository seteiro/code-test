#ifndef MVFS_ABI_H
#define MVFS_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MVFS_PATH_CAP 1024u
#define MVFS_NAME_CAP 64u
#define MVFS_LINK_LIMIT 40u

#define MVFS_O_RDONLY 0x0000
#define MVFS_O_WRONLY 0x0001
#define MVFS_O_RDWR   0x0002
#define MVFS_O_ACCMODE 0x0003
#define MVFS_O_CREAT  0x0200
#define MVFS_O_TRUNC  0x0400
#define MVFS_O_APPEND 0x0800
#define MVFS_O_DIRECTORY 0x0010

#define MVFS_MNT_READONLY 0x0001u
#define MVFS_MNT_NODEV    0x0002u

#define MVFS_S_IFMT  0170000u
#define MVFS_S_IFREG 0100000u
#define MVFS_S_IFDIR 0040000u
#define MVFS_S_IFLNK 0120000u
#define MVFS_S_IFCHR 0020000u

#define MVFS_IOC_NRBITS 8
#define MVFS_IOC_TYPEBITS 8
#define MVFS_IOC_SIZEBITS 14
#define MVFS_IOC_DIRBITS 2
#define MVFS_IOC_NRSHIFT 0
#define MVFS_IOC_TYPESHIFT 8
#define MVFS_IOC_SIZESHIFT 16
#define MVFS_IOC_DIRSHIFT 30
#define MVFS_IOC_NONE 0u
#define MVFS_IOC_WRITE 1u
#define MVFS_IOC_READ 2u
#define MVFS_IOC_RW 3u
#define MVFS_IOC(dir_, type_, nr_, size_) \
    (((uint32_t)(dir_) << MVFS_IOC_DIRSHIFT) | \
     ((uint32_t)(size_) << MVFS_IOC_SIZESHIFT) | \
     ((uint32_t)(type_) << MVFS_IOC_TYPESHIFT) | \
     ((uint32_t)(nr_) << MVFS_IOC_NRSHIFT))
#define MVFS_IOC_DIR(cmd_) (((uint32_t)(cmd_) >> MVFS_IOC_DIRSHIFT) & 3u)
#define MVFS_IOC_SIZE(cmd_) (((uint32_t)(cmd_) >> MVFS_IOC_SIZESHIFT) & 0x3fffu)

#define MVFS_VCLOCK_GET_EPOCH MVFS_IOC(MVFS_IOC_READ, 'k', 1, sizeof(uint64_t))
#define MVFS_VCLOCK_SET_EPOCH MVFS_IOC(MVFS_IOC_WRITE, 'k', 2, sizeof(uint64_t))
#define MVFS_VCLOCK_GET_INFO  MVFS_IOC(MVFS_IOC_READ, 'k', 3, 24u)
#define MVFS_VCLOCK_ECHO      MVFS_IOC(MVFS_IOC_RW, 'k', 4, 16u)
#define MVFS_VCLOCK_ADVANCE   MVFS_IOC(MVFS_IOC_WRITE, 'k', 5, sizeof(uint64_t))

typedef struct mvfs_fd_table mvfs_fd_table;
typedef struct mvfs_open_file mvfs_open_file;
typedef struct mvfs_vnode mvfs_vnode;
typedef struct mvfs_mount_point mvfs_mount_point;

struct mvfs_stat {
    uint64_t ino;
    uint64_t size;
    uint32_t mode;
    uint32_t nlink;
    int64_t mtime;
    uint32_t reserved_[2];
};

struct mvfs_vclock_info {
    uint64_t epoch;
    uint64_t ticks;
    uint32_t echo_capacity;
    uint32_t reserved;
};

struct mvfs_ioctl_request {
    uint32_t cmd;
    void *arg;
};

int mvfs_init(void);
int mvfs_shutdown(void);
int mvfs_errno(void);

mvfs_mount_point *mvfs_mount(const char *source, const char *type,
                             const char *target, uint32_t flags);
int mvfs_umount(mvfs_mount_point *mp);
size_t mvfs_mount_pins(const mvfs_mount_point *mp);
size_t mvfs_mount_children(const mvfs_mount_point *mp);
int mvfs_mount_is_devless(const mvfs_mount_point *mp);

int mvfs_open(const char *path, int flags, uint32_t mode);
int mvfs_openat(int fd, const char *path, int flags, uint32_t mode);
int mvfs_close(int fd);
int mvfs_dup(int fd);
ssize_t mvfs_read(int fd, void *buf, size_t len);
ssize_t mvfs_write(int fd, const void *buf, size_t len);
off_t mvfs_lseek(int fd, off_t off, int whence);
int mvfs_fstat(int fd, struct mvfs_stat *st);
int mvfs_ioctl(int fd, const struct mvfs_ioctl_request *req);

int mvfs_mkdir(const char *path, uint32_t mode);
int mvfs_symlink(const char *target, const char *linkpath);
ssize_t mvfs_readlink(const char *path, char *buf, size_t len);
int mvfs_unlink(const char *path);
int mvfs_rmdir(const char *path);
int mvfs_rename(const char *oldpath, const char *newpath);
int mvfs_stat(const char *path, struct mvfs_stat *st);
int mvfs_chdir(const char *path);
int mvfs_getcwd(char *buf, size_t len);

mvfs_vnode *mvfs_lookup(const char *path);
void mvfs_vnode_put(mvfs_vnode *vp);
size_t mvfs_vnode_pins(const mvfs_vnode *vp);

int mvfs_path_norm(char *out, size_t cap, const char *in);
int mvfs_format_mode(char *out, size_t cap, uint32_t mode);
int mvfs_copy_from_user(void *dst, const void *src, size_t len);
int mvfs_copy_to_user(void *dst, const void *src, size_t len);

#ifdef __cplusplus
}
#endif
#endif
