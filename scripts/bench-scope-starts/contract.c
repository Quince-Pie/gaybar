/* Compile alongside the production static archive, with assertions enabled. */
#include <assert.h>
#include <stdio.h>
#ifndef SCOPES_IMPLEMENTATION
#define SCOPES_IMPLEMENTATION "broker/scopes.c"
#endif
#include SCOPES_IMPLEMENTATION

static void exercise(bool gate_cache, bool known_broken)
{
    uint64_t now, next;
    assert(gb_sys_monotonic(&now) == 0);
    struct binding_group group = {};
    struct scope_binding binding = {.group = &group};
    struct scope_context context = {.live = true, .starting = 3};
    struct cache_request pending = {.target = 1};
    struct gb_scopes scopes = {
        .owner = &scope_owner,
        .options = {.starting_limit = 1, .backend.cache_directory = -1},
        .cache = gate_cache ? &pending : nullptr,
        .starting = gate_cache ? 0 : 1,
        .custom_restart = true,
        .options.restart.disabled = true,
    };
    struct scope_instance requests[3] = {
        {.id = 7, .deadline = now + 60'000'000'000},
        {.id = 9, .deadline = now - 1},
        {.id = 11, .deadline = now + 30'000'000'000},
    };
    for (size_t i = 0; i < 3; ++i) {
        requests[i].context = &context;
        requests[i].binding = &binding;
        requests[i].references = 1;
        enqueue(&scopes, &requests[i], SCHEDULE_START);
    }
    assert(gb_scopes_wait_deadline(&scopes, UINT64_MAX, &next) == 0);
    bool selected_short = next == requests[1].deadline;
    assert(gb_scopes_progress(&scopes, 1) == 0);
    bool completed_short =
        requests[1].error == -ETIMEDOUT && requests[1].closed && requests[1].failed;
    assert(!requests[0].error && !requests[0].closed && !requests[2].error && !requests[2].closed);
    printf("%s earliest short=%d, expired the precise provider=%d\n",
           gate_cache ? "file operation pending" : "worker pool occupied", selected_short,
           completed_short);
    assert(selected_short != known_broken && completed_short != known_broken);
    if (known_broken)
        return;
    assert(gb_scopes_wait_deadline(&scopes, UINT64_MAX, &next) == 0 &&
           next == requests[2].deadline);
    assert(gb_scopes_wait_deadline(&scopes, now, &next) == 0 && next == now);
    unschedule(&scopes, &requests[2]);
    assert(gb_scopes_wait_deadline(&scopes, UINT64_MAX, &next) == 0 &&
           next == requests[0].deadline);
    scopes.cache = nullptr;
    scopes.starting = 0;
    assert(gb_scopes_wait_deadline(&scopes, UINT64_MAX, &next) == 0 && next == 0);
}

#ifndef OLD_START_FIFO
static void exercise_retirement_and_ties(void)
{
    struct scope_context context = {.live = true};
    struct binding_group group = {};
    struct scope_binding binding = {.group = &group};
    struct gb_scopes r = {.owner = &scope_owner, .options.starting_limit = 1, .starting = 1};
    struct scope_instance nodes[] = {
        {.id = 3, .deadline = 10},  {.id = 31, .deadline = 50}, {.id = 99, .deadline = 90},
        {.id = 19, .deadline = 50}, {.id = 71, .deadline = 50},
    };
    for (size_t i = 0; i < sizeof(nodes) / sizeof(*nodes); ++i) {
        nodes[i].context = &context;
        nodes[i].binding = &binding;
        nodes[i].references = 1;
        enqueue(&r, &nodes[i], SCHEDULE_START);
        enqueue(&r, &nodes[i], SCHEDULE_START);
    }
    assert(first_start(&r) == &nodes[0]);
    assert(nodes[3].scheduled == SCHEDULE_START_TREE && nodes[4].scheduled == SCHEDULE_START_TREE);
    assert(retire_instance(&r, &nodes[0], false) == 0);
    assert(nodes[0].retiring && nodes[0].closed && nodes[0].scheduled == SCHEDULE_READY);
    assert(retire_instance(&r, &nodes[0], false) == 0);
    unschedule(&r, &nodes[0]);
    assert(!r.ready.head && first_start(&r) == &nodes[3]);
    wait_at(&r, &nodes[3], 500);
    assert(r.earliest == &nodes[3] && first_start(&r) == &nodes[1]);
    enqueue(&r, &nodes[3], SCHEDULE_START);
    assert(!r.earliest && first_start(&r) == &nodes[3]);
    assert(retire_instance(&r, &nodes[3], false) == 0);
    assert(nodes[3].closed && nodes[3].deadline == 0 && r.ready.head == &nodes[3]);
    unschedule(&r, &nodes[3]);
    assert(first_start(&r) == &nodes[1]);
    unschedule(&r, &nodes[1]);
    assert(first_start(&r) == &nodes[4]);
    unschedule(&r, &nodes[2]);
    assert(!r.starts.head && r.start_min == &nodes[4]);
    struct cache_request pending = {.target = 1};
    r.cache = &pending;
    r.options.backend.cache_directory = -1;
    uint64_t when;
    assert(gb_scopes_wait_deadline(&r, UINT64_MAX, &when) == 0 && when == 50);
    r.cache = nullptr;
    assert(gb_scopes_progress(&r, 1) == 0);
    assert(nodes[4].closed && nodes[4].error == -ETIMEDOUT);
    puts("stable cross-index ties, duplicate enqueue, waiting and retiring list/tree nodes passed");
}
#endif

int main(int argc, char **argv)
{
    bool known_broken = argc == 2 && strcmp(argv[1], "--expect-head-mask") == 0;
    exercise(false, known_broken);
    exercise(true, known_broken);
#ifndef OLD_START_FIFO
    if (!known_broken)
        exercise_retirement_and_ties();
#endif
}
