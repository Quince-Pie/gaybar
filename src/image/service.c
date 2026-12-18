#include "service.h"
#include "pixels_private.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static thread_local unsigned char owner_cookie;
struct gb_pixel_service {
    const void *owner;
    struct gb_worker *worker;
    struct gb_pixel_pool *pool;
    struct gb_pixel_service_result result;
    void (*notify)(void *);
    void *notify_context;
    uint8_t *boot_cfg;
    uint32_t boot_len, boot_sent, boot_cap;
    uint64_t epoch, ceiling, sequence, handle, startup_deadline;
    uint32_t files, max_chunk_bytes;
    uint8_t prefix[GB_PIXEL_JOB_HEADER];
    enum gb_pixel_job kind;
    int fatal;
    bool booted, configured, ready, busy, pending, closing, closed, notifying;
};
static void free_boot_cfg(struct gb_pixel_service *s)
{
    if (s->boot_cfg) {
        gb_pixel_pool_deallocate(s->pool, s->boot_cfg, s->boot_cap);
        s->boot_cfg = nullptr;
        s->boot_len = s->boot_sent = s->boot_cap = 0;
    }
}
static void append_dir_entry(char *buf, uint32_t cap, uint32_t *len, const char *dir, size_t dlen,
                             const char *suffix)
{
    while (dlen > 1 && dir[dlen - 1] == '/')
        --dlen;
    if (!dlen || dir[0] != '/')
        return;
    size_t slen = suffix ? strlen(suffix) : 0;
    if (dlen + slen + 2 > cap - *len)
        return;
    char candidate[512];
    if (dlen + slen >= sizeof(candidate))
        return;
    memcpy(candidate, dir, dlen);
    if (slen)
        memcpy(candidate + dlen, suffix, slen);
    size_t clen = dlen + slen;
    /* Deduplicate against already emitted colon-separated entries */
    uint32_t start = 0;
    while (start < *len && buf[start])
        ++start;
    if (start < *len)
        ++start; /* skip NUL after theme name */
    for (uint32_t p = start; p < *len;) {
        uint32_t e = p;
        while (e < *len && buf[e] != ':')
            ++e;
        if (e - p == clen && !memcmp(buf + p, candidate, clen))
            return;
        p = e + 1;
    }
    if (*len > start)
        buf[(*len)++] = ':';
    memcpy(buf + *len, candidate, clen);
    *len += (uint32_t)clen;
}
static bool valid_theme_token(const char *s, size_t n)
{
    if (!n || n >= 128 || s[0] == '.')
        return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f || c == '/' || c == '\\' || c == '"' || c == '\'')
            return false;
        if (c == '.' && i + 1 < n && s[i + 1] == '.')
            return false;
    }
    return true;
}
static bool match_ci(const char *s, size_t n, const char *lit)
{
    size_t m = strlen(lit);
    if (n != m)
        return false;
    for (size_t i = 0; i < m; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c + ('a' - 'A'));
        if (c != (unsigned char)lit[i])
            return false;
    }
    return true;
}
static bool read_cfg_file(const char *path, char *buf, size_t cap, size_t *out_len)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        (void)close(fd);
        return false;
    }
    size_t want = (uint64_t)st.st_size < cap - 1 ? (size_t)st.st_size : cap - 1;
    size_t got = 0;
    while (got < want) {
        ssize_t n = read(fd, buf + got, want - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    (void)close(fd);
    buf[got] = '\0';
    *out_len = got;
    return got > 0;
}
static bool extract_ini_theme(const char *path, const char *section, const char *key, char out[128])
{
    char buf[16384];
    size_t len = 0;
    if (!read_cfg_file(path, buf, sizeof(buf), &len))
        return false;
    size_t key_len = strlen(key);
    bool in_sec = section == nullptr;
    size_t pos = 0;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && buf[eol] != '\n')
            ++eol;
        size_t a = pos, b = eol;
        pos = eol + 1;
        while (a < b && (buf[a] == ' ' || buf[a] == '\t'))
            ++a;
        while (b > a && (buf[b - 1] == '\r' || buf[b - 1] == ' ' || buf[b - 1] == '\t'))
            --b;
        if (a == b || buf[a] == '#' || buf[a] == ';')
            continue;
        if (buf[a] == '[' && buf[b - 1] == ']') {
            if (section)
                in_sec = match_ci(buf + a + 1, b - a - 2, section);
            continue;
        }
        if (!in_sec)
            continue;
        const char *eq = memchr(buf + a, '=', b - a);
        if (!eq)
            continue;
        size_t kl = (size_t)(eq - (buf + a));
        while (kl && (buf[a + kl - 1] == ' ' || buf[a + kl - 1] == '\t'))
            --kl;
        if (kl != key_len || memcmp(buf + a, key, key_len) != 0)
            continue;
        const char *v = eq + 1;
        size_t vl = (size_t)((buf + b) - v);
        while (vl && (*v == ' ' || *v == '\t')) {
            ++v;
            --vl;
        }
        if (vl >= 2 && ((v[0] == '"' && v[vl - 1] == '"') || (v[0] == '\'' && v[vl - 1] == '\''))) {
            ++v;
            vl -= 2;
        }
        if (valid_theme_token(v, vl)) {
            memcpy(out, v, vl);
            out[vl] = '\0';
            return true;
        }
    }
    return false;
}
static bool detect_desktop_icon_theme(char out[128])
{
    const char *xdg_cfg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    char base[512] = {};
    if (xdg_cfg && xdg_cfg[0] == '/') {
        if (snprintf(base, sizeof(base), "%s", xdg_cfg) >= (int)sizeof(base))
            base[0] = '\0';
    } else if (home && home[0] == '/') {
        if (snprintf(base, sizeof(base), "%s/.config", home) >= (int)sizeof(base))
            base[0] = '\0';
    }
    char path[640];
    if (base[0]) {
        if (snprintf(path, sizeof(path), "%s/gtk-4.0/settings.ini", base) < (int)sizeof(path) &&
            extract_ini_theme(path, "settings", "gtk-icon-theme-name", out))
            return true;
        if (snprintf(path, sizeof(path), "%s/gtk-3.0/settings.ini", base) < (int)sizeof(path) &&
            extract_ini_theme(path, "settings", "gtk-icon-theme-name", out))
            return true;
        if (snprintf(path, sizeof(path), "%s/kdeglobals", base) < (int)sizeof(path) &&
            extract_ini_theme(path, "icons", "Theme", out))
            return true;
    }
    if (home && home[0] == '/' &&
        snprintf(path, sizeof(path), "%s/.gtkrc-2.0", home) < (int)sizeof(path) &&
        extract_ini_theme(path, nullptr, "gtk-icon-theme-name", out))
        return true;
    return false;
}
static void append_colon_dirs(char *scratch, uint32_t cap, uint32_t *len, const char *list,
                              const char *suffix)
{
    if (!list || !*list)
        return;
    for (const char *p = list; *p;) {
        const char *colon = strchr(p, ':');
        size_t n = colon ? (size_t)(colon - p) : strlen(p);
        append_dir_entry(scratch, cap, len, p, n, suffix);
        if (!colon)
            break;
        p = colon + 1;
    }
}
static void build_boot_theme_cfg(struct gb_pixel_service *s, const char *cfg_theme,
                                 const char *cfg_dirs)
{
    free_boot_cfg(s);
    char scratch[8192];
    char detected[128] = {};
    const char *theme = getenv("GAYBAR_ICON_THEME");
    if (!theme || !*theme)
        theme = (cfg_theme && *cfg_theme) ? cfg_theme : nullptr;
    if (!theme || !*theme)
        theme = getenv("ICON_THEME");
    if ((!theme || !*theme) && detect_desktop_icon_theme(detected))
        theme = detected;
    if (!theme || !*theme)
        theme = "Adwaita";
    size_t tlen = strlen(theme);
    if (tlen > 127)
        tlen = 127;
    memcpy(scratch, theme, tlen);
    scratch[tlen] = '\0';
    uint32_t len = (uint32_t)tlen + 1u;

    append_colon_dirs(scratch, sizeof(scratch), &len, getenv("GAYBAR_ICON_DIRS"), nullptr);
    append_colon_dirs(scratch, sizeof(scratch), &len, cfg_dirs, nullptr);

    const char *xdg_home = getenv("XDG_DATA_HOME");
    const char *xdg_state = getenv("XDG_STATE_HOME");
    const char *home = getenv("HOME");
    if (xdg_home && xdg_home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, xdg_home, strlen(xdg_home), "/icons");
    else if (home && home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, home, strlen(home), "/.local/share/icons");
    if (home && home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, home, strlen(home), "/.icons");

    if (xdg_home && xdg_home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, xdg_home, strlen(xdg_home),
                         "/flatpak/exports/share/icons");
    else if (home && home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, home, strlen(home),
                         "/.local/share/flatpak/exports/share/icons");

    if (xdg_state && xdg_state[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, xdg_state, strlen(xdg_state),
                         "/nix/profile/share/icons");
    else if (home && home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, home, strlen(home),
                         "/.local/state/nix/profile/share/icons");
    if (home && home[0] == '/')
        append_dir_entry(scratch, sizeof(scratch), &len, home, strlen(home),
                         "/.nix-profile/share/icons");

    const char *user = getenv("USER");
    if (user && valid_theme_token(user, strlen(user))) {
        char per_user[256];
        int n = snprintf(per_user, sizeof(per_user), "/etc/profiles/per-user/%s/share/icons", user);
        if (n > 0 && (size_t)n < sizeof(per_user))
            append_dir_entry(scratch, sizeof(scratch), &len, per_user, (size_t)n, nullptr);
    }

    const char *xdg_dirs = getenv("XDG_DATA_DIRS");
    if (!xdg_dirs || !*xdg_dirs)
        xdg_dirs = "/usr/local/share:/usr/share";
    append_colon_dirs(scratch, sizeof(scratch), &len, xdg_dirs, "/icons");

    append_dir_entry(scratch, sizeof(scratch), &len, "/var/lib/flatpak/exports/share/icons",
                     strlen("/var/lib/flatpak/exports/share/icons"), nullptr);
    append_dir_entry(scratch, sizeof(scratch), &len, "/run/current-system/sw/share/icons",
                     strlen("/run/current-system/sw/share/icons"), nullptr);
    append_dir_entry(scratch, sizeof(scratch), &len, "/usr/local/share/icons",
                     strlen("/usr/local/share/icons"), nullptr);
    append_dir_entry(scratch, sizeof(scratch), &len, "/usr/share/icons", strlen("/usr/share/icons"),
                     nullptr);
    append_dir_entry(scratch, sizeof(scratch), &len, "/usr/share/pixmaps",
                     strlen("/usr/share/pixmaps"), nullptr);

    int err = 0;
    uint8_t *copy = gb_pixel_pool_allocate(s->pool, len, &err);
    if (copy) {
        memcpy(copy, scratch, len);
        s->boot_cfg = copy;
        s->boot_len = s->boot_cap = len;
        s->boot_sent = 0;
    }
}
static void prepare_boot_theme_cfg(struct gb_pixel_service *s)
{
    build_boot_theme_cfg(s, nullptr, nullptr);
}
static int owned(const struct gb_pixel_service *s)
{
    return !s ? -EINVAL : s->owner != &owner_cookie ? -EXDEV : s->notifying ? -EBUSY : 0;
}
static void notify_parent(void *context)
{
    struct gb_pixel_service *s = context;
    if (s->notify) {
        s->notifying = true;
        s->notify(s->notify_context);
        s->notifying = false;
    }
}
int gb_pixel_service_observe(struct gb_pixel_service *s, void (*notify)(void *), void *context)
{
    int r = owned(s);
    if (r)
        return r;
    s->notify = notify;
    s->notify_context = context;
    return gb_worker_observe(s->worker, notify_parent, s);
}
int gb_pixel_service_transport_allocation(const struct gb_pixel_service *s, size_t *bytes)
{
    int r = owned(s);
    return r ? r : gb_worker_allocation(s->worker, bytes);
}
static int fail(struct gb_pixel_service *s, int error)
{
    if (!s->fatal)
        s->fatal = error;
    s->closing = true;
    return gb_worker_abort(s->worker, error);
}
int gb_pixel_service_start(struct gb_pixel_service **out, struct gb_reactor *reactor,
                           uint64_t epoch, const char *executable,
                           const struct gb_preparer_limits *limits, uint32_t files,
                           struct gb_pixel_pool *pool, uint64_t deadline_ns)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!pool || !files || !limits || !limits->artifact_bytes ||
        limits->artifact_bytes > SIZE_MAX || limits->max_input_bytes <= GB_PIXEL_JOB_HEADER ||
        limits->max_output_bytes < GB_PIXEL_JOB_REPLY)
        return -EINVAL;
    int error;
    struct gb_pixel_service *s = gb_pixel_pool_allocate(pool, sizeof(*s), &error);
    if (!s)
        return error;
    *s =
        (struct gb_pixel_service){.owner = &owner_cookie,
                                  .pool = pool,
                                  .epoch = epoch,
                                  .ceiling = limits->artifact_bytes,
                                  .files = files,
                                  .startup_deadline = deadline_ns,
                                  .max_chunk_bytes = limits->max_input_bytes - GB_PIXEL_JOB_HEADER};
    int r = gb_worker_start_preparer(&s->worker, reactor, epoch, executable, limits, deadline_ns);
    if (r < 0) {
        if (!s->worker) {
            gb_pixel_pool_deallocate(pool, s, sizeof(*s));
            return r;
        }
        s->fatal = r;
        s->closing = true;
    } else
        prepare_boot_theme_cfg(s);
    *out = s;
    return r;
}
int gb_pixel_service_set_theme(struct gb_pixel_service *s, const char *theme,
                               const char *theme_dirs)
{
    int r = owned(s);
    if (r)
        return r;
    if (s->closing || s->closed)
        return -ESHUTDOWN;
    if (s->configured || s->boot_sent)
        return -EBUSY;
    if ((!theme || !*theme) && (!theme_dirs || !*theme_dirs))
        return 0;
    build_boot_theme_cfg(s, theme, theme_dirs);
    return 0;
}
static int submit(struct gb_pixel_service *s, enum gb_pixel_job kind, gb_pixel_handle handle,
                  uint64_t argument, struct gb_bytes bytes, uint64_t deadline, uint64_t *sequence)
{
    gb_put_u32(s->prefix, GB_PIXEL_JOB_MAGIC);
    gb_put_u32(s->prefix + 4, kind);
    gb_put_u64(s->prefix + 8, handle);
    gb_put_u64(s->prefix + 16, argument);
    uint64_t next;
    int r = gb_worker_invoke_borrowed(s->worker, s->prefix, sizeof(s->prefix), bytes.data,
                                      bytes.length, deadline, &next);
    if (r)
        return r;
    s->sequence = next;
    s->handle = handle;
    s->kind = kind;
    s->busy = true;
    *sequence = next;
    return 0;
}
int gb_pixel_service_submit(struct gb_pixel_service *s, enum gb_pixel_job kind,
                            gb_pixel_handle handle, uint64_t argument, struct gb_bytes bytes,
                            uint64_t deadline, uint64_t *sequence)
{
    int r = owned(s);
    if (r || !sequence || (bytes.length && !bytes.data))
        return r ? r : -EINVAL;
    if (s->closing || s->closed)
        return -ESHUTDOWN;
    if (!s->ready || s->busy || s->pending)
        return -EBUSY;
    if (gb_pixel_job_is_begin(kind)
            ? handle || argument < (kind == GB_PIXEL_BEGIN ? GB_PIXELS_HEADER : 1u) || bytes.length
        : kind == GB_PIXEL_APPEND                          ? !handle || argument || !bytes.length
        : kind == GB_PIXEL_FINISH || kind == GB_PIXEL_DROP ? !handle || argument || bytes.length
                                                           : true)
        return -EINVAL;
    if (bytes.length > s->max_chunk_bytes)
        return -EMSGSIZE;
    return submit(s, kind, handle, argument, bytes, deadline, sequence);
}
static int complete(struct gb_pixel_service *s, const struct gb_worker_notice *notice)
{
    if (!s->busy || notice->sequence != s->sequence || notice->status ||
        notice->length != GB_PIXEL_JOB_REPLY || notice->records != 1 ||
        gb_get_u32(notice->bytes) != GB_PIXEL_JOB_REPLY - 4 || gb_get_u32(notice->bytes + 28))
        return -EPROTO;
    int status = (int32_t)gb_get_u32(notice->bytes + 4);
    uint64_t handle = gb_get_u64(notice->bytes + 8), offset = gb_get_u64(notice->bytes + 16);
    uint32_t representation = gb_get_u32(notice->bytes + 24);
    bool resource = s->kind == GB_PIXEL_FINISH && !status;
    bool identity = gb_pixel_job_is_begin(s->kind) && !status ? (uint32_t)handle && (handle >> 32)
                                                              : handle == s->handle;
    if (status > 0 || !identity || resource != notice->has_resource || offset > s->ceiling ||
        (!status && (offset || representation)))
        return -EPROTO;
    struct gb_pixel_asset *asset = nullptr;
    if (resource) {
        int fd;
        int r = gb_worker_take_resource(s->worker, s->sequence, &fd);
        if (r)
            return r;
        struct gb_pixel_error error;
        r = gb_pixel_asset_map_trusted(s->pool, fd, &asset, &error);
        (void)close(fd);
        if (r && r != -ENOMEM && r != -ENOSPC && r != -EMFILE)
            return r;
        status = r;
    }
    s->busy = false;
    if (s->kind == GB_PIXEL_CONFIG) {
        if (status)
            return status;
        s->configured = true;
        if (!s->boot_len) {
            free_boot_cfg(s);
            s->ready = true;
        }
        return 0;
    }
    if (s->kind == GB_PIXEL_THEME_APPEND) {
        if (status)
            return status;
        if (s->boot_sent >= s->boot_len) {
            free_boot_cfg(s);
            s->ready = true;
        }
        return 0;
    }
    s->result = (struct gb_pixel_service_result){s->sequence, handle,
                                                 status,      {status, offset, representation},
                                                 asset,       resource && status != 0};
    s->pending = true;
    return 0;
}
int gb_pixel_service_progress(struct gb_pixel_service *s)
{
    int r = owned(s);
    if (r)
        return r;
    r = gb_worker_progress(s->worker);
    if (r < 0)
        return r;
    struct gb_worker_notice notice;
    while ((r = gb_worker_next(s->worker, &notice)) > 0) {
        if (notice.kind == GB_WORKER_NOTICE_CLOSED) {
            s->closed = s->closing = true;
            if (notice.status && !s->fatal)
                s->fatal = notice.status;
            if (s->busy) {
                if (s->kind != GB_PIXEL_CONFIG && s->kind != GB_PIXEL_THEME_APPEND) {
                    s->result = (struct gb_pixel_service_result){.sequence = s->sequence,
                                                                 .handle = s->handle,
                                                                 .status = s->fatal ? s->fatal
                                                                                    : -ESHUTDOWN};
                    s->pending = true;
                }
                s->busy = false;
            }
        } else if (notice.kind == GB_WORKER_NOTICE_FAILED) {
            r = fail(s, notice.status ? notice.status : -EPROTO);
            if (r < 0)
                return r;
        } else if (notice.kind == GB_WORKER_NOTICE_READY) {
            if (notice.status || notice.length || notice.has_resource || s->booted) {
                r = fail(s, notice.status ? notice.status : -EPROTO);
                if (r < 0)
                    return r;
            } else
                s->booted = true;
        } else {
            r = complete(s, &notice);
            if (r < 0) {
                r = fail(s, r);
                if (r < 0)
                    return r;
            }
        }
    }
    if (!r && s->booted && !s->ready && !s->busy && !s->closing) {
        uint64_t sequence;
        if (!s->configured)
            r = submit(s, GB_PIXEL_CONFIG, 0, s->files, (struct gb_bytes){}, s->startup_deadline,
                       &sequence);
        else if (s->boot_sent < s->boot_len) {
            uint32_t rem = s->boot_len - s->boot_sent;
            uint32_t n = rem < s->max_chunk_bytes ? rem : s->max_chunk_bytes;
            uint64_t arg = s->boot_sent == 0 ? s->boot_len : 0;
            r = submit(s, GB_PIXEL_THEME_APPEND, 0, arg,
                       (struct gb_bytes){s->boot_cfg + s->boot_sent, n}, s->startup_deadline,
                       &sequence);
            if (!r)
                s->boot_sent += n;
        }
        if (r)
            r = fail(s, r);
    }
    return r;
}
int gb_pixel_service_next(struct gb_pixel_service *s, struct gb_pixel_service_result *out)
{
    int r = owned(s);
    if (r || !out)
        return r ? r : -EINVAL;
    if (!s->pending)
        return 0;
    *out = s->result;
    s->result = (struct gb_pixel_service_result){};
    s->pending = false;
    return 1;
}
int gb_pixel_service_status(const struct gb_pixel_service *s, struct gb_pixel_service_status *out)
{
    int r = owned(s);
    if (r || !out)
        return r ? r : -EINVAL;
    *out = (struct gb_pixel_service_status){s->epoch, s->max_chunk_bytes, s->fatal,   s->ready,
                                            s->busy,  s->pending,         s->closing, s->closed};
    return 0;
}
int gb_pixel_service_stop(struct gb_pixel_service *s, uint64_t deadline)
{
    int r = owned(s);
    if (r || s->closing || s->closed)
        return r;
    if (s->busy || !s->ready)
        return fail(s, -ECANCELED);
    r = gb_worker_shutdown(s->worker, deadline);
    if (!r)
        s->closing = true;
    return r;
}
int gb_pixel_service_abort(struct gb_pixel_service *s, int reason)
{
    int r = owned(s);
    if (r || reason >= 0)
        return r ? r : -EINVAL;
    return s->closed ? 0 : fail(s, reason);
}
int gb_pixel_service_destroy(struct gb_pixel_service **handle)
{
    if (!handle)
        return -EINVAL;
    struct gb_pixel_service *s = *handle;
    if (!s)
        return 0;
    int r = owned(s);
    if (r)
        return r;
    if (!s->closed || s->busy || s->pending)
        return -EBUSY;
    r = gb_worker_destroy(&s->worker);
    if (r)
        return r;
    free_boot_cfg(s);
    gb_pixel_pool_deallocate(s->pool, s, sizeof(*s));
    *handle = nullptr;
    return 0;
}
