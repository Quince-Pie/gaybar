/* Ordered requests use the view's still-unused predecessor/successor links.
 * Mixed deadlines use a dense array and cache its minimum across a dispatch
 * batch. Repeated minimum loss promotes the same array to an indexed heap. */
#ifndef GAYBAR_APP_CONFIGURE_WAIT_H
#define GAYBAR_APP_CONFIGURE_WAIT_H
#include <errno.h>
#include <stdckdint.h>
#include <stdint.h>
#include <stdlib.h>

struct configure_wait {
    struct view *view;
    uint64_t deadline;
};
struct configure_queue {
    union {
        struct {
            struct view *first, *last;
        };
        struct {
            struct view *winner;
            size_t scan_credit;
        };
    };
    struct configure_wait *entries;
    size_t count, capacity, planned;
    union {
        size_t ordering_credit;
        uint64_t lower;
    };
    bool heap;
};
static int configure_storage(struct configure_queue *q, size_t roles)
{
    if (roles <= q->capacity)
        return 0;
    size_t bytes;
    if (ckd_mul(&bytes, roles, sizeof(*q->entries)))
        return -EOVERFLOW;
    void *entries = realloc(q->entries, bytes);
    if (!entries)
        return -ENOMEM;
    q->entries = entries;
    q->capacity = roles;
    return 0;
}
static int configure_reserve(struct configure_queue *q, size_t roles)
{
    if (roles > SIZE_MAX / sizeof(*q->entries))
        return -EOVERFLOW;
    if (roles < q->count)
        return -EINVAL;
    if (q->entries) {
        int r = configure_storage(q, roles);
        if (r)
            return r;
    } else if (roles > q->planned)
        q->ordering_credit += roles - q->planned;
    else if (q->ordering_credit > roles)
        q->ordering_credit = roles;
    q->planned = roles;
    return 0;
}
static void configure_clear(struct configure_queue *q)
{
    while (!q->entries && q->first) {
        struct view *v = q->first;
        q->first = v->configure_after;
        v->configure_before = v->configure_after = nullptr;
        v->configure_until = 0;
    }
    if (q->entries)
        for (size_t i = 0; i < q->count; ++i)
            q->entries[i].view->configure_position = 0;
    free(q->entries);
    *q = (struct configure_queue){};
}
static void configure_place(struct configure_queue *q, size_t i, struct configure_wait entry)
{
    q->entries[i] = entry;
    entry.view->configure_position = i + 1;
}
static void configure_up(struct configure_queue *q, size_t index, struct configure_wait entry)
{
    while (index) {
        size_t parent = (index - 1) / 2;
        if (q->entries[parent].deadline <= entry.deadline)
            break;
        configure_place(q, index, q->entries[parent]);
        index = parent;
    }
    configure_place(q, index, entry);
}
static void configure_down(struct configure_queue *q, size_t index, struct configure_wait entry)
{
    while (index < q->count / 2) {
        size_t child = index * 2 + 1;
        if (child + 1 < q->count && q->entries[child + 1].deadline < q->entries[child].deadline)
            ++child;
        if (entry.deadline <= q->entries[child].deadline)
            break;
        configure_place(q, index, q->entries[child]);
        index = child;
    }
    configure_place(q, index, entry);
}
static uint64_t configure_due(uint64_t now, uint64_t timeout)
{
    uint64_t deadline;
    if (ckd_add(&deadline, now, timeout) || deadline == UINT64_MAX)
        deadline = UINT64_MAX - 1;
    return deadline;
}
static bool configure_link(struct configure_queue *q, struct view *v, uint64_t due)
{
    struct view *before = q->last, *after = nullptr;
    if (before && due < before->configure_until) {
        before = nullptr;
        after = q->first;
        if (due > after->configure_until) {
            if (due - after->configure_until <= q->last->configure_until - due) {
                before = after;
                after = after->configure_after;
                while (after->configure_until < due) {
                    if (!q->ordering_credit)
                        return false;
                    --q->ordering_credit;
                    before = after;
                    after = after->configure_after;
                }
            } else {
                after = q->last;
                before = after->configure_before;
                while (due < before->configure_until) {
                    if (!q->ordering_credit)
                        return false;
                    --q->ordering_credit;
                    after = before;
                    before = before->configure_before;
                }
            }
        }
    }
    v->configure_until = due;
    v->configure_before = before;
    v->configure_after = after;
    if (before)
        before->configure_after = v;
    else
        q->first = v;
    if (after)
        after->configure_before = v;
    else
        q->last = v;
    ++q->count;
    return true;
}
static int configure_insert(struct configure_queue *q, struct view *v, uint64_t now,
                            uint64_t timeout)
{
    if (q->count >= q->planned || v->configure_position || !timeout)
        abort();
    uint64_t deadline = configure_due(now, timeout);
    if (!q->entries) {
        if (configure_link(q, v, deadline))
            return 0;
        int r = configure_storage(q, q->planned);
        if (r)
            return r;
        size_t i = 0;
        struct view *winner = q->first;
        while (q->first) {
            struct view *member = q->first;
            q->first = member->configure_after;
            member->configure_before = member->configure_after = nullptr;
            configure_place(q, i++, (struct configure_wait){member, member->configure_until});
        }
        q->winner = winner;
        q->lower = q->entries[0].deadline;
        q->scan_credit = 2 * q->planned; /* Planned records already fit SIZE_MAX / sizeof(entry). */
    }
    struct configure_wait entry = {v, deadline};
    if (q->heap)
        configure_up(q, q->count++, entry);
    else {
        if (!q->count || deadline <= q->lower) {
            q->winner = v;
            q->lower = deadline;
        }
        configure_place(q, q->count++, entry);
    }
    return 0;
}
static void configure_remove(struct configure_queue *q, struct view *v)
{
    if (!q->entries) {
        if (v->configure_before)
            v->configure_before->configure_after = v->configure_after;
        else
            q->first = v->configure_after;
        if (v->configure_after)
            v->configure_after->configure_before = v->configure_before;
        else
            q->last = v->configure_before;
        v->configure_before = v->configure_after = nullptr;
        v->configure_until = 0;
        --q->count;
        return;
    }
    size_t index = v->configure_position - 1;
    if (index >= q->count || q->entries[index].view != v)
        abort();
    v->configure_position = 0;
    struct configure_wait last = q->entries[--q->count];
    if (!q->heap) {
        if (index != q->count)
            configure_place(q, index, last);
        if (v == q->winner)
            q->winner = last.view != v && last.deadline == q->lower ? last.view : nullptr;
        return;
    }
    if (index == q->count)
        return;
    if (index && last.deadline < q->entries[(index - 1) / 2].deadline) {
        configure_up(q, index, last);
        return;
    }
    configure_down(q, index, last);
}
static struct view *configure_first(struct configure_queue *q)
{
    if (!q->entries || !q->count)
        return q->entries ? nullptr : q->first;
    if (!q->heap && !q->winner) {
        if (q->count > q->scan_credit) {
            for (size_t i = q->count / 2; i; --i)
                configure_down(q, i - 1, q->entries[i - 1]);
            q->heap = true;
        } else {
            struct configure_wait best = q->entries[0];
            for (size_t i = 1; i < q->count; ++i)
                if (q->entries[i].deadline < best.deadline)
                    best = q->entries[i];
            q->lower = best.deadline;
            q->winner = best.view;
            q->scan_credit -= q->count;
        }
    }
    return q->heap ? q->entries[0].view : q->winner;
}
static uint64_t configure_deadline(struct configure_queue *q)
{
    struct view *v = configure_first(q);
    if (!v)
        return UINT64_MAX;
    if (!q->entries)
        return v->configure_until;
    return q->heap ? q->entries[0].deadline : q->lower;
}
#endif
