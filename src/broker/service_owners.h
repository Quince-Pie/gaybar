#ifndef GAYBAR_SERVICE_OWNERS_H
#define GAYBAR_SERVICE_OWNERS_H
/* Included after the service/capability representation. Groups are immutable
 * identities retained by capabilities and optional native retirement leases;
 * tree removal never moves payloads. */
static int domain_compare(const struct domain *a, const struct domain *b)
{
    return (a->id > b->id) - (a->id < b->id);
}
RB_PROTOTYPE_STATIC(owner_tree, domain, tree, domain_compare)
RB_GENERATE_STATIC(owner_tree, domain, tree, domain_compare)

static struct domain *domain_find(struct gb_services *s, uint64_t id)
{
    struct domain key = {.id = id};
    return RB_FIND(owner_tree, &s->owners, &key);
}
static void owner_dequeue(struct gb_services *s, struct domain *d)
{
    if (d->pending_previous)
        d->pending_previous->pending_next = d->pending_next;
    else
        s->pending_owner_head = d->pending_next;
    if (d->pending_next)
        d->pending_next->pending_previous = d->pending_previous;
    else
        s->pending_owner_tail = d->pending_previous;
    d->pending_previous = d->pending_next = nullptr;
    --s->pending_owners;
}
static void owner_enqueue(struct gb_services *s, struct domain *d)
{
    d->pending_previous = s->pending_owner_tail;
    d->pending_next = nullptr;
    if (s->pending_owner_tail)
        s->pending_owner_tail->pending_next = d;
    else
        s->pending_owner_head = d;
    s->pending_owner_tail = d;
    ++s->pending_owners;
}
static int domain_get(struct gb_services *s, uint64_t id, struct domain **out)
{
    struct domain *d = domain_find(s, id);
    if (!d) {
        d = calloc(1, sizeof(*d));
        if (!d)
            return -ENOMEM;
        d->id = id;
        d->head = none;
        d->blocked_tail = none;
        if (RB_INSERT(owner_tree, &s->owners, d))
            abort();
        ++s->domains;
    }
    *out = d;
    return 0;
}
static void domain_maybe_free(struct gb_services *s, struct domain *d)
{
    if (d->live)
        return;
    if (d->head != none || d->blocked_tail != none)
        abort();
    if (d->phase == DOMAIN_DRAINING && d->drain_watch) {
        const struct gb_service_drain_watch *watch = d->drain_watch;
        d->drain_watch = nullptr;
        watch->notify(watch->owner);
    }
    if (d->held || d->observers)
        return;
    if (d->phase == DOMAIN_ACTIVE)
        (void)RB_REMOVE(owner_tree, &s->owners, d);
    else if (d->phase == DOMAIN_REVOKING)
        owner_dequeue(s, d);
    --s->domains;
    free_sized(d, sizeof(*d));
}
static void owner_unlist(struct capability *cap)
{
    struct gb_services *s = cap->services;
    struct domain *d = cap->domain;
    if (cap->owner_previous != none)
        at(s, cap->owner_previous)->owner_next = cap->owner_next;
    else
        d->head = cap->owner_next;
    if (cap->owner_next != none)
        at(s, cap->owner_next)->owner_previous = cap->owner_previous;
    cap->owner_next = cap->owner_previous = none;
    if (d->head == none && d->phase == DOMAIN_REVOKING) {
        owner_dequeue(s, d);
        d->phase = DOMAIN_DRAINING;
    }
}
#endif
