#ifndef O4_C11_GRAPH_ANALYTICS_CONTRACT_H
#define O4_C11_GRAPH_ANALYTICS_CONTRACT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t u;       // 0 <= u < num_nodes
    int32_t v;       // 0 <= v < num_nodes
    uint32_t w;      // positive edge weight > 0
    uint8_t tag;     // edge tag in 0..7
} GraphEdge;

typedef struct {
    int32_t src;
    int32_t dst;
    uint8_t forbidden_mask; // bitmask: edge with ((1u << tag) & forbidden_mask) != 0 is forbidden
} PathQuery;

typedef struct {
    uint64_t triangle_count;      // exact count of unordered simple triangles {a,b,c} in the undirected projection of edges with tag != 7 (deduplicated simple undirected edges, ignoring self-loops)
    uint64_t triangle_weight_sum; // exact sum over those unique triangles of (min_w(a,b) + min_w(b,c) + min_w(a,c)), where min_w(x,y) is minimum weight among active (tag != 7) undirected edges between x and y
} GraphAnalyticsResult;

// Answers all Q directed shortest-path queries into out_dist[0..num_queries-1] (UINT64_MAX if unreachable)
// AND fills *out_result with exact undirected triangle statistics.
void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
);

#ifdef __cplusplus
}
#endif

#endif // O4_C11_GRAPH_ANALYTICS_CONTRACT_H
