/* Included in the display owner. Candidate surfaces complete a normal draw
 * while unmapped. Their pixels, input mapping and renderer leases move
 * together across publication. */
static const char *active_reload_path(const struct preview *p)
{
    if (p->promoted_active && p->promoted_path)
        return p->promoted_path;
    if (p->options->builtin_default)
        return "<builtin:default>";
    if (p->options->reload && p->options->reload->path && p->options->reload->path[0])
        return p->options->reload->path;
    return "";
}
static const char *candidate_reload_path(const struct preview *p)
{
    if (p->promoted_path)
        return p->promoted_path;
    return active_reload_path(p);
}
static const struct gb_config_origin *active_reload_origin(struct preview *p)
{
    if (p->has_promoted_origin)
        return &p->promoted_origin;
    if (p->options->builtin_default) {
        char *discovered = nullptr;
        if (gb_xdg_config_discover(&discovered) != 0 || !discovered) {
            free(discovered);
            return nullptr;
        }
        if (gb_config_origin_open(&p->promoted_origin, discovered) != 0) {
            free(discovered);
            return nullptr;
        }
        p->promoted_path = discovered;
        p->has_promoted_origin = true;
        gb_diag_note("promoted configuration from <builtin:default> to %s", discovered);
        return &p->promoted_origin;
    }
    return p->options->origin;
}
static void complete_reload_waiters(struct preview *p, uint64_t completed_gen,
                                    const struct gb_reload_report *report)
{
    struct reload *q = &p->reload;
    size_t keep = 0;
    for (size_t i = 0; i < q->waiter_count; ++i) {
        if (q->waiters[i].target_gen <= completed_gen) {
            if (p->inspect)
                gb_inspect_server_complete_reload(p->inspect, q->waiters[i].req_id, report);
        } else {
            q->waiters[keep++] = q->waiters[i];
        }
    }
    q->waiter_count = keep;
}
static void remove_row(struct reload_monitor **at, uint32_t bars)
{
    struct reload_monitor *row = *at;
    *at = row->next;
    if (row->slots)
        for (uint32_t i = 0; i < bars; ++i)
            replace_slot(row->slots[i], true);
    --row->monitor->references;
    free(row->slots);
    free(row);
}
static void release_rows(struct reload *q)
{
    configure_clear(&q->configures);
    while (q->monitors)
        remove_row(&q->monitors, q->bar_count);
    q->frames_needed = 0;
    q->needs_keyboard = false;
}
static int rollback(struct preview *p)
{
    struct reload *q = &p->reload;
    release_rows(q);
    gb_wall_abort(&p->wallpaper);
    if (q->staged) {
        int r = gb_dashboard_discard(p->dashboard);
        if (r)
            return r;
    }
    if (p->dashboard && p->options->dashboard)
        (void)gb_dashboard_set_config_directory(
            p->dashboard, p->promoted_active && p->has_promoted_origin
                              ? p->promoted_origin.directory
                              : p->options->dashboard->modules.config_directory);
    free(q->bars);
    q->bars = nullptr;
    q->bar_count = 0;
    q->staged = false;
    q->error = 0;
    gb_file_scan_cancel(q->files);
    gb_declarations_destroy(&q->declarations);
    p->desired = channels_for(gb_declarations_runtime(p->configuration)->composition_bytes,
                              p->renderer ? p->gpu_worker : (p->hybrid || p->options->graphite));
    return 0;
}
static void reload_diagnostic(struct preview *p, int error, uint32_t source,
                              const struct view *waiting)
{
    struct reload *q = &p->reload;
    struct gb_config_value v = {};
    if (q->declarations && source != GB_SCHEMA_NONE) {
        int read = gb_config_get(gb_declarations_input(q->declarations), source, &v);
        if (read)
            v = (struct gb_config_value){};
    }
    const char *rpath = candidate_reload_path(p);
    q->last_span_start = v.start;
    q->last_span_end = v.end;
    snprintf(q->last_error_msg, sizeof(q->last_error_msg), "%s", strerror(-error));
    fprintf(stderr, "gaybar: reload %llu rejected at %s:%u-%u: ", (unsigned long long)q->started,
            rpath, v.start, v.end);
    if (waiting) {
        const char *name = "(unnamed)";
        uint32_t count = gb_shell_output_count(p->shell);
        for (uint32_t i = 0; i < count; ++i) {
            struct gb_output_info info;
            if (!gb_shell_output(p->shell, i, &info) && info.identity == waiting->output) {
                if (info.name)
                    name = info.name;
                break;
            }
        }
        fprintf(stderr, "first layer configure for output %s (%llu), bar %.*s: ", name,
                (unsigned long long)waiting->output, (int)waiting->effective.bar.length,
                waiting->effective.bar.data);
    }
    fprintf(stderr, "%s (%d)", strerror(-error), error);
    if (waiting) {
        uint64_t now;
        if (!gb_sys_monotonic(&now))
            fprintf(stderr, " [wait %llu ns, budget %llu ns]",
                    (unsigned long long)(now - waiting->configure_started),
                    (unsigned long long)waiting->effective.configure_timeout_ns);
    }
    fputc('\n', stderr);
}
static int stage_rows(struct preview *p, bool refresh_sources)
{
    struct reload *q = &p->reload;
    gb_dashboard_reset_stage_contexts(p->dashboard);
    int r = gb_dashboard_stage_residents(p->dashboard);
    if (!r)
        r = gb_dashboard_stage_context(p->dashboard, 0);
    struct monitor **position = &p->monitors;
    struct reload_monitor **at = &q->monitors;
    size_t finite = 0;
    q->frames_needed = 0;
    q->needs_keyboard = false;
    uint32_t count = gb_shell_output_count(p->shell);
    for (uint32_t i = 0; !r && i < count; ++i) {
        const struct gb_output_info *output = &p->outputs[i];
        position = monitor_position(position, output->identity);
        struct monitor *m = *position;
        if (!m || m->identity != output->identity || !m->present || m->closed || m->dormant)
            continue;
        while (*at && (*at)->monitor->identity > m->identity)
            remove_row(at, q->bar_count);
        struct reload_monitor *row = *at;
        bool fresh = !row || row->monitor != m;
        if (fresh) {
            if (m->references == UINT64_MAX)
                return -EOVERFLOW;
            row = calloc(1, sizeof(*row));
            if (!row)
                return -ENOMEM;
            row->slots = q->bar_count ? calloc(q->bar_count, sizeof(*row->slots)) : nullptr;
            if (q->bar_count && !row->slots) {
                free(row);
                return -ENOMEM;
            }
            row->monitor = m;
            ++m->references;
            row->next = *at;
            *at = row;
        }
        at = &row->next;
        r = gb_dashboard_stage_context(p->dashboard, m->context);
        if (!output->ready)
            continue;
        if (output->error)
            return output->error;
        for (uint32_t bar = 0; !r && bar < q->bar_count; ++bar) {
            struct view **slot = &row->slots[bar];
            bool resolve = fresh || row->revision != output->revision;
            if (refresh_sources && *slot) {
                int admission = gb_dashboard_view_admission((*slot)->dashboard, &q->source);
                if (admission < 0)
                    return admission;
                if (admission == 2) {
                    replace_slot(*slot, true);
                    resolve = true;
                }
            }
            if (resolve)
                r = configure_slot(p, m, output, q->declarations, q->bars[bar], slot, true);
            struct view *v = *slot;
            if (!r && v) {
                q->needs_keyboard |= v->config.accepts_input && v->config.keyboard_mode != 0;
                q->frames_needed += !v->held || v->material_wait;
                finite +=
                    v->configure_position || (!v->created && v->effective.configure_timeout_ns);
            }
        }
        row->revision = output->revision;
    }
    while (*at)
        remove_row(at, q->bar_count);
    q->catalog = p->catalog;
    p->maintenance = true;
    return r ? r : configure_reserve(&q->configures, finite);
}
static int stage_configuration(struct preview *p)
{
    struct reload *q = &p->reload;
    const struct gb_decl_runtime *runtime = gb_declarations_runtime(q->declarations);
    bool gpu = runtime->renderer == GB_RENDERER_GRAPHITE_VULKAN ||
               (runtime->renderer == GB_RENDERER_AUTO && p->using_graphite);
    if (!p->hybrid && gpu != p->using_graphite) {
        uint32_t table = setting_source(q->declarations, 0, GB_BYTES_LITERAL("runtime"));
        q->source = table ? setting_source(q->declarations, table, GB_BYTES_LITERAL("renderer"))
                          : GB_SCHEMA_NONE;
        return -EPERM;
    }
    if (gb_declarations_alias_count(q->declarations) > 0)
        gb_shell_request_output_layout(p->shell);
    int r = gb_output_bars(q->declarations, p->options->bar, &q->bars, &q->bar_count);
    if (!r && p->options->dashboard)
        r = gb_dashboard_set_config_directory(
            p->dashboard, p->has_promoted_origin ? p->promoted_origin.directory
                                                 : p->options->dashboard->modules.config_directory);
    if (!r)
        r = gb_dashboard_stage(p->dashboard, q->declarations, q->files);
    if (!r) {
        q->staged = true;
        int directory = p->has_promoted_origin ? p->promoted_origin.directory
                                               : p->options->dashboard->modules.config_directory;
        r = gb_wall_stage(&p->wallpaper, p->reactor, gb_declarations_wallpaper(p->configuration),
                          gb_declarations_wallpaper(q->declarations), directory);
        if (r)
            return r;
        size_t size = gb_declarations_runtime(p->configuration)->composition_bytes;
        if (size < runtime->composition_bytes)
            size = runtime->composition_bytes;
        p->desired =
            channels_for(size, p->renderer ? p->gpu_worker : (p->hybrid || p->options->graphite));
        q->unchanged = !p->renderer_error && gb_dashboard_stage_unchanged(p->dashboard);
        q->catalog = p->catalog;
        if (!q->unchanged)
            r = stage_rows(p, false);
    }
    return r;
}
static int publish_configuration(struct preview *p)
{
    struct reload *q = &p->reload;
    int wall = gb_wall_ready(&p->wallpaper);
    if (wall <= 0) {
        if (wall < 0) {
            q->source = setting_source(q->declarations, 0, GB_BYTES_LITERAL("wallpaper"));
            q->error = wall;
        }
        return wall < 0;
    }
    for (struct reload_monitor *row = q->monitors; row; row = row->next)
        for (uint32_t i = 0; i < q->bar_count; ++i) {
            struct view *v = row->slots[i];
            if (!v)
                continue;
            struct gb_surface_status status;
            int r = gb_surface_get_status(v->surface, &status);
            if (r)
                return r;
            if (status.closed || status.error) {
                q->error = status.error ? status.error : -ESTALE;
                return 1;
            }
            if (v->held->frame.geometry != status.geometry.geometry ||
                (v->held->gpu && !gb_graphics_slot_current(v->held->gpu)) ||
                !held_text_current(v)) {
                r = finish_held(v, -ESTALE);
                if (r != -ESTALE && r != -ECANCELED)
                    return r ? r : -EPROTO;
                if (!v->material_wait)
                    ++q->frames_needed;
                v->material_wait = false;
                enqueue(v, READY_QUEUE);
            }
        }
    if (q->frames_needed)
        return 1;
    if (p->renderer && !p->retiring_renderer &&
        (p->desired.input != p->channels.input || p->desired.output != p->channels.output ||
         p->control == GB_RENDER_CHANNEL_LIMITS))
        return 0;
    const struct gb_decl_runtime *prior = gb_declarations_runtime(p->configuration),
                                 *next_runtime = gb_declarations_runtime(q->declarations);
    struct gb_keyboard_change keyboard;
    int policy = gb_keyboards_prepare_limits(p->keyboards, &next_runtime->keyboard, &keyboard);
    struct gb_keyboards *first = nullptr;
    if (!policy && !p->keyboards && q->needs_keyboard)
        policy = make_keyboards(p, &next_runtime->keyboard, &first);
    struct gb_composition_pool *fresh = nullptr;
    bool resize_composition = prior->composition_bytes != next_runtime->composition_bytes;
    if (!policy && (resize_composition || first))
        policy = gb_shell_prepare_composition(p->shell, next_runtime->composition_bytes,
                                              first != nullptr, &fresh);
    if (policy) {
        if (gb_keyboards_destroy(&first))
            abort();
        q->error = policy;
        uint32_t table = setting_source(q->declarations, 0, GB_BYTES_LITERAL("runtime"));
        q->source = table ? setting_source(q->declarations, table, GB_BYTES_LITERAL("keyboard"))
                          : GB_SCHEMA_NONE;
        return 1;
    }
    int wallpaper_error = gb_wall_commit(&p->wallpaper);
    if (wallpaper_error) {
        gb_composition_pool_release(fresh);
        if (gb_keyboards_destroy(&first))
            abort();
        if (wallpaper_error == -EINPROGRESS)
            return 0;
        q->error = wallpaper_error;
        return 1;
    }
    struct gb_scope_change change;
    int r = gb_dashboard_publish(p->dashboard, &change);
    if (r) {
        gb_composition_pool_release(fresh);
        if (gb_keyboards_destroy(&first))
            abort();
        return r;
    }
    if (first) {
        gb_shell_adopt_keyboards(p->shell, first, &fresh);
        p->keyboards = first;
    } else {
        gb_keyboards_commit_limits(p->keyboards, &keyboard);
        if (resize_composition)
            gb_shell_commit_composition(p->shell, next_runtime->composition_bytes, &fresh);
    }
    p->desired = channels_for(next_runtime->composition_bytes,
                              p->renderer ? p->gpu_worker : (p->hybrid || p->options->graphite));
    for (struct reload_monitor *row = q->monitors; row; row = row->next) {
        struct monitor *m = row->monitor;
        uint32_t next = 0;
        for (uint32_t i = 0; i < m->count; ++i) {
            while (next < q->bar_count && gb_output_bar_order(&q->bars[next], &p->bars[i]) < 0)
                ++next;
            struct view *old = m->current[i];
            if (!old)
                continue;
            if (next < q->bar_count && !gb_output_bar_order(&q->bars[next], &p->bars[i]) &&
                row->slots[next]) {
                row->slots[next]->previous = old;
                old->successor = row->slots[next];
            } else
                retire_view(old);
        }
        free(m->current);
        m->current = row->slots;
        m->count = q->bar_count;
        row->slots = nullptr;
        for (uint32_t i = 0; i < m->count; ++i)
            if (m->current[i]) {
                m->current[i]->proposal = nullptr;
                gb_graphics_stage_view(m->current[i]->graphic, false);
                if (backdrop_needs_sync(p, m->current[i]))
                    (void)invalidate_scene(m->current[i]);
                enqueue(m->current[i], READY_QUEUE);
            }
    }
    release_rows(q);
    if (p->configuration != p->options->configuration)
        gb_declarations_destroy(&p->configuration);
    p->configuration = q->declarations;
    q->declarations = nullptr;
    free(p->bars);
    p->bars = q->bars;
    p->bar_count = q->bar_count;
    q->bars = nullptr;
    q->bar_count = 0;
    q->staged = false;
    p->renderer_error = 0;
    p->using_graphite = next_runtime->renderer == GB_RENDERER_GRAPHITE_VULKAN ||
                        (next_runtime->renderer == GB_RENDERER_AUTO && p->using_graphite);
    p->auto_renderer = next_runtime->renderer == GB_RENDERER_AUTO;
    if (p->has_promoted_origin)
        p->promoted_active = true;
    ++p->reload_published;
    p->maintenance = true;
    fprintf(stderr,
            "gaybar: reload %llu published retained=%llu started=%llu retired=%llu redraw=%u\n",
            (unsigned long long)q->started, (unsigned long long)change.retained,
            (unsigned long long)change.started, (unsigned long long)change.retired, !q->unchanged);
    struct gb_reload_report rep = {.ok = true,
                                   .redraw = !q->unchanged,
                                   .generation = p->reload_published,
                                   .retained = change.retained,
                                   .started = change.started,
                                   .retired = change.retired,
                                   .config_path = active_reload_path(p),
                                   .message = "published"};
    complete_reload_waiters(p, q->started, &rep);
    return 1;
}
static int reload_progress(struct preview *p)
{
    struct reload *q = &p->reload;
    if (!p->options->origin && !p->options->builtin_default && !p->has_promoted_origin)
        return 0;
    bool superseded = p->closing || q->requested != q->started;
    int work = 0, r;
    if (superseded) {
        gb_config_load_cancel(q->load);
        if (q->declarations) {
            if ((r = rollback(p)))
                return r;
            ++work;
        }
    }
    if (q->load) {
        r = gb_config_load_progress(q->load);
        if (r < 0)
            return r;
        work += r;
        struct gb_configuration_result parsed;
        r = gb_config_load_take(q->load, &parsed);
        if (r < 0)
            return r;
        if (r) {
            if (superseded)
                gb_declarations_destroy(&parsed.declarations);
            else if (parsed.error.error) {
                ++p->reload_failures;
                const char *rpath = candidate_reload_path(p);
                const char *emsg =
                    parsed.error.message[0] ? parsed.error.message : strerror(-parsed.error.error);
                fprintf(stderr, "gaybar: reload %llu rejected at %s:%u-%u: %s (%d)\n",
                        (unsigned long long)q->started, rpath, parsed.error.start, parsed.error.end,
                        emsg, parsed.error.error);
                struct gb_reload_report rep = {.ok = false,
                                               .error = parsed.error.error,
                                               .generation = p->reload_published,
                                               .span_start = parsed.error.start,
                                               .span_end = parsed.error.end,
                                               .config_path = rpath,
                                               .message = emsg};
                complete_reload_waiters(p, q->started, &rep);
            } else
                q->declarations = parsed.declarations;
            ++work;
        }
        if (gb_config_load_closed(q->load)) {
            if ((r = gb_config_load_destroy(&q->load)))
                return r;
            ++work;
        }
    }
    if (q->files) {
        if (!q->declarations)
            gb_file_scan_cancel(q->files);
        uint32_t file_origin;
        int status = gb_file_scan_result(q->files, &file_origin);
        if (status != 1) {
            r = gb_file_scan_progress(q->files);
            if (r < 0)
                return r;
            work += r;
            status = gb_file_scan_result(q->files, &file_origin);
            if (status < 0 && q->declarations) {
                reload_diagnostic(p, status, file_origin, nullptr);
                if (!superseded) {
                    ++p->reload_failures;
                    struct gb_reload_report rep = {.ok = false,
                                                   .error = status,
                                                   .generation = p->reload_published,
                                                   .span_start = q->last_span_start,
                                                   .span_end = q->last_span_end,
                                                   .config_path = candidate_reload_path(p),
                                                   .message = q->last_error_msg};
                    complete_reload_waiters(p, q->started, &rep);
                }
                if ((r = rollback(p)))
                    return r;
                ++work;
            }
        }
        if (!q->declarations) {
            r = gb_file_scan_destroy(&q->files);
            if (r && r != -EBUSY)
                return r;
            work += !r;
        }
    }
    if (p->closing)
        return work;
    if (q->started != q->requested && !q->load && !q->files) {
        q->started = q->requested;
        q->source = GB_SCHEMA_NONE;
        const struct gb_config_origin *orig = active_reload_origin(p);
        if (!orig) {
            struct gb_reload_report rep = {.ok = true,
                                           .generation = p->reload_published,
                                           .config_path = "<builtin:default>",
                                           .message =
                                               "active <builtin:default> configuration unchanged"};
            complete_reload_waiters(p, q->started, &rep);
            return work + 1;
        }
        size_t rbudget = (p->options->reload && p->options->reload->budget)
                             ? p->options->reload->budget
                             : (64u << 20);
        uint32_t rlimit = (p->options->reload && p->options->reload->input_limit)
                              ? p->options->reload->input_limit
                              : (4u << 20);
        uint64_t rtimeout = (p->options->reload && p->options->reload->timeout_ns)
                                ? p->options->reload->timeout_ns
                                : UINT64_C(10000000000);
        uint64_t epoch, deadline, now;
        r = gb_epoch_reserve(&p->epochs, 1, &epoch);
        if (!r)
            r = gb_sys_monotonic(&now);
        if (!r && ckd_add(&deadline, now, rtimeout))
            r = -EOVERFLOW;
        struct gb_config_load_spec spec = {orig, q->preparer, rbudget, rlimit};
        if (!r)
            r = gb_config_load_start(&q->load, p->reactor, epoch, &spec, deadline);
        if (r) {
            ++p->reload_failures;
            reload_diagnostic(p, r, GB_SCHEMA_NONE, nullptr);
            struct gb_reload_report rep = {.ok = false,
                                           .error = r,
                                           .generation = p->reload_published,
                                           .config_path = candidate_reload_path(p),
                                           .message = q->last_error_msg};
            complete_reload_waiters(p, q->started, &rep);
        }
        return work + 1;
    }
    if (!q->declarations)
        return work;
    if (!q->files) {
        uint64_t epoch;
        const struct gb_dashboard_options *o = p->options->dashboard;
        r = gb_epoch_reserve(&p->epochs, 1, &epoch);
        if (!r)
            r = gb_file_scan_start(
                &q->files, p->reactor, epoch, q->declarations,
                p->has_promoted_origin ? p->promoted_origin.directory : o->modules.config_directory,
                o->modules.bundle_directory, o->modules.file_parallelism, o->registry_bytes,
                o->timeout_ns, o->modules.preparer, o->modules.immutable_bundle);
        if (r) {
            ++p->reload_failures;
            reload_diagnostic(p, r, GB_SCHEMA_NONE, nullptr);
            struct gb_reload_report rep = {.ok = false,
                                           .error = r,
                                           .generation = p->reload_published,
                                           .config_path = candidate_reload_path(p),
                                           .message = q->last_error_msg};
            complete_reload_waiters(p, q->started, &rep);
            if ((r = rollback(p)))
                return r;
        }
        return work + 1;
    }
    if (gb_file_scan_result(q->files, nullptr) != 1)
        return work;
    if (!q->staged) {
        q->error = stage_configuration(p);
        if (!q->staged && q->error == -EAGAIN) {
            q->error = 0;
            return work;
        }
        ++work;
    } else if (!q->error && !q->unchanged && q->catalog != p->catalog) {
        q->error = stage_rows(p, false);
        ++work;
    }
    if (!q->error) {
        r = gb_dashboard_candidate_ready(p->dashboard, &q->source);
        if (r < 0)
            q->error = r;
        else if (r == 2) {
            q->error = stage_rows(p, true);
            ++work;
        } else if (r && !q->frames_needed)
            return publish_configuration(p);
    }
    struct view *expired = nullptr;
    if (!q->error && q->configures.count) {
        uint64_t now;
        if ((r = gb_sys_monotonic(&now)))
            return r;
        if (now >= configure_deadline(&q->configures)) {
            expired = configure_first(&q->configures);
            uint32_t field = expired->effective.winners[GB_WIN_CONFIGURE_TIMEOUT] != GB_SCHEMA_NONE
                                 ? GB_WIN_CONFIGURE_TIMEOUT
                                 : GB_WIN_VIEW;
            output_error(expired, -ETIMEDOUT, field,
                         field == GB_WIN_CONFIGURE_TIMEOUT ? GB_BYTES_LITERAL("configure_timeout")
                                                           : GB_BYTES_LITERAL("view"));
        }
    }
    if (q->error) {
        ++p->reload_failures;
        reload_diagnostic(p, q->error, q->source, expired);
        struct gb_reload_report rep = {.ok = false,
                                       .error = q->error,
                                       .generation = p->reload_published,
                                       .span_start = q->last_span_start,
                                       .span_end = q->last_span_end,
                                       .config_path = candidate_reload_path(p),
                                       .message = q->last_error_msg};
        complete_reload_waiters(p, q->started, &rep);
        if ((r = rollback(p)))
            return r;
        ++work;
    }
    return work;
}
