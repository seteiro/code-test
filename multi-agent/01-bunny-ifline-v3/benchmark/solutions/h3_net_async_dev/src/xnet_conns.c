#include "xnet_hooks.h"
#include "xnet_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

xnet_conn_table *xnet_conn_table_create(size_t initial_capacity)
{
    xnet_conn_table *table = calloc(1, sizeof(*table));
    size_t capacity = initial_capacity == 0 ? XNET_CONN_INITIAL_CAPACITY : initial_capacity;
    if (table == NULL) {
        return NULL;
    }
    table->entries = calloc(capacity, sizeof(*table->entries));
    if (table->entries == NULL) {
        free(table);
        return NULL;
    }
    if (pthread_mutex_init(&table->mutex, NULL) != 0) {
        free(table->entries);
        free(table);
        return NULL;
    }
    table->capacity = capacity;
    return table;
}

void xnet_conn_table_destroy(xnet_conn_table *table)
{
    if (table == NULL) {
        return;
    }
    pthread_mutex_destroy(&table->mutex);
    free(table->entries);
    free(table);
}

int xnet_conn_upsert(xnet_conn_table *table, const xnet_conn *connection)
{
    xnet_conn value;
    size_t index;
    if (table == NULL || connection == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    value = *connection;
    value.peer[sizeof(value.peer) - 1] = '\0';
    pthread_mutex_lock(&table->mutex);
    for (index = 0; index < table->count; ++index) {
        if (table->entries[index].id == value.id) {
            table->entries[index] = value;
            ++table->version;
            pthread_mutex_unlock(&table->mutex);
            return XNET_OK;
        }
    }
    if (table->count == table->capacity) {
        size_t new_capacity = table->capacity > (size_t)-1 / 2
                                  ? (size_t)-1 : table->capacity * 2;
        xnet_conn *grown;
        if (new_capacity <= table->capacity ||
            new_capacity > (size_t)-1 / sizeof(*table->entries)) {
            pthread_mutex_unlock(&table->mutex);
            return XNET_ERR_CAPACITY;
        }
        grown = malloc(new_capacity * sizeof(*grown));
        if (grown == NULL) {
            pthread_mutex_unlock(&table->mutex);
            return XNET_ERR_CAPACITY;
        }
        memcpy(grown, table->entries, table->count * sizeof(*grown));
        free(table->entries);
        table->entries = grown;
        table->capacity = new_capacity;
    }
    table->entries[table->count++] = value;
    ++table->version;
    pthread_mutex_unlock(&table->mutex);
    return XNET_OK;
}

int xnet_conn_remove(xnet_conn_table *table, uint32_t id)
{
    size_t index;
    if (table == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    pthread_mutex_lock(&table->mutex);
    for (index = 0; index < table->count; ++index) {
        if (table->entries[index].id == id) {
            if (index + 1 < table->count) {
                memmove(&table->entries[index], &table->entries[index + 1],
                        (table->count - index - 1) * sizeof(*table->entries));
            }
            --table->count;
            ++table->version;
            pthread_mutex_unlock(&table->mutex);
            return 1;
        }
    }
    pthread_mutex_unlock(&table->mutex);
    return 0;
}

int xnet_conn_get(xnet_conn_table *table, uint32_t id, xnet_conn *output)
{
    size_t index;
    if (table == NULL || output == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    pthread_mutex_lock(&table->mutex);
    for (index = 0; index < table->count; ++index) {
        if (table->entries[index].id == id) {
            *output = table->entries[index];
            pthread_mutex_unlock(&table->mutex);
            return 1;
        }
    }
    pthread_mutex_unlock(&table->mutex);
    return 0;
}

size_t xnet_conn_count(const xnet_conn_table *table)
{
    size_t count;
    if (table == NULL) {
        return 0;
    }
    pthread_mutex_lock((pthread_mutex_t *)&table->mutex);
    count = table->count;
    pthread_mutex_unlock((pthread_mutex_t *)&table->mutex);
    return count;
}

size_t xnet_conn_capacity(const xnet_conn_table *table)
{
    size_t capacity;
    if (table == NULL) {
        return 0;
    }
    pthread_mutex_lock((pthread_mutex_t *)&table->mutex);
    capacity = table->capacity;
    pthread_mutex_unlock((pthread_mutex_t *)&table->mutex);
    return capacity;
}

int xnet_conn_export(xnet_conn_table *table, size_t *output_count,
                     uint64_t *output_version)
{
    xnet_conn *snapshot;
    size_t count;
    size_t index;
    uint64_t version;
    if (table == NULL || output_count == NULL || output_version == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    xnet_hook_enter("connection-snapshot");
    pthread_mutex_lock(&table->mutex);
    count = table->count;
    version = table->version;
    snapshot = NULL;
    if (count != 0) {
        snapshot = malloc(count * sizeof(*snapshot));
        if (snapshot == NULL) {
            pthread_mutex_unlock(&table->mutex);
            xnet_hook_exit("connection-snapshot");
            return XNET_ERR_CAPACITY;
        }
        memcpy(snapshot, table->entries, count * sizeof(*snapshot));
    }
    pthread_mutex_unlock(&table->mutex);
    xnet_hook_exit("connection-snapshot");

    for (index = 0; index < count; ++index) {
        char line[XNET_EMIT_LINE_MAX];
        int written = snprintf(line, sizeof(line),
                               "conn id=%u in=%u out=%u state=%u last=%llu peer=%s",
                               snapshot[index].id, snapshot[index].bytes_in,
                               snapshot[index].bytes_out, snapshot[index].state,
                               (unsigned long long)snapshot[index].last_seen_ms,
                               snapshot[index].peer);
        if (written > 0) {
            xnet_emit_line(line);
        }
    }
    free(snapshot);
    *output_count = count;
    *output_version = version;
    return XNET_OK;
}
