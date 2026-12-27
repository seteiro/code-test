#ifndef XNET_ABI_H
#define XNET_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#define XNET_ABI_VERSION 3u
#define XNET_POOL_BLOCKS 96u
#define XNET_BLOCK_SIZE 2048u
#define XNET_FRAG_SLOTS 64u
#define XNET_FRAME_HEADER_SIZE 28u
#define XNET_MAX_REASSEMBLED 2048u
#define XNET_MAX_FRAGMENT 1024u
#define XNET_INIT_STAGES 5u
#define XNET_CONN_INITIAL_CAPACITY 16u
#define XNET_TIMER_WHEEL_SLOTS 64u
#define XNET_TIMER_WHEEL_LAYERS 4u
#define XNET_FRAG_TIMEOUT_MS 5000u
#define XNET_EMIT_LINE_MAX 256u

/* All public structures are stable for this assessment. */
typedef enum xnet_status_code {
    XNET_OK = 0,
    XNET_ERR_ARGUMENT = -1,
    XNET_ERR_CAPACITY = -2,
    XNET_ERR_STATE = -3,
    XNET_ERR_MALFORMED = -4,
    XNET_ERR_OVERLAP = -5,
    XNET_ERR_TIMEOUT = -6,
    XNET_ERR_CHECKSUM = -7,
    XNET_ERR_NOT_FOUND = -8
} xnet_status_code;

typedef struct xnet_pool xnet_pool;

typedef struct xnet_block {
    struct xnet_block *next;
    xnet_pool *pool;
    unsigned char *data;
    size_t capacity;
    size_t length;
    unsigned references;
    unsigned serial;
} xnet_block;

typedef struct xnet_pool {
    xnet_block *free_head;
    xnet_block *all_blocks;
    unsigned char *storage;
    size_t block_count;
    size_t block_size;
    size_t in_use;
    size_t acquired_total;
    size_t released_total;
    unsigned serial;
} xnet_pool;

typedef struct xnet_frag_engine {
    xnet_pool *pool;
    struct xnet_frag_slot *slots;
    size_t slot_count;
    size_t active_slots;
    size_t completions;
    size_t expirations;
    size_t rejected;
} xnet_frag_engine;

typedef struct xnet_conn {
    uint32_t id;
    uint32_t bytes_in;
    uint32_t bytes_out;
    uint32_t state;
    uint64_t last_seen_ms;
    char peer[48];
} xnet_conn;

typedef struct xnet_conn_table {
    pthread_mutex_t mutex;
    xnet_conn *entries;
    size_t count;
    size_t capacity;
    uint64_t version;
} xnet_conn_table;

typedef void (*xnet_timer_callback)(void *argument);

typedef struct xnet_timer_wheel {
    pthread_mutex_t mutex;
    struct xnet_timer_node *buckets[XNET_TIMER_WHEEL_LAYERS][XNET_TIMER_WHEEL_SLOTS];
    struct xnet_timer_node *running;
    uint64_t tick_ms;
    uint64_t current_tick;
    size_t timer_count;
    size_t capacity;
} xnet_timer_wheel;

typedef struct xnet_device_config {
    unsigned fail_stage;
    size_t pool_blocks;
    size_t block_size;
    size_t frag_slots;
    size_t timer_capacity;
    uint64_t timer_tick_ms;
} xnet_device_config;

typedef struct xnet_device_stats {
    unsigned stage;
    int initialized;
    size_t pool_in_use;
    size_t pool_available;
    size_t frag_active;
    size_t frag_completions;
    size_t frag_expirations;
    size_t frag_rejected;
    size_t timer_count;
    size_t conn_count;
} xnet_device_stats;

typedef struct xnet_device {
    int initialized;
    unsigned stage;
    xnet_pool *pool;
    xnet_frag_engine *fragments;
    xnet_timer_wheel *timers;
    xnet_conn_table *connections;
} xnet_device;

typedef enum xnet_frag_result {
    XNET_FRAG_ACCEPTED = 0,
    XNET_FRAG_COMPLETE = 1,
    XNET_FRAG_DENIED = -1
} xnet_frag_result;

typedef struct xnet_frame_header {
    uint32_t magic;
    uint8_t version;
    uint8_t flags;
    uint16_t header_bytes;
    uint32_t fragment_id;
    uint32_t offset;
    uint32_t total_length;
    uint32_t payload_length;
    uint32_t checksum;
} xnet_frame_header;

xnet_pool *xnet_pool_create(size_t block_count, size_t block_size);
void xnet_pool_destroy(xnet_pool *pool);
xnet_block *xnet_pool_acquire(xnet_pool *pool);
void xnet_block_retain(xnet_block *block);
void xnet_block_release(xnet_block *block);
size_t xnet_pool_available(const xnet_pool *pool);

xnet_frag_engine *xnet_frag_create(xnet_pool *pool, size_t slot_count);
void xnet_frag_destroy(xnet_frag_engine *engine);
xnet_frag_result xnet_frag_input(xnet_frag_engine *engine, uint32_t fragment_id,
                                 uint32_t offset, uint32_t total_length,
                                 int final_fragment, const void *payload,
                                 size_t payload_length, uint64_t now_ms,
                                 xnet_block **completed);
void xnet_frag_tick(xnet_frag_engine *engine, uint64_t now_ms);
size_t xnet_frag_active(const xnet_frag_engine *engine);

xnet_conn_table *xnet_conn_table_create(size_t initial_capacity);
void xnet_conn_table_destroy(xnet_conn_table *table);
int xnet_conn_upsert(xnet_conn_table *table, const xnet_conn *connection);
int xnet_conn_remove(xnet_conn_table *table, uint32_t id);
int xnet_conn_get(xnet_conn_table *table, uint32_t id, xnet_conn *output);
size_t xnet_conn_count(const xnet_conn_table *table);
size_t xnet_conn_capacity(const xnet_conn_table *table);
int xnet_conn_export(xnet_conn_table *table, size_t *output_count,
                     uint64_t *output_version);

xnet_timer_wheel *xnet_timer_create(size_t capacity, uint64_t tick_ms);
void xnet_timer_destroy(xnet_timer_wheel *wheel);
int xnet_timer_schedule(xnet_timer_wheel *wheel, uint32_t timer_id,
                        uint64_t delay_ms, xnet_timer_callback callback,
                        void *argument);
int xnet_timer_cancel(xnet_timer_wheel *wheel, uint32_t timer_id);
int xnet_timer_poll(xnet_timer_wheel *wheel, uint64_t now_ms);
size_t xnet_timer_count(const xnet_timer_wheel *wheel);

void xnet_device_config_default(xnet_device_config *config);
xnet_device *xnet_device_init(const xnet_device_config *config);
xnet_device *xnet_device_global(void);
int xnet_device_status(xnet_device *device, xnet_device_stats *stats);
int xnet_device_send(xnet_device *device, uint32_t fragment_id,
                     const void *payload, size_t payload_length);
void xnet_device_deinit(xnet_device *device);

int xnet_proto_encode(const xnet_frame_header *header,
                      const void *payload, void *output, size_t capacity,
                      size_t *output_length);
int xnet_proto_decode(const void *input, size_t input_length,
                      xnet_frame_header *header, const void **payload);
int xnet_wire_receive(xnet_device *device, const void *input, size_t length,
                      uint64_t now_ms);
uint32_t xnet_crc32(const void *data, size_t length);
size_t xnet_addr_format(char *output, size_t capacity,
                        uint32_t address, uint16_t port);
size_t xnet_hex_dump(char *output, size_t capacity,
                     const void *data, size_t length);
void xnet_metrics_ring_record(size_t *values, size_t capacity,
                              size_t *position, size_t *count, size_t value);
void xnet_diag_dump(xnet_device *device, char *output, size_t capacity);

#endif
