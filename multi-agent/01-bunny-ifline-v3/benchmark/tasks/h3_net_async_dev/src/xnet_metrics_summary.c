#include "xnet_internal.h"

#include <stddef.h>
#include <string.h>

int xnet_metrics_summarize(const size_t *values, size_t count,
                           xnet_metric_summary *summary)
{
    xnet_metric_summary result;
    size_t index;
    if (values == NULL || summary == NULL) {
        return XNET_ERR_ARGUMENT;
    }
    memset(&result, 0, sizeof(result));
    if (count == 0) {
        *summary = result;
        return XNET_OK;
    }
    result.samples = count;
    result.minimum = values[0];
    result.maximum = values[0];
    result.last = values[count - 1];
    for (index = 0; index < count; ++index) {
        size_t value = values[index];
        if (value < result.minimum) {
            result.minimum = value;
        }
        if (value > result.maximum) {
            result.maximum = value;
        }
        if ((size_t)-1 - result.total < value) {
            result.total = (size_t)-1;
        } else {
            result.total += value;
        }
    }
    result.average = result.total / count;
    *summary = result;
    return XNET_OK;
}

size_t xnet_metrics_ring_snapshot(const size_t *values, size_t capacity,
                                 size_t position, size_t count,
                                 size_t *output, size_t output_capacity)
{
    size_t available;
    size_t copied;
    size_t index;
    if (values == NULL || output == NULL || capacity == 0 || count > capacity) {
        return 0;
    }
    if (position >= capacity) {
        position %= capacity;
    }
    available = count < output_capacity ? count : output_capacity;
    copied = available;
    for (index = 0; index < available; ++index) {
        size_t source = (position + capacity - count + index) % capacity;
        output[index] = values[source];
    }
    return copied;
}
