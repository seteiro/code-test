#include "ksync_support.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct ksync_config {
    pthread_mutex_t lock;
    ksync_config_entry *entries;
    uint32_t capacity;
    uint32_t count;
    uint64_t parsed;
    uint64_t rejected;
};

static char *trim(char *text)
{
    while (*text == ' ' || *text == '\t' || *text == '\r') {
        ++text;
    }
    size_t length = strlen(text);
    while (length != 0 && (text[length - 1] == ' ' || text[length - 1] == '\t' ||
                           text[length - 1] == '\r')) {
        text[--length] = '\0';
    }
    return text;
}

ksync_config *ksync_config_create(uint32_t capacity)
{
    if (capacity == 0) {
        return NULL;
    }
    ksync_config *config = calloc(1, sizeof(*config));
    if (config == NULL) {
        return NULL;
    }
    config->entries = calloc(capacity, sizeof(*config->entries));
    if (config->entries == NULL) {
        free(config);
        return NULL;
    }
    if (pthread_mutex_init(&config->lock, NULL) != 0) {
        free(config->entries);
        free(config);
        return NULL;
    }
    config->capacity = capacity;
    return config;
}

void ksync_config_destroy(ksync_config *config)
{
    if (config == NULL) {
        return;
    }
    pthread_mutex_destroy(&config->lock);
    free(config->entries);
    free(config);
}

int ksync_config_load(ksync_config *config, const char *text, size_t length)
{
    if (config == NULL || (text == NULL && length != 0)) {
        return KSYNC_ERR_INVALID;
    }
    char *copy = malloc(length + 1);
    if (copy == NULL) {
        return KSYNC_ERR_NOMEM;
    }
    if (length != 0) {
        memcpy(copy, text, length);
    }
    copy[length] = '\0';
    pthread_mutex_lock(&config->lock);
    char *cursor = copy;
    while (*cursor != '\0') {
        char *line = cursor;
        char *newline = strchr(cursor, '\n');
        if (newline != NULL) {
            *newline = '\0';
            cursor = newline + 1;
        } else {
            cursor += strlen(cursor);
        }
        line = trim(line);
        if (*line == '\0' || *line == '#') {
            continue;
        }
        char *equals = strchr(line, '=');
        if (equals == NULL) {
            config->rejected++;
            continue;
        }
        *equals = '\0';
        char *key = trim(line);
        char *value = trim(equals + 1);
        size_t key_length = strlen(key);
        size_t value_length = strlen(value);
        if (key_length == 0 || key_length >= KSYNC_CONFIG_KEY_MAX ||
            value_length >= KSYNC_CONFIG_VALUE_MAX) {
            config->rejected++;
            continue;
        }
        uint32_t index = 0;
        while (index < config->count && strcmp(config->entries[index].key, key) != 0) {
            ++index;
        }
        if (index == config->count) {
            if (config->count == config->capacity) {
                config->rejected++;
                continue;
            }
            config->count++;
        }
        memset(&config->entries[index], 0, sizeof(config->entries[index]));
        memcpy(config->entries[index].key, key, key_length + 1);
        memcpy(config->entries[index].value, value, value_length + 1);
        config->parsed++;
    }
    pthread_mutex_unlock(&config->lock);
    free(copy);
    return KSYNC_OK;
}

int ksync_config_get(ksync_config *config, const char *key, char *value, size_t capacity)
{
    if (config == NULL || key == NULL || value == NULL || capacity == 0) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&config->lock);
    for (uint32_t index = 0; index < config->count; ++index) {
        if (strcmp(config->entries[index].key, key) == 0) {
            size_t length = strlen(config->entries[index].value);
            if (length + 1 > capacity) {
                pthread_mutex_unlock(&config->lock);
                return KSYNC_ERR_FULL;
            }
            memcpy(value, config->entries[index].value, length + 1);
            pthread_mutex_unlock(&config->lock);
            return KSYNC_OK;
        }
    }
    pthread_mutex_unlock(&config->lock);
    return KSYNC_ERR_NOTFOUND;
}

int ksync_config_entry_count(ksync_config *config, uint32_t *count)
{
    if (config == NULL || count == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&config->lock);
    *count = config->count;
    pthread_mutex_unlock(&config->lock);
    return KSYNC_OK;
}

int ksync_config_get_info(ksync_config *config, ksync_config_info *info)
{
    if (config == NULL || info == NULL) {
        return KSYNC_ERR_INVALID;
    }
    pthread_mutex_lock(&config->lock);
    memset(info, 0, sizeof(*info));
    info->size = (uint32_t)sizeof(*info);
    info->entries = config->count;
    info->parsed = config->parsed;
    info->rejected = config->rejected;
    pthread_mutex_unlock(&config->lock);
    return KSYNC_OK;
}
