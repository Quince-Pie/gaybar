static int popup_pair(struct gb_declarations *d, uint32_t source, bool positive, int32_t out[2])
{
    struct gb_config_value a = value(d, source);
    if (a.kind != GB_CONFIG_ARRAY || a.children.count != 2)
        return problem(d, source, -EINVAL, "popup requires a pair of integers");
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = a.children.first + i;
        struct gb_config_value v = value(d, id);
        if (v.kind != GB_CONFIG_I64 && v.kind != GB_CONFIG_U64)
            return problem(d, id, -EINVAL, "popup coordinate must be integral");
        if ((v.kind == GB_CONFIG_U64 && v.bits > INT32_MAX) ||
            (int64_t)v.bits < (positive ? 1 : INT32_MIN) || (int64_t)v.bits > INT32_MAX)
            return problem(d, id, -ERANGE, "popup coordinate outside its protocol range");
        out[i] = (int32_t)v.bits;
    }
    return 0;
}
static int popup_size_spec(struct gb_declarations *d, uint32_t source, int32_t out[2],
                           uint32_t *auto_bits)
{
    *auto_bits = 0;
    struct gb_config_value a = value(d, source);
    if (a.kind == GB_CONFIG_STRING) {
        if (!equal(a.text, "auto"))
            return problem(d, source, -EINVAL, "popup size must be 'auto' or a pair of dimensions");
        out[0] = 480;
        out[1] = 480;
        *auto_bits = GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT;
        return 0;
    }
    if (a.kind != GB_CONFIG_ARRAY || a.children.count != 2)
        return problem(d, source, -EINVAL, "popup size must be 'auto' or a pair of dimensions");
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t id = a.children.first + i;
        struct gb_config_value v = value(d, id);
        if (v.kind == GB_CONFIG_STRING) {
            if (!equal(v.text, "auto"))
                return problem(d, id, -EINVAL, "popup dimension string must be 'auto'");
            out[i] = 480;
            *auto_bits |= i == 0 ? GB_POPUP_AUTO_WIDTH : GB_POPUP_AUTO_HEIGHT;
            continue;
        }
        if (v.kind != GB_CONFIG_I64 && v.kind != GB_CONFIG_U64)
            return problem(d, id, -EINVAL, "popup coordinate must be integral or 'auto'");
        if ((v.kind == GB_CONFIG_U64 && v.bits > INT32_MAX) || (int64_t)v.bits < 1 ||
            (int64_t)v.bits > INT32_MAX)
            return problem(d, id, -ERANGE, "popup coordinate outside its protocol range");
        out[i] = (int32_t)v.bits;
    }
    return 0;
}
static int popup_action(struct gb_declarations *d, struct gb_decl_node *node,
                        enum gb_action_trigger effective_trigger, uint32_t *companion_seq,
                        struct gb_decl_action *a)
{
    static const char *const keys[] = {
        "popup",   "size",     "offset",     "anchor",    "gravity",           "adjust",
        "grab",    "reactive", "resizable",  "row",       "configure_timeout", "when",
        "on_open", "on_close", "open_while", "ready_when"};
    static const char *const edges[] = {"none",         "top",      "bottom",      "left",
                                        "right",        "top-left", "bottom-left", "top-right",
                                        "bottom-right", "auto",     "pointer"};
    static const char *const adjust[] = {"slide-x", "slide-y",  "flip-x",
                                         "flip-y",  "resize-x", "resize-y"};
    int r = fields(d, a->source, keys, sizeof(keys) / sizeof(*keys));
    if (r)
        return r;
    if (effective_trigger > GB_TRIGGER_RELEASE)
        return problem(d, a->source, -EINVAL, "a popup launcher requires a pointer button");
    uint32_t id = member(d, a->source, "popup");
    struct gb_bytes target;
    if ((r = string(d, id, false, &target)))
        return r;
    uint32_t view = lookup_view(d, target);
    if (view == GB_SCHEMA_NONE)
        return problem(d, id, -ENOENT, "unknown popup view");
    a->provider = GB_ACTION_POPUP | view;
    a->popup_on_open = GB_SCHEMA_NONE;
    a->popup_on_close = GB_SCHEMA_NONE;
    a->popup_open_while = GB_SCHEMA_NONE;
    a->popup_ready_when = GB_SCHEMA_NONE;
    node->flags |= GB_NODE_POPUP_OWNER;
    int32_t size[2] = {480, 320}, offset[2] = {};
    uint32_t auto_bits = 0;
    if ((id = member(d, a->source, "size")) != GB_SCHEMA_NONE &&
        (r = popup_size_spec(d, id, size, &auto_bits)))
        return r;
    if ((id = member(d, a->source, "offset")) != GB_SCHEMA_NONE &&
        (r = popup_pair(d, id, false, offset)))
        return r;
    a->popup_width = (uint32_t)size[0];
    a->popup_height = (uint32_t)size[1];
    a->popup_x = offset[0];
    a->popup_y = offset[1];
    uint32_t bits = auto_bits;
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t edge = 9;
        id = member(d, a->source, i ? "gravity" : "anchor");
        if (id != GB_SCHEMA_NONE && (r = choice(d, id, edges, i ? 10 : 11, &edge)))
            return r;
        bits |= (uint32_t)(edge == 9    ? GB_POPUP_AUTO_EDGE
                           : edge == 10 ? GB_POPUP_POINTER
                                        : edge)
                << (4 * i);
    }
    id = member(d, a->source, "adjust");
    uint32_t mask = 63;
    if (id != GB_SCHEMA_NONE) {
        struct gb_config_value opts = value(d, id);
        if (opts.kind != GB_CONFIG_ARRAY)
            return problem(d, id, -EINVAL, "adjust must be an array of popup constraints");
        mask = 0;
        for (uint32_t i = 0; i < opts.children.count; ++i) {
            uint8_t bit;
            if ((r = choice(d, opts.children.first + i, adjust, 6, &bit)))
                return r;
            if (mask & (1u << bit))
                return problem(d, opts.children.first + i, -EEXIST, "duplicate popup constraint");
            mask |= 1u << bit;
        }
    }
    bits |= mask << 8;
    bool grab = true, reactive = true, resizable = false;
    if ((id = member(d, a->source, "grab")) != GB_SCHEMA_NONE && (r = boolean(d, id, &grab)))
        return r;
    if ((id = member(d, a->source, "reactive")) != GB_SCHEMA_NONE &&
        (r = boolean(d, id, &reactive)))
        return r;
    if ((id = member(d, a->source, "resizable")) != GB_SCHEMA_NONE &&
        (r = boolean(d, id, &resizable)))
        return r;
    if (grab)
        bits |= GB_POPUP_GRAB;
    if (reactive)
        bits |= GB_POPUP_REACTIVE;
    if (resizable)
        bits |= GB_ACTION_POPUP_RESIZABLE;
    if ((id = member(d, a->source, "row")) != GB_SCHEMA_NONE) {
        struct gb_bytes row;
        if ((r = string(d, id, false, &row)))
            return r;
        if (!equal(row, "current"))
            return problem(d, id, -EINVAL, "popup row must be current");
        bits |= GB_POPUP_CURRENT;
        node->flags |= GB_NODE_ACTION_ROW;
        if (!(node->flags & GB_NODE_ROW_CONTEXT))
            node->flags |= GB_NODE_REQUIRES_ROW;
    }
    uint64_t ns = UINT64_C(10000000000);
    if ((id = member(d, a->source, "configure_timeout")) != GB_SCHEMA_NONE &&
        (r = gb_config_duration_ns(&d->input, id, &ns)))
        return problem(d, id, r, "invalid popup configure timeout");
    a->popup_rules = bits;
    a->popup_time_low = (uint32_t)ns;
    a->popup_time_high = (uint32_t)(ns >> 32);

    struct binding_source_options no_defaults = {.provider = GB_SCHEMA_NONE,
                                                 .table = GB_SCHEMA_NONE};
    if ((id = member(d, a->source, "when")) != GB_SCHEMA_NONE) {
        bool neg = false;
        uint32_t carrier = GB_SCHEMA_NONE;
        if ((r = emit_binding_companion(d, node, id, &no_defaults, false, companion_seq, &carrier,
                                        &neg)))
            return r;
        a->action_flags |= GB_ACTION_WHEN_PRESENT | (neg ? GB_ACTION_WHEN_NEGATE : 0u);
        a->when_ref = carrier;
    }
    if ((id = member(d, a->source, "on_open")) != GB_SCHEMA_NONE) {
        if (value(d, id).kind != GB_CONFIG_TABLE || member(d, id, "popup") != GB_SCHEMA_NONE)
            return problem(d, id, -EINVAL, "on_open must be a provider action table");
        if (*companion_seq == UINT32_MAX)
            return -EOVERFLOW;
        if ((r = compile_provider_candidate(d, node, id, effective_trigger, GB_TRIGGER_COMPANION,
                                            (*companion_seq)++, false, false, &a->popup_on_open)))
            return r;
    }
    if ((id = member(d, a->source, "on_close")) != GB_SCHEMA_NONE) {
        if (value(d, id).kind != GB_CONFIG_TABLE || member(d, id, "popup") != GB_SCHEMA_NONE)
            return problem(d, id, -EINVAL, "on_close must be a provider action table");
        if (*companion_seq == UINT32_MAX)
            return -EOVERFLOW;
        if ((r = compile_provider_candidate(d, node, id, effective_trigger, GB_TRIGGER_COMPANION,
                                            (*companion_seq)++, true, false, &a->popup_on_close)))
            return r;
    }
    if ((id = member(d, a->source, "open_while")) != GB_SCHEMA_NONE) {
        bool neg = false;
        uint32_t carrier = GB_SCHEMA_NONE;
        if ((r = emit_binding_companion(d, node, id, &no_defaults, false, companion_seq, &carrier,
                                        &neg)))
            return r;
        if (neg)
            a->action_flags |= GB_ACTION_OPEN_WHILE_NEGATE;
        a->popup_open_while = carrier;
    }
    if ((id = member(d, a->source, "ready_when")) != GB_SCHEMA_NONE) {
        bool neg = false;
        uint32_t carrier = GB_SCHEMA_NONE;
        if ((r = emit_binding_companion(d, node, id, &no_defaults, false, companion_seq, &carrier,
                                        &neg)))
            return r;
        if (neg)
            a->action_flags |= GB_ACTION_READY_WHEN_NEGATE;
        a->popup_ready_when = carrier;
    }
    return 0;
}
