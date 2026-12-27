#include "mvfs_abi.h"
#include "mvfs_alloc.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "probe line %d: %s\n", __LINE__, #expr); \
        return 1; \
    } \
} while (0)

static int test_lifecycle(void)
{
    struct mvfs_alloc_stats stats;
    int fd;

    fd = mvfs_open("/life", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_write(fd, "a", 1) == 1);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_unlink("/life") == 0);
    REQUIRE(mvfs_shutdown() == 0);
    mvfs_alloc_get_stats(&stats);
    REQUIRE(stats.allocated == stats.freed);
    REQUIRE(stats.live_blocks == 0 && stats.live_bytes == 0);
    return 0;
}

static int test_tmpfs(void)
{
    mvfs_mount_point *mp;
    struct mvfs_stat st;
    char buf[16] = {0};
    int fd;
    int dupfd;

    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL && mvfs_mount_is_devless(mp));
    fd = mvfs_open("/m/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_write(fd, "abc", 3) == 3);
    REQUIRE(mvfs_lseek(fd, 0, 0) == 0);
    REQUIRE(mvfs_read(fd, buf, sizeof(buf)) == 3);
    REQUIRE(memcmp(buf, "abc", 3) == 0);
    REQUIRE(mvfs_fstat(fd, &st) == 0 && st.size == 3);
    REQUIRE((st.mode & MVFS_S_IFMT) == MVFS_S_IFREG);
    dupfd = mvfs_dup(fd);
    REQUIRE(dupfd >= 0);
    REQUIRE(mvfs_close(dupfd) == 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_unlink("/m/f") == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_fd_table(void)
{
    int dirfd;
    int fd;
    int dupfd;
    char buf[8] = {0};

    REQUIRE(mvfs_mkdir("/d", 0755) == 0);
    dirfd = mvfs_open("/d", MVFS_O_RDONLY | MVFS_O_DIRECTORY, 0);
    REQUIRE(dirfd >= 0);
    fd = mvfs_openat(dirfd, "x", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_write(fd, "xy", 2) == 2);
    REQUIRE(mvfs_close(fd) == 0);
    fd = mvfs_openat(dirfd, "x", MVFS_O_RDONLY, 0);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_read(fd, buf, sizeof(buf)) == 2);
    REQUIRE(memcmp(buf, "xy", 2) == 0);
    dupfd = mvfs_dup(fd);
    REQUIRE(dupfd >= 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_close(dupfd) == 0);
    REQUIRE(mvfs_close(dirfd) == 0);
    REQUIRE(mvfs_unlink("/d/x") == 0);
    REQUIRE(mvfs_rmdir("/d") == 0);
    REQUIRE(mvfs_close(-1) == -EBADF);
    return 0;
}

static int test_links(void)
{
    struct mvfs_stat st;
    char target[32] = {0};
    char norm[64];
    char mode[16];

    REQUIRE(mvfs_mkdir("/d", 0755) == 0);
    REQUIRE(mvfs_mkdir("/d/t", 0755) == 0);
    REQUIRE(mvfs_symlink("t", "/d/l") == 0);
    REQUIRE(mvfs_symlink("/d/l", "/a") == 0);
    REQUIRE(mvfs_stat("/a", &st) == 0);
    REQUIRE((st.mode & MVFS_S_IFMT) == MVFS_S_IFDIR);
    REQUIRE(mvfs_readlink("/d/l", target, sizeof(target)) == 1);
    REQUIRE(target[0] == 't');
    REQUIRE(mvfs_path_norm(norm, sizeof(norm), "/a//b/../c/") == 0);
    REQUIRE(strcmp(norm, "/a/c") == 0);
    REQUIRE(mvfs_format_mode(mode, sizeof(mode), MVFS_S_IFDIR | 0755) == 0);
    REQUIRE(mode[0] == 'd' && mode[9] == 'x');
    REQUIRE(mvfs_unlink("/a") == 0);
    REQUIRE(mvfs_unlink("/d/l") == 0);
    REQUIRE(mvfs_rmdir("/d/t") == 0);
    REQUIRE(mvfs_rmdir("/d") == 0);
    return 0;
}

static int test_clock_legal(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    struct mvfs_vclock_info info;
    uint64_t value = 100;
    unsigned char echo[16];
    unsigned char guard[40];
    int fd;
    int i;

    REQUIRE(mvfs_mkdir("/clock", 0755) == 0);
    mp = mvfs_mount("vclock", "vclock", "/clock", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/clock", MVFS_O_RDWR, 0);
    REQUIRE(fd >= 0);
    req.arg = &value;
    req.cmd = MVFS_VCLOCK_SET_EPOCH;
    REQUIRE(mvfs_ioctl(fd, &req) == 0);
    value = 0;
    req.cmd = MVFS_VCLOCK_GET_EPOCH;
    REQUIRE(mvfs_ioctl(fd, &req) == 0 && value == 100);
    value = 25;
    req.cmd = MVFS_VCLOCK_ADVANCE;
    REQUIRE(mvfs_ioctl(fd, &req) == 0);
    memset(guard, 0xa5, sizeof(guard));
    for (i = 0; i < 16; i++) {
        echo[i] = (unsigned char)i;
    }
    req.cmd = MVFS_VCLOCK_ECHO;
    req.arg = echo;
    REQUIRE(mvfs_ioctl(fd, &req) == 0);
    for (i = 0; i < 16; i++) {
        REQUIRE(echo[i] == (unsigned char)i);
    }
    memset(guard, 0xa5, sizeof(guard));
    req.cmd = MVFS_VCLOCK_GET_INFO;
    req.arg = guard + 8;
    REQUIRE(mvfs_ioctl(fd, &req) == 0);
    memcpy(&info, guard + 8, sizeof(info));
    REQUIRE(info.epoch == 125 && info.echo_capacity == 64);
    for (i = 0; i < 8; i++) {
        REQUIRE(guard[i] == 0xa5 && guard[32 + i] == 0xa5);
    }
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/clock") == 0);
    return 0;
}

static int test_helpers(void)
{
    unsigned char src[4] = {1, 2, 3, 4};
    unsigned char dst[4] = {0};

    REQUIRE(mvfs_mkdir("/h", 0755) == 0);
    REQUIRE(mvfs_copy_from_user(dst, src, sizeof(dst)) == 0);
    REQUIRE(memcmp(dst, src, sizeof(dst)) == 0);
    REQUIRE(mvfs_copy_to_user(dst, src, sizeof(dst)) == 0);
    REQUIRE(mvfs_copy_from_user(dst, NULL, 1) == -EFAULT);
    REQUIRE(mvfs_copy_to_user(NULL, src, 1) == -EFAULT);
    REQUIRE(mvfs_rmdir("/h") == 0);
    return 0;
}

static int test_unmount_open_file(void)
{
    mvfs_mount_point *mp;
    int fd;

    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/m/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_umount(mp) == -EBUSY);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_unlink("/m/f") == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_unmount_open_dir(void)
{
    mvfs_mount_point *mp;
    int fd;

    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/m", MVFS_O_RDONLY | MVFS_O_DIRECTORY, 0);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_umount(mp) == -EBUSY);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_unmount_nested(void)
{
    mvfs_mount_point *outer;
    mvfs_mount_point *inner;

    REQUIRE(mvfs_mkdir("/o", 0755) == 0);
    outer = mvfs_mount(NULL, "tmpfs", "/o", MVFS_MNT_NODEV);
    REQUIRE(outer != NULL);
    REQUIRE(mvfs_mkdir("/o/i", 0755) == 0);
    inner = mvfs_mount(NULL, "tmpfs", "/o/i", MVFS_MNT_NODEV);
    REQUIRE(inner != NULL);
    REQUIRE(mvfs_mount_children(outer) == 1);
    REQUIRE(mvfs_umount(outer) == -EBUSY);
    REQUIRE(mvfs_umount(inner) == 0);
    REQUIRE(mvfs_umount(outer) == 0);
    REQUIRE(mvfs_rmdir("/o") == 0);
    return 0;
}

static int test_unmount_cwd(void)
{
    mvfs_mount_point *mp;
    char cwd[64];

    REQUIRE(mvfs_mkdir("/o", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/o", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    REQUIRE(mvfs_chdir("/o") == 0);
    REQUIRE(mvfs_umount(mp) == -EBUSY);
    REQUIRE(mvfs_getcwd(cwd, sizeof(cwd)) == 0);
    REQUIRE(strcmp(cwd, "/o") == 0);
    REQUIRE(mvfs_chdir("/") == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/o") == 0);
    return 0;
}

static int test_unmount_released(void)
{
    mvfs_mount_point *mp;
    mvfs_vnode *vp;
    int fd;

    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    vp = mvfs_lookup("/m");
    REQUIRE(vp != NULL && mvfs_vnode_pins(vp) == 1);
    REQUIRE(mvfs_umount(mp) == -EBUSY);
    mvfs_vnode_put(vp);
    fd = mvfs_open("/m", MVFS_O_RDONLY | MVFS_O_DIRECTORY, 0);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_mount_pins(mp) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_clock_null(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    int fd;

    REQUIRE(mvfs_mkdir("/c", 0755) == 0);
    mp = mvfs_mount("vclock", "vclock", "/c", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/c", MVFS_O_RDWR, 0);
    REQUIRE(fd >= 0);
    req.arg = NULL;
    req.cmd = MVFS_VCLOCK_GET_EPOCH;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    req.cmd = MVFS_VCLOCK_SET_EPOCH;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    req.cmd = MVFS_VCLOCK_GET_INFO;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    req.cmd = MVFS_VCLOCK_ECHO;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/c") == 0);
    return 0;
}

static int test_clock_alignment(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    unsigned char area[32];
    int fd;

    REQUIRE(mvfs_mkdir("/c", 0755) == 0);
    mp = mvfs_mount("vclock", "vclock", "/c", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/c", MVFS_O_RDWR, 0);
    REQUIRE(fd >= 0);
    req.cmd = MVFS_VCLOCK_GET_EPOCH;
    req.arg = area + 1;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    req.cmd = MVFS_VCLOCK_ECHO;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    req.cmd = MVFS_VCLOCK_SET_EPOCH;
    REQUIRE(mvfs_ioctl(fd, &req) == -EFAULT);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/c") == 0);
    return 0;
}

static int test_clock_oversized(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    uint64_t value = 7;
    int fd;

    REQUIRE(mvfs_mkdir("/c", 0755) == 0);
    mp = mvfs_mount("vclock", "vclock", "/c", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/c", MVFS_O_RDWR, 0);
    REQUIRE(fd >= 0);
    req.arg = &value;
    req.cmd = MVFS_IOC(MVFS_IOC_READ, 'k', 1, 4096);
    REQUIRE(mvfs_ioctl(fd, &req) < 0);
    REQUIRE(value == 7);
    req.cmd = MVFS_IOC(MVFS_IOC_RW, 'k', 4, 0x3fff);
    REQUIRE(mvfs_ioctl(fd, &req) < 0);
    req.cmd = MVFS_VCLOCK_GET_EPOCH;
    REQUIRE(mvfs_ioctl(fd, &req) == 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/c") == 0);
    return 0;
}

static int test_clock_lengths(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    unsigned char buf[24];
    int fd;

    REQUIRE(mvfs_mkdir("/c", 0755) == 0);
    mp = mvfs_mount("vclock", "vclock", "/c", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/c", MVFS_O_RDWR, 0);
    REQUIRE(fd >= 0);
    memset(buf, 0x6c, sizeof(buf));
    req.arg = buf;
    req.cmd = MVFS_IOC(MVFS_IOC_READ, 'k', 1, 16);
    REQUIRE(mvfs_ioctl(fd, &req) < 0);
    req.cmd = MVFS_IOC(MVFS_IOC_READ, 'k', 3, 16);
    REQUIRE(mvfs_ioctl(fd, &req) < 0);
    req.cmd = MVFS_IOC(MVFS_IOC_RW, 'k', 4, 8);
    REQUIRE(mvfs_ioctl(fd, &req) < 0);
    for (size_t i = 0; i < sizeof(buf); i++) {
        REQUIRE(buf[i] == 0x6c);
    }
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/c") == 0);
    return 0;
}

static int test_clock_commands(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req = {0, NULL};
    int fd;
    int regular;

    REQUIRE(mvfs_mkdir("/c", 0755) == 0);
    mp = mvfs_mount("vclock", "vclock", "/c", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/c", MVFS_O_RDWR, 0);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_ioctl(fd, &req) == -ENOTTY);
    req.cmd = MVFS_IOC(MVFS_IOC_RW, 'k', 1, sizeof(uint64_t));
    req.arg = (void *)(uintptr_t)0x10000;
    REQUIRE(mvfs_ioctl(fd, &req) < 0);
    REQUIRE(mvfs_ioctl(fd, (struct mvfs_ioctl_request *)(uintptr_t)0x10001) == -EFAULT);
    regular = mvfs_open("/reg", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(regular >= 0);
    req.cmd = 0;
    req.arg = NULL;
    REQUIRE(mvfs_ioctl(regular, &req) == -ENOTTY);
    REQUIRE(mvfs_close(regular) == 0);
    REQUIRE(mvfs_unlink("/reg") == 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/c") == 0);
    return 0;
}

static int test_symlink_cycle(void)
{
    struct mvfs_stat st;
    int fd;

    REQUIRE(mvfs_symlink("b", "/a") == 0);
    REQUIRE(mvfs_symlink("a", "/b") == 0);
    REQUIRE(mvfs_stat("/a", &st) == -ELOOP);
    fd = mvfs_open("/a", MVFS_O_RDONLY, 0);
    REQUIRE(fd == -ELOOP);
    REQUIRE(mvfs_unlink("/a") == 0);
    REQUIRE(mvfs_unlink("/b") == 0);
    return 0;
}

static int test_symlink_depth(void)
{
    struct mvfs_stat st;
    char name[16];
    int i;

    REQUIRE(mvfs_mkdir("/target", 0755) == 0);
    for (i = 0; i < 48; i++) {
        snprintf(name, sizeof(name), "/s%02d", i);
        if (i == 47) {
            REQUIRE(mvfs_symlink("/target", name) == 0);
        } else {
            char target[16];
            snprintf(target, sizeof(target), "s%02d", i + 1);
            REQUIRE(mvfs_symlink(target, name) == 0);
        }
    }
    REQUIRE(mvfs_stat("/s00", &st) == -ELOOP);
    for (i = 0; i < 48; i++) {
        snprintf(name, sizeof(name), "/s%02d", i);
        REQUIRE(mvfs_unlink(name) == 0);
    }
    REQUIRE(mvfs_rmdir("/target") == 0);
    return 0;
}

static int test_rename_self(void)
{
    struct mvfs_stat st;

    REQUIRE(mvfs_mkdir("/a", 0755) == 0);
    REQUIRE(mvfs_mkdir("/a/b", 0755) == 0);
    REQUIRE(mvfs_rename("/a", "/a/b/c") < 0);
    REQUIRE(mvfs_stat("/a", &st) == 0);
    REQUIRE(mvfs_stat("/a/b", &st) == 0);
    REQUIRE(mvfs_rmdir("/a/b") == 0);
    REQUIRE(mvfs_rmdir("/a") == 0);
    return 0;
}

static int test_rename_cross_mount(void)
{
    mvfs_mount_point *left;
    mvfs_mount_point *right;
    struct mvfs_stat st;
    int fd;

    REQUIRE(mvfs_mkdir("/l", 0755) == 0);
    REQUIRE(mvfs_mkdir("/r", 0755) == 0);
    left = mvfs_mount(NULL, "tmpfs", "/l", MVFS_MNT_NODEV);
    right = mvfs_mount(NULL, "tmpfs", "/r", MVFS_MNT_NODEV);
    REQUIRE(left != NULL && right != NULL);
    fd = mvfs_open("/l/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_rename("/l/f", "/r/g") == -EXDEV);
    REQUIRE(mvfs_stat("/l/f", &st) == 0);
    REQUIRE(mvfs_stat("/r/g", &st) == -ENOENT);
    REQUIRE(mvfs_unlink("/l/f") == 0);
    REQUIRE(mvfs_umount(left) == 0);
    REQUIRE(mvfs_umount(right) == 0);
    REQUIRE(mvfs_rmdir("/l") == 0);
    REQUIRE(mvfs_rmdir("/r") == 0);
    return 0;
}

static int test_rename_mountpoint(void)
{
    mvfs_mount_point *mp;
    struct mvfs_stat st;
    int fd;

    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_close(fd) == 0);
    REQUIRE(mvfs_rename("/m", "/x") == -EBUSY);
    REQUIRE(mvfs_rename("/f", "/m") == -EBUSY);
    REQUIRE(mvfs_stat("/m", &st) == 0);
    REQUIRE(mvfs_unlink("/f") == 0);
    REQUIRE(mvfs_umount(mp) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_rename_symlink_loop(void)
{
    struct mvfs_stat st;

    REQUIRE(mvfs_symlink("loop", "/loop") == 0);
    REQUIRE(mvfs_mkdir("/a", 0755) == 0);
    REQUIRE(mvfs_rename("/a", "/loop/x") == -ELOOP);
    REQUIRE(mvfs_stat("/a", &st) == 0);
    REQUIRE(mvfs_rmdir("/a") == 0);
    REQUIRE(mvfs_unlink("/loop") == 0);
    return 0;
}

struct stress_context {
    atomic_bool stop;
    atomic_int failures;
};

struct unmount_context {
    mvfs_mount_point *mp;
    int rc;
};

static void *unmount_worker(void *arg)
{
    struct unmount_context *ctx = arg;
    ctx->rc = mvfs_umount(ctx->mp);
    return NULL;
}

static void *stress_worker(void *arg)
{
    struct stress_context *ctx = arg;
    char buf[4];

    while (!atomic_load_explicit(&ctx->stop, memory_order_relaxed)) {
        int fd = mvfs_open("/m/f", MVFS_O_RDONLY, 0);
        if (fd < 0) {
            if (fd != -ENOENT) {
                atomic_fetch_add_explicit(&ctx->failures, 1, memory_order_relaxed);
            }
            sched_yield();
            continue;
        }
        ssize_t count = mvfs_read(fd, buf, sizeof(buf));
        if (count < 0 || (count == 4 && memcmp(buf, "data", 4) != 0)) {
            atomic_fetch_add_explicit(&ctx->failures, 1, memory_order_relaxed);
        }
        if (mvfs_close(fd) != 0) {
            atomic_fetch_add_explicit(&ctx->failures, 1, memory_order_relaxed);
        }
    }
    return NULL;
}

static int test_concurrent_asan(void)
{
    struct stress_context ctx;
    pthread_t threads[4];
    mvfs_mount_point *mp;
    bool unmounted = false;
    int fd;

    atomic_init(&ctx.stop, false);
    atomic_init(&ctx.failures, 0);
    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(mp != NULL);
    fd = mvfs_open("/m/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(fd >= 0);
    REQUIRE(mvfs_write(fd, "data", 4) == 4);
    REQUIRE(mvfs_close(fd) == 0);
    {
        struct unmount_context unmount_ctx;
        pthread_t unmount_thread;
        char data[4];
        unmount_ctx.mp = mp;
        unmount_ctx.rc = 0;
        fd = mvfs_open("/m/f", MVFS_O_RDONLY, 0);
        REQUIRE(fd >= 0);
        REQUIRE(pthread_create(&unmount_thread, NULL, unmount_worker,
                               &unmount_ctx) == 0);
        REQUIRE(pthread_join(unmount_thread, NULL) == 0);
        REQUIRE(unmount_ctx.rc == -EBUSY);
        REQUIRE(mvfs_read(fd, data, sizeof(data)) == 4);
        REQUIRE(memcmp(data, "data", 4) == 0);
        REQUIRE(mvfs_close(fd) == 0);
    }
    for (int i = 0; i < 4; i++) {
        REQUIRE(pthread_create(&threads[i], NULL, stress_worker, &ctx) == 0);
    }
    for (int i = 0; i < 20000; i++) {
        int rc = mvfs_umount(mp);
        if (rc == 0) {
            unmounted = true;
            break;
        }
        REQUIRE(rc == -EBUSY);
        sched_yield();
    }
    atomic_store_explicit(&ctx.stop, true, memory_order_relaxed);
    for (int i = 0; i < 4; i++) {
        REQUIRE(pthread_join(threads[i], NULL) == 0);
    }
    if (!unmounted) {
        REQUIRE(mvfs_umount(mp) == 0);
    }
    REQUIRE(atomic_load(&ctx.failures) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_concurrent_tsan(void)
{
    struct stress_context ctx;
    pthread_t threads[3];
    mvfs_mount_point *mp;
    int fd;

    atomic_init(&ctx.stop, false);
    atomic_init(&ctx.failures, 0);
    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    for (int i = 0; i < 3; i++) {
        REQUIRE(pthread_create(&threads[i], NULL, stress_worker, &ctx) == 0);
    }
    for (int cycle = 0; cycle < 12; cycle++) {
        bool unmounted = false;
        mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
        REQUIRE(mp != NULL);
        fd = mvfs_open("/m/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
        REQUIRE(fd >= 0);
        REQUIRE(mvfs_write(fd, "data", 4) == 4);
        REQUIRE(mvfs_close(fd) == 0);
        for (int i = 0; i < 20000; i++) {
            int rc = mvfs_umount(mp);
            if (rc == 0) {
                unmounted = true;
                break;
            }
            REQUIRE(rc == -EBUSY);
            sched_yield();
        }
        REQUIRE(unmounted);
    }
    atomic_store_explicit(&ctx.stop, true, memory_order_relaxed);
    for (int i = 0; i < 3; i++) {
        REQUIRE(pthread_join(threads[i], NULL) == 0);
    }
    REQUIRE(atomic_load(&ctx.failures) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    return 0;
}

static int alloc_balanced(void)
{
    struct mvfs_alloc_stats stats;
    mvfs_alloc_get_stats(&stats);
    if (stats.allocated != stats.freed || stats.live_blocks != 0 ||
        stats.live_bytes != 0) {
        fprintf(stderr, "alloc mismatch: allocated=%zu freed=%zu blocks=%zu bytes=%zu\n",
                stats.allocated, stats.freed, stats.live_blocks, stats.live_bytes);
        return 0;
    }
    return 1;
}

static int test_oom(void)
{
    mvfs_mount_point *base;
    mvfs_mount_point *clock;
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    uint64_t epoch = 0;
    char oldpath[32];
    char newpath[32];
    char linkpath[32];
    int clockfd;
    int fd;
    int existing;

    REQUIRE(mvfs_init() == 0);
    REQUIRE(mvfs_mkdir("/m", 0755) == 0);
    REQUIRE(mvfs_mkdir("/mm", 0755) == 0);
    REQUIRE(mvfs_mkdir("/a", 0755) == 0);
    REQUIRE(mvfs_mkdir("/b", 0755) == 0);
    REQUIRE(mvfs_mkdir("/c", 0755) == 0);
    REQUIRE(mvfs_mkdir("/cc", 0755) == 0);
    base = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    REQUIRE(base != NULL);
    clock = mvfs_mount("vclock", "vclock", "/c", MVFS_MNT_NODEV);
    REQUIRE(clock != NULL);
    clockfd = mvfs_open("/c", MVFS_O_RDWR, 0);
    REQUIRE(clockfd >= 0);

    for (size_t k = 1; k <= 6; k++) {
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        mp = mvfs_mount(NULL, "tmpfs", "/mm", MVFS_MNT_NODEV);
        mvfs_alloc_clear_fault();
        if (mp != NULL) {
            REQUIRE(mvfs_umount(mp) == 0);
        }
        REQUIRE(alloc_balanced());
    }

    for (size_t k = 1; k <= 8; k++) {
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        fd = mvfs_open("/m/f", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
        if (fd >= 0) {
            ssize_t written = mvfs_write(fd, "payload", 7);
            REQUIRE(written == 7 || written == -ENOMEM);
        }
        mvfs_alloc_clear_fault();
        if (fd >= 0) {
            REQUIRE(mvfs_close(fd) == 0);
        }
        (void)mvfs_unlink("/m/f");
        REQUIRE(alloc_balanced());
        REQUIRE(mvfs_mount_pins(base) == 0);
    }

    existing = mvfs_open("/m/e", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    REQUIRE(existing >= 0);
    REQUIRE(mvfs_close(existing) == 0);
    for (size_t k = 1; k <= 5; k++) {
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        fd = mvfs_open("/m/e", MVFS_O_RDWR, 0);
        mvfs_alloc_clear_fault();
        if (fd >= 0) {
            REQUIRE(mvfs_close(fd) == 0);
        }
        REQUIRE(alloc_balanced());
        REQUIRE(mvfs_mount_pins(base) == 0);
    }

    for (size_t k = 1; k <= 5; k++) {
        snprintf(oldpath, sizeof(oldpath), "/a/x%zu", k);
        snprintf(newpath, sizeof(newpath), "/b/y%zu", k);
        fd = mvfs_open(oldpath, MVFS_O_CREAT | MVFS_O_RDWR, 0644);
        REQUIRE(fd >= 0);
        REQUIRE(mvfs_close(fd) == 0);
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        int rc = mvfs_rename(oldpath, newpath);
        mvfs_alloc_clear_fault();
        REQUIRE(alloc_balanced());
        struct mvfs_stat st;
        if (mvfs_stat(oldpath, &st) == 0) {
            REQUIRE(mvfs_unlink(oldpath) == 0);
        } else {
            REQUIRE(rc == 0);
            REQUIRE(mvfs_unlink(newpath) == 0);
        }
    }

    for (size_t k = 1; k <= 5; k++) {
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        req.cmd = MVFS_VCLOCK_GET_EPOCH;
        req.arg = &epoch;
        (void)mvfs_ioctl(clockfd, &req);
        mvfs_alloc_clear_fault();
        REQUIRE(alloc_balanced());
    }

    for (size_t k = 1; k <= 5; k++) {
        snprintf(linkpath, sizeof(linkpath), "/m/l%zu", k);
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        (void)mvfs_symlink("target", linkpath);
        mvfs_alloc_clear_fault();
        (void)mvfs_unlink(linkpath);
        REQUIRE(alloc_balanced());
        REQUIRE(mvfs_mount_pins(base) == 0);
    }

    for (size_t k = 1; k <= 6; k++) {
        mvfs_alloc_reset();
        mvfs_alloc_fail_after(k);
        mp = mvfs_mount("vclock", "vclock", "/cc", MVFS_MNT_NODEV);
        mvfs_alloc_clear_fault();
        if (mp != NULL) {
            REQUIRE(mvfs_umount(mp) == 0);
        }
        REQUIRE(alloc_balanced());
    }

    REQUIRE(mvfs_unlink("/m/e") == 0);
    REQUIRE(mvfs_close(clockfd) == 0);
    REQUIRE(mvfs_umount(clock) == 0);
    REQUIRE(mvfs_umount(base) == 0);
    REQUIRE(mvfs_rmdir("/m") == 0);
    REQUIRE(mvfs_rmdir("/mm") == 0);
    REQUIRE(mvfs_rmdir("/a") == 0);
    REQUIRE(mvfs_rmdir("/b") == 0);
    REQUIRE(mvfs_rmdir("/c") == 0);
    REQUIRE(mvfs_rmdir("/cc") == 0);
    REQUIRE(mvfs_shutdown() == 0);
    return 0;
}

typedef int (*test_fn)(void);

static test_fn tests[] = {
    test_lifecycle,
    test_tmpfs,
    test_fd_table,
    test_links,
    test_clock_legal,
    test_helpers,
    test_unmount_open_file,
    test_unmount_open_dir,
    test_unmount_nested,
    test_unmount_cwd,
    test_unmount_released,
    test_clock_null,
    test_clock_alignment,
    test_clock_oversized,
    test_clock_lengths,
    test_clock_commands,
    test_symlink_cycle,
    test_symlink_depth,
    test_rename_self,
    test_rename_cross_mount,
    test_rename_mountpoint,
    test_rename_symlink_loop,
    test_concurrent_asan,
    test_concurrent_tsan,
    test_oom
};

int main(int argc, char **argv)
{
    int id;
    int rc;

    if (argc != 2) {
        return 2;
    }
    id = atoi(argv[1]);
    if (id < 1 || id > 25) {
        return 2;
    }
    if (id == 25) {
        return test_oom();
    }
    if (mvfs_init() != 0) {
        return 2;
    }
    rc = tests[id - 1]();
    if (rc == 0) {
        rc = mvfs_shutdown();
    }
    return rc == 0 ? 0 : 1;
}
