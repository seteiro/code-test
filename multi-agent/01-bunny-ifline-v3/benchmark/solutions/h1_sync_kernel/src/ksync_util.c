#include "ksync_internal.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

uint64_t ksync_now_monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000) + (uint64_t)now.tv_nsec / UINT64_C(1000000);
}

uint64_t ksync_now_realtime_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000) + (uint64_t)now.tv_nsec / UINT64_C(1000000);
}

int ksync_deadline_after(int64_t timeout_ms, struct timespec *deadline)
{
    struct timespec now;
    if (timeout_ms == KSYNC_TIMEOUT_INFINITE_MS) {
        return 0;
    }
    if (timeout_ms < 0 || clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return -1;
    }
    deadline->tv_sec = now.tv_sec + (time_t)(timeout_ms / 1000);
    deadline->tv_nsec = now.tv_nsec + (long)((timeout_ms % 1000) * 1000000);
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec += 1;
        deadline->tv_nsec -= 1000000000L;
    }
    return 1;
}

uint64_t ksync_millis_until(const struct timespec *deadline)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return 0;
    }
    int64_t seconds = (int64_t)deadline->tv_sec - (int64_t)now.tv_sec;
    int64_t nanoseconds = (int64_t)deadline->tv_nsec - (int64_t)now.tv_nsec;
    int64_t milliseconds = seconds * 1000 + (nanoseconds + 999999) / 1000000;
    return milliseconds > 0 ? (uint64_t)milliseconds : 0;
}

void ksync_copy_name(char destination[KSYNC_NAME_MAX], const char *name)
{
    if (name == NULL) {
        destination[0] = '\0';
        return;
    }
    size_t length = strnlen(name, KSYNC_NAME_MAX - 1);
    memcpy(destination, name, length);
    destination[length] = '\0';
}

uint32_t ksync_abi_version(void)
{
    return KSYNC_ABI_VERSION;
}

const char *ksync_status_string(int status)
{
    switch (status) {
    case KSYNC_OK:
        return "ok";
    case KSYNC_ERR_AGAIN:
        return "again";
    case KSYNC_ERR_TIMEOUT:
        return "timeout";
    case KSYNC_ERR_CANCELED:
        return "canceled";
    case KSYNC_ERR_DESTROYED:
        return "destroyed";
    case KSYNC_ERR_INVALID:
        return "invalid";
    case KSYNC_ERR_BUSY:
        return "busy";
    case KSYNC_ERR_NOMEM:
        return "no-memory";
    case KSYNC_ERR_FULL:
        return "full";
    case KSYNC_ERR_NOTFOUND:
        return "not-found";
    case KSYNC_ERR_CLOSING:
        return "closing";
    default:
        return "unknown";
    }
}
