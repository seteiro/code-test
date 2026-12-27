#include "xnet_internal.h"

#include <stdlib.h>
#include <string.h>

static pthread_mutex_t global_lock = PTHREAD_MUTEX_INITIALIZER;
static xnet_device *global_device;

void xnet_device_config_default(xnet_device_config *config)
{
    if (config == NULL) {
        return;
    }
    config->fail_stage = 0;
    config->pool_blocks = XNET_POOL_BLOCKS;
    config->block_size = XNET_BLOCK_SIZE;
    config->frag_slots = XNET_FRAG_SLOTS;
    config->timer_capacity = 64;
    config->timer_tick_ms = 5;
}

static void publish(xnet_device *device)
{
    pthread_mutex_lock(&global_lock);
    global_device = device;
    pthread_mutex_unlock(&global_lock);
}

static void discard(xnet_device *device)
{
    pthread_mutex_lock(&global_lock);
    if (global_device == device) {
        global_device = NULL;
    }
    pthread_mutex_unlock(&global_lock);
}

xnet_device *xnet_device_init(const xnet_device_config *config)
{
    xnet_device_config settings;
    xnet_device *device;
    if (config == NULL) {
        xnet_device_config_default(&settings);
        config = &settings;
    }
    if (config->pool_blocks == 0 || config->block_size < XNET_MAX_REASSEMBLED ||
        config->frag_slots == 0 || config->timer_capacity == 0 ||
        config->timer_tick_ms == 0 || config->fail_stage > XNET_INIT_STAGES) {
        return NULL;
    }
    device = calloc(1, sizeof(*device));
    if (device == NULL) {
        return NULL;
    }
    if (config->fail_stage != 1) {
        device->pool = xnet_pool_create(config->pool_blocks, config->block_size);
    }
    if (device->pool == NULL) {
        goto failure;
    }
    device->stage = 1;

    if (config->fail_stage != 2) {
        device->fragments = xnet_frag_create(device->pool, config->frag_slots);
    }
    if (device->fragments == NULL) {
        goto failure;
    }
    device->stage = 2;

    if (config->fail_stage != 3) {
        device->timers = xnet_timer_create(config->timer_capacity,
                                           config->timer_tick_ms);
    }
    if (device->timers == NULL) {
        goto failure;
    }
    device->stage = 3;

    if (config->fail_stage != 4) {
        device->connections = xnet_conn_table_create(XNET_CONN_INITIAL_CAPACITY);
    }
    if (device->connections == NULL) {
        goto failure;
    }
    device->stage = 4;

    if (config->fail_stage == 5) {
        goto failure;
    }
    device->initialized = 1;
    device->stage = 5;
    publish(device);
    return device;

failure:
    publish(device);
    xnet_timer_destroy(device->timers);
    xnet_conn_table_destroy(device->connections);
    xnet_pool_destroy(device->pool);
    if (device->stage == 4) {
        xnet_pool_destroy(device->pool);
    }
    free(device);
    return NULL;
}

xnet_device *xnet_device_global(void)
{
    xnet_device *device;
    pthread_mutex_lock(&global_lock);
    device = global_device;
    pthread_mutex_unlock(&global_lock);
    return device;
}

int xnet_device_status(xnet_device *device, xnet_device_stats *stats)
{
    if (device == NULL || stats == NULL || device->initialized == 0) {
        return XNET_ERR_STATE;
    }
    memset(stats, 0, sizeof(*stats));
    stats->stage = device->stage;
    stats->initialized = device->initialized;
    stats->pool_in_use = device->pool->in_use;
    stats->pool_available = xnet_pool_available(device->pool);
    stats->frag_active = xnet_frag_active(device->fragments);
    stats->frag_completions = device->fragments->completions;
    stats->frag_expirations = device->fragments->expirations;
    stats->frag_rejected = device->fragments->rejected;
    stats->timer_count = xnet_timer_count(device->timers);
    stats->conn_count = xnet_conn_count(device->connections);
    return XNET_OK;
}

int xnet_device_send(xnet_device *device, uint32_t fragment_id,
                     const void *payload, size_t payload_length)
{
    xnet_block *input;
    xnet_block *output;
    int result;
    if (device == NULL || device->initialized == 0 || payload == NULL ||
        payload_length == 0 || payload_length > XNET_MAX_REASSEMBLED) {
        return XNET_ERR_ARGUMENT;
    }
    input = xnet_pool_acquire(device->pool);
    if (input == NULL) {
        return XNET_ERR_CAPACITY;
    }
    memcpy(input->data, payload, payload_length);
    input->length = payload_length;
    result = xnet_frag_input(device->fragments, fragment_id, 0,
                             (uint32_t)payload_length, 1, input->data,
                             input->length, 0, &output);
    xnet_block_release(input);
    if (result == XNET_FRAG_COMPLETE) {
        xnet_block_release(output);
        return XNET_OK;
    }
    return result;
}

void xnet_device_deinit(xnet_device *device)
{
    if (device == NULL) {
        return;
    }
    discard(device);
    xnet_frag_destroy(device->fragments);
    xnet_timer_destroy(device->timers);
    xnet_conn_table_destroy(device->connections);
    xnet_pool_destroy(device->pool);
    device->initialized = 0;
    device->fragments = NULL;
    device->timers = NULL;
    device->connections = NULL;
    device->pool = NULL;
    free(device);
}
