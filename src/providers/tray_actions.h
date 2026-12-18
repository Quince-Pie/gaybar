static constexpr uint64_t ACTION_TAG = UINT64_C(1) << 62;

#ifndef GB_TRAY_MENU_ACTION_SUPPORT
static inline int menu_action_admit(const struct gb_action *input, uint64_t operation, uint64_t now,
                                    bool *handled)
{
    (void)input;
    (void)operation;
    (void)now;
    *handled = false;
    return 0;
}
#endif

static struct gb_bytes action_owner(const struct tray_action_owner *o)
{
    return (struct gb_bytes){o->length <= sizeof(o->name) ? o->name : o->long_name, o->length};
}
static void action_release_owner(struct tray_action_owner *o)
{
    if (o->length > sizeof(o->name))
        free(o->long_name);
}
static int action_target(uint64_t registration, struct gb_tray_item_view *item)
{
    if (client.bus.phase != GB_BUS_READY || client.connection != client.bus.generation)
        return -GB_ESTALE;
    if (!client.service.active && (client.watch.role != GB_TRAY_HOST || !client.host.authority ||
                                   client.host.authority != client.watch.owner_generation))
        return -GB_ESTALE;
    int r = client.service.active ? gb_tray_roster_id(&client.service.items, registration, item)
                                  : gb_tray_host_action_id(&client.host, registration, item);
    return r == 1 ? 0 : r < 0 ? r : -GB_ESTALE;
}
static int action_integer(const struct gb_config_value *v, int32_t *out)
{
    if (v->kind != GB_CONFIG_I64 && v->kind != GB_CONFIG_U64)
        return -GB_EINVAL;
    if ((v->kind == GB_CONFIG_U64 && v->bits > INT32_MAX) || (int64_t)v->bits < INT32_MIN ||
        (int64_t)v->bits > INT32_MAX)
        return -GB_ERANGE;
    *out = (int32_t)v->bits;
    return 0;
}
static int action_parameters(const struct gb_action *input, struct tray_action_request *q,
                             enum tray_action_method *method, struct gb_bytes *token)
{
    if (equal(input->name, "scroll"))
        *method = TRAY_SCROLL;
    else if (equal(input->name, "activate"))
        *method = TRAY_ACTIVATE;
    else if (equal(input->name, "secondary-activate"))
        *method = TRAY_SECONDARY;
    else if (equal(input->name, "context-menu"))
        *method = TRAY_CONTEXT;
    else
        return -GB_ENOTSUP;
    const struct gb_config *args = &input->arguments;
    struct gb_config_value table;
    if (gb_config_get(args, 0, &table) || table.kind != GB_CONFIG_TABLE)
        return -GB_EINVAL;
    unsigned seen = 0;
    for (uint32_t i = 0; i < table.children.count; ++i) {
        uint32_t id = table.children.first + i;
        struct gb_config_value v;
        if (gb_config_get(args, id, &v))
            return -GB_EPROTO;
        if (equal(v.key, "registration")) {
            if (gb_config_u64(args, id, &q->registration) || !q->registration)
                return -GB_EINVAL;
            seen |= 1;
        } else if (*method == TRAY_SCROLL && equal(v.key, "axis")) {
            uint64_t axis;
            if (gb_config_u64(args, id, &axis) || axis > 1)
                return -GB_EINVAL;
            q->axis = (uint32_t)axis;
            seen |= 2;
        } else if (*method == TRAY_SCROLL && equal(v.key, "delta")) {
            int r = action_integer(&v, &q->delta);
            if (r)
                return r;
            seen |= 4;
        } else if (*method != TRAY_SCROLL && (equal(v.key, "x") || equal(v.key, "y"))) {
            unsigned axis = v.key.data[0] == 'y';
            int r = action_integer(&v, &q->coords[axis]);
            if (r)
                return r;
            seen |= 2u << axis;
        } else if (*method != TRAY_SCROLL && equal(v.key, "token")) {
            if (v.kind != GB_CONFIG_STRING ||
                (v.text.length && memchr(v.text.data, 0, v.text.length)))
                return -GB_EINVAL;
            *token = v.text;
        } else
            return -GB_EINVAL;
    }
    return seen == 7 ? 0 : -GB_EINVAL;
}
static int action_reserve(uint32_t *index)
{
    struct tray_actions *a = &client.actions;
    if (a->free_head) {
        *index = a->free_head - 1;
        a->free_head = a->slots[*index].next;
        return 0;
    }
    if (a->used == client.options.pending_actions)
        return -GB_ENOSPC;
    if (a->used == a->capacity) {
        uint32_t room = client.options.pending_actions - a->capacity;
        uint32_t by = a->capacity ? a->capacity : 4;
        uint32_t capacity = a->capacity + (room < by ? room : by);
        size_t bytes;
        if (ckd_mul(&bytes, (size_t)capacity, sizeof(*a->slots)))
            return -GB_EOVERFLOW;
        void *p = realloc(a->slots, bytes);
        if (!p)
            return -GB_ENOMEM;
        a->slots = p;
        a->capacity = capacity;
    }
    *index = a->used++;
    return 0;
}
static void action_free(uint32_t index)
{
    struct tray_actions *a = &client.actions;
    a->slots[index].next = a->free_head;
    a->free_head = index + 1;
}
static int action_alloc_token(struct gb_bytes token, struct tray_token **out)
{
    *out = nullptr;
    if (!token.length)
        return 0;
    size_t bytes;
    if (token.length >= client.options.message_bytes ||
        ckd_add(&bytes, sizeof(**out), token.length))
        return -GB_EMSGSIZE;
    struct tray_token *tok = malloc(bytes);
    if (!tok)
        return -GB_ENOMEM;
    tok->length = token.length;
    memcpy(tok->text, token.data, token.length);
    *out = tok;
    return 0;
}
static int action_submit_prepared_slot(uint32_t index, uint64_t operation,
                                       struct tray_action_request q, enum tray_action_method method,
                                       uint64_t now)
{
    uint32_t serial;
    /* Adjacent reservations in this single-owner registry. */
    int r = q.token ? gb_bus_calls_serial(&client.calls, &serial) : 0;
    if (!r)
        r = gb_bus_calls_add(&client.calls, ACTION_TAG | ((uint64_t)method << 32) | index,
                             tray_after(now, client.options.timeout), &serial);
    if (r)
        return r;
    client.actions.slots[index] = (struct tray_action_slot){.operation = operation, .request = q};
    return 0;
}
static int action_admit(const struct gb_record_view *event, uint64_t now)
{
    struct tray_action_request q = {};
    struct gb_bytes token = {};
    enum tray_action_method method;
    struct gb_action input;
    int r = gb_module_action_event(event, &input);
    if (!r) {
        bool menu_handled = false;
        int mr = menu_action_admit(&input, event->operation, now, &menu_handled);
        if (menu_handled)
            return mr;
    }
    if (!r)
        r = action_parameters(&input, &q, &method, &token);
    struct gb_tray_item_view item;
    if (!r)
        r = action_target(q.registration, &item);
    uint32_t index;
    if (!r)
        r = action_reserve(&index);
    if (!r) {
        r = action_alloc_token(token, &q.token);
        if (!r)
            r = action_submit_prepared_slot(index, event->operation, q, method, now);
        if (!r)
            return 0;
        free(q.token);
        action_free(index);
    }
    const struct gb_action_result result = {GB_ACTION_NOT_SENT, r, 0};
    return gb_module_action_result(event->operation, &result);
}
static void action_enqueue_done(uint32_t index, enum gb_action_outcome outcome, int error)
{
    struct tray_actions *a = &client.actions;
    struct tray_action_slot *s = &a->slots[index];
    s->result = (struct gb_action_result){outcome, error, 0};
    s->next = 0;
    if (a->done_tail)
        a->slots[a->done_tail - 1].next = index + 1;
    else
        a->done_head = index + 1;
    a->done_tail = index + 1;
}
/* The registry has already retired this serial. A retained result may have
 * to wait for a later turn with enough output space. */
static void action_complete(const struct gb_bus_call *call, enum gb_action_outcome outcome,
                            int error)
{
    struct tray_actions *a = &client.actions;
    uint32_t index = (uint32_t)call->tag;
    struct tray_action_slot *s = &a->slots[index];
    if (call->offered)
        action_release_owner(&s->owner);
    else
        free(s->request.token);
    action_enqueue_done(index, outcome, error);
}
static int action_finish(const struct gb_bus_call *call, enum gb_action_outcome outcome, int error)
{
    struct gb_bus_call removed;
    if (gb_bus_calls_remove(&client.calls, client.connection, call->serial, &removed) != 1)
        return -GB_EPROTO;
    action_complete(&removed, outcome, error);
    return 0;
}
static int action_flush(void)
{
    struct tray_actions *a = &client.actions;
    for (uint32_t i = 0; i < client.options.work && a->done_head; ++i) {
        if (gb_module_output_available() < GB_RECORD_HEADER + GB_ACTION_RESULT_BYTES + 20)
            break;
        uint32_t index = a->done_head - 1;
        struct tray_action_slot *s = &a->slots[index];
        int r = gb_module_action_result(s->operation, &s->result);
        if (r)
            return r;
        a->done_head = s->next;
        if (!a->done_head)
            a->done_tail = 0;
        action_free(index);
    }
    return 0;
}
static int encode_effect(struct gb_bus_message_spec *spec, const struct tray_action_request *q,
                         enum tray_action_method method, struct gb_bus_message *message)
{
    static const struct gb_bytes names[] = {
        {(const uint8_t *)"Scroll", sizeof("Scroll") - 1},
        {(const uint8_t *)"Activate", sizeof("Activate") - 1},
        {(const uint8_t *)"SecondaryActivate", sizeof("SecondaryActivate") - 1},
        {(const uint8_t *)"ContextMenu", sizeof("ContextMenu") - 1}};
    if (method == TRAY_ACTIVATE && action_prefers_menu(q->registration))
        method = TRAY_CONTEXT;
    spec->member = names[method];
    struct gb_bus_body body;
    if (method == TRAY_SCROLL)
        body = (struct gb_bus_body){.kind = GB_BUS_BODY_IS,
                                    .value.is = {q->delta, q->axis ? GB_BYTES_LITERAL("horizontal")
                                                                   : GB_BYTES_LITERAL("vertical")}};
    else
        body = (struct gb_bus_body){.kind = GB_BUS_BODY_II,
                                    .value.numbers = {q->coords[0], q->coords[1]}};
    return gb_bus_message_encode(spec, &body, client.options.message_bytes, message);
}
static int action_offer(const struct gb_bus_call *call)
{
    struct tray_action_slot *s = &client.actions.slots[(uint32_t)call->tag];
    struct tray_action_request *q = &s->request;
    struct gb_tray_item_view item = {};
    int r = action_target(q->registration, &item);
    uint32_t space = gb_bus_transport_offer_space(&client.bus);
    if (!r && !space)
        return -GB_EAGAIN;
    struct gb_bus_message prefix = {}, message = {};
    struct tray_action_owner owner = {};
    if (!r && (!item.owner.length || item.owner.length > UINT8_MAX))
        r = -GB_EPROTO;
    struct gb_bus_message_spec spec = {.kind = 1,
                                       .flags = 2,
                                       .destination = item.owner,
                                       .path = item.path,
                                       .interface = GB_BYTES_LITERAL("org.kde.StatusNotifierItem")};
    if (!r && q->token) {
        spec.serial = call->serial - 1;
        spec.flags = 3; /* No auto-start, no reply expected to the optional extension. */
        spec.member = GB_BYTES_LITERAL("ProvideXdgActivationToken");
        struct gb_bus_body body = {.kind = GB_BUS_BODY_STRING,
                                   .value.texts = {{q->token->text, q->token->length}}};
        r = gb_bus_message_encode(&spec, &body, client.options.message_bytes, &prefix);
    }
    bool separate = prefix.length && space <= prefix.length;
    if (!r && !separate) {
        spec.serial = call->serial;
        spec.flags = 2;
        r = encode_effect(&spec, q, (enum tray_action_method)((call->tag & ~ACTION_TAG) >> 32),
                          &message);
    }
    if (!r && !separate) {
        owner.length = (uint8_t)item.owner.length;
        uint8_t *name = owner.name;
        if (owner.length > sizeof(owner.name))
            name = owner.long_name = malloc(owner.length);
        if (!name)
            r = -GB_ENOMEM;
        else
            memcpy(name, item.owner.data, owner.length);
    }
    struct gb_bytes first = {prefix.data, prefix.length}, effect = {message.data, message.length};
    if (r == -GB_ENOMEM && prefix.length && !separate) {
        /* The prefix can leave before constructing the effect and its reply
         * owner. Shared peak storage must not reduce the split contract. */
        action_release_owner(&owner);
        owner = (struct tray_action_owner){};
        gb_bus_message_release(&message);
        r = 0;
        separate = true;
    }
    if (!r && !separate) {
        r = prefix.length ? gb_bus_transport_offer_pair(&client.bus, first, effect)
                          : gb_bus_transport_offer(&client.bus, effect, 1);
        if (r == 1) {
            separate = true;
            r = 0;
        }
    }
    if (!r && separate)
        r = gb_bus_transport_offer(&client.bus, first, 1);
    gb_bus_message_release(&prefix);
    gb_bus_message_release(&message);
    if (r) {
        action_release_owner(&owner);
        if (r == -GB_EAGAIN)
            return r;
        r = action_finish(call, GB_ACTION_NOT_SENT, r);
        return r ? r : 1;
    }
    free(q->token);
    q->token = nullptr;
    if (separate) {
        action_release_owner(&owner);
        return 0;
    }
    s->owner = owner;
    return gb_bus_calls_offered(&client.calls, client.connection, call->serial);
}
static int action_response(const struct gb_bus_packet *p, const struct gb_bus_header *h,
                           const struct gb_bus_call *call)
{
    if (!same(span(p, h->destination), unique()))
        return 0;
    struct gb_bytes sender = span(p, h->sender);
    if (p->kind == 3 && equal(sender, "org.freedesktop.DBus")) {
        struct gb_bytes error = span(p, h->error);
        if (equal(error, "org.freedesktop.DBus.Error.ServiceUnknown") ||
            equal(error, "org.freedesktop.DBus.Error.NameHasNoOwner"))
            return action_finish(call, GB_ACTION_NOT_EXECUTED, -GB_ENOENT);
        if (equal(error, "org.freedesktop.DBus.Error.AccessDenied"))
            return action_finish(call, GB_ACTION_NOT_EXECUTED, -GB_EACCES);
        return action_finish(call, GB_ACTION_UNKNOWN, -GB_EIO);
    }
    if (!same(sender, action_owner(&client.actions.slots[(uint32_t)call->tag].owner)))
        return 0;
    if (p->kind == 3)
        return action_finish(call, GB_ACTION_FAILED, -GB_EIO);
    struct gb_bus_body_view body = {};
    int r = gb_bus_body_read(p, h, GB_BUS_BODY_EMPTY, 0, &body);
    return action_finish(call, r ? GB_ACTION_UNKNOWN : GB_ACTION_SUCCEEDED, r);
}
