/* The installed implementation and its source-level variants share both helpers.
 * Two alternative policies use the same intrusive instance and registry records. */
#if QUEUE_POLICY == 0
static inline void add_start(struct gb_scopes *r, struct scope_instance *n)
{
    enqueue(r, n, SCHEDULE_START);
}
static inline void drop_start(struct gb_scopes *r, struct scope_instance *n)
{
    unschedule(r, n);
}
static inline struct scope_instance *pick_start(struct gb_scopes *r, bool blocked)
{
    (void)blocked;
    return first_start(r);
}
#else
static void add_start(struct gb_scopes *r, struct scope_instance *n)
{
    if (n->scheduled == SCHEDULE_START || n->scheduled == SCHEDULE_START_TREE)
        return;
    if (n->scheduled != SCHEDULE_NONE)
        unschedule(r, n);
#if QUEUE_POLICY == 1
    n->scheduled = SCHEDULE_START;
    if (!r->starts.head || (r->start_min && start_compare(n, r->start_min) < 0))
        r->start_min = n;
    append_queue(&r->starts, n);
#else
    n->wake = n->deadline;
    if (RB_INSERT(scope_waits, &r->start_tree, n))
        abort();
    if (!r->start_min || wait_compare(n, r->start_min) < 0)
        r->start_min = n;
    n->scheduled = SCHEDULE_START_TREE;
#endif
}
static void drop_start(struct gb_scopes *r, struct scope_instance *n)
{
#if QUEUE_POLICY == 1
    unlink_queue(&r->starts, n);
    if (r->start_min == n)
        r->start_min = nullptr;
#else
    if (r->start_min == n)
        r->start_min = RB_NEXT(scope_waits, &r->start_tree, n);
    (void)RB_REMOVE(scope_waits, &r->start_tree, n);
#endif
    n->scheduled = SCHEDULE_NONE;
}
static struct scope_instance *pick_start(struct gb_scopes *r, bool blocked)
{
#if QUEUE_POLICY == 1
    if (!blocked)
        return r->starts.head;
    if (!r->start_min && r->starts.head) {
        struct scope_instance *min = r->starts.head;
        for (struct scope_instance *n = min->queue_next; n; n = n->queue_next)
            if (start_compare(n, min) < 0)
                min = n;
        r->start_min = min;
    }
#else
    (void)blocked;
#endif
    return r->start_min;
}
#endif
