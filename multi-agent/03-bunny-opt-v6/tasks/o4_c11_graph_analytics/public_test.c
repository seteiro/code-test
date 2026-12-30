#include "contract.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void fail_msg(const char *msg) {
    fprintf(stderr, "PUBLIC_TEST_FAIL: %s\n", msg);
    exit(1);
}

static void test_handcrafted(void) {
    // 6 nodes:
    // Active undirected edges (tag != 7):
    //   {0,1}: min_w = 4 (edges: 0->1 w=10 tag=0, 0->1 w=4 tag=1, 1->0 w=7 tag=2)
    //   {1,2}: min_w = 5 (edges: 1->2 w=5 tag=0, 2->1 w=9 tag=3)
    //   {0,2}: min_w = 6 (edges: 2->0 w=6 tag=0, 0->2 w=20 tag=4)
    //   {2,3}: min_w = 3 (edges: 2->3 w=3 tag=2)
    //   {1,3}: min_w = 8 (edges: 1->3 w=8 tag=0)
    //   {0,4}: only tag=7 edge (0->4 w=2 tag=7) -> ignored for triangles, allowed in paths unless bit 7 set!
    //   {1,4}: (4->1 w=2 tag=0)
    //   {0,0}: self-loop (0->0 w=1 tag=0) -> ignored for triangles
    //   node 5: isolated
    //
    // Triangles in active simple graph (tag != 7):
    //   1) {0,1,2}: 4 + 5 + 6 = 15
    //   2) {1,2,3}: 5 + 3 + 8 = 16
    //   Total triangles = 2, weight sum = 31.
    const GraphEdge edges[] = {
        {0, 1, 10, 0},
        {0, 1,  4, 1},
        {1, 0,  7, 2},
        {1, 2,  5, 0},
        {2, 1,  9, 3},
        {2, 0,  6, 0},
        {0, 2, 20, 4},
        {2, 3,  3, 2},
        {1, 3,  8, 0},
        {0, 4,  2, 7},
        {4, 1,  2, 0},
        {0, 0,  1, 0},
    };
    const int32_t E = (int32_t)(sizeof(edges) / sizeof(edges[0]));

    const PathQuery queries[] = {
        // 0 -> 3, no forbidden: 0->4(2,tag7)->1(2,tag0)->2(5,tag0)->3(3,tag2) = 12; OR 0->1(4,tag1)->2(5)->3(3)=12; OR 0->1(4)->3(8)=12 -> 12
        {0, 3, 0x00},
        // 0 -> 3, forbid tag 1 & tag 7 (mask 0x82): 0->1(10,tag0)->2(5,tag0)->3(3,tag2) = 18; 0->1(10)->3(8)=18 -> 18
        {0, 3, (1u << 1) | (1u << 7)},
        // 0 -> 3, forbid tag 0 & tag 2 (mask 0x05): 0->2(20,tag4) cannot reach 3; 0->1(4,tag1) cannot reach 3 -> UINT64_MAX
        {0, 3, (1u << 0) | (1u << 2)},
        // 0 -> 1, forbid tag 0 & tag 1 (mask 0x03): takes 0->2(20,tag4)->1(9,tag3) = 29
        {0, 1, (1u << 0) | (1u << 1)},
        // 0 -> 1, forbid tag 0, 1 & 3 (mask 0x0B): unreachable -> UINT64_MAX
        {0, 1, (1u << 0) | (1u << 1) | (1u << 3)},
        // 0 -> 1, forbid tag 0 only (mask 0x01): 0->1(4,tag1) = 4
        {0, 1, (1u << 0)},
        // 0 -> 5 unreachable
        {0, 5, 0x00},
        // 5 -> 5 with all tags forbidden -> 0
        {5, 5, 0xFF},
        // 2 -> 4, no forbidden: 2->0(6,tag0)->4(2,tag7) = 8
        {2, 4, 0x00},
        // 2 -> 4, forbid tag 7 -> unreachable
        {2, 4, (1u << 7)},
    };
    const int32_t Q = (int32_t)(sizeof(queries) / sizeof(queries[0]));
    const uint64_t expected_dist[] = {
        12,
        18,
        UINT64_MAX,
        29,
        UINT64_MAX,
        4,
        UINT64_MAX,
        0,
        8,
        UINT64_MAX,
    };

    uint64_t out_dist[10];
    GraphAnalyticsResult res = {0, 0};
    run_graph_analytics(6, E, edges, Q, queries, out_dist, &res);

    for (int32_t i = 0; i < Q; ++i) {
        if (out_dist[i] != expected_dist[i]) {
            fprintf(stderr, "Query %d mismatch: got %" PRIu64 ", expected %" PRIu64 "\n",
                    i, out_dist[i], expected_dist[i]);
            fail_msg("handcrafted query mismatch");
        }
    }
    if (res.triangle_count != 2 || res.triangle_weight_sum != 31) {
        fprintf(stderr, "Triangle mismatch: got (%" PRIu64 ", %" PRIu64 "), expected (2, 31)\n",
                res.triangle_count, res.triangle_weight_sum);
        fail_msg("handcrafted triangle mismatch");
    }
}

static void test_complete_k6_64bit(void) {
    // Complete undirected K6 with large weights (1000000000 + u + v) -> tests 64-bit weight sum.
    // Also add parallel heavier edges and a tag=7 lighter edge (which must NOT affect triangle min_w).
    GraphEdge edges[200];
    int32_t E = 0;
    const uint32_t BASE = 1000000000u;
    for (int32_t u = 0; u < 6; ++u) {
        for (int32_t v = u + 1; v < 6; ++v) {
            uint32_t w = BASE + (uint32_t)(u * 10 + v);
            edges[E++] = (GraphEdge){u, v, w + 50u, 2};
            edges[E++] = (GraphEdge){v, u, w, 1};
            edges[E++] = (GraphEdge){u, v, 1u, 7}; // tag=7 must NOT reduce triangle min_w
        }
    }

    PathQuery queries[2] = {
        {0, 5, 0x00},       // tag 7 edge 0->5 has weight 1
        {0, 5, (1u << 7)},  // without tag 7: 0->5 w=BASE+5+50
    };
    uint64_t out_dist[2];
    GraphAnalyticsResult res = {0, 0};
    run_graph_analytics(6, E, edges, 2, queries, out_dist, &res);

    if (out_dist[0] != 1 || out_dist[1] != (uint64_t)(BASE + 55u)) {
        fprintf(stderr, "K6 dist mismatch: got (%" PRIu64 ", %" PRIu64 ")\n", out_dist[0], out_dist[1]);
        fail_msg("K6 query mismatch");
    }

    uint64_t exp_cnt = 0;
    uint64_t exp_sum = 0;
    for (int32_t a = 0; a < 6; ++a) {
        for (int32_t b = a + 1; b < 6; ++b) {
            for (int32_t c = b + 1; c < 6; ++c) {
                exp_cnt++;
                exp_sum += (uint64_t)(BASE + (uint32_t)(a * 10 + b))
                         + (uint64_t)(BASE + (uint32_t)(b * 10 + c))
                         + (uint64_t)(BASE + (uint32_t)(a * 10 + c));
            }
        }
    }
    if (res.triangle_count != exp_cnt || res.triangle_weight_sum != exp_sum) {
        fprintf(stderr, "K6 tri mismatch: got (%" PRIu64 ", %" PRIu64 "), expected (%" PRIu64 ", %" PRIu64 ")\n",
                res.triangle_count, res.triangle_weight_sum, exp_cnt, exp_sum);
        fail_msg("K6 triangle mismatch");
    }
}

int main(void) {
    test_handcrafted();
    test_complete_k6_64bit();
    printf("PUBLIC_CHECK_OK\n");
    return 0;
}
