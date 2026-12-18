/* A resolved, visible bar owns the renderer lifetime. Retiring views and
 * compositor-held buffers keep that lifetime open until their last release. */
static int prepare_view_renderer(struct preview *p, struct view *v)
{
    const struct gb_preview_options *options = p->options;
    bool first = !p->renderer;
    if (first)
        p->renderer_start_commits = p->commits;
    if (v->graphite)
        gb_shell_request_gpu(p->shell, true);
    else if (p->configuration)
        gb_shell_request_presentation(p->shell);

    constexpr uint32_t graphite_required =
        GB_SHELL_COMPOSITOR | GB_SHELL_LAYER | GB_SHELL_VIEWPORT | GB_SHELL_FRACTIONAL |
        GB_SHELL_DMABUF | GB_SHELL_SYNCOBJ | GB_SHELL_PRESENTATION;
    uint32_t required = v->graphite ? graphite_required : GB_SHELL_SOFTWARE;
    int r = gb_shell_require(p->shell, required);
    if (r == -ENOTSUP && v->graphite && v->effective.owner &&
        gb_declarations_runtime(v->effective.owner)->renderer == GB_RENDERER_AUTO) {
        char missing[512];
        (void)gb_shell_diagnose_missing(p->shell, required, missing, sizeof(missing));
        r = fallback_to_software(p, missing, r);
        if (!r)
            r = gb_shell_require(p->shell, GB_SHELL_SOFTWARE);
    }
    if (!r && !v->graphite && !p->arena)
        r = gb_pixel_arena_create(&p->arena, options->arena_bytes);
    if (!r && !v->graphite && p->arena_error)
        r = p->arena_error;
    if (r || !first)
        return r;

    bool gpu_worker = options->graphite ||
                      (p->hybrid && gb_shell_require(p->shell, graphite_required) != -ENOTSUP);
    p->gpu_worker = gpu_worker;
    char *path = nullptr;
    r = gb_bundle_path(gpu_worker ? "gaybar-gpu-prepare" : "gaybar-render", &path);
    if (r)
        return r;
    struct gb_renderer_limits limits = {options->cache_bytes, 1 << 20, GB_RENDER_REPLY_BYTES,
                                        1 << 26, 1 << 27};
    if (p->configuration) {
        p->desired =
            channels_for(gb_declarations_runtime(p->configuration)->composition_bytes, gpu_worker);
        p->channels = p->desired;
        limits.max_input_bytes = p->channels.input;
        limits.max_output_bytes = p->channels.output;
    }
    uint64_t owner, end;
    r = gb_epoch_reserve(&p->epochs, 3, &owner);
    if (!r)
        r = future(&end);
    if (!r && gpu_worker) {
        uint64_t bytes = options->gpu_bytes ? options->gpu_bytes : (UINT64_C(128) << 20);
        if (limits.max_output_bytes < GB_GPU_REPLY_BYTES)
            limits.max_output_bytes = GB_GPU_REPLY_BYTES;
        r = gb_worker_start_graphite(&p->renderer, p->reactor, owner, path, &limits, bytes, end);
        if (!r)
            r = gb_graphics_create(&p->graphics, p->reactor, p->renderer, owner + 1, bytes,
                                   limits.scene_bytes, options->buffers);
    } else if (!r) {
        r = gb_worker_start_renderer(&p->renderer, p->reactor, owner, path,
                                     gb_pixel_arena_fd(p->arena), &limits, end);
    }
    free(path);
    if (!r && p->configuration)
        r = gb_scene_resources_create(&p->resources, &p->epochs, limits.scene_bytes);
    if (!r && p->configuration)
        r = gb_image_encoder_start(&p->encoder, p->reactor, owner + 2);
    return r;
}

static struct gb_graphics_stats all_graphics_stats(const struct preview *p)
{
    struct gb_graphics_stats s = gb_graphics_stats(p->graphics), b = p->previous_graphics;
    s.peak = s.peak > b.peak ? s.peak : b.peak;
    s.imports += b.imports;
    s.reuses += b.reuses;
    s.retired += b.retired;
    s.evicted += b.evicted;
    s.presented += b.presented;
    s.discarded += b.discarded;
    s.unsampled += b.unsampled;
    s.abandoned += b.abandoned;
    s.producer_checks += b.producer_checks;
    s.release_witnesses += b.release_witnesses;
    return s;
}

static struct gb_scene_resource_stats all_image_stats(const struct preview *p)
{
    struct gb_scene_resource_stats s = gb_scene_resources_stats(p->resources);
    s.loads += p->previous_images.loads;
    s.admitted_bytes += p->previous_images.admitted_bytes;
    s.drops += p->previous_images.drops;
    return s;
}

static int idle_renderer_progress(struct preview *p)
{
    if (p->closing || (!p->renderer && !p->encoder && !p->arena && !p->retiring_renderer))
        return 0;
    if (!p->retiring_renderer &&
        (p->views || p->reaping || p->pending_view || p->pending_resource || p->encoding_view ||
         p->control || gb_graphics_busy(p->graphics)))
        return 0;
    p->retiring_renderer = true;
    gb_image_encoder_stop(p->encoder);
    if (p->renderer && !p->renderer_stopped && !p->render_closed) {
        uint64_t end;
        int r = future(&end);
        if (!r)
            r = p->render_ready ? gb_worker_shutdown(p->renderer, end)
                                : gb_worker_abort(p->renderer, -ECANCELED);
        if (r == -EBUSY)
            return 0;
        if (r)
            return r;
        p->renderer_stopped = true;
        return 1;
    }
    if ((p->renderer && !p->render_closed) || !gb_image_encoder_closed(p->encoder) ||
        p->pending_view || p->encoding_view || p->pending_resource || p->reaping ||
        gb_graphics_has_views(p->graphics) || gb_graphics_busy(p->graphics))
        return 0;
    struct gb_graphics_stats graphics = all_graphics_stats(p);
    struct gb_scene_resource_stats images = all_image_stats(p);
    int r = gb_shm_pool_destroy(&p->pool);
    if (!r)
        r = gb_graphics_destroy(&p->graphics);
    if (!r) {
        p->previous_graphics = graphics;
        r = gb_scene_resources_destroy(&p->resources);
    }
    if (!r) {
        p->previous_images = images;
        r = gb_image_encoder_destroy(&p->encoder);
    }
    if (!r)
        r = gb_worker_destroy(&p->renderer);
    if (!r)
        r = gb_pixel_arena_destroy(&p->arena);
    if (r == -EBUSY)
        return 0;
    if (r)
        return r;
    p->render_closed = p->render_ready = p->renderer_stopped = p->retiring_renderer = false;
    p->gpu_worker = false;
    p->arena_bound = false;
    p->arena_error = 0;
    p->renderer_start_commits = p->commits;
    p->maintenance = true;
    return 1;
}
