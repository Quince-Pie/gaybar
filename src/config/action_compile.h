#include <linux/input-event-codes.h>
/* Schema implementation fragment. The existing source/cell interner preserves
 * shared lookups and diagnostics; action arguments have their own typed shape. */
enum { ARG_PENDING = 8, ARG_PENDING_LITERAL = 9 };
static uint32_t argument_tag(uint32_t source, uint32_t kind)
{
    if (source > GB_ARGUMENT_SOURCE_MASK || kind > 15)
        abort();
    return source | (kind << GB_ARGUMENT_SOURCE_BITS);
}
static int action_trigger(struct gb_declarations *d, uint32_t source,
                          enum gb_action_trigger *trigger, uint32_t *code)
{
    struct gb_bytes key = value(d, source).key, name = key;
    uint32_t colon = 0;
    while (colon < key.length && key.data[colon] != ':')
        ++colon;
    name.length = colon;
    *code = UINT32_MAX;
    if (equal(name, "click")) {
        *trigger = GB_TRIGGER_CLICK;
        *code = BTN_LEFT;
    } else if (equal(name, "secondary-click")) {
        *trigger = GB_TRIGGER_CLICK;
        *code = BTN_RIGHT;
    } else if (equal(name, "middle-click")) {
        *trigger = GB_TRIGGER_CLICK;
        *code = BTN_MIDDLE;
    } else if (equal(name, "primary-press")) {
        *trigger = GB_TRIGGER_PRESS;
        *code = BTN_LEFT;
    } else if (equal(name, "secondary-press")) {
        *trigger = GB_TRIGGER_PRESS;
        *code = BTN_RIGHT;
    } else if (equal(name, "middle-press")) {
        *trigger = GB_TRIGGER_PRESS;
        *code = BTN_MIDDLE;
    } else if (equal(name, "press"))
        *trigger = GB_TRIGGER_PRESS;
    else if (equal(name, "release"))
        *trigger = GB_TRIGGER_RELEASE;
    else if (equal(name, "axis"))
        *trigger = GB_TRIGGER_AXIS;
    else if (equal(name, "wheel"))
        *trigger = GB_TRIGGER_WHEEL;
    else if (equal(name, "enter"))
        *trigger = GB_TRIGGER_ENTER;
    else if (equal(name, "leave"))
        *trigger = GB_TRIGGER_LEAVE;
    else if (equal(name, "motion"))
        *trigger = GB_TRIGGER_MOTION;
    else if (equal(name, "key"))
        *trigger = GB_TRIGGER_KEY;
    else if (equal(name, "resize"))
        *trigger = GB_TRIGGER_RESIZE;
    else if (equal(name, "text-commit"))
        *trigger = GB_TRIGGER_TEXT_COMMIT;
    else
        return problem(d, source, -EINVAL, "unknown action trigger");
    if (colon == key.length)
        return 0;
    if ((*trigger > GB_TRIGGER_WHEEL && *trigger != GB_TRIGGER_KEY) ||
        equal(name, "secondary-click") || equal(name, "middle-click") ||
        equal(name, "primary-press") || equal(name, "secondary-press") ||
        equal(name, "middle-press"))
        return problem(d, source, -EINVAL, "this trigger has no code selector");
    struct gb_bytes suffix = {key.data + colon + 1, key.length - colon - 1};
    if (equal(suffix, "any")) {
        *code = UINT32_MAX;
        return 0;
    }
    if (!suffix.length)
        return problem(d, source, -EINVAL, "empty trigger code");
    uint32_t n = 0;
    for (uint32_t i = 0; i < suffix.length; ++i)
        if (suffix.data[i] < '0' || suffix.data[i] > '9' || ckd_mul(&n, n, 10) ||
            ckd_add(&n, n, suffix.data[i] - '0'))
            return problem(d, source, -ERANGE, "invalid trigger code");
    if ((*trigger == GB_TRIGGER_KEY && n == UINT32_MAX) ||
        (*trigger != GB_TRIGGER_KEY && n > (*trigger <= GB_TRIGGER_RELEASE ? UINT16_MAX : 1u)))
        return problem(d, source, -ERANGE, "trigger code outside its protocol range");
    *code = n;
    return 0;
}
static int action_event(struct binding_builder *b, uint32_t source, uint32_t *event)
{
    static const char *const names[GB_EVENT_FIELDS] = {"surface_x",
                                                       "surface_y",
                                                       "x",
                                                       "y",
                                                       "width",
                                                       "height",
                                                       "normalized_x",
                                                       "normalized_y",
                                                       "button",
                                                       "state",
                                                       "axis",
                                                       "value",
                                                       "time_ms",
                                                       "serial",
                                                       "seat",
                                                       "received_ns",
                                                       "keycode",
                                                       "keysym",
                                                       "modifiers",
                                                       "consumed",
                                                       "base_codepoint",
                                                       "composing",
                                                       "text",
                                                       "activation_token",
                                                       "screen_x",
                                                       "screen_y",
                                                       "columns",
                                                       "rows"};
    struct gb_bytes text;
    int r = string(b->d, source, false, &text);
    if (r)
        return r;
    for (uint32_t i = 0; i < GB_EVENT_FIELDS; ++i)
        if (equal(text, names[i])) {
            *event = i;
            b->plan.flags |= 1u << (i + 1);
            return 0;
        }
    return problem(b->d, source, -EINVAL, "unknown action event value");
}
static int action_cell(struct binding_builder *b, uint32_t source,
                       const struct binding_source_options *defaults, uint32_t *cell)
{
    struct gb_declarations *d = b->d;
    struct binding_source_options selected = *defaults;
    uint32_t field = source;
    if (value(d, source).kind == GB_CONFIG_TABLE) {
        static const char *const names[] = {"source", "field"};
        int r = fields(d, source, names, 2);
        if (r)
            return r;
        uint32_t override = member(d, source, "source");
        if (override != GB_SCHEMA_NONE && (r = source_options(d, override, &selected)))
            return r;
        field = member(d, source, "field");
    }
    struct gb_bytes column;
    int r = string(d, field, false, &column);
    return r ? r : binding_cell(b, &selected, column, source, cell);
}
static int action_condition_cell(struct binding_builder *b, uint32_t source,
                                 const struct binding_source_options *defaults,
                                 bool allow_shorthand, uint32_t *out_provider,
                                 uint32_t *out_field_node, uint32_t *out_cell, bool *out_negate)
{
    struct gb_declarations *d = b->d;
    struct binding_source_options selected = *defaults;
    uint32_t field = source;
    *out_negate = false;
    if (allow_shorthand && value(d, source).kind == GB_CONFIG_STRING) {
        struct gb_bytes column;
        int r = string(d, field, false, &column);
        if (r)
            return r;
        *out_provider = selected.provider;
        *out_field_node = field;
        return binding_cell(b, &selected, column, source, out_cell);
    }
    static const char *const names[] = {"source", "field", "negate"};
    int r = fields(d, source, names, 3);
    if (r)
        return r;
    uint32_t override = member(d, source, "source");
    if (override != GB_SCHEMA_NONE && (r = source_options(d, override, &selected)))
        return r;
    uint32_t neg_id = member(d, source, "negate");
    if (neg_id != GB_SCHEMA_NONE && (r = boolean(d, neg_id, out_negate)))
        return r;
    field = member(d, source, "field");
    struct gb_bytes column;
    if ((r = string(d, field, false, &column)))
        return r;
    *out_provider = selected.provider;
    *out_field_node = field;
    return binding_cell(b, &selected, column, source, out_cell);
}
static int action_arguments(struct binding_builder *b, uint32_t input, uint32_t origin,
                            const struct binding_source_options *defaults, uint32_t *first,
                            uint32_t *count, uint32_t *keys, uint32_t *texts, uint32_t *dynamic)
{
    struct gb_declarations *d = b->d;
    struct gb_decl_actions *a = &d->actions;
    if (a->node_count == UINT32_MAX)
        return -EOVERFLOW;
    int r = grow(d, (void **)&a->nodes, &a->node_capacity, a->node_count + 1, sizeof(*a->nodes));
    if (r)
        return r;
    *first = a->node_count++;
    *count = 1;
    *keys = *texts = 0;
    *dynamic = GB_SCHEMA_NONE;
    uint32_t last_dynamic = GB_SCHEMA_NONE;
    if (input == GB_SCHEMA_NONE) {
        a->nodes[*first] = (struct gb_argument_node){argument_tag(origin, GB_ARGUMENT_TABLE), 1, 0};
        return 0;
    }
    a->nodes[*first] = (struct gb_argument_node){argument_tag(input, ARG_PENDING), input, 0};
    for (uint32_t at = 0; at < *count; ++at) {
        struct gb_argument_node n = a->nodes[*first + at];
        uint32_t source = gb_argument_source(&n), actual = n.a;
        if (at && ckd_add(keys, *keys, value(d, source).key.length))
            return -EOVERFLOW;
        bool literal = (n.source_kind >> GB_ARGUMENT_SOURCE_BITS) == ARG_PENDING_LITERAL;
        struct gb_config_value v = value(d, actual);
        if (!literal && v.kind == GB_CONFIG_TABLE && v.children.count == 1) {
            uint32_t directive = v.children.first;
            struct gb_config_value operand = value(d, directive);
            if (equal(operand.key, "@literal")) {
                literal = true;
                actual = directive;
                v = operand;
            } else if (equal(operand.key, "@event")) {
                n.source_kind = argument_tag(source, GB_ARGUMENT_EVENT);
                r = action_event(b, directive, &n.a);
            } else if (equal(operand.key, "@cell")) {
                n.source_kind = argument_tag(source, GB_ARGUMENT_CELL);
                r = action_cell(b, directive, defaults, &n.a);
            } else if (equal(operand.key, "@row_id")) {
                struct binding_source_options selected = *defaults;
                if (operand.kind == GB_CONFIG_TABLE)
                    r = source_options(d, directive, &selected);
                else if (operand.kind != GB_CONFIG_BOOL || !operand.bits)
                    return problem(d, directive, -EINVAL,
                                   "@row_id requires true or a model source");
                n.source_kind = argument_tag(source, GB_ARGUMENT_CELL);
                if (!r)
                    r = intern_cell(b, &selected, (struct gb_bytes){}, directive, &n.a);
            }
            if (gb_argument_kind(&n) == GB_ARGUMENT_EVENT ||
                gb_argument_kind(&n) == GB_ARGUMENT_CELL) {
                n.b = GB_SCHEMA_NONE;
                if (r)
                    return r;
                if (last_dynamic == GB_SCHEMA_NONE)
                    *dynamic = at;
                else
                    a->nodes[*first + last_dynamic].b = at;
                last_dynamic = at;
                a->nodes[*first + at] = n;
                continue;
            }
        }
        if (v.kind == GB_CONFIG_TABLE || v.kind == GB_CONFIG_ARRAY) {
            uint32_t end, total;
            if (ckd_add(&end, *count, v.children.count) || ckd_add(&total, *first, end))
                return -EOVERFLOW;
            r = grow(d, (void **)&a->nodes, &a->node_capacity, total, sizeof(*a->nodes));
            if (r)
                return r;
            n = (struct gb_argument_node){argument_tag(source, v.kind == GB_CONFIG_TABLE
                                                                   ? GB_ARGUMENT_TABLE
                                                                   : GB_ARGUMENT_ARRAY),
                                          *count, v.children.count};
            for (uint32_t i = 0; i < v.children.count; ++i) {
                uint32_t child = v.children.first + i;
                a->nodes[*first + *count + i] = (struct gb_argument_node){
                    argument_tag(child, literal ? ARG_PENDING_LITERAL : ARG_PENDING), child, 0};
            }
            *count = end;
            a->node_count = total;
        } else {
            n = (struct gb_argument_node){argument_tag(source, GB_ARGUMENT_LITERAL), actual, 0};
            if ((v.kind == GB_CONFIG_STRING ||
                 (v.kind >= GB_CONFIG_DATE && v.kind <= GB_CONFIG_OFFSET_DATETIME)) &&
                ckd_add(texts, *texts, v.text.length))
                return -EOVERFLOW;
        }
        a->nodes[*first + at] = n;
    }
    return 0;
}
static int append_decl_action(struct gb_declarations *d, const struct gb_decl_action *item,
                              uint32_t *out_id)
{
    struct gb_decl_actions *a = &d->actions;
    if (a->count == UINT32_MAX)
        return -EOVERFLOW;
    int r = grow(d, (void **)&a->items, &a->capacity, a->count + 1, sizeof(*a->items));
    if (r)
        return r;
    *out_id = a->count;
    a->items[a->count++] = *item;
    return 0;
}
static void free_binding_pages(struct binding_builder *b)
{
    while (b->pages) {
        struct binding_page *page = b->pages;
        b->pages = page->next;
        b->d->allocation -= sizeof(*page);
        free_sized(page, sizeof(*page));
    }
}
static int emit_binding_companion(struct gb_declarations *d, struct gb_decl_node *node,
                                  uint32_t cond_source,
                                  const struct binding_source_options *defaults,
                                  bool allow_shorthand, uint32_t *companion_seq,
                                  uint32_t *out_action, bool *out_negate)
{
    if (*companion_seq == UINT32_MAX)
        return -EOVERFLOW;
    struct gb_decl_bindings *bindings = &d->bindings;
    struct binding_builder b = {.d = d,
                                .plan = {.first_source = bindings->source_count,
                                         .first_cell = bindings->cell_count,
                                         .first_part = bindings->part_count}};
    uint32_t prov = GB_SCHEMA_NONE, field_node = GB_SCHEMA_NONE, cell = GB_SCHEMA_NONE;
    int r = action_condition_cell(&b, cond_source, defaults, allow_shorthand, &prov, &field_node,
                                  &cell, out_negate);
    struct gb_decl_action carrier = {.source = cond_source,
                                     .provider = prov,
                                     .next_candidate = GB_SCHEMA_NONE,
                                     .when_ref = GB_SCHEMA_NONE,
                                     .name = field_node,
                                     .plan = GB_SCHEMA_NONE,
                                     .trigger = GB_TRIGGER_COMPANION,
                                     .code = (*companion_seq)++,
                                     .close_cell = GB_SCHEMA_NONE};
    if (!r)
        r = action_arguments(&b, GB_SCHEMA_NONE, cond_source, defaults, &carrier.arguments,
                             &carrier.count, &carrier.key_bytes, &carrier.text_bytes,
                             &carrier.dynamic);
    if (!r) {
        if (bindings->plan_count == UINT32_MAX)
            r = -EOVERFLOW;
        else
            r = grow(d, (void **)&bindings->plans, &bindings->plan_capacity,
                     bindings->plan_count + 1, sizeof(*bindings->plans));
        if (!r) {
            carrier.plan = bindings->plan_count;
            bindings->plans[bindings->plan_count++] = b.plan;
        }
    }
    free_binding_pages(&b);
    if (r)
        return r;
    if (b.plan.flags & GB_BIND_CURRENT_ROW) {
        node->flags |= GB_NODE_ACTION_ROW;
        if (!(node->flags & GB_NODE_ROW_CONTEXT))
            node->flags |= GB_NODE_REQUIRES_ROW;
    }
    return append_decl_action(d, &carrier, out_action);
}
static int compile_provider_candidate(struct gb_declarations *d, struct gb_decl_node *node,
                                      uint32_t input, enum gb_action_trigger effective_trigger,
                                      enum gb_action_trigger actual_trigger, uint32_t actual_code,
                                      bool forbid_events, bool allow_close_popup,
                                      uint32_t *out_action)
{
    struct gb_decl_action action = {.source = input,
                                    .provider = GB_SCHEMA_NONE,
                                    .next_candidate = GB_SCHEMA_NONE,
                                    .when_ref = GB_SCHEMA_NONE,
                                    .name = input,
                                    .plan = GB_SCHEMA_NONE,
                                    .trigger = actual_trigger,
                                    .code = actual_code,
                                    .close_cell = GB_SCHEMA_NONE};
    if (actual_trigger == GB_TRIGGER_TEXT_COMMIT)
        action.purpose = 0;
    struct gb_decl_bindings *bindings = &d->bindings;
    struct binding_builder b = {.d = d,
                                .plan = {.first_source = bindings->source_count,
                                         .first_cell = bindings->cell_count,
                                         .first_part = bindings->part_count}};
    struct binding_source_options defaults = {.provider = GB_SCHEMA_NONE, .table = GB_SCHEMA_NONE};
    uint32_t arguments = GB_SCHEMA_NONE;
    struct gb_config_value v = value(d, input);
    int r = 0;
    if (v.kind == GB_CONFIG_STRING) {
        if (node->kind != GB_VIEW_PROVIDER)
            r = problem(d, input, -EINVAL, "action shorthand requires a provider view");
        else
            action.provider = node->widget.provider;
    } else if (v.kind == GB_CONFIG_TABLE) {
        static const char *const names[] = {"provider",    "action", "args",
                                            "source",      "when",   "activation_timeout",
                                            "close_popup", "purpose"};
        size_t allowed = effective_trigger == GB_TRIGGER_TEXT_COMMIT ? 8
                         : allow_close_popup                         ? 7
                         : forbid_events                             ? 5
                                                                     : 6;
        r = fields(d, input, names, allowed);
        uint32_t purpose = member(d, input, "purpose");
        if (!r && purpose != GB_SCHEMA_NONE) {
            static const char *const purposes[] = {
                "normal", "alpha",    "digits", "number", "phone", "url",      "email",
                "name",   "password", "pin",    "date",   "time",  "datetime", "terminal"};
            uint8_t selected;
            r = choice(d, purpose, purposes, 14, &selected);
            if (!r)
                action.purpose = selected;
        }
        if (!r)
            r = provider_reference(d, member(d, input, "provider"), &action.provider);
        if (!r)
            r = source_options(d, member(d, input, "source"), &defaults);
        action.name = member(d, input, "action");
        arguments = member(d, input, "args");
        uint32_t when_id = member(d, input, "when");
        if (!r && when_id != GB_SCHEMA_NONE) {
            uint32_t dummy_prov, dummy_field, when_cell = GB_SCHEMA_NONE;
            bool neg = false;
            r = action_condition_cell(&b, when_id, &defaults, false, &dummy_prov, &dummy_field,
                                      &when_cell, &neg);
            if (!r) {
                action.action_flags |= GB_ACTION_WHEN_PRESENT | (neg ? GB_ACTION_WHEN_NEGATE : 0u);
                action.when_ref = when_cell;
            }
        }
        uint32_t close_id = allow_close_popup ? member(d, input, "close_popup") : GB_SCHEMA_NONE;
        if (!r && close_id != GB_SCHEMA_NONE) {
            struct gb_config_value cv = value(d, close_id);
            if (cv.kind == GB_CONFIG_BOOL) {
                if (cv.bits)
                    action.action_flags |= GB_ACTION_CLOSE_POPUP_ALWAYS;
            } else if (cv.kind == GB_CONFIG_STRING || cv.kind == GB_CONFIG_TABLE) {
                uint32_t dummy_prov, dummy_field, close_cell = GB_SCHEMA_NONE;
                bool neg = false;
                r = action_condition_cell(&b, close_id, &defaults, true, &dummy_prov, &dummy_field,
                                          &close_cell, &neg);
                if (!r) {
                    action.action_flags |=
                        GB_ACTION_CLOSE_POPUP_CELL | (neg ? GB_ACTION_CLOSE_POPUP_NEGATE : 0u);
                    action.close_cell = close_cell;
                }
            } else
                r = problem(d, close_id, -EINVAL,
                            "close_popup must be a boolean, column name, or condition table");
        }
    } else
        r = problem(d, input, -EINVAL, "expected an action table or shorthand");

    struct gb_bytes name = {};
    if (!r)
        r = string(d, action.name, false, &name);
    if (!r)
        r = action_arguments(&b, arguments, input, &defaults, &action.arguments, &action.count,
                             &action.key_bytes, &action.text_bytes, &action.dynamic);
    if (!r) {
        uint32_t events = b.plan.flags >> 1;
        uint32_t timeout = (!forbid_events && v.kind == GB_CONFIG_TABLE)
                               ? member(d, input, "activation_timeout")
                               : GB_SCHEMA_NONE;
        if (forbid_events && events)
            r = problem(d, input, -EINVAL, "on_close action cannot use @event operands");
        if (!r &&
            (events & ((1u << GB_EVENT_ACTIVATION_TOKEN) | (1u << GB_EVENT_SCREEN_X) |
                       (1u << GB_EVENT_SCREEN_Y))) &&
            effective_trigger > GB_TRIGGER_RELEASE)
            r = problem(d, input, -EINVAL,
                        "activation and screen position require a pointer button");
        if (!r && timeout != GB_SCHEMA_NONE && !(events & (1u << GB_EVENT_ACTIVATION_TOKEN)))
            r = problem(d, timeout, -EINVAL,
                        "activation_timeout requires an activation_token operand");
        if (!r && (events & (1u << GB_EVENT_ACTIVATION_TOKEN))) {
            uint64_t ns = UINT64_C(2000000000);
            if (timeout != GB_SCHEMA_NONE && (r = gb_config_duration_ns(&d->input, timeout, &ns)))
                r = problem(d, timeout, r, "activation_timeout must be a duration");
            b.plan.activation_wait[0] = (uint32_t)ns;
            b.plan.activation_wait[1] = (uint32_t)(ns >> 32);
        }
    }
    if (!r && 4 + (uint64_t)name.length + GB_CONFIG_HEADER +
                      (uint64_t)action.count * GB_CONFIG_NODE + action.key_bytes +
                      action.text_bytes >
                  UINT32_MAX)
        r = problem(d, input, -EOVERFLOW, "action image exceeds its wire extent");
    if (!r && (b.plan.cell_count || b.plan.source_count || b.plan.flags)) {
        if (bindings->plan_count == UINT32_MAX)
            r = -EOVERFLOW;
        else
            r = grow(d, (void **)&bindings->plans, &bindings->plan_capacity,
                     bindings->plan_count + 1, sizeof(*bindings->plans));
        if (!r) {
            action.plan = bindings->plan_count;
            bindings->plans[bindings->plan_count++] = b.plan;
        }
    }
    free_binding_pages(&b);
    if (r)
        return r;
    if (b.plan.flags & GB_BIND_CURRENT_ROW) {
        node->flags |= GB_NODE_ACTION_ROW;
        if (!(node->flags & GB_NODE_ROW_CONTEXT))
            node->flags |= GB_NODE_REQUIRES_ROW;
    }
    return append_decl_action(d, &action, out_action);
}
static int action_compare(const struct gb_decl_action *a, const struct gb_decl_action *b)
{
    if (a->trigger != b->trigger)
        return (a->trigger > b->trigger) - (a->trigger < b->trigger);
    return (gb_action_selector(a) > gb_action_selector(b)) -
           (gb_action_selector(a) < gb_action_selector(b));
}
static int perm_compare(const struct gb_decl_action *base, uint32_t x, uint32_t y)
{
    int cmp = action_compare(&base[x], &base[y]);
    return cmp ? cmp : (x > y) - (x < y);
}
static void perm_sift(const struct gb_decl_action *base, uint32_t *order, uint32_t count,
                      uint32_t root)
{
    while (root < count / 2) {
        uint32_t child = root * 2 + 1;
        if (child + 1 < count && perm_compare(base, order[child], order[child + 1]) < 0)
            ++child;
        if (perm_compare(base, order[root], order[child]) >= 0)
            return;
        uint32_t tmp = order[root];
        order[root] = order[child];
        order[child] = tmp;
        root = child;
    }
}
static void perm_sort(const struct gb_decl_action *base, uint32_t *order, uint32_t count)
{
    for (uint32_t i = count / 2; i; --i)
        perm_sift(base, order, count, i - 1);
    for (uint32_t i = count; i > 1; --i) {
        uint32_t tmp = order[0];
        order[0] = order[i - 1];
        order[i - 1] = tmp;
        perm_sift(base, order, i - 1, 0);
    }
}
static void remap_action_ref(uint32_t *ref, uint32_t first, uint32_t count,
                             const uint32_t *old_to_new)
{
    if (*ref != GB_SCHEMA_NONE && *ref >= first && *ref - first < count)
        *ref = old_to_new[*ref - first];
}
#include "popup_compile.h"
static int compile_single_candidate(struct gb_declarations *d, struct gb_decl_node *node,
                                    uint32_t elem_source, uint32_t diag_source,
                                    enum gb_action_trigger effective_trigger,
                                    enum gb_action_trigger actual_trigger, uint32_t actual_code,
                                    uint32_t *companion_seq, uint32_t *out_id)
{
    struct gb_config_value v = value(d, elem_source);
    if (v.kind == GB_CONFIG_TABLE && member(d, elem_source, "popup") != GB_SCHEMA_NONE) {
        struct gb_decl_action action = {.source = elem_source,
                                        .provider = GB_SCHEMA_NONE,
                                        .next_candidate = GB_SCHEMA_NONE,
                                        .when_ref = GB_SCHEMA_NONE,
                                        .trigger = actual_trigger,
                                        .code = actual_code};
        int r = popup_action(d, node, effective_trigger, companion_seq, &action);
        if (r)
            return r;
        action.source = diag_source;
        return append_decl_action(d, &action, out_id);
    }
    int r = compile_provider_candidate(d, node, elem_source, effective_trigger, actual_trigger,
                                       actual_code, false, true, out_id);
    if (!r)
        d->actions.items[*out_id].source = diag_source;
    return r;
}
static int action_compile(struct gb_declarations *d, struct gb_decl_node *node)
{
    uint32_t source = node->actions;
    if (source == GB_SCHEMA_NONE)
        return 0;
    struct gb_config_value table_ = value(d, source);
    if (!table_.children.count) {
        node->actions = GB_SCHEMA_NONE;
        return 0;
    }
    struct gb_decl_actions *a = &d->actions;
    if (a->group_count == UINT32_MAX)
        return -EOVERFLOW;
    uint32_t first = a->count, companion_seq = 0;
    int r = 0;
    for (uint32_t i = 0; i < table_.children.count; ++i) {
        uint32_t input = table_.children.first + i;
        enum gb_action_trigger trig;
        uint32_t code;
        r = action_trigger(d, input, &trig, &code);
        if (r)
            return r;
        struct gb_config_value v = value(d, input);
        if (v.kind == GB_CONFIG_ARRAY) {
            if (!v.children.count)
                return problem(d, input, -EINVAL, "action candidate array must not be empty");
            uint32_t prev_id = GB_SCHEMA_NONE;
            for (uint32_t k = 0; k < v.children.count; ++k) {
                uint32_t elem = v.children.first + k;
                enum gb_action_trigger act_trig = k == 0 ? trig : GB_TRIGGER_COMPANION;
                uint32_t act_code = k == 0 ? code : 0;
                if (k > 0) {
                    if (companion_seq == UINT32_MAX)
                        return -EOVERFLOW;
                    act_code = companion_seq++;
                }
                uint32_t cur_id = GB_SCHEMA_NONE;
                r = compile_single_candidate(d, node, elem, k == 0 ? input : elem, trig, act_trig,
                                             act_code, &companion_seq, &cur_id);
                if (r)
                    return r;
                if (prev_id != GB_SCHEMA_NONE)
                    a->items[prev_id].next_candidate = cur_id;
                prev_id = cur_id;
            }
        } else {
            uint32_t cur_id = GB_SCHEMA_NONE;
            r = compile_single_candidate(d, node, input, input, trig, trig, code, &companion_seq,
                                         &cur_id);
            if (r)
                return r;
        }
    }
    uint32_t total = a->count - first;
    size_t scratch_bytes;
    if (ckd_mul(&scratch_bytes, (size_t)total,
                2 * sizeof(uint32_t) + sizeof(struct gb_decl_action)))
        return -EOVERFLOW;
    void *scratch = nullptr;
    if ((r = reserve(d, &scratch, 0, scratch_bytes)) < 0)
        return r;
    uint32_t *order = scratch;
    uint32_t *old_to_new = order + total;
    struct gb_decl_action *sorted = (void *)(old_to_new + total);
    for (uint32_t i = 0; i < total; ++i)
        order[i] = i;
    perm_sort(a->items + first, order, total);
    for (uint32_t i = 0; i < total; ++i) {
        sorted[i] = a->items[first + order[i]];
        old_to_new[order[i]] = first + i;
    }
    for (uint32_t i = 0; i < total; ++i) {
        struct gb_decl_action *it = &sorted[i];
        remap_action_ref(&it->next_candidate, first, total, old_to_new);
        if (gb_action_is_popup(it)) {
            remap_action_ref(&it->when_ref, first, total, old_to_new);
            remap_action_ref(&it->popup_on_open, first, total, old_to_new);
            remap_action_ref(&it->popup_on_close, first, total, old_to_new);
            remap_action_ref(&it->popup_open_while, first, total, old_to_new);
            remap_action_ref(&it->popup_ready_when, first, total, old_to_new);
        }
    }
    memcpy(a->items + first, sorted, (size_t)total * sizeof(*sorted));
    d->allocation -= scratch_bytes;
    free_sized(scratch, scratch_bytes);
    for (uint32_t i = first + 1; i < first + total; ++i)
        if (!action_compare(&a->items[i - 1], &a->items[i]))
            return problem(d, a->items[i].source, -EEXIST, "duplicate normalized action trigger");
    r = grow(d, (void **)&a->groups, &a->group_capacity, a->group_count + 1, sizeof(*a->groups));
    if (r)
        return r;
    node->actions = a->group_count;
    a->groups[a->group_count++] = (struct gb_decl_action_group){source, first, total};
    return 0;
}
