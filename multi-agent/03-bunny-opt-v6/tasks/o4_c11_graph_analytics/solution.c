#include "contract.h"

#include <stdint.h>
#include <stdlib.h>

typedef struct {
    int32_t to;
    uint32_t w;
} SimpleAdjEdge;

typedef struct {
    SimpleAdjEdge *items;
    int32_t len;
    int32_t cap;
} AdjList;

static void adj_add_or_min(AdjList *list, int32_t to, uint32_t w) {
    for (int32_t i = 0; i < list->len; ++i) {
        if (list->items[i].to == to) {
            if (w < list->items[i].w) {
                list->items[i].w = w;
            }
            return;
        }
    }
    if (list->len == list->cap) {
        int32_t new_cap = list->cap ? list->cap * 2 : 8;
        SimpleAdjEdge *next = (SimpleAdjEdge *)realloc(
            list->items, (size_t)new_cap * sizeof(SimpleAdjEdge));
        if (!next) {
            abort();
        }
        list->items = next;
        list->cap = new_cap;
    }
    list->items[list->len].to = to;
    list->items[list->len].w = w;
    list->len++;
}

static uint64_t naive_bellman_ford(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    PathQuery q,
    uint64_t *dist
) {
    if (q.src == q.dst) {
        return 0;
    }
    for (int32_t i = 0; i < num_nodes; ++i) {
        dist[i] = UINT64_MAX;
    }
    dist[q.src] = 0;

    for (int32_t iter = 0; iter < num_nodes - 1; ++iter) {
        int changed = 0;
        for (int32_t e = 0; e < num_edges; ++e) {
            const GraphEdge *ge = &edges[e];
            if (((1u << ge->tag) & q.forbidden_mask) != 0) {
                continue;
            }
            uint64_t du = dist[ge->u];
            if (du == UINT64_MAX) {
                continue;
            }
            uint64_t cand = du + (uint64_t)ge->w;
            if (cand < dist[ge->v]) {
                dist[ge->v] = cand;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }
    return dist[q.dst];
}

static void naive_triangle_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    GraphAnalyticsResult *out_result
) {
    out_result->triangle_count = 0;
    out_result->triangle_weight_sum = 0;
    if (num_nodes < 3 || num_edges < 3) {
        return;
    }

    AdjList *adj = (AdjList *)calloc((size_t)num_nodes, sizeof(AdjList));
    if (!adj) {
        abort();
    }

    // Build deduplicated undirected upper-triangular adjacency lists (a < b)
    for (int32_t e = 0; e < num_edges; ++e) {
        const GraphEdge *ge = &edges[e];
        if (ge->tag == 7 || ge->u == ge->v) {
            continue;
        }
        int32_t a = ge->u < ge->v ? ge->u : ge->v;
        int32_t b = ge->u < ge->v ? ge->v : ge->u;
        adj_add_or_min(&adj[a], b, ge->w);
    }

    uint64_t tri_count = 0;
    uint64_t tri_wsum = 0;

    for (int32_t a = 0; a < num_nodes; ++a) {
        const AdjList *la = &adj[a];
        for (int32_t i = 0; i < la->len; ++i) {
            int32_t b = la->items[i].to;
            uint32_t wab = la->items[i].w;
            for (int32_t j = i + 1; j < la->len; ++j) {
                int32_t c = la->items[j].to;
                uint32_t wac = la->items[j].w;
                int32_t lo = b < c ? b : c;
                int32_t hi = b < c ? c : b;
                const AdjList *llo = &adj[lo];
                for (int32_t k = 0; k < llo->len; ++k) {
                    if (llo->items[k].to == hi) {
                        tri_count++;
                        tri_wsum += (uint64_t)wab + (uint64_t)wac + (uint64_t)llo->items[k].w;
                        break;
                    }
                }
            }
        }
    }

    for (int32_t i = 0; i < num_nodes; ++i) {
        free(adj[i].items);
    }
    free(adj);

    out_result->triangle_count = tri_count;
    out_result->triangle_weight_sum = tri_wsum;
}

void run_graph_analytics(
    int32_t num_nodes,
    int32_t num_edges,
    const GraphEdge *edges,
    int32_t num_queries,
    const PathQuery *queries,
    uint64_t *out_dist,
    GraphAnalyticsResult *out_result
) {
    if (num_nodes <= 0) {
        for (int32_t q = 0; q < num_queries; ++q) {
            out_dist[q] = (queries[q].src == queries[q].dst) ? 0 : UINT64_MAX;
        }
        out_result->triangle_count = 0;
        out_result->triangle_weight_sum = 0;
        return;
    }

    uint64_t *dist = (uint64_t *)malloc((size_t)num_nodes * sizeof(uint64_t));
    if (!dist) {
        abort();
    }

    for (int32_t q = 0; q < num_queries; ++q) {
        out_dist[q] = naive_bellman_ford(num_nodes, num_edges, edges, queries[q], dist);
    }

    free(dist);
    naive_triangle_analytics(num_nodes, num_edges, edges, out_result);
}
