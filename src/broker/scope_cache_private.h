/* One shared directory resolution per wave of provider admissions. Every path
 * and output buffer stays live until its io_uring completion is retired. */
enum cache_component { CACHE_BASE, CACHE_ROOT, CACHE_PREFIX, CACHE_HOME, CACHE_PROJECT, CACHE_AOT };
enum cache_operation { CACHE_OPEN, CACHE_MKDIR, CACHE_VERIFY };
struct cache_request {
    struct gb_event_sink sink;
    struct gb_scopes *registry;
    uint64_t epoch, cancel_retry_at;
    gb_source parent;
    gb_ticket target, cancel;
    size_t bytes;
    struct statx metadata;
    struct open_how how;
    const char *name;
    char *remaining;
    int error;
    enum cache_component component;
    enum cache_operation operation;
    uint8_t cancel_delay_ms;
    bool append_dot_cache, created, abandoned, cancel_sent;
    char path[];
};

static bool cache_pending(const struct gb_scopes *r)
{
    return r->cache && (r->cache->target || r->cache->cancel);
}

static void free_cache_request(struct gb_scopes *r)
{
    struct cache_request *c = r->cache;
    if (c->target || c->cancel)
        abort();
    if (c->parent && gb_reactor_source_release(r->reactor, c->epoch, c->parent))
        abort();
    r->allocation -= c->bytes;
    r->cache = nullptr;
    free_sized(c, c->bytes);
}

static int issue_cache_request(struct cache_request *c, enum cache_operation operation)
{
    struct gb_reactor *r = c->registry->reactor;
    c->operation = operation;
    if (operation == CACHE_VERIFY)
        return gb_reactor_statx(r, c->epoch, c->parent, "", AT_EMPTY_PATH, STATX_MODE | STATX_UID,
                                &c->metadata, c, &c->target);
    if (operation == CACHE_MKDIR)
        return gb_reactor_mkdirat(r, c->epoch, c->parent, c->name, 0700, c, &c->target);
    c->how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    if (c->component >= CACHE_PROJECT)
        c->how.flags |= O_NOFOLLOW;
    return gb_reactor_openat2(r, c->epoch, c->parent, c->name, &c->how, false, c, &c->target);
}

static int next_cache_component(struct cache_request *c)
{
    if (c->component == CACHE_ROOT || c->component == CACHE_PREFIX) {
        char *name = c->remaining;
        name += strspn(name, "/");
        if (*name) {
            char *end = name + strcspn(name, "/");
            c->remaining = end;
            if (*end) {
                *end = 0;
                ++c->remaining;
            }
            c->name = name;
            c->component = CACHE_PREFIX;
            c->created = false;
            return issue_cache_request(c, CACHE_OPEN);
        }
    }
    if (c->component == CACHE_AOT)
        return gb_reactor_source_take(c->registry->reactor, c->epoch, c->parent,
                                      &c->registry->options.backend.cache_directory);
    if (c->component == CACHE_PROJECT) {
        c->component = CACHE_AOT;
        c->name = "aot";
    } else if (c->append_dot_cache && c->component != CACHE_HOME) {
        c->component = CACHE_HOME;
        c->name = ".cache";
    } else {
        c->component = CACHE_PROJECT;
        c->name = "gaybar";
    }
    c->created = false;
    return issue_cache_request(c, CACHE_OPEN);
}

static int cache_completion(void *context, const struct gb_io_event *event)
{
    struct cache_request *c = context;
    struct gb_reactor *r = c->registry->reactor;
    if (event->owner != c->epoch || (event->flags & IORING_CQE_F_MORE))
        return -ESTALE;
    if (event->ticket == c->cancel) {
        c->cancel = 0;
        return gb_reactor_retire(r, c->epoch, event->ticket);
    }
    if (event->ticket != c->target)
        return -ESTALE;
    int result = event->result, fd = -1;
    if (!c->abandoned && c->operation == CACHE_OPEN && result >= 0) {
        int err = gb_reactor_take_descriptor(r, c->epoch, c->target, &fd);
        if (err)
            return err;
    }
    c->target = 0;
    int err = gb_reactor_retire(r, c->epoch, event->ticket);
    if (err || c->abandoned) {
        if (fd >= 0)
            (void)close(fd);
        return err;
    }
    if (result == -EINTR) {
        c->error = issue_cache_request(c, c->operation);
    } else if (c->operation == CACHE_MKDIR) {
        c->created = true;
        c->error = result < 0 && result != -EEXIST ? result : issue_cache_request(c, CACHE_OPEN);
    } else if (c->operation == CACHE_OPEN && c->component == CACHE_BASE &&
               (result == -ENOENT || result == -ENAMETOOLONG)) {
        /* Missing or longer-than-one-syscall XDG paths are built from pinned directories. */
        c->component = CACHE_ROOT;
        c->remaining = c->path;
        c->name = "/";
        c->error = issue_cache_request(c, CACHE_OPEN);
    } else if (result == -ENOENT && c->operation == CACHE_OPEN && !c->created &&
               c->component != CACHE_ROOT) {
        c->error = issue_cache_request(c, CACHE_MKDIR);
    } else if (result < 0) {
        c->error = result;
    } else if (c->operation == CACHE_VERIFY) {
        const uint32_t fields = STATX_MODE | STATX_UID;
        if ((c->metadata.stx_mask & fields) != fields || c->metadata.stx_uid != geteuid() ||
            (c->metadata.stx_mode & 077))
            c->error = -EPERM;
        else {
            c->error = next_cache_component(c);
            if (!c->error && c->registry->options.backend.cache_directory >= 0)
                c->parent = 0;
        }
    } else {
        if (c->parent && gb_reactor_source_release(r, c->epoch, c->parent))
            abort();
        c->parent = 0;
        c->error = gb_reactor_source_adopt(r, c->epoch, fd, &c->parent);
        if (c->error)
            (void)close(fd);
        else
            c->error = c->component >= CACHE_PROJECT ? issue_cache_request(c, CACHE_VERIFY)
                                                     : next_cache_component(c);
    }
    return 0;
}

static int prepare_cache(struct gb_scopes *r)
{
    if (cache_pending(r))
        return -EINPROGRESS;
    if (r->cache) {
        if (!r->cache->abandoned)
            return r->cache->error;
        free_cache_request(r);
    }
    bool append_dot_cache;
    const char *base = gb_user_cache_root(&append_dot_cache);
    if (!base || *base != '/')
        return -EINVAL;
    size_t length = strlen(base) + 1, bytes;
    if (ckd_add(&bytes, sizeof(struct cache_request), length))
        return -EOVERFLOW;
    if (bytes > r->options.metadata_bytes - r->allocation)
        return -ENOSPC;
    struct cache_request *c = calloc(1, bytes);
    if (!c)
        return -ENOMEM;
    r->cache = c;
    r->allocation += bytes;
    c->bytes = bytes;
    c->sink.accept = cache_completion;
    c->registry = r;
    c->append_dot_cache = append_dot_cache;
    memcpy(c->path, base, length);
    c->name = c->path;
    c->error = gb_epoch_reserve(r->options.epochs, 1, &c->epoch);
    if (!c->error)
        c->error = issue_cache_request(c, CACHE_OPEN);
    return c->error ? c->error : -EINPROGRESS;
}

static int release_unused_cache_request(struct gb_scopes *r, uint64_t now)
{
    struct cache_request *c = r->cache;
    if (!c || (!c->abandoned && (r->starts.head || r->start_min) && !r->stopping &&
               r->options.backend.cache_directory < 0))
        return 0;
    if (!cache_pending(r)) {
        free_cache_request(r);
        return 0;
    }
    c->abandoned = true;
    if (!c->target || c->cancel_sent || c->cancel_retry_at > now)
        return 0;
    int result = gb_reactor_cancel(r->reactor, c->epoch, c->target, c, &c->cancel);
    if (!result) {
        /* A running filesystem operation may outlive its cancellation CQE. */
        c->cancel_sent = true;
        c->cancel_retry_at = 0;
    } else if (result == -ENOSPC || result == -EAGAIN || result == -ENOMEM ||
               result == -EOVERFLOW) {
        if (!c->cancel_delay_ms)
            c->cancel_delay_ms = 1;
        else if (c->cancel_delay_ms < 64)
            c->cancel_delay_ms *= 2;
        uint64_t delay = (uint64_t)c->cancel_delay_ms * 1'000'000;
        c->cancel_retry_at = now < UINT64_MAX - delay ? now + delay : UINT64_MAX - 1;
        return 0;
    }
    return result;
}
