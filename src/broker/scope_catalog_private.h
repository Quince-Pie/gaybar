static void release_binding(struct gb_scopes *r, struct scope_binding *b)
{
    struct binding_group *g = b->group;
    if (!--g->references) {
        r->allocation -= g->bytes;
        gb_declarations_destroy(&g->declarations);
        free_sized(g, g->bytes);
    }
}
void gb_scope_catalog_release(struct gb_scope_catalog **p)
{
    struct gb_scope_catalog *c = *p;
    if (!c)
        return;
    *p = nullptr;
    if (!--c->references) {
        struct gb_scopes *r = c->registry;
        for (uint32_t i = 0; i < c->count; ++i)
            release_binding(r, c->bindings[i]);
        --r->catalogs;
        r->allocation -= c->bytes;
        gb_declarations_destroy(&c->declarations);
        free_sized(c, c->bytes);
    }
}
bool gb_scope_catalog_same_lineage(const struct gb_scope_catalog *a,
                                   const struct gb_scope_catalog *b)
{
    return a && b && a->registry == b->registry && a->lineage == b->lineage;
}
void gb_scope_catalog_acquire(struct gb_scope_catalog *c)
{
    if (c) {
        if (c->references == SIZE_MAX)
            abort();
        ++c->references;
    }
}
static struct gb_bytes provider_key(const struct gb_declarations *d, uint32_t provider)
{
    struct gb_config_value value;
    if (gb_config_get(gb_declarations_input(d), gb_declarations_provider(d, provider)->source,
                      &value))
        abort();
    return value.key;
}
static int name_order(struct gb_bytes a, struct gb_bytes b)
{
    size_t bytes = a.length < b.length ? a.length : b.length;
    int r = bytes ? memcmp(a.data, b.data, bytes) : 0;
    return r ? r : (a.length > b.length) - (a.length < b.length);
}
static int make_catalog(struct gb_scopes *r, struct gb_declarations *d,
                        struct gb_scope_catalog **out)
{
    uint32_t count = gb_declarations_provider_count(d);
    if (r->next_catalog == UINT64_MAX)
        return -EOVERFLOW;
    size_t bytes;
    if (ckd_mul(&bytes, (size_t)count, sizeof(struct scope_binding *)) ||
        ckd_add(&bytes, bytes, sizeof(struct gb_scope_catalog)))
        return -EOVERFLOW;
    size_t available = r->options.metadata_bytes - r->allocation;
    if (bytes > available)
        return -ENOSPC;
    struct gb_scope_catalog *c = calloc(1, bytes);
    if (!c)
        return -ENOMEM;
    c->registry = r;
    c->references = 1;
    c->bytes = bytes;
    c->count = count;
    c->declarations = d;
    uint32_t made = 0, old = 0;
    const struct gb_scope_catalog *a = r->active;
    for (uint32_t i = 0; i < count; ++i) {
        if (a && old < a->count) {
            struct gb_bytes name = provider_key(d, i);
            while (old < a->count) {
                int order = name_order(provider_key(a->declarations, old), name);
                if (order > 0)
                    break;
                uint32_t previous = old++;
                if (!order) {
                    bool group_changed =
                        share_group_enabled(r, a->declarations) != share_group_enabled(r, d) &&
                        provider_group_eligible(gb_declarations_provider_plan(d, i));
                    if (!group_changed &&
                        gb_declarations_same_provider(a->declarations, previous, d, i))
                        c->bindings[i] = a->bindings[previous];
                    break;
                }
            }
        }
        made += !c->bindings[i];
    }
    struct binding_group *g = nullptr;
    if (made) {
        size_t group_bytes;
        if (ckd_mul(&group_bytes, (size_t)made, sizeof(struct scope_binding)) ||
            ckd_add(&group_bytes, group_bytes, sizeof(*g))) {
            free(c);
            return -EOVERFLOW;
        }
        if (group_bytes > available - bytes) {
            free(c);
            return -ENOSPC;
        }
        g = malloc(group_bytes);
        if (!g) {
            free(c);
            return -ENOMEM;
        }
        *g = (struct binding_group){.declarations = d, .bytes = group_bytes};
        gb_declarations_acquire(d);
        r->allocation += group_bytes;
    }
    uint32_t at = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!c->bindings[i]) {
            struct scope_binding *b = &g->bindings[at++];
            *b = (struct scope_binding){g, i, a ? GB_SCHEMA_NONE : i};
            c->bindings[i] = b;
        }
        ++c->bindings[i]->group->references;
    }
    gb_declarations_acquire(d);
    r->allocation += bytes;
    ++r->catalogs;
    c->lineage = ++r->next_catalog;
    *out = c;
    return 0;
}
struct gb_scope_catalog *gb_scopes_current(struct gb_scopes *r)
{
    return r ? r->active : nullptr;
}
int gb_scopes_stage(struct gb_scopes *r, struct gb_declarations *d,
                    const struct gb_file_scan *files, struct gb_scope_catalog **out)
{
    int error = owned(r);
    if (error || !d || !out)
        return error ? error : -EINVAL;
    *out = nullptr;
    if (r->stopping || r->candidate)
        return r->stopping ? -ESHUTDOWN : -EBUSY;
    error = make_catalog(r, d, &r->candidate);
    if (!error) {
        r->candidate->files = files;
        *out = r->candidate;
    }
    return error;
}
static bool files_match(const struct gb_scope_catalog *c, const struct scope_instance *n)
{
    uint32_t i = gb_declarations_find_provider(
                 c->declarations,
                 provider_key(n->binding->group->declarations, n->binding->origin)),
             count = 0;
    const struct gb_file_stamp *files = gb_file_scan_provider(c->files, i, &count);
    return files && gb_configured_files_match(n->backend, files, count);
}
static const struct gb_decl_provider_plan *instance_plan(const struct scope_instance *n)
{
    return gb_declarations_provider_plan(n->binding->group->declarations, n->binding->origin);
}
static bool counted(const struct scope_instance *n)
{
    return n->keyed && !n->provisional && n->binding->active != GB_SCHEMA_NONE;
}
static bool eager(const struct gb_scopes *r, const struct scope_binding *b)
{
    return gb_declarations_provider(r->active->declarations, b->active)->start == GB_START_EAGER;
}
