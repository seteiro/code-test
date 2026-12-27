#include "xnet_internal.h"

#include <stdio.h>
#include <string.h>

void xnet_diag_dump(xnet_device *device, char *output, size_t capacity)
{
    xnet_device_stats stats;
    size_t history[8] = {0};
    size_t ordered[8];
    xnet_metric_summary summary;
    size_t position = 0;
    size_t count = 0;
    size_t index;
    int written;
    if (output == NULL || capacity == 0) {
        return;
    }
    output[0] = '\0';
    if (xnet_device_status(device, &stats) != XNET_OK) {
        snprintf(output, capacity, "device unavailable");
        return;
    }
    xnet_metrics_ring_record(history, 8, &position, &count, stats.pool_in_use);
    xnet_metrics_ring_record(history, 8, &position, &count, stats.frag_active);
    xnet_metrics_ring_record(history, 8, &position, &count, stats.timer_count);
    (void)xnet_metrics_ring_snapshot(history, 8, position, count, ordered, 8);
    (void)xnet_metrics_summarize(ordered, count, &summary);
    written = snprintf(output, capacity,
                       "stage=%u pool=%zu/%zu frags=%zu timers=%zu conns=%zu",
                       stats.stage, stats.pool_in_use, stats.pool_available,
                       stats.frag_active, stats.timer_count, stats.conn_count);
    if (written < 0 || (size_t)written >= capacity) {
        return;
    }
    for (index = 0; index < count && (size_t)written + 2 < capacity; ++index) {
        written += snprintf(output + written, capacity - (size_t)written,
                            " h%zu=%zu", index, ordered[index]);
    }
    if ((size_t)written + 2 < capacity) {
        written += snprintf(output + written, capacity - (size_t)written,
                            " avg=%zu max=%zu", summary.average, summary.maximum);
    }
}
