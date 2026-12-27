#include "mvfs_internal.h"

#include <string.h>

int mvfs_path_norm(char *out, size_t cap, const char *in)
{
    char work[MVFS_PATH_CAP];
    size_t marks[MVFS_PATH_CAP / 2];
    size_t mark_count = 0;
    size_t used = 1;
    char *cursor;

    if (out == NULL || in == NULL || cap == 0) {
        return -EINVAL;
    }
    out[0] = '/';
    out[1] = '\0';
    if (strlen(in) >= MVFS_PATH_CAP) {
        return -ENAMETOOLONG;
    }
    strcpy(work, in);
    cursor = work;
    while (*cursor != '\0') {
        char *component;
        char *part;
        size_t len;

        while (*cursor == '/') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }
        part = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            cursor++;
        }
        component = work + (size_t)(part - work);
        if (*cursor != '\0') {
            *cursor++ = '\0';
        }
        if (strcmp(component, ".") == 0) {
            continue;
        }
        if (strcmp(component, "..") == 0) {
            if (mark_count != 0) {
                used = marks[--mark_count];
                out[used] = '\0';
            }
            continue;
        }
        len = strlen(component);
        if (len == 0 || len >= MVFS_NAME_CAP || used + len >= cap ||
            used + len + 1 >= MVFS_PATH_CAP) {
            return -ENAMETOOLONG;
        }
        marks[mark_count++] = used;
        if (used > 1) {
            out[used++] = '/';
        }
        memcpy(out + used, component, len);
        used += len;
        out[used] = '\0';
    }
    if (out[0] == '\0') {
        if (cap < 2) {
            return -ENOSPC;
        }
        out[0] = '/';
        out[1] = '\0';
    }
    return 0;
}

int mvfs_format_mode(char *out, size_t cap, uint32_t mode)
{
    char text[11];
    static const char perms[] = "rwxrwxrwx";
    uint32_t i;

    if (out == NULL || cap < sizeof(text)) {
        return -ENOSPC;
    }
    switch (mode & MVFS_S_IFMT) {
    case MVFS_S_IFDIR: text[0] = 'd'; break;
    case MVFS_S_IFREG: text[0] = '-'; break;
    case MVFS_S_IFLNK: text[0] = 'l'; break;
    case MVFS_S_IFCHR: text[0] = 'c'; break;
    default: text[0] = '?'; break;
    }
    for (i = 0; i < 9; i++) {
        text[i + 1] = (mode & (1u << (8 - i))) != 0 ? perms[i] : '-';
    }
    text[10] = '\0';
    memcpy(out, text, sizeof(text));
    return 0;
}
