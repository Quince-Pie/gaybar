/* A popup is an ordinary renderer/dashboard view on the same output scope.
 * Parent and child scenes own distinct frame credits, buffers and snapshots. */
static void popup_lifecycle_notify(void *ctx, uint64_t id, bool by_surface, int outcome)
{
    struct preview *p = ctx;
    if (!p || p->closing || !id)
        return;
    for (struct view *v = p->views; v; v = v->next) {
        if (!v->popup || !v->present)
            continue;
        if (by_surface ? (v->surface && gb_surface_identity(v->surface) == id)
                       : (v->identity == id)) {
            if (outcome < 0)
                retire_view(v);
            else {
                v->popup->on_open_done = true;
                v->popup->dirty = true;
                p->maintenance = true;
            }
            return;
        }
    }
}
static int open_popup(void *ctx, struct gb_popup_launch *request, struct gb_popup_ticket **ticket)
{
    struct preview *p = ctx;
    request->opened_view = 0;
    if (p->closing || !ticket || !*ticket)
        return -ESHUTDOWN;
    struct view *parent = p->views;
    while (parent && (!parent->surface || gb_surface_identity(parent->surface) != request->surface))
        parent = parent->next;
    if (!parent || !parent->present || parent->proposal || !parent->dashboard ||
        parent->monitor->closed)
        return -ESTALE;
    struct gb_popup_launch launch = *request;
    struct gb_sp120_rect anchor;
    int r = gb_input_popup_anchor(parent->committed_input, &launch, &anchor);
    if (r)
        return r;
    struct gb_popup_rect clipped;
    r = gb_surface_popup_check(p->shell, parent->surface, *ticket, launch.policy, anchor, &clipped);
    if (r && r != -EAGAIN)
        return r;
    struct view *old = parent->popup_children;
    while (old && (!old->present || old->popup->launch.seat != launch.seat))
        old = old->popup->sibling;
    if (old && old->popup->launch.identity == launch.identity &&
        old->popup->launch.action == launch.action &&
        old->popup->launch.program == launch.program) {
        retire_view(old);
        return 0;
    }
    struct monitor *m = parent->monitor;
    if (p->next_view == UINT64_MAX || m->references == UINT64_MAX)
        return -EOVERFLOW;
    struct view *v = calloc(1, sizeof(*v) + sizeof(struct popup_view));
    if (!v)
        return -ENOMEM;
    v->popup = (void *)(v + 1);
    v->app = p;
    v->monitor = m;
    v->output = parent->output;
    v->identity = ++p->next_view;
    bool auto_sized = (launch.policy.rules & (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT)) != 0;
    const struct gb_declarations *decls = gb_view_program_declarations(launch.program);
    const struct gb_decl_action *pdecl =
        decls ? gb_declarations_action(decls, launch.action) : nullptr;
    bool initial_ready = true;
    if (pdecl && pdecl->popup_ready_when != GB_SCHEMA_NONE) {
        initial_ready = false;
        if (parent->latest && gb_input_popup_ready_when(parent->latest, launch.identity,
                                                        launch.action, &initial_ready) < 0)
            initial_ready = false;
    }
    v->present = true;
    v->ready = initial_ready && !auto_sized;
    v->graphite = parent->graphite;
    v->content = 1;
    v->image_fd = -1;
    /* The parent stays alive through final unlink. Its immutable style
     * sequence can be shared by the popup and every descendant. */
    v->effective = parent->effective;
    /* Bind exactly one background provider for the lifetime of this popup.
     * A parent may outlive a withdrawn global. Never switch an in-flight
     * foreground between renderers when capabilities change. */
    v->popup->live_glass =
        v->effective.glass.kind && (v->effective.popup_backdrop == GB_POPUP_BACKDROP_LIVE ||
                                    (v->effective.popup_backdrop == GB_POPUP_BACKDROP_AUTO &&
                                     gb_shell_require(p->shell, GB_SHELL_LIVE_GLASS) == 0));
    if (v->effective.glass.kind && !gb_material_view(v->effective.glass_elements)) {
        /* The popup's root marker describes its own background. It
         * isn't an interaction target of the parent status bar. */
        if (gb_material_controls(v->effective.glass_elements))
            v->effective.glass_interactive = false;
        uint8_t *layout = v->popup->material_layout;
        memset(layout, 0, 16);
        memcpy(layout, "GBV1", 4);
        if (v->effective.glass_elements.length)
            memcpy(layout + 8, v->effective.glass_elements.data + 8, 8);
        v->effective.glass_elements = (struct gb_bytes){layout, 16};
    }
    v->effective.view = launch.view;
    v->effective.width = launch.policy.width;
    v->effective.height = launch.policy.height;
    v->effective.present |= GB_OUTPUT_WIDTH | GB_OUTPUT_HEIGHT;
    v->effective.keyboard = (launch.policy.rules & GB_POPUP_GRAB) ? 2 : 0;
    v->effective.exclusive_zone = 0;
    v->effective.exclusive_mode = 0;
    v->effective.autohide_enabled = false;
    r = gb_output_surface_config(&v->effective, &v->config);
    uint64_t now = 0;
    if (!r && launch.policy.configure_timeout_ns) {
        r = gb_sys_monotonic(&now);
        if (!r && p->popup_waits.count == p->popup_waits.planned)
            r = configure_reserve(&p->popup_waits, p->popup_waits.count + 1);
    }
    struct gb_input_snapshot *snap = launch.snapshot ? launch.snapshot : parent->committed_input;
    struct gb_action_image *on_close_image = nullptr;
    if (!r && pdecl && pdecl->popup_on_close != GB_SCHEMA_NONE) {
        r = p->input ? gb_input_prepare_close(p->input, snap, launch.ordinal, pdecl->popup_on_close,
                                              &on_close_image)
                     : -ENOTSUP;
    }
    if (!r)
        r = gb_dashboard_popup_view_create_seat(&v->dashboard, parent->dashboard,
                                                find_seat_context(p, launch.seat), &v->effective,
                                                launch.row, model_changed, v);
    if (!r && launch.policy.configure_timeout_ns) {
        r = configure_insert(&p->popup_waits, v, now, launch.policy.configure_timeout_ns);
        if (!r)
            v->popup->waiting = true;
    }
    if (r) {
        gb_input_discard_prepared(&on_close_image);
        int cleanup = gb_dashboard_view_destroy(&v->dashboard);
        free(v);
        return cleanup ? cleanup : r;
    }
    if (old)
        retire_view(old);
    struct popup_view *popup = v->popup;
    popup->launch = launch;
    popup->launch.snapshot = nullptr;
    popup->max_width = launch.policy.width;
    popup->max_height = launch.policy.height;
    popup->ready_seen = initial_ready;
    if (!initial_ready)
        popup->dirty = true;
    popup->ticket = *ticket;
    *ticket = nullptr;
    if (on_close_image) {
        popup->on_close_image = on_close_image;
        popup->on_close_action = pdecl->popup_on_close;
        popup->launch_snapshot = snap;
        gb_input_snapshot_acquire(popup->launch_snapshot);
    }
    popup->on_open_done = !pdecl || pdecl->popup_on_open == GB_SCHEMA_NONE;
    if (pdecl && pdecl->popup_open_while != GB_SCHEMA_NONE) {
        bool initial_open = false;
        if (parent->latest &&
            gb_input_popup_open_while(parent->latest, launch.identity, launch.action,
                                      &initial_open) == 1 &&
            initial_open)
            popup->seen_open = true;
        popup->dirty = true;
    }
    popup->anchor = anchor;
    popup->parent = parent;
    popup->sibling = parent->popup_children;
    popup->sibling_link = &parent->popup_children;
    if (popup->sibling)
        popup->sibling->popup->sibling_link = &popup->sibling;
    parent->popup_children = v;
    ++m->references;
    v->next = p->views;
    p->views = v;
    task_add(v, BUILD_TASK);
    p->maintenance = true;
    request->opened_view = v->identity;
    return 1;
}
static void popup_error(struct view *v, int r)
{
    if (v->present)
        fprintf(stderr, "gaybar: popup view %u on surface %llu closed (%d)\n",
                v->popup->launch.view, (unsigned long long)v->popup->launch.surface, r);
    retire_view(v);
}
static int popup_refresh(struct view *v)
{
    struct popup_view *q = v->popup;
    if (!q->parent->present || !q->parent->surface || !q->parent->committed_input)
        return -ESTALE;
    if (!q->dirty)
        return 0;
    int r = gb_input_popup_anchor(q->parent->committed_input, &q->launch, &q->anchor);
    if (r)
        return r;
    bool still_open = true;
    int ow = q->parent->latest ? gb_input_popup_open_while(q->parent->latest, q->launch.identity,
                                                           q->launch.action, &still_open)
                               : 0;
    if (ow < 0)
        return ow;
    if (ow > 0) {
        if (still_open)
            q->seen_open = true;
        else if (q->seen_open) {
            retire_view(v);
            return 0;
        } else if (q->on_open_done) {
            if (q->parent->tasks[BUILD_TASK].queued) {
                v->app->maintenance = true;
                return 0;
            }
            retire_view(v);
            return 0;
        }
    }
    if (!q->ready_seen && q->parent->latest) {
        bool now_ready = false;
        int rw = gb_input_popup_ready_when(q->parent->latest, q->launch.identity, q->launch.action,
                                           &now_ready);
        if (rw < 0)
            return rw;
        if (rw == 0 || now_ready) {
            q->ready_seen = true;
            if (!(q->launch.policy.rules & (GB_POPUP_AUTO_WIDTH | GB_POPUP_AUTO_HEIGHT)))
                v->ready = true;
            else
                enqueue(v, READY_QUEUE);
            v->app->maintenance = true;
        }
    }
    q->dirty = false;
    struct view *parent = q->parent;
    if (parent->effective.scale != v->effective.scale) {
        if (v->surface && (r = gb_surface_set_raster_scale(v->surface, parent->effective.scale)))
            return r;
        v->config.raster_scale = v->effective.scale = parent->effective.scale;
    }
    if (v->graphic) {
        r = gb_graphics_set_nodes(v->graphic, parent->effective.node_paths);
        if (r < 0)
            return r;
        if (r && (v->active || v->staged) && (r = invalidate_scene(v)))
            return r;
    }
    memcpy(v->effective.node_paths, parent->effective.node_paths, sizeof(v->effective.node_paths));
    if (v->surface && (q->launch.policy.rules & GB_POPUP_REACTIVE))
        return gb_surface_popup_reposition(v->surface, q->anchor);
    return 0;
}
static int expire_popups(struct preview *p)
{
    uint64_t end = configure_deadline(&p->popup_waits);
    if (end == UINT64_MAX)
        return 0;
    uint64_t now;
    int r = gb_sys_monotonic(&now);
    if (r || now < end)
        return r;
    popup_error(configure_first(&p->popup_waits), -ETIMEDOUT);
    return 1;
}
