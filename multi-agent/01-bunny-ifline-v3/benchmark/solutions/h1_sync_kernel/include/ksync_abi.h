#ifndef KSYNC_ABI_H
#define KSYNC_ABI_H

#include <stddef.h>
#include <stdint.h>

#define KSYNC_ABI_VERSION UINT32_C(0x00030001)
#define KSYNC_NAME_MAX 32
#define KSYNC_CONFIG_KEY_MAX 32
#define KSYNC_CONFIG_VALUE_MAX 96
#define KSYNC_TRACE_MESSAGE_MAX 96
#define KSYNC_DIAG_MESSAGE_MAX 128
#define KSYNC_TIMEOUT_INFINITE_MS INT64_C(-1)

#define KSYNC_F_NONE UINT32_C(0x00000000)
#define KSYNC_F_TRACE UINT32_C(0x00000001)
#define KSYNC_F_STRICT UINT32_C(0x00000002)

enum ksync_status {
    KSYNC_OK = 0,
    KSYNC_ERR_AGAIN = -1,
    KSYNC_ERR_TIMEOUT = -2,
    KSYNC_ERR_CANCELED = -3,
    KSYNC_ERR_DESTROYED = -4,
    KSYNC_ERR_INVALID = -5,
    KSYNC_ERR_BUSY = -6,
    KSYNC_ERR_NOMEM = -7,
    KSYNC_ERR_FULL = -8,
    KSYNC_ERR_NOTFOUND = -9,
    KSYNC_ERR_CLOSING = -10
};

enum ksync_wait_reason {
    KSYNC_REASON_NONE = 0,
    KSYNC_REASON_COMPLETED = 1,
    KSYNC_REASON_TIMEOUT = 2,
    KSYNC_REASON_CANCELED = 4,
    KSYNC_REASON_DESTROYED = 8
};

enum ksync_completion_state {
    KSYNC_COMPLETION_WAITING = 0,
    KSYNC_COMPLETION_DONE = 1,
    KSYNC_COMPLETION_DESTROYED = 3
};

enum ksync_object_state {
    KSYNC_OBJECT_OPEN = 0,
    KSYNC_OBJECT_CLOSING = 1,
    KSYNC_OBJECT_CLOSED = 2
};

enum ksync_trace_level {
    KSYNC_TRACE_VERBOSE = 0,
    KSYNC_TRACE_INFO = 1,
    KSYNC_TRACE_WARN = 2,
    KSYNC_TRACE_ERROR = 3
};

enum ksync_diag_level {
    KSYNC_DIAG_INFO = 0,
    KSYNC_DIAG_WARN = 1,
    KSYNC_DIAG_ERROR = 2
};

enum ksync_stats_kind {
    KSYNC_STATS_HIT = 0,
    KSYNC_STATS_MISS = 1,
    KSYNC_STATS_ADD = 2,
    KSYNC_STATS_REMOVE = 3,
    KSYNC_STATS_DROP = 4
};

typedef struct ksync_completion_info {
    uint32_t size;
    uint32_t state;
    uint64_t generation;
    uint64_t done_count;
    uint64_t wait_count;
    uint64_t timeout_count;
    uint64_t cancel_count;
    uint32_t waiter_count;
    uint32_t flags;
    uint32_t reserved[2];
} ksync_completion_info;

typedef struct ksync_waitqueue_info {
    uint32_t size;
    uint32_t state;
    uint32_t capacity;
    uint32_t count;
    uint64_t push_count;
    uint64_t pop_count;
    uint64_t drop_count;
    uint64_t remove_count;
    uint32_t reserved[4];
} ksync_waitqueue_info;

typedef struct ksync_cancel_info {
    uint32_t size;
    uint32_t state;
    uint32_t waiter_count;
    uint32_t reserved0;
    uint64_t cancel_count;
    uint64_t generation;
    uint32_t reserved[8];
} ksync_cancel_info;

typedef struct ksync_epoch_info {
    uint32_t size;
    uint32_t state;
    uint32_t capacity;
    uint32_t live_count;
    uint64_t epoch;
    uint64_t retired_count;
    uint64_t collected_count;
    uint32_t active_count;
    uint32_t pinned_count;
    uint32_t reserved[4];
} ksync_epoch_info;

typedef struct ksync_work_batch_info {
    uint32_t size;
    uint32_t state;
    uint32_t workers;
    uint32_t queue_depth;
    uint64_t submitted;
    uint64_t completed;
    uint64_t canceled;
    uint64_t failed;
    uint32_t reserved[4];
} ksync_work_batch_info;

typedef struct ksync_stats_snapshot {
    uint32_t size;
    uint32_t shard_count;
    uint32_t reserved0;
    uint32_t reserved1;
    uint64_t hits;
    uint64_t misses;
    uint64_t adds;
    uint64_t removes;
    uint64_t drops;
    uint64_t reserved[1];
} ksync_stats_snapshot;

typedef struct ksync_trace_record {
    uint64_t sequence;
    uint64_t timestamp_ms;
    uint32_t level;
    uint32_t component;
    uint32_t event;
    uint32_t reserved;
    char message[KSYNC_TRACE_MESSAGE_MAX];
} ksync_trace_record;

typedef struct ksync_trace_info {
    uint32_t size;
    uint32_t capacity;
    uint32_t reserved0;
    uint32_t reserved1;
    uint64_t written;
    uint64_t dropped;
    uint64_t sequence;
    uint32_t reserved[6];
} ksync_trace_info;

typedef struct ksync_config_entry {
    char key[KSYNC_CONFIG_KEY_MAX];
    char value[KSYNC_CONFIG_VALUE_MAX];
} ksync_config_entry;

typedef struct ksync_config_info {
    uint32_t size;
    uint32_t entries;
    uint32_t reserved0;
    uint32_t reserved1;
    uint64_t parsed;
    uint64_t rejected;
    uint32_t reserved[8];
} ksync_config_info;

typedef struct ksync_diag_record {
    uint64_t sequence;
    uint64_t timestamp_ms;
    uint32_t level;
    uint32_t subsystem;
    char message[KSYNC_DIAG_MESSAGE_MAX];
} ksync_diag_record;

typedef struct ksync_diag_info {
    uint32_t size;
    uint32_t records;
    uint32_t reserved0;
    uint32_t reserved1;
    uint64_t captured;
    uint64_t dropped;
    uint32_t reserved[8];
} ksync_diag_info;

typedef struct ksync_completion_guard {
    uint64_t reserved[4];
} ksync_completion_guard;

_Static_assert(sizeof(ksync_completion_info) == 64, "completion info layout");
_Static_assert(sizeof(ksync_waitqueue_info) == 64, "waitqueue info layout");
_Static_assert(sizeof(ksync_cancel_info) == 64, "cancel info layout");
_Static_assert(sizeof(ksync_epoch_info) == 64, "epoch info layout");
_Static_assert(sizeof(ksync_work_batch_info) == 64, "batch info layout");
_Static_assert(sizeof(ksync_stats_snapshot) == 64, "stats layout");
_Static_assert(sizeof(ksync_trace_record) == 128, "trace record layout");
_Static_assert(sizeof(ksync_trace_info) == 64, "trace info layout");
_Static_assert(sizeof(ksync_config_entry) == 128, "config entry layout");
_Static_assert(sizeof(ksync_config_info) == 64, "config info layout");
_Static_assert(sizeof(ksync_diag_record) == 152, "diag record layout");
_Static_assert(sizeof(ksync_diag_info) == 64, "diag info layout");
_Static_assert(sizeof(ksync_completion_guard) == 32, "completion guard layout");
_Static_assert(offsetof(ksync_completion_info, generation) == 8, "completion generation offset");
_Static_assert(offsetof(ksync_completion_info, waiter_count) == 48, "completion waiter offset");
_Static_assert(offsetof(ksync_work_batch_info, submitted) == 16, "batch submitted offset");
_Static_assert(offsetof(ksync_epoch_info, epoch) == 16, "epoch epoch offset");
_Static_assert(offsetof(ksync_trace_record, message) == 32, "trace message offset");
_Static_assert(KSYNC_ERR_TIMEOUT == -2, "timeout status value");
_Static_assert(KSYNC_REASON_DESTROYED == 8, "destroyed reason value");

#endif
