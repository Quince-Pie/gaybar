#ifndef GAYBAR_SCENE_FLOW_H
#define GAYBAR_SCENE_FLOW_H
#include "flex.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
enum gb_flow_align : uint8_t {
    GB_FLOW_START,
    GB_FLOW_END,
    GB_FLOW_CENTER,
    GB_FLOW_STRETCH,
    GB_FLOW_BASELINE
};
enum gb_flow_pack : uint8_t {
    GB_FLOW_PACK_START,
    GB_FLOW_PACK_END,
    GB_FLOW_PACK_CENTER,
    GB_FLOW_PACK_BETWEEN,
    GB_FLOW_PACK_AROUND,
    GB_FLOW_PACK_EVENLY,
    GB_FLOW_PACK_STRETCH
};
struct gb_flow_item {
    struct gb_flex_item main;
    double main_before, main_after, cross_before, cross_after;
    int64_t priority;
    enum gb_flow_align align;
    bool elidable;
};
struct gb_flow_options {
    double main, cross, gap, line_gap; /* +infinity means auto extent, gaps finite >= 0. */
    enum gb_flow_pack justify, align_content;
    bool wrap, elide;
};
struct gb_flow_measurement {
    double cross, baseline;  /* Natural cross size and first baseline, in logical units. */
    double minimum, maximum; /* Cross bounds resolved under the definite main size. */
};
/* A renderer-owned query: main is definite; cross is +infinity for natural
 * measurement or the definite stretched size. The callback must preserve the
 * input/scratch/output arrays, return finite nonnegative cross size and a finite
 * baseline, finite nonnegative minimum and maximum >= minimum (possibly +inf).
 * Bounds may depend on main but must remain stable when the same query is
 * stretched in cross. Honor definite box constraints in descendant layout.
 * Baselines may lie outside the box. Cross measurement need not perform paint. */
typedef int (*gb_flow_measure)(void *user, size_t item, double main, double cross,
                               struct gb_flow_measurement *measurement);
enum { GB_FLOW_HIDDEN = 1 };
struct gb_flow_box {
    double main, cross, main_size, cross_size;
    uint64_t flags;
};
struct gb_flow_result {
    double main, cross;
    double natural_cross; /* Completed natural line extents before cross packing/stretch. */
    double min_main, max_main, min_cross, max_cross; /* Union of visible border boxes. */
    size_t lines, visible;
};
struct gb_flow_cursor;
struct gb_flow_query {
    const struct gb_flow_cursor *owner;
    size_t item, serial;
    double main, cross;
};
/* One complete row/column flow operation on already measured main-axis items.
 * Greedy wrapping preserves declaration order and uses bounded preferred sizes
 * plus margins/gaps. Each line uses gb_flex_allocate. Negative finite margins
 * are supported; sizes and gaps are nonnegative. Cross measurement follows main
 * allocation, then line alignment and optional stretching. This is the native
 * bar flow contract, not a claim of browser CSS flexbox conformance.
 *
 * Optional elision preserves nonelidable items and all size bounds. For nowrap,
 * hide lowest-priority eligible items until minimum sizes fit (later items lose
 * equal-priority ties), then distribute among survivors. For wrapping, only an
 * individually oversized eligible item needs main-axis elision. Cross overflow
 * is reported through bounds; clipping/scrolling are separate policies.
 *
 * All arrays are disjoint. Scratch has gb_flow_scratch_size(count) bytes and
 * max_align_t alignment. No allocation/recursion. Failure leaves boxes/result
 * unchanged, including callback failures. Scratch is unspecified after return.
 * FE_TONEAREST and no fast-math are required, as for gb_flex_allocate. */
int gb_flow_scratch_size(size_t count, size_t *bytes);
/* Explicit owner-thread continuation for nested layout. begin retains borrows
 * until completion/abandonment. next returns 1 with a measurement request, 2
 * after atomic publication, or a negative failure. A pending request is stable
 * until answered. answer rejects stale/mismatched requests without consuming
 * the pending request. There is no native recursion, replay of completed line
 * allocation, heap ownership, or cleanup required when abandoning a cursor.
 * Query identity belongs to this cursor lifetime only; not an asynchronous IPC
 * token. Structural loops and one line's allocator are not hard-real-time steps. */
int gb_flow_begin(const struct gb_flow_item *items, size_t count,
                  const struct gb_flow_options *options, void *scratch, size_t scratch_bytes,
                  struct gb_flow_box *boxes, struct gb_flow_result *result,
                  struct gb_flow_cursor **cursor);
int gb_flow_next(struct gb_flow_cursor *cursor, struct gb_flow_query *query);
int gb_flow_answer(struct gb_flow_cursor *cursor, const struct gb_flow_query *query,
                   const struct gb_flow_measurement *measurement);
/* Synchronous adapter over the exact same continuation. */
int gb_flow_allocate(const struct gb_flow_item *items, size_t count,
                     const struct gb_flow_options *options, gb_flow_measure measure, void *user,
                     void *scratch, size_t scratch_bytes, struct gb_flow_box *boxes,
                     struct gb_flow_result *result);
#ifdef __cplusplus
}
#endif
#endif
