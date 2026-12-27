#ifndef XNET_HOOKS_H
#define XNET_HOOKS_H

#include <stddef.h>
#include <stdint.h>

#include "xnet_abi.h"

#define XNET_CRITICAL_BUDGET_NS UINT64_C(2000000)

typedef void (*xnet_emit_line_fn)(void *argument, const char *line);

typedef struct xnet_hooks {
    xnet_emit_line_fn emit_line;
    void *emit_argument;
} xnet_hooks;

typedef struct xnet_hook_stats {
    uint64_t critical_entries;
    uint64_t critical_exits;
    uint64_t critical_overflows;
    uint64_t slow_output_in_critical;
    uint64_t max_critical_ns;
} xnet_hook_stats;

void xnet_hooks_install(const xnet_hooks *hooks);
void xnet_emit_line(const char *line);
void xnet_hook_enter(const char *section);
void xnet_hook_exit(const char *section);
void xnet_hook_get_stats(xnet_hook_stats *stats);

#endif
