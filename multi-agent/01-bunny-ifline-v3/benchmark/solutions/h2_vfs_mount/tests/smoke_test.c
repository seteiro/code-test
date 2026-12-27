#include "mvfs_abi.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #expr); \
        return 1; \
    } \
} while (0)

static int test_regular_file(void)
{
    mvfs_mount_point *mp;
    int fd;
    char data[16] = {0};
    struct mvfs_stat st;

    mp = mvfs_mount(NULL, "tmpfs", "/m", MVFS_MNT_NODEV);
    CHECK(mp != NULL);
    fd = mvfs_open("/m/note", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    CHECK(fd >= 0);
    CHECK(mvfs_write(fd, "hello", 5) == 5);
    CHECK(mvfs_lseek(fd, 0, 0) == 0);
    CHECK(mvfs_read(fd, data, sizeof(data)) == 5);
    CHECK(memcmp(data, "hello", 5) == 0);
    CHECK(mvfs_fstat(fd, &st) == 0 && st.size == 5);
    CHECK(mvfs_close(fd) == 0);
    CHECK(mvfs_unlink("/m/note") == 0);
    CHECK(mvfs_umount(mp) == 0);
    CHECK(mvfs_rmdir("/m") == 0);
    return 0;
}

static int test_links(void)
{
    char target[32] = {0};
    struct mvfs_stat st;

    CHECK(mvfs_mkdir("/d", 0755) == 0);
    CHECK(mvfs_mkdir("/d/targetdir", 0755) == 0);
    CHECK(mvfs_symlink("targetdir", "/d/link") == 0);
    CHECK(mvfs_symlink("/d/link", "/alias") == 0);
    CHECK(mvfs_stat("/alias", &st) == 0);
    CHECK((st.mode & MVFS_S_IFMT) == MVFS_S_IFDIR);
    CHECK(mvfs_readlink("/d/link", target, sizeof(target)) == 9);
    CHECK(strcmp(target, "targetdir") == 0);
    CHECK(mvfs_unlink("/alias") == 0);
    CHECK(mvfs_unlink("/d/link") == 0);
    CHECK(mvfs_rmdir("/d/targetdir") == 0);
    CHECK(mvfs_rmdir("/d") == 0);
    return 0;
}

static int test_clock(void)
{
    mvfs_mount_point *mp;
    struct mvfs_ioctl_request req;
    struct mvfs_vclock_info info;
    uint64_t value = 123456;
    unsigned char echo[16];
    int fd;

    memset(echo, 0x5a, sizeof(echo));
    mp = mvfs_mount("vclock", "vclock", "/clock", MVFS_MNT_NODEV);
    CHECK(mp != NULL);
    fd = mvfs_open("/clock", MVFS_O_RDWR, 0);
    CHECK(fd >= 0);
    req.cmd = MVFS_VCLOCK_SET_EPOCH;
    req.arg = &value;
    CHECK(mvfs_ioctl(fd, &req) == 0);
    value = 0;
    req.cmd = MVFS_VCLOCK_GET_EPOCH;
    CHECK(mvfs_ioctl(fd, &req) == 0);
    CHECK(value == 123456);
    req.cmd = MVFS_VCLOCK_ECHO;
    req.arg = echo;
    CHECK(mvfs_ioctl(fd, &req) == 0);
    CHECK(echo[0] == 0x5a && echo[15] == 0x5a);
    req.cmd = MVFS_VCLOCK_GET_INFO;
    req.arg = &info;
    CHECK(mvfs_ioctl(fd, &req) == 0);
    CHECK(info.epoch == 123456 && info.echo_capacity == 64);
    CHECK(mvfs_close(fd) == 0);
    CHECK(mvfs_umount(mp) == 0);
    CHECK(mvfs_rmdir("/clock") == 0);
    return 0;
}

static int test_rename(void)
{
    struct mvfs_stat st;
    int fd;

    CHECK(mvfs_mkdir("/a", 0755) == 0);
    CHECK(mvfs_mkdir("/b", 0755) == 0);
    fd = mvfs_open("/a/x", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    CHECK(fd >= 0);
    CHECK(mvfs_write(fd, "x", 1) == 1);
    CHECK(mvfs_close(fd) == 0);
    CHECK(mvfs_rename("/a/x", "/b/y") == 0);
    CHECK(mvfs_stat("/a/x", &st) == -ENOENT);
    CHECK(mvfs_stat("/b/y", &st) == 0 && st.size == 1);
    CHECK(mvfs_unlink("/b/y") == 0);
    CHECK(mvfs_rmdir("/a") == 0);
    CHECK(mvfs_rmdir("/b") == 0);
    return 0;
}

static int test_nested_lifecycle(void)
{
    mvfs_mount_point *outer;
    mvfs_mount_point *inner;
    int fd;

    outer = mvfs_mount(NULL, "tmpfs", "/outer", MVFS_MNT_NODEV);
    CHECK(outer != NULL);
    CHECK(mvfs_mkdir("/outer/inner", 0755) == 0);
    inner = mvfs_mount(NULL, "tmpfs", "/outer/inner", MVFS_MNT_NODEV);
    CHECK(inner != NULL);
    fd = mvfs_open("/outer/file", MVFS_O_CREAT | MVFS_O_RDWR, 0644);
    CHECK(fd >= 0);
    CHECK(mvfs_umount(outer) == -EBUSY);
    CHECK(mvfs_close(fd) == 0);
    CHECK(mvfs_unlink("/outer/file") == 0);
    CHECK(mvfs_umount(inner) == 0);
    CHECK(mvfs_umount(outer) == 0);
    CHECK(mvfs_rmdir("/outer") == 0);
    return 0;
}

int main(void)
{
    CHECK(mvfs_init() == 0);
    CHECK(mvfs_mkdir("/m", 0755) == 0);
    CHECK(mvfs_mkdir("/clock", 0755) == 0);
    CHECK(mvfs_mkdir("/outer", 0755) == 0);
    CHECK(test_regular_file() == 0);
    CHECK(test_links() == 0);
    CHECK(test_clock() == 0);
    CHECK(test_rename() == 0);
    CHECK(test_nested_lifecycle() == 0);
    CHECK(mvfs_shutdown() == 0);
    puts("smoke: 5/5");
    return 0;
}
