#include "xnet_abi.h"
#include "xnet_hooks.h"

#include <stdio.h>
#include <string.h>

static int output_lines;
static size_t output_count;

static void collect_line(void *argument, const char *line)
{
    (void)argument;
    (void)line;
    ++output_lines;
}

static int pool_path(void)
{
    xnet_pool *pool = xnet_pool_create(4, 256);
    xnet_block *block;
    int ok = 0;
    if (pool == NULL) {
        return 0;
    }
    block = xnet_pool_acquire(pool);
    if (block == NULL) {
        goto done;
    }
    memcpy(block->data, "packet", 7);
    xnet_block_retain(block);
    xnet_block_release(block);
    ok = xnet_pool_available(pool) == 3 && block->references == 1 &&
         memcmp(block->data, "packet", 7) == 0;
    xnet_block_release(block);
    ok = ok && xnet_pool_available(pool) == 4;
done:
    xnet_pool_destroy(pool);
    return ok;
}

static int connection_path(void)
{
    xnet_hooks hooks = {collect_line, &output_count};
    xnet_conn_table *table = xnet_conn_table_create(2);
    xnet_conn connection;
    size_t count = 0;
    uint64_t version = 0;
    unsigned id;
    int ok;
    memset(&connection, 0, sizeof(connection));
    xnet_hooks_install(&hooks);
    output_lines = 0;
    ok = table != NULL;
    for (id = 1; ok && id <= 40; ++id) {
        connection.id = id;
        connection.bytes_in = id * 2;
        connection.bytes_out = id * 3;
        snprintf(connection.peer, sizeof(connection.peer), "192.0.2.%u:80", id);
        ok = xnet_conn_upsert(table, &connection) == XNET_OK;
    }
    ok = ok && xnet_conn_export(table, &count, &version) == XNET_OK &&
         count == 40 && output_lines == 40;
    xnet_conn_table_destroy(table);
    return ok;
}

static int device_path(void)
{
    xnet_device_config config;
    xnet_device *device;
    xnet_device_stats stats;
    int ok;
    xnet_device_config_default(&config);
    config.pool_blocks = 8;
    config.frag_slots = 4;
    device = xnet_device_init(&config);
    ok = device != NULL && xnet_device_global() == device &&
         xnet_device_send(device, 1, "hello", 5) == XNET_OK &&
         xnet_device_status(device, &stats) == XNET_OK &&
         stats.stage == 5 && stats.pool_in_use == 0;
    xnet_device_deinit(device);
    return ok;
}

static int fragment_path(void)
{
    xnet_pool *pool = xnet_pool_create(8, 512);
    xnet_frag_engine *engine = xnet_frag_create(pool, 4);
    xnet_block *output = NULL;
    int first;
    int second;
    int ok = 0;
    if (pool == NULL || engine == NULL) {
        goto done;
    }
    first = xnet_frag_input(engine, 9, 3, 6, 1, "def", 3, 10, &output);
    second = xnet_frag_input(engine, 9, 0, 6, 0, "abc", 3, 11, &output);
    ok = first == XNET_FRAG_ACCEPTED && second == XNET_FRAG_COMPLETE &&
         output != NULL && output->length == 6 &&
         memcmp(output->data, "abcdef", 6) == 0;
    xnet_block_release(output);
    ok = ok && xnet_pool_available(pool) == 8;
done:
    xnet_frag_destroy(engine);
    xnet_pool_destroy(pool);
    return ok;
}

typedef struct repeating_timer {
    xnet_timer_wheel *wheel;
    unsigned calls;
} repeating_timer;

static void repeat_once(void *argument)
{
    repeating_timer *state = argument;
    ++state->calls;
    if (state->calls == 1) {
        xnet_timer_schedule(state->wheel, 44, 5, repeat_once, state);
    }
}

static int timer_path(void)
{
    xnet_timer_wheel *wheel = xnet_timer_create(4, 5);
    repeating_timer state;
    int ok;
    if (wheel == NULL) {
        return 0;
    }
    state.wheel = wheel;
    state.calls = 0;
    ok = xnet_timer_schedule(wheel, 44, 5, repeat_once, &state) == XNET_OK &&
         xnet_timer_poll(wheel, 5) == 1 &&
         xnet_timer_poll(wheel, 10) == 1 && state.calls == 2 &&
         xnet_timer_count(wheel) == 0;
    xnet_timer_destroy(wheel);
    return ok;
}

int main(void)
{
    int passed = 0;
    int result;
    result = pool_path();
    passed += result;
    printf("pool %s\n", result ? "ok" : "failed");
    result = connection_path();
    passed += result;
    printf("connections %s\n", result ? "ok" : "failed");
    result = device_path();
    passed += result;
    printf("device %s\n", result ? "ok" : "failed");
    result = fragment_path();
    passed += result;
    printf("fragments %s\n", result ? "ok" : "failed");
    result = timer_path();
    passed += result;
    printf("timers %s\n", result ? "ok" : "failed");
    printf("smoke: %d/5\n", passed);
    return passed == 5 ? 0 : 1;
}
