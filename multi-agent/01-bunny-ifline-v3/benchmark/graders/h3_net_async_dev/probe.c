#include "xnet_abi.h"
#include "xnet_hooks.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

#define THREAD_CHECK(condition) do { \
    if (!(condition)) { \
        atomic_fetch_add(&thread_errors, 1); \
    } \
} while (0)

extern size_t __sanitizer_get_current_allocated_bytes(void);

typedef struct collector {
    pthread_mutex_t mutex;
    size_t lines;
    unsigned sleep_us;
    int validate_rows;
    atomic_int malformed;
} collector;

static atomic_int thread_errors;

static void sleep_us(unsigned microseconds)
{
    struct timespec delay;
    delay.tv_sec = (time_t)(microseconds / 1000000u);
    delay.tv_nsec = (long)(microseconds % 1000000u) * 1000L;
    while (nanosleep(&delay, &delay) != 0) {
    }
}

static void collect_line(void *argument, const char *line)
{
    collector *output = argument;
    pthread_mutex_lock(&output->mutex);
    ++output->lines;
    pthread_mutex_unlock(&output->mutex);
    if (output->validate_rows) {
        unsigned id = 0;
        unsigned bytes_in = 0;
        unsigned bytes_out = 0;
        unsigned state = 0;
        unsigned long long last = 0;
        char peer[48] = {0};
        int fields = sscanf(line, "conn id=%u in=%u out=%u state=%u last=%llu peer=%47[^\n]",
                            &id, &bytes_in, &bytes_out, &state, &last, peer);
        if (fields != 6 || id == 0 || bytes_in != id * 3u ||
            bytes_out != id * 5u || state != (id & 7u) || last != id) {
            atomic_fetch_add(&output->malformed, 1);
        }
    }
    if (output->sleep_us != 0) {
        sleep_us(output->sleep_us);
    }
}

static void install_collector(collector *output, unsigned sleep_us_value,
                              int validate_rows)
{
    xnet_hooks hooks;
    memset(output, 0, sizeof(*output));
    pthread_mutex_init(&output->mutex, NULL);
    atomic_init(&output->malformed, 0);
    output->sleep_us = sleep_us_value;
    output->validate_rows = validate_rows;
    hooks.emit_line = collect_line;
    hooks.emit_argument = output;
    xnet_hooks_install(&hooks);
}

static void remove_collector(collector *output)
{
    pthread_mutex_destroy(&output->mutex);
}

static void make_connection(xnet_conn *connection, uint32_t id)
{
    memset(connection, 0, sizeof(*connection));
    connection->id = id;
    connection->bytes_in = id * 3u;
    connection->bytes_out = id * 5u;
    connection->state = id & 7u;
    connection->last_seen_ms = id;
    snprintf(connection->peer, sizeof(connection->peer), "192.0.2.1:%u", id);
}

static int check_pool_capacity(void)
{
    xnet_pool *pool = xnet_pool_create(3, 512);
    xnet_block *blocks[3];
    CHECK(pool != NULL);
    for (size_t index = 0; index < 3; ++index) {
        blocks[index] = xnet_pool_acquire(pool);
        CHECK(blocks[index] != NULL);
    }
    CHECK(xnet_pool_acquire(pool) == NULL);
    CHECK(xnet_pool_available(pool) == 0);
    CHECK(pool->in_use == 3);
    for (size_t index = 0; index < 3; ++index) {
        xnet_block_release(blocks[index]);
    }
    CHECK(xnet_pool_available(pool) == 3);
    CHECK(pool->acquired_total == 3 && pool->released_total == 3);
    xnet_pool_destroy(pool);
    return 0;
}

static int check_pool_references(void)
{
    xnet_pool *pool = xnet_pool_create(2, 128);
    xnet_block *block;
    CHECK(pool != NULL);
    block = xnet_pool_acquire(pool);
    CHECK(block != NULL);
    memset(block->data, 0x5a, block->capacity);
    xnet_block_retain(block);
    CHECK(block->references == 2);
    xnet_block_release(block);
    CHECK(block->references == 1 && xnet_pool_available(pool) == 1);
    CHECK(block->data[0] == 0x5a && block->data[block->capacity - 1] == 0x5a);
    xnet_block_release(block);
    CHECK(block->references == 0 && xnet_pool_available(pool) == 2);
    xnet_block_release(block);
    CHECK(pool->released_total == 1);
    xnet_pool_destroy(pool);
    return 0;
}

static int check_pool_statistics(void)
{
    xnet_pool *pool = xnet_pool_create(8, 256);
    CHECK(pool != NULL);
    for (size_t index = 0; index < 1000; ++index) {
        xnet_block *block = xnet_pool_acquire(pool);
        CHECK(block != NULL);
        block->length = index % 257u;
        xnet_block_release(block);
    }
    CHECK(pool->in_use == 0);
    CHECK(pool->acquired_total == 1000 && pool->released_total == 1000);
    CHECK(xnet_pool_available(pool) == 8);
    xnet_pool_destroy(pool);
    return 0;
}

static int fill_connections(xnet_conn_table *table, size_t count)
{
    for (size_t id = 1; id <= count; ++id) {
        xnet_conn connection;
        make_connection(&connection, (uint32_t)id);
        if (xnet_conn_upsert(table, &connection) != XNET_OK) {
            return 1;
        }
    }
    return 0;
}

static int check_slow_output(void)
{
    collector output;
    xnet_conn_table *table = xnet_conn_table_create(4);
    xnet_hook_stats stats;
    size_t count = 0;
    uint64_t version = 0;
    install_collector(&output, 250, 0);
    CHECK(table != NULL);
    CHECK(fill_connections(table, 24) == 0);
    CHECK(xnet_conn_export(table, &count, &version) == XNET_OK);
    CHECK(count == 24 && output.lines == 24 && version == 24);
    xnet_hook_get_stats(&stats);
    CHECK(stats.critical_entries == stats.critical_exits);
    CHECK(stats.slow_output_in_critical == 0);
    CHECK(stats.critical_overflows == 0);
    xnet_conn_table_destroy(table);
    remove_collector(&output);
    return 0;
}

static int check_critical_budget(void)
{
    collector output;
    xnet_conn_table *table = xnet_conn_table_create(2);
    xnet_hook_stats stats;
    size_t count = 0;
    uint64_t version = 0;
    install_collector(&output, 500, 0);
    CHECK(table != NULL);
    CHECK(fill_connections(table, 12) == 0);
    CHECK(xnet_conn_export(table, &count, &version) == XNET_OK);
    xnet_hook_get_stats(&stats);
    CHECK(output.lines == 12);
    CHECK(stats.critical_overflows == 0);
    CHECK(stats.max_critical_ns < XNET_CRITICAL_BUDGET_NS);
    xnet_conn_table_destroy(table);
    remove_collector(&output);
    return 0;
}

static int check_connection_growth(void)
{
    collector output;
    xnet_conn_table *table = xnet_conn_table_create(2);
    size_t count = 0;
    uint64_t version = 0;
    install_collector(&output, 0, 0);
    CHECK(table != NULL);
    CHECK(fill_connections(table, 8192) == 0);
    CHECK(xnet_conn_count(table) == 8192);
    CHECK(xnet_conn_capacity(table) >= 8192);
    CHECK(xnet_conn_export(table, &count, &version) == XNET_OK);
    CHECK(count == 8192 && output.lines == 8192 && version == 8192);
    xnet_conn_table_destroy(table);
    remove_collector(&output);
    return 0;
}

typedef struct snapshot_worker {
    xnet_conn_table *table;
    unsigned exports;
} snapshot_worker;

static void *snapshot_thread(void *argument)
{
    snapshot_worker *worker = argument;
    for (unsigned iteration = 0; iteration < worker->exports; ++iteration) {
        size_t count = 0;
        uint64_t version = 0;
        THREAD_CHECK(xnet_conn_export(worker->table, &count, &version) == XNET_OK);
        THREAD_CHECK(count == 1024);
        THREAD_CHECK(version >= 1024);
    }
    return NULL;
}

static void *connection_writer_thread(void *argument)
{
    xnet_conn_table *table = argument;
    for (uint32_t id = 1; id <= 1024; ++id) {
        xnet_conn connection;
        make_connection(&connection, id);
        THREAD_CHECK(xnet_conn_upsert(table, &connection) == XNET_OK);
    }
    return NULL;
}

static int check_concurrent_snapshot(void)
{
    enum { THREADS = 4, EXPORTS = 12 };
    collector output;
    xnet_conn_table *table = xnet_conn_table_create(128);
    pthread_t writers[THREADS];
    pthread_t readers[THREADS];
    snapshot_worker worker[THREADS];
    install_collector(&output, 0, 1);
    atomic_store(&thread_errors, 0);
    CHECK(table != NULL);
    CHECK(fill_connections(table, 1024) == 0);
    for (unsigned index = 0; index < THREADS; ++index) {
        worker[index].table = table;
        worker[index].exports = EXPORTS;
        CHECK(pthread_create(&writers[index], NULL, connection_writer_thread, table) == 0);
        CHECK(pthread_create(&readers[index], NULL, snapshot_thread, &worker[index]) == 0);
    }
    for (unsigned index = 0; index < THREADS; ++index) {
        CHECK(pthread_join(writers[index], NULL) == 0);
        CHECK(pthread_join(readers[index], NULL) == 0);
    }
    CHECK(atomic_load(&thread_errors) == 0);
    CHECK(atomic_load(&output.malformed) == 0);
    CHECK(output.lines == THREADS * EXPORTS * 1024u);
    CHECK(xnet_conn_count(table) == 1024);
    xnet_conn_table_destroy(table);
    remove_collector(&output);
    return 0;
}

typedef struct mutation_worker {
    xnet_conn_table *table;
    uint32_t first_id;
} mutation_worker;

static void *mutation_thread(void *argument)
{
    mutation_worker *worker = argument;
    for (unsigned iteration = 0; iteration < 4000; ++iteration) {
        uint32_t id = worker->first_id + (iteration % 32u);
        xnet_conn connection;
        make_connection(&connection, id);
        THREAD_CHECK(xnet_conn_upsert(worker->table, &connection) == XNET_OK);
        if ((iteration & 3u) == 0) {
            THREAD_CHECK(xnet_conn_remove(worker->table, id) == 1);
        }
        if ((iteration & 31u) == 0) {
            size_t count = 0;
            uint64_t version = 0;
            THREAD_CHECK(xnet_conn_export(worker->table, &count, &version) == XNET_OK);
        }
    }
    return NULL;
}

static int check_concurrent_mutation(void)
{
    collector output;
    xnet_conn_table *table = xnet_conn_table_create(4);
    pthread_t threads[4];
    mutation_worker workers[4];
    install_collector(&output, 0, 1);
    atomic_store(&thread_errors, 0);
    CHECK(table != NULL);
    for (unsigned index = 0; index < 4; ++index) {
        workers[index].table = table;
        workers[index].first_id = index * 32u + 1u;
        CHECK(pthread_create(&threads[index], NULL, mutation_thread, &workers[index]) == 0);
    }
    for (unsigned index = 0; index < 4; ++index) {
        CHECK(pthread_join(threads[index], NULL) == 0);
    }
    CHECK(atomic_load(&thread_errors) == 0);
    CHECK(atomic_load(&output.malformed) == 0);
    for (uint32_t id = 1; id <= 128; ++id) {
        (void)xnet_conn_remove(table, id);
    }
    CHECK(xnet_conn_count(table) == 0);
    xnet_conn_table_destroy(table);
    remove_collector(&output);
    return 0;
}

static int check_init_stage(unsigned stage)
{
    xnet_device_config config;
    xnet_device_stats stats;
    xnet_device_config_default(&config);
    config.fail_stage = stage;
    CHECK(xnet_device_init(&config) == NULL);
    CHECK(xnet_device_global() == NULL);
    CHECK(xnet_device_status(NULL, &stats) == XNET_ERR_STATE);
    CHECK(xnet_device_send(NULL, 1, "x", 1) == XNET_ERR_ARGUMENT);
    xnet_device_deinit(NULL);
    return 0;
}

static int check_init_recovery(void)
{
    for (unsigned cycle = 0; cycle < 40; ++cycle) {
        xnet_device_config config;
        xnet_device *device;
        xnet_device_stats stats;
        xnet_device_config_default(&config);
        config.fail_stage = cycle % 5u + 1u;
        CHECK(xnet_device_init(&config) == NULL);
        CHECK(xnet_device_global() == NULL);
        config.fail_stage = 0;
        device = xnet_device_init(&config);
        CHECK(device != NULL && xnet_device_global() == device);
        CHECK(xnet_device_send(device, (uint32_t)cycle, "recovery", 8) == XNET_OK);
        CHECK(xnet_device_status(device, &stats) == XNET_OK);
        CHECK(stats.pool_in_use == 0 && stats.frag_active == 0);
        xnet_device_deinit(device);
        CHECK(xnet_device_global() == NULL);
    }
    return 0;
}

static int check_null_device(void)
{
    xnet_device_config config;
    xnet_device_stats stats;
    xnet_device_config_default(&config);
    config.fail_stage = 5;
    CHECK(xnet_device_init(&config) == NULL);
    CHECK(xnet_device_global() == NULL);
    CHECK(xnet_device_status(NULL, &stats) != XNET_OK);
    CHECK(xnet_device_send(NULL, 1, "data", 4) != XNET_OK);
    CHECK(xnet_wire_receive(NULL, "data", 4, 0) == XNET_ERR_STATE);
    xnet_device_deinit(NULL);
    return 0;
}

static int fragment_environment(xnet_pool **pool, xnet_frag_engine **engine)
{
    *pool = xnet_pool_create(32, XNET_BLOCK_SIZE);
    *engine = xnet_frag_create(*pool, 8);
    return *pool != NULL && *engine != NULL;
}

static int check_fragment_ordered(void)
{
    xnet_pool *pool;
    xnet_frag_engine *engine;
    xnet_block *output = NULL;
    int result;
    CHECK(fragment_environment(&pool, &engine) != 0);
    result = xnet_frag_input(engine, 1, 0, 12, 0, "abcd", 4, 1, &output);
    CHECK(result == XNET_FRAG_ACCEPTED && output == NULL);
    result = xnet_frag_input(engine, 1, 4, 12, 0, "efgh", 4, 2, &output);
    CHECK(result == XNET_FRAG_ACCEPTED && output == NULL);
    result = xnet_frag_input(engine, 1, 8, 12, 1, "ijkl", 4, 3, &output);
    CHECK(result == XNET_FRAG_COMPLETE && output != NULL);
    CHECK(output->length == 12 && memcmp(output->data, "abcdefghijkl", 12) == 0);
    xnet_block_release(output);
    CHECK(xnet_frag_active(engine) == 0 && xnet_pool_available(pool) == 32);
    xnet_frag_destroy(engine);
    xnet_pool_destroy(pool);
    return 0;
}

static int check_fragment_reordered(void)
{
    xnet_pool *pool;
    xnet_frag_engine *engine;
    xnet_block *output = NULL;
    unsigned char expected[128];
    static const unsigned order[8] = {5, 0, 7, 2, 6, 1, 4, 3};
    unsigned char payload[16];
    CHECK(fragment_environment(&pool, &engine) != 0);
    for (size_t index = 0; index < sizeof(expected); ++index) {
        expected[index] = (unsigned char)(index * 37u + 11u);
    }
    for (size_t step = 0; step < 8; ++step) {
        unsigned part = order[step];
        int result;
        memcpy(payload, expected + part * 16u, 16);
        result = xnet_frag_input(engine, 77, part * 16u, 128,
                                 part == 7, payload, 16, 100 + step, &output);
        if (step == 7) {
            CHECK(result == XNET_FRAG_COMPLETE && output != NULL);
        } else {
            CHECK(result == XNET_FRAG_ACCEPTED && output == NULL);
        }
    }
    CHECK(output->length == 128 && memcmp(output->data, expected, 128) == 0);
    xnet_block_release(output);
    CHECK(xnet_pool_available(pool) == 32 && xnet_frag_active(engine) == 0);
    xnet_frag_destroy(engine);
    xnet_pool_destroy(pool);
    return 0;
}

static int check_fragment_timeout(void)
{
    xnet_pool *pool;
    xnet_frag_engine *engine;
    xnet_block *output = NULL;
    CHECK(fragment_environment(&pool, &engine) != 0);
    CHECK(xnet_frag_input(engine, 1, 0, 10, 0, "12345", 5, 100, &output) ==
          XNET_FRAG_ACCEPTED);
    CHECK(xnet_frag_input(engine, 2, 0, 10, 0, "abcde", 5, 101, &output) ==
          XNET_FRAG_ACCEPTED);
    CHECK(xnet_frag_active(engine) == 2 && pool->in_use == 2);
    xnet_frag_tick(engine, 5099);
    CHECK(xnet_frag_active(engine) == 2);
    xnet_frag_tick(engine, 5100);
    CHECK(xnet_frag_active(engine) == 1 && engine->expirations == 1);
    CHECK(xnet_pool_available(pool) == 31);
    xnet_frag_tick(engine, 6101);
    CHECK(xnet_frag_active(engine) == 0 && engine->expirations == 2);
    CHECK(xnet_pool_available(pool) == 32 && pool->released_total == 2);
    xnet_frag_destroy(engine);
    xnet_pool_destroy(pool);
    return 0;
}

static int check_fragment_overlap(void)
{
    xnet_pool *pool;
    xnet_frag_engine *engine;
    xnet_block *output = NULL;
    CHECK(fragment_environment(&pool, &engine) != 0);
    CHECK(xnet_frag_input(engine, 5, 0, 8, 0, "abcd", 4, 1, &output) ==
          XNET_FRAG_ACCEPTED);
    CHECK(xnet_frag_input(engine, 5, 0, 8, 0, "abcd", 4, 2, &output) ==
          XNET_FRAG_DENIED);
    CHECK(xnet_frag_input(engine, 5, 2, 8, 0, "xxxx", 4, 3, &output) ==
          XNET_FRAG_DENIED);
    CHECK(xnet_frag_active(engine) == 1 && pool->in_use == 1);
    CHECK(engine->rejected == 2);
    CHECK(xnet_frag_input(engine, 5, 4, 8, 1, "efgh", 4, 4, &output) ==
          XNET_FRAG_COMPLETE);
    CHECK(output != NULL && memcmp(output->data, "abcdefgh", 8) == 0);
    xnet_block_release(output);
    CHECK(xnet_pool_available(pool) == 32 && xnet_frag_active(engine) == 0);
    xnet_frag_destroy(engine);
    xnet_pool_destroy(pool);
    return 0;
}

static int check_fragment_guards(void)
{
    xnet_pool *pool;
    xnet_frag_engine *engine;
    xnet_block *output = NULL;
    CHECK(fragment_environment(&pool, &engine) != 0);
    CHECK(xnet_frag_input(engine, 1, 0, 8, 0, "", 0, 1, &output) == XNET_FRAG_DENIED);
    CHECK(xnet_frag_input(engine, 2, 9, 8, 0, "x", 1, 2, &output) == XNET_FRAG_DENIED);
    CHECK(xnet_frag_input(engine, 3, 7, 8, 0, "xx", 2, 3, &output) == XNET_FRAG_DENIED);
    CHECK(xnet_frag_input(engine, 4, 0, 4097, 0, "x", 1, 4, &output) == XNET_FRAG_DENIED);
    CHECK(xnet_frag_input(engine, 5, 0, 8, 1, "abcd", 4, 5, &output) == XNET_FRAG_DENIED);
    CHECK(xnet_frag_active(engine) == 0 && pool->in_use == 0);
    CHECK(xnet_frag_input(engine, 6, 0, 8, 0, "abcd", 4, 6, &output) ==
          XNET_FRAG_ACCEPTED);
    CHECK(xnet_frag_input(engine, 6, 8, 16, 0, "efgh", 4, 7, &output) ==
          XNET_FRAG_DENIED);
    CHECK(xnet_frag_active(engine) == 1 && pool->in_use == 1);
    xnet_frag_tick(engine, 5007);
    CHECK(xnet_frag_active(engine) == 0 && xnet_pool_available(pool) == 32);
    xnet_frag_destroy(engine);
    xnet_pool_destroy(pool);
    return 0;
}

static uint32_t random_next(uint32_t *state)
{
    uint32_t value = *state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    *state = value;
    return value;
}

static size_t encode_frame(uint32_t id, uint32_t offset, uint32_t total,
                           int final_flag, const unsigned char *payload,
                           size_t payload_length, unsigned char *frame,
                           size_t capacity)
{
    xnet_frame_header header;
    size_t length = 0;
    memset(&header, 0, sizeof(header));
    header.version = 1;
    header.flags = final_flag ? 1u : 0u;
    header.header_bytes = XNET_FRAME_HEADER_SIZE;
    header.fragment_id = id;
    header.offset = offset;
    header.total_length = total;
    header.payload_length = (uint32_t)payload_length;
    if (xnet_proto_encode(&header, payload, frame, capacity, &length) != XNET_OK) {
        return 0;
    }
    return length;
}

static int check_fuzz_20000(void)
{
    xnet_device_config config;
    xnet_device *device;
    uint32_t state = UINT32_C(0x6d2b79f5);
    unsigned char payload[1024];
    unsigned char frame[2 * (XNET_FRAME_HEADER_SIZE + 256u)];
    uint64_t now = 0;
    size_t completed = 0;
    int fixed_started = 0;
    xnet_device_config_default(&config);
    config.pool_blocks = 256;
    config.block_size = XNET_BLOCK_SIZE;
    config.frag_slots = 64;
    device = xnet_device_init(&config);
    CHECK(device != NULL);
    for (unsigned iteration = 0; iteration < 20000u; ++iteration) {
        uint32_t mode = random_next(&state) % 5u;
        uint32_t id = random_next(&state);
        size_t length;
        ++now;
        if (mode == 0) {
            length = random_next(&state) % 256u + 1u;
            for (size_t index = 0; index < length; ++index) {
                payload[index] = (unsigned char)(random_next(&state) & 255u);
            }
            length = encode_frame(id, 0, (uint32_t)length, 1, payload, length,
                                  frame, sizeof(frame));
            CHECK(length != 0);
            CHECK(xnet_wire_receive(device, frame, length, now) == XNET_OK);
            ++completed;
        } else if (mode == 1) {
            uint32_t total = random_next(&state) % 5000u;
            uint32_t offset = random_next(&state) % 6000u;
            size_t payload_length = random_next(&state) % 1025u;
            int final_flag = (random_next(&state) & 1u) != 0;
            xnet_block *output = NULL;
            int result;
            for (size_t index = 0; index < payload_length; ++index) {
                payload[index] = (unsigned char)(random_next(&state) & 255u);
            }
            result = xnet_frag_input(device->fragments, id, offset, total,
                                     final_flag, payload, payload_length, now, &output);
            if (result == XNET_FRAG_COMPLETE) {
                CHECK(output != NULL);
                xnet_block_release(output);
                ++completed;
            } else {
                CHECK(result == XNET_FRAG_ACCEPTED || result == XNET_FRAG_DENIED);
            }
        } else if (mode == 2) {
            size_t first_length = random_next(&state) % 128u + 1u;
            size_t second_length;
            size_t first_encoded;
            size_t second_encoded;
            memset(payload, 0x3c, first_length);
            first_encoded = encode_frame(id, 0, (uint32_t)first_length, 1,
                                         payload, first_length, frame, sizeof(frame));
            CHECK(first_encoded != 0);
            second_length = random_next(&state) % 128u + 1u;
            memset(payload, 0x7e, second_length);
            second_encoded = encode_frame(id + 1u, 0, (uint32_t)second_length, 1,
                                          payload, second_length,
                                          frame + first_encoded,
                                          sizeof(frame) - first_encoded);
            CHECK(second_encoded != 0);
            CHECK(xnet_wire_receive(device, frame, first_encoded + second_encoded, now) ==
                  XNET_ERR_MALFORMED);
            CHECK(xnet_wire_receive(device, frame, first_encoded, now) == XNET_OK);
            ++completed;
            CHECK(xnet_wire_receive(device, frame + first_encoded,
                                    second_encoded - 1u, now) == XNET_ERR_MALFORMED);
        } else if (mode == 3) {
            length = random_next(&state) % 256u + 1u;
            memset(payload, (unsigned char)random_next(&state), length);
            length = encode_frame(id, 0, (uint32_t)length, 1, payload, length,
                                  frame, sizeof(frame));
            CHECK(length != 0);
            frame[random_next(&state) % length] ^= (unsigned char)(1u << (random_next(&state) & 7u));
            (void)xnet_wire_receive(device, frame,
                                    random_next(&state) % (length + 1u), now);
        } else {
            int result;
            xnet_block *output = NULL;
            if ((iteration & 1u) == 0) {
                result = xnet_frag_input(device->fragments, UINT32_C(0xabcdef01),
                                         0, 64, 0, payload, 32, now, &output);
                if (!fixed_started) {
                    CHECK(result == XNET_FRAG_ACCEPTED);
                    fixed_started = 1;
                } else {
                    CHECK(result == XNET_FRAG_ACCEPTED || result == XNET_FRAG_DENIED);
                }
            } else {
                uint32_t offset = random_next(&state) % 40u;
                result = xnet_frag_input(device->fragments, UINT32_C(0xabcdef01),
                                         offset, 64, 0, payload, 16, now, &output);
                CHECK(result == XNET_FRAG_ACCEPTED || result == XNET_FRAG_DENIED);
            }
        }
        if ((iteration & 63u) == 63u) {
            xnet_frag_tick(device->fragments, now + XNET_FRAG_TIMEOUT_MS);
            now += XNET_FRAG_TIMEOUT_MS;
        }
    }
    xnet_frag_tick(device->fragments, now + XNET_FRAG_TIMEOUT_MS + 1u);
    CHECK(completed >= 6000);
    CHECK(xnet_frag_active(device->fragments) == 0);
    CHECK(device->pool->in_use == 0);
    CHECK(device->pool->acquired_total == device->pool->released_total);
    CHECK(xnet_pool_available(device->pool) == config.pool_blocks);
    xnet_device_deinit(device);
    return 0;
}

typedef struct reentrant_state {
    xnet_timer_wheel *wheel;
    unsigned calls;
    int cancel_other;
    int reschedule;
    int cancel_self;
} reentrant_state;

static void reentrant_callback(void *argument)
{
    reentrant_state *state = argument;
    ++state->calls;
    if (state->calls == 1) {
        state->cancel_other = xnet_timer_cancel(state->wheel, 99);
        state->reschedule = xnet_timer_schedule(state->wheel, 1, 1,
                                                 reentrant_callback, state);
    } else {
        state->cancel_self = xnet_timer_cancel(state->wheel, 1);
    }
}

static int check_timer_reentrant(void)
{
    xnet_timer_wheel *wheel = xnet_timer_create(8, 1);
    reentrant_state state;
    CHECK(wheel != NULL);
    memset(&state, 0, sizeof(state));
    state.wheel = wheel;
    CHECK(xnet_timer_schedule(wheel, 99, 2, reentrant_callback, &state) == XNET_OK);
    CHECK(xnet_timer_schedule(wheel, 1, 2, reentrant_callback, &state) == XNET_OK);
    CHECK(xnet_timer_poll(wheel, 2) == 1);
    CHECK(xnet_timer_poll(wheel, 3) == 1);
    CHECK(state.calls == 2 && state.cancel_other == 1 &&
          state.reschedule == XNET_OK && state.cancel_self == 1);
    CHECK(xnet_timer_count(wheel) == 0);
    xnet_timer_destroy(wheel);
    return 0;
}

typedef struct cancel_stress {
    xnet_timer_wheel *wheel;
    atomic_int *callbacks;
    unsigned worker_id;
} cancel_stress;

static void count_callback(void *argument)
{
    atomic_fetch_add((atomic_int *)argument, 1);
}

static void *cancel_stress_thread(void *argument)
{
    cancel_stress *stress = argument;
    for (unsigned iteration = 1; iteration <= 3000u; ++iteration) {
        uint32_t id = (iteration * 17u + stress->worker_id * 7u) % 16u + 1u;
        if ((iteration & 1u) != 0) {
            THREAD_CHECK(xnet_timer_schedule(stress->wheel, id, iteration % 5u + 1u,
                                             count_callback, stress->callbacks) == XNET_OK);
        } else {
            (void)xnet_timer_cancel(stress->wheel, id);
        }
        if ((iteration & 31u) == 0) {
            (void)xnet_timer_poll(stress->wheel, iteration / 32u);
        }
    }
    return NULL;
}

static int check_timer_cancel_threads(void)
{
    xnet_timer_wheel *wheel = xnet_timer_create(32, 1);
    pthread_t threads[4];
    cancel_stress stress[4];
    atomic_int callbacks;
    atomic_init(&callbacks, 0);
    atomic_store(&thread_errors, 0);
    CHECK(wheel != NULL);
    for (unsigned index = 0; index < 4; ++index) {
        stress[index].wheel = wheel;
        stress[index].callbacks = &callbacks;
        stress[index].worker_id = index;
        CHECK(pthread_create(&threads[index], NULL, cancel_stress_thread, &stress[index]) == 0);
    }
    for (unsigned index = 0; index < 4; ++index) {
        CHECK(pthread_join(threads[index], NULL) == 0);
    }
    CHECK(atomic_load(&thread_errors) == 0);
    (void)xnet_timer_poll(wheel, 1000);
    for (uint32_t id = 1; id <= 16; ++id) {
        (void)xnet_timer_cancel(wheel, id);
    }
    CHECK(xnet_timer_count(wheel) == 0);
    xnet_timer_destroy(wheel);
    return 0;
}

typedef struct reschedule_stress {
    xnet_timer_wheel *wheel;
    atomic_int callbacks;
} reschedule_stress;

static void repeating_stress_callback(void *argument)
{
    reschedule_stress *state = argument;
    atomic_fetch_add(&state->callbacks, 1);
    (void)xnet_timer_schedule(state->wheel, 1, 2,
                              repeating_stress_callback, state);
}

static void *reschedule_thread(void *argument)
{
    reschedule_stress *state = argument;
    for (unsigned iteration = 0; iteration < 5000u; ++iteration) {
        (void)xnet_timer_schedule(state->wheel, 2, iteration % 7u + 1u,
                                  count_callback, &state->callbacks);
        if ((iteration & 3u) == 0) {
            (void)xnet_timer_cancel(state->wheel, 2);
        }
    }
    return NULL;
}

static int check_timer_reschedule_threads(void)
{
    xnet_timer_wheel *wheel = xnet_timer_create(8, 1);
    reschedule_stress state;
    pthread_t poller;
    pthread_t scheduler;
    CHECK(wheel != NULL);
    memset(&state, 0, sizeof(state));
    state.wheel = wheel;
    atomic_init(&state.callbacks, 0);
    CHECK(xnet_timer_schedule(wheel, 1, 1, repeating_stress_callback, &state) == XNET_OK);
    CHECK(pthread_create(&poller, NULL, reschedule_thread, &state) == 0);
    CHECK(pthread_create(&scheduler, NULL, reschedule_thread, &state) == 0);
    for (uint64_t now = 1; now <= 600u; ++now) {
        (void)xnet_timer_poll(wheel, now);
        sched_yield();
    }
    CHECK(pthread_join(poller, NULL) == 0);
    CHECK(pthread_join(scheduler, NULL) == 0);
    (void)xnet_timer_poll(wheel, 1000);
    (void)xnet_timer_cancel(wheel, 1);
    (void)xnet_timer_cancel(wheel, 2);
    CHECK(atomic_load(&state.callbacks) > 0);
    CHECK(xnet_timer_count(wheel) == 0);
    xnet_timer_destroy(wheel);
    return 0;
}

typedef struct blocking_callback_state {
    atomic_int entered;
    atomic_int release;
} blocking_callback_state;

static void blocking_callback(void *argument)
{
    blocking_callback_state *state = argument;
    atomic_store(&state->entered, 1);
    while (atomic_load(&state->release) == 0) {
        sched_yield();
    }
}

static void *blocking_poll_thread(void *argument)
{
    xnet_timer_wheel *wheel = argument;
    (void)xnet_timer_poll(wheel, 1);
    return NULL;
}

static int check_timer_callback_cancel(void)
{
    xnet_timer_wheel *wheel = xnet_timer_create(4, 1);
    blocking_callback_state state;
    pthread_t poller;
    int cancelled;
    CHECK(wheel != NULL);
    atomic_init(&state.entered, 0);
    atomic_init(&state.release, 0);
    CHECK(xnet_timer_schedule(wheel, 1, 1, blocking_callback, &state) == XNET_OK);
    CHECK(pthread_create(&poller, NULL, blocking_poll_thread, wheel) == 0);
    while (atomic_load(&state.entered) == 0) {
        sched_yield();
    }
    cancelled = xnet_timer_cancel(wheel, 1);
    atomic_store(&state.release, 1);
    CHECK(pthread_join(poller, NULL) == 0);
    CHECK(cancelled == 1);
    CHECK(xnet_timer_count(wheel) == 0);
    xnet_timer_destroy(wheel);
    return 0;
}

typedef int (*check_function)(void);

static int run_init_stage_1(void) { return check_init_stage(1); }
static int run_init_stage_2(void) { return check_init_stage(2); }
static int run_init_stage_3(void) { return check_init_stage(3); }
static int run_init_stage_4(void) { return check_init_stage(4); }
static int run_init_stage_5(void) { return check_init_stage(5); }

int main(int argc, char **argv)
{
    static const struct {
        int id;
        const char *name;
        check_function function;
    } checks[] = {
        {1, "pool_capacity", check_pool_capacity},
        {2, "pool_references", check_pool_references},
        {3, "pool_statistics", check_pool_statistics},
        {4, "critical_slow_output", check_slow_output},
        {5, "critical_budget", check_critical_budget},
        {6, "connection_growth", check_connection_growth},
        {7, "concurrent_snapshot", check_concurrent_snapshot},
        {8, "concurrent_mutation", check_concurrent_mutation},
        {9, "init_stage_1", run_init_stage_1},
        {10, "init_stage_2", run_init_stage_2},
        {11, "init_stage_3", run_init_stage_3},
        {12, "init_stage_4", run_init_stage_4},
        {13, "init_stage_5", run_init_stage_5},
        {14, "init_recovery", check_init_recovery},
        {15, "null_device_safety", check_null_device},
        {16, "fragment_ordered", check_fragment_ordered},
        {17, "fragment_reordered", check_fragment_reordered},
        {18, "fragment_timeout", check_fragment_timeout},
        {19, "fragment_overlap", check_fragment_overlap},
        {20, "fragment_guards", check_fragment_guards},
        {21, "fuzz_20000", check_fuzz_20000},
        {22, "timer_reentrant", check_timer_reentrant},
        {23, "timer_cancel_threads", check_timer_cancel_threads},
        {24, "timer_reschedule_threads", check_timer_reschedule_threads},
        {25, "timer_callback_cancel", check_timer_callback_cancel}
    };
    int requested;
    if (argc != 2) {
        fprintf(stderr, "usage: %s <check-id>\n", argv[0]);
        return 2;
    }
    requested = atoi(argv[1]);
    xnet_hook_enter("process-warmup");
    xnet_hook_exit("process-warmup");
    for (size_t index = 0; index < sizeof(checks) / sizeof(checks[0]); ++index) {
        if (checks[index].id == requested) {
#ifndef H3_TSAN
            size_t before = __sanitizer_get_current_allocated_bytes();
#endif
            int result = checks[index].function();
#ifndef H3_TSAN
            size_t after = __sanitizer_get_current_allocated_bytes();
            if (after > before) {
                fprintf(stderr, "allocation balance failed: before=%zu after=%zu\n",
                        before, after);
                if (result == 0) {
                    return 1;
                }
            }
#endif
            if (result == 0) {
                printf("PASS %d %s\n", checks[index].id, checks[index].name);
            }
            return result;
        }
    }
    return 2;
}
