#ifndef GAYBAR_SCENE_BUDGET_H
#define GAYBAR_SCENE_BUDGET_H
#include <errno.h>
#include <stddef.h>
/* Optional owner-controlled quota growth. The callback may retire independent
 * caches, then authorize a new ceiling. It must not re-enter or mutate the
 * requesting allocator. The record and owner are borrowed through the operation. */
struct gb_workspace_reclaimer {
    void *owner;
    int (*reserve)(void *owner, size_t required, size_t *budget);
};
static inline int gb_workspace_grow(const struct gb_workspace_reclaimer *reclaimer, size_t required,
                                    size_t *budget)
{
    if (required <= *budget)
        return 0;
    if (!reclaimer)
        return -ENOSPC;
    if (!reclaimer->reserve)
        return -EINVAL;
    size_t proposed = *budget;
    int r = reclaimer->reserve(reclaimer->owner, required, &proposed);
    if (r)
        return r < 0 ? r : -EPROTO;
    if (proposed < required)
        return -ENOSPC;
    *budget = proposed;
    return 0;
}
#endif
