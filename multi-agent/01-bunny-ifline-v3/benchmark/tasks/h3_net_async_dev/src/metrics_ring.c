#include "xnet_abi.h"

void xnet_metrics_ring_record(size_t *values, size_t capacity,
                              size_t *position, size_t *count, size_t value)
{
    if (values == NULL || position == NULL || count == NULL || capacity == 0) {
        return;
    }
    values[*position] = value;
    *position = (*position + 1) % capacity;
    if (*count < capacity) {
        ++*count;
    }
}
