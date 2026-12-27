#include "xnet_hooks.h"
#include "xnet_internal.h"

#include <stdatomic.h>
#include <string.h>

static xnet_hooks active_hooks;
static _Atomic uint64_t critical_entries;
static _Atomic uint64_t critical_exits;
static _Atomic uint64_t critical_overflows;
static _Atomic uint64_t slow_output_in_critical;
static _Atomic uint64_t max_critical_ns;
static _Thread_local unsigned critical_depth;
static _Thread_local uint64_t critical_started_ns;

void xnet_hooks_install(const xnet_hooks *hooks)
{
    if (hooks != NULL) {
        active_hooks = *hooks;
    } else {
        memset(&active_hooks, 0, sizeof(active_hooks));
    }
}

void xnet_emit_line(const char *line)
{
    if (line == NULL) {
        return;
    }
    if (critical_depth != 0) {
        atomic_fetch_add_explicit(&slow_output_in_critical, 1, memory_order_relaxed);
    }
    if (active_hooks.emit_line != NULL) {
        active_hooks.emit_line(active_hooks.emit_argument, line);
    }
}

void xnet_hook_enter(const char *section)
{
    (void)section;
    if (critical_depth == 0) {
        critical_started_ns = xnet_now_ns();
    }
    ++critical_depth;
    atomic_fetch_add_explicit(&critical_entries, 1, memory_order_relaxed);
}

void xnet_hook_exit(const char *section)
{
    uint64_t elapsed;
    uint64_t previous;
    (void)section;
    if (critical_depth == 0) {
        return;
    }
    --critical_depth;
    if (critical_depth != 0) {
        return;
    }
    elapsed = xnet_now_ns() - critical_started_ns;
    atomic_fetch_add_explicit(&critical_exits, 1, memory_order_relaxed);
    if (elapsed > XNET_CRITICAL_BUDGET_NS) {
        atomic_fetch_add_explicit(&critical_overflows, 1, memory_order_relaxed);
    }
    previous = atomic_load_explicit(&max_critical_ns, memory_order_relaxed);
    while (previous < elapsed &&
           !atomic_compare_exchange_weak_explicit(&max_critical_ns, &previous,
                                                   elapsed, memory_order_relaxed,
                                                   memory_order_relaxed)) {
    }
}

void xnet_hook_get_stats(xnet_hook_stats *stats)
{
    if (stats == NULL) {
        return;
    }
    stats->critical_entries = atomic_load(&critical_entries);
    stats->critical_exits = atomic_load(&critical_exits);
    stats->critical_overflows = atomic_load(&critical_overflows);
    stats->slow_output_in_critical = atomic_load(&slow_output_in_critical);
    stats->max_critical_ns = atomic_load(&max_critical_ns);
}
