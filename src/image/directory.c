#include "directory.h"
#include "pixels_private.h"
#include "protocol.h"
#include "worker/wire.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <stdckdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

struct pixel_slot {
    uint64_t value; /* Asset pointer via uintptr_t, or remote handle. Zero is free. */
    uint32_t generation, next;
};
static_assert(sizeof(uintptr_t) <= sizeof(uint64_t));
static_assert(sizeof(struct pixel_slot) == 16);
enum : uint32_t { PIXEL_LOCAL, PIXEL_REMOTE, PIXEL_ENCODED };
struct encoded_upload {
    size_t length, received;
    gb_media_decoder *decode;
    uint8_t bytes[];
};
/* A real directory handle has nonzero slot and generation halves. */
static constexpr uint64_t remote_pending = 1;
static struct gb_pixel_asset *slot_asset(const struct pixel_slot *s)
{
    return (struct gb_pixel_asset *)(uintptr_t)s->value;
}
enum : uint8_t { ICON_DIR_FIXED = 0, ICON_DIR_SCALABLE = 1, ICON_DIR_THRESHOLD = 2 };
struct icon_subdir {
    char path[120];
    uint16_t size, scale, min_size, max_size, threshold;
    uint8_t type;
};
struct cached_theme {
    size_t alloc_bytes;
    char name[128];
    char inherits[8][128];
    uint8_t inherit_count;
    uint32_t subdir_count;
    struct icon_subdir subdirs[];
};
struct icon_theme_state {
    uint8_t *cfg_buf;
    size_t cfg_cap;
    uint32_t cfg_len, cfg_received;
    char default_theme[128];
    struct gb_bytes base_dirs[64];
    uint32_t base_dir_count;
    struct cached_theme *cache[8];
    uint32_t cache_count;
};
struct gb_pixel_directory {
    struct gb_pixel_pool *pool;
    struct pixel_slot *slots;
    uint32_t capacity, free_head, count;
    gb_media_sized_decoder *decode_sized;
    struct icon_theme_state *themes;
};
static constexpr uint32_t none = UINT32_MAX;
int gb_pixel_directory_create(struct gb_pixel_directory **out, struct gb_pixel_pool *pool)
{
    if (!out || !pool)
        return -EINVAL;
    int error;
    struct gb_pixel_directory *d = gb_pixel_pool_allocate(pool, sizeof(*d), &error);
    if (!d)
        return error;
    *d = (struct gb_pixel_directory){.pool = pool, .free_head = none};
    *out = d;
    return 0;
}
static void release_asset(struct gb_pixel_asset *asset)
{
    if (gb_pixel_asset_family(asset))
        gb_pixel_asset_release(asset);
    else
        gb_pixel_upload_abort(&asset);
}
static void release_slot(struct gb_pixel_directory *d, const struct pixel_slot *s)
{
    if (s->next == PIXEL_LOCAL)
        release_asset(slot_asset(s));
    else if (s->next == PIXEL_ENCODED) {
        struct encoded_upload *u = (struct encoded_upload *)(uintptr_t)s->value;
        gb_pixel_pool_deallocate(d->pool, u, sizeof(*u) + u->length);
    }
}
static void destroy_themes(struct gb_pixel_directory *d)
{
    struct icon_theme_state *t = d->themes;
    if (!t)
        return;
    for (uint32_t i = 0; i < t->cache_count; ++i)
        if (t->cache[i])
            gb_pixel_pool_deallocate(d->pool, t->cache[i], t->cache[i]->alloc_bytes);
    if (t->cfg_buf)
        gb_pixel_pool_deallocate(d->pool, t->cfg_buf, t->cfg_cap);
    gb_pixel_pool_deallocate(d->pool, t, sizeof(*t));
    d->themes = nullptr;
}
void gb_pixel_directory_set_sized_decoder(struct gb_pixel_directory *d,
                                          gb_media_sized_decoder *decode_sized)
{
    if (d)
        d->decode_sized = decode_sized;
}
void gb_pixel_directory_destroy(struct gb_pixel_directory **directory)
{
    if (!directory || !*directory)
        return;
    struct gb_pixel_directory *d = *directory;
    if (d->count)
        for (uint32_t i = 0; i < d->capacity; ++i)
            if (d->slots[i].value)
                release_slot(d, &d->slots[i]);
    destroy_themes(d);
    struct gb_pixel_pool *pool = d->pool;
    gb_pixel_pool_deallocate(pool, d->slots, (size_t)d->capacity * sizeof(*d->slots));
    gb_pixel_pool_deallocate(pool, d, sizeof(*d));
    *directory = nullptr;
}

static bool safe_abs_path(const char *path, size_t len)
{
    if (!len || len >= 1024 || path[0] != '/')
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (!path[i])
            return false;
        if (path[i] == '/' && i + 2 < len && path[i + 1] == '.' && path[i + 2] == '.' &&
            (i + 3 == len || path[i + 3] == '/'))
            return false;
    }
    return true;
}
static bool safe_rel_token(const char *s, size_t len)
{
    if (!len || len >= 256 || s[0] == '/' || s[0] == '.')
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (!s[i] || s[i] == '\\')
            return false;
        if (s[i] == '.' && i + 1 < len && s[i + 1] == '.')
            return false;
    }
    return true;
}
static int open_regular_ro(const char *path)
{
    struct open_how how = {.flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY,
                           .resolve = RESOLVE_NO_MAGICLINKS};
    long fd = syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how));
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat((int)fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        int err = S_ISREG(st.st_mode) ? -errno : -EINVAL;
        (void)close((int)fd);
        return err ? err : -EINVAL;
    }
    return (int)fd;
}
static bool regular_exists(const char *path)
{
    int fd = open_regular_ro(path);
    if (fd < 0)
        return false;
    (void)close(fd);
    return true;
}
static int read_regular_file(struct gb_pixel_pool *pool, const char *path, size_t max_bytes,
                             uint8_t **out_buf, size_t *out_len)
{
    int fd = open_regular_ro(path);
    if (fd < 0)
        return fd;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0 || (uint64_t)st.st_size > max_bytes) {
        int err = st.st_size <= 0                    ? -EBADMSG
                  : (uint64_t)st.st_size > max_bytes ? -EMSGSIZE
                                                     : -errno;
        (void)close(fd);
        return err;
    }
    size_t size = (size_t)st.st_size;
    int r = 0;
    uint8_t *buf = gb_pixel_pool_allocate(pool, size, &r);
    if (!buf) {
        (void)close(fd);
        return r;
    }
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, buf + got, size - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            r = -errno;
            break;
        }
        if (n == 0) {
            r = -EIO;
            break;
        }
        got += (size_t)n;
    }
    (void)close(fd);
    if (r) {
        gb_pixel_pool_deallocate(pool, buf, size);
        return r;
    }
    *out_buf = buf;
    *out_len = size;
    return 0;
}

int gb_pixel_directory_append_theme_config(struct gb_pixel_directory *d, uint64_t total_len,
                                           struct gb_bytes chunk)
{
    if (!d || !chunk.data || !chunk.length)
        return -EINVAL;
    if (!d->themes) {
        if (!total_len || total_len > 8192)
            return -EINVAL;
        int r = 0;
        struct icon_theme_state *t = gb_pixel_pool_allocate(d->pool, sizeof(*t), &r);
        if (!t)
            return r;
        uint8_t *buf = gb_pixel_pool_allocate(d->pool, (size_t)total_len, &r);
        if (!buf) {
            gb_pixel_pool_deallocate(d->pool, t, sizeof(*t));
            return r;
        }
        *t = (struct icon_theme_state){
            .cfg_buf = buf, .cfg_cap = (size_t)total_len, .cfg_len = (uint32_t)total_len};
        d->themes = t;
    } else if (total_len)
        return -EALREADY;
    struct icon_theme_state *t = d->themes;
    if (chunk.length > t->cfg_len - t->cfg_received)
        return -EMSGSIZE;
    memcpy(t->cfg_buf + t->cfg_received, chunk.data, chunk.length);
    t->cfg_received += chunk.length;
    if (t->cfg_received == t->cfg_len) {
        uint32_t nul = 0;
        while (nul < t->cfg_len && t->cfg_buf[nul])
            ++nul;
        if (nul == 0 || nul >= sizeof(t->default_theme) || nul >= t->cfg_len)
            return -EPROTO;
        memcpy(t->default_theme, t->cfg_buf, nul);
        t->default_theme[nul] = '\0';
        uint32_t p = nul + 1;
        while (p < t->cfg_len && t->base_dir_count < 64) {
            uint32_t e = p;
            while (e < t->cfg_len && t->cfg_buf[e] != ':')
                ++e;
            uint32_t dlen = e - p;
            if (dlen && safe_abs_path((const char *)(t->cfg_buf + p), dlen))
                t->base_dirs[t->base_dir_count++] = (struct gb_bytes){t->cfg_buf + p, dlen};
            p = e + 1;
        }
    }
    return 0;
}

static bool parse_u16_trim(const uint8_t *s, size_t len, uint16_t *out)
{
    while (len && (*s == ' ' || *s == '\t')) {
        ++s;
        --len;
    }
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        --len;
    if (!len)
        return false;
    uint32_t v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        v = v * 10u + (uint32_t)(s[i] - '0');
        if (v > UINT16_MAX)
            return false;
    }
    *out = (uint16_t)v;
    return true;
}
static bool slice_eq_ci(const uint8_t *s, size_t len, const char *lit)
{
    while (len && (*s == ' ' || *s == '\t')) {
        ++s;
        --len;
    }
    while (len && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        --len;
    size_t n = strlen(lit);
    if (len != n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t a = s[i];
        if (a >= 'A' && a <= 'Z')
            a = (uint8_t)(a + ('a' - 'A'));
        if (a != (uint8_t)lit[i])
            return false;
    }
    return true;
}

static void parse_index_theme_bytes(const uint8_t *data, size_t len, struct icon_subdir *subdirs,
                                    uint32_t max_subdirs, uint32_t *subdir_count,
                                    char inherits[8][128], uint8_t *inherit_count)
{
    bool in_header = false;
    int32_t cur_dir = -1;
    size_t pos = 0;
    while (pos < len) {
        size_t eol = pos;
        while (eol < len && data[eol] != '\n')
            ++eol;
        size_t lstart = pos, lend = eol;
        pos = eol + 1;
        while (lstart < lend && (data[lstart] == ' ' || data[lstart] == '\t'))
            ++lstart;
        while (lend > lstart &&
               (data[lend - 1] == '\r' || data[lend - 1] == ' ' || data[lend - 1] == '\t'))
            --lend;
        if (lstart == lend || data[lstart] == '#')
            continue;
        if (data[lstart] == '[' && data[lend - 1] == ']') {
            const uint8_t *sec = data + lstart + 1;
            size_t slen = lend - lstart - 2;
            in_header = slen == 10 && !memcmp(sec, "Icon Theme", 10);
            cur_dir = -1;
            if (!in_header && slen < 120 && safe_rel_token((const char *)sec, slen)) {
                for (uint32_t i = 0; i < *subdir_count; ++i) {
                    if (strlen(subdirs[i].path) == slen && !memcmp(subdirs[i].path, sec, slen)) {
                        cur_dir = (int32_t)i;
                        break;
                    }
                }
            }
            continue;
        }
        const uint8_t *eq = memchr(data + lstart, '=', lend - lstart);
        if (!eq)
            continue;
        size_t klen = (size_t)(eq - (data + lstart));
        while (klen && (data[lstart + klen - 1] == ' ' || data[lstart + klen - 1] == '\t'))
            --klen;
        const uint8_t *val = eq + 1;
        size_t vlen = (size_t)((data + lend) - val);
        while (vlen && (*val == ' ' || *val == '\t')) {
            ++val;
            --vlen;
        }
        if (in_header) {
            if ((klen == 11 && !memcmp(data + lstart, "Directories", 11)) ||
                (klen == 17 && !memcmp(data + lstart, "ScaledDirectories", 17))) {
                size_t p = 0;
                while (p < vlen && *subdir_count < max_subdirs) {
                    size_t c = p;
                    while (c < vlen && val[c] != ',')
                        ++c;
                    size_t tl = c - p;
                    const char *ts = (const char *)(val + p);
                    while (tl && (*ts == ' ' || *ts == '\t')) {
                        ++ts;
                        --tl;
                    }
                    while (tl && (ts[tl - 1] == ' ' || ts[tl - 1] == '\t'))
                        --tl;
                    if (tl < 120 && safe_rel_token(ts, tl)) {
                        bool dup = false;
                        for (uint32_t i = 0; i < *subdir_count; ++i)
                            if (strlen(subdirs[i].path) == tl && !memcmp(subdirs[i].path, ts, tl))
                                dup = true;
                        if (!dup) {
                            struct icon_subdir *sd = &subdirs[(*subdir_count)++];
                            *sd = (struct icon_subdir){
                                .scale = 1, .threshold = 2, .type = ICON_DIR_THRESHOLD};
                            memcpy(sd->path, ts, tl);
                            sd->path[tl] = '\0';
                        }
                    }
                    p = c + 1;
                }
            } else if (klen == 8 && !memcmp(data + lstart, "Inherits", 8)) {
                size_t p = 0;
                while (p < vlen && *inherit_count < 8) {
                    size_t c = p;
                    while (c < vlen && val[c] != ',')
                        ++c;
                    size_t tl = c - p;
                    const char *ts = (const char *)(val + p);
                    while (tl && (*ts == ' ' || *ts == '\t')) {
                        ++ts;
                        --tl;
                    }
                    while (tl && (ts[tl - 1] == ' ' || ts[tl - 1] == '\t'))
                        --tl;
                    if (tl && tl < 128 && safe_rel_token(ts, tl) && !memchr(ts, '/', tl)) {
                        bool dup = false;
                        for (uint8_t i = 0; i < *inherit_count; ++i)
                            if (strlen(inherits[i]) == tl && !memcmp(inherits[i], ts, tl))
                                dup = true;
                        if (!dup) {
                            memcpy(inherits[*inherit_count], ts, tl);
                            inherits[(*inherit_count)++][tl] = '\0';
                        }
                    }
                    p = c + 1;
                }
            }
        } else if (cur_dir >= 0) {
            struct icon_subdir *sd = &subdirs[cur_dir];
            uint16_t num = 0;
            if (klen == 4 && !memcmp(data + lstart, "Size", 4) && parse_u16_trim(val, vlen, &num) &&
                num > 0) {
                sd->size = num;
                if (!sd->min_size)
                    sd->min_size = num;
                if (!sd->max_size)
                    sd->max_size = num;
            } else if (klen == 5 && !memcmp(data + lstart, "Scale", 5) &&
                       parse_u16_trim(val, vlen, &num) && num > 0) {
                sd->scale = num;
            } else if (klen == 7 && !memcmp(data + lstart, "MinSize", 7) &&
                       parse_u16_trim(val, vlen, &num) && num > 0) {
                sd->min_size = num;
            } else if (klen == 7 && !memcmp(data + lstart, "MaxSize", 7) &&
                       parse_u16_trim(val, vlen, &num) && num > 0) {
                sd->max_size = num;
            } else if (klen == 9 && !memcmp(data + lstart, "Threshold", 9) &&
                       parse_u16_trim(val, vlen, &num)) {
                sd->threshold = num;
            } else if (klen == 4 && !memcmp(data + lstart, "Type", 4)) {
                if (slice_eq_ci(val, vlen, "fixed"))
                    sd->type = ICON_DIR_FIXED;
                else if (slice_eq_ci(val, vlen, "scalable"))
                    sd->type = ICON_DIR_SCALABLE;
                else if (slice_eq_ci(val, vlen, "threshold"))
                    sd->type = ICON_DIR_THRESHOLD;
            }
        }
    }
}

static bool build_joined_path(char out[1024], struct gb_bytes base, const char *a, const char *b,
                              const char *c, const char *ext)
{
    size_t pos = 0;
    if (!base.length || base.length >= 900)
        return false;
    memcpy(out, base.data, base.length);
    pos = base.length;
    const char *parts[3] = {a, b, c};
    for (unsigned i = 0; i < 3; ++i) {
        if (!parts[i] || !*parts[i])
            continue;
        size_t n = strlen(parts[i]);
        if (pos + 1 + n >= 1016)
            return false;
        out[pos++] = '/';
        memcpy(out + pos, parts[i], n);
        pos += n;
    }
    if (ext && *ext) {
        size_t n = strlen(ext);
        if (pos + n >= 1023)
            return false;
        memcpy(out + pos, ext, n);
        pos += n;
    }
    out[pos] = '\0';
    return safe_abs_path(out, pos);
}

static const struct cached_theme *load_theme_spec(struct gb_pixel_directory *d,
                                                  const struct gb_bytes *dirs, uint32_t dir_count,
                                                  const char *theme_name, bool cacheable)
{
    struct icon_theme_state *t = d->themes;
    if (cacheable && t) {
        for (uint32_t i = 0; i < t->cache_count; ++i)
            if (!strcmp(t->cache[i]->name, theme_name))
                return t->cache[i];
    }
    enum { MAX_SUBDIRS = 512 };
    int err = 0;
    size_t scratch_bytes = MAX_SUBDIRS * sizeof(struct icon_subdir);
    struct icon_subdir *tmp = gb_pixel_pool_allocate(d->pool, scratch_bytes, &err);
    if (!tmp)
        return nullptr;
    uint32_t count = 0;
    char inherits[8][128] = {};
    uint8_t inherit_count = 0;
    for (uint32_t i = 0; i < dir_count; ++i) {
        char idx_path[1024];
        if (!build_joined_path(idx_path, dirs[i], theme_name, "index.theme", nullptr, nullptr))
            continue;
        uint8_t *fbytes = nullptr;
        size_t flen = 0;
        if (read_regular_file(d->pool, idx_path, 512u * 1024u, &fbytes, &flen) == 0) {
            parse_index_theme_bytes(fbytes, flen, tmp, MAX_SUBDIRS, &count, inherits,
                                    &inherit_count);
            gb_pixel_pool_deallocate(d->pool, fbytes, flen);
        }
    }
    /* Filter out entries that never declared Size= */
    uint32_t valid = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (tmp[i].size > 0) {
            if (!tmp[i].min_size)
                tmp[i].min_size = tmp[i].size;
            if (!tmp[i].max_size)
                tmp[i].max_size = tmp[i].size;
            tmp[valid++] = tmp[i];
        }
    }
    size_t alloc_bytes = sizeof(struct cached_theme) + (size_t)valid * sizeof(struct icon_subdir);
    struct cached_theme *ct = gb_pixel_pool_allocate(d->pool, alloc_bytes, &err);
    if (!ct) {
        gb_pixel_pool_deallocate(d->pool, tmp, scratch_bytes);
        return nullptr;
    }
    *ct = (struct cached_theme){
        .alloc_bytes = alloc_bytes, .inherit_count = inherit_count, .subdir_count = valid};
    size_t nlen = strlen(theme_name);
    if (nlen >= sizeof(ct->name))
        nlen = sizeof(ct->name) - 1;
    memcpy(ct->name, theme_name, nlen);
    ct->name[nlen] = '\0';
    memcpy(ct->inherits, inherits, sizeof(inherits));
    if (valid)
        memcpy(ct->subdirs, tmp, (size_t)valid * sizeof(struct icon_subdir));
    gb_pixel_pool_deallocate(d->pool, tmp, scratch_bytes);

    if (cacheable && t) {
        if (t->cache_count == 8) {
            gb_pixel_pool_deallocate(d->pool, t->cache[0], t->cache[0]->alloc_bytes);
            memmove(t->cache, t->cache + 1, 7 * sizeof(t->cache[0]));
            --t->cache_count;
        }
        t->cache[t->cache_count++] = ct;
    }
    return ct;
}

static bool dir_matches_size(const struct icon_subdir *sd, uint16_t size, uint16_t scale)
{
    if (sd->scale != scale)
        return false;
    if (sd->type == ICON_DIR_FIXED)
        return sd->size == size;
    if (sd->type == ICON_DIR_SCALABLE)
        return sd->min_size <= size && size <= sd->max_size;
    int32_t lo = (int32_t)sd->size - (int32_t)sd->threshold;
    int32_t hi = (int32_t)sd->size + (int32_t)sd->threshold;
    return (int32_t)size >= lo && (int32_t)size <= hi;
}
static uint32_t dir_size_distance(const struct icon_subdir *sd, uint16_t size, uint16_t scale)
{
    int32_t req = (int32_t)size * (int32_t)scale;
    int32_t sc = (int32_t)sd->scale;
    if (sd->type == ICON_DIR_FIXED) {
        int32_t d = (int32_t)sd->size * sc - req;
        return (uint32_t)(d < 0 ? -d : d);
    }
    if (sd->type == ICON_DIR_SCALABLE) {
        int32_t lo = (int32_t)sd->min_size * sc, hi = (int32_t)sd->max_size * sc;
        return req < lo ? (uint32_t)(lo - req) : req > hi ? (uint32_t)(req - hi) : 0u;
    }
    int32_t lo = ((int32_t)sd->size - (int32_t)sd->threshold) * sc;
    int32_t hi = ((int32_t)sd->size + (int32_t)sd->threshold) * sc;
    return req < lo ? (uint32_t)(lo - req) : req > hi ? (uint32_t)(req - hi) : 0u;
}

static bool lookup_in_theme(const struct cached_theme *ct, const struct gb_bytes *dirs,
                            uint32_t dir_count, const char *stem, uint16_t size, uint16_t scale,
                            char out_path[1024])
{
    /* Pass 1: exact DirectoryMatchesSize per Freedesktop Icon Theme Spec */
    for (uint32_t s = 0; s < ct->subdir_count; ++s) {
        const struct icon_subdir *sd = &ct->subdirs[s];
        if (!dir_matches_size(sd, size, scale))
            continue;
        const char *exts[3] = {sd->type == ICON_DIR_SCALABLE ? ".svg" : ".png",
                               sd->type == ICON_DIR_SCALABLE ? ".png" : ".svg", ".xpm"};
        for (uint32_t b = 0; b < dir_count; ++b) {
            for (unsigned e = 0; e < 3; ++e) {
                if (build_joined_path(out_path, dirs[b], ct->name, sd->path, stem, exts[e]) &&
                    regular_exists(out_path))
                    return true;
            }
        }
    }
    /* Pass 2: minimal DirectorySizeDistance within this theme */
    uint32_t best_dist = UINT32_MAX;
    bool found = false;
    char candidate[1024];
    for (uint32_t s = 0; s < ct->subdir_count; ++s) {
        const struct icon_subdir *sd = &ct->subdirs[s];
        uint32_t dist = dir_size_distance(sd, size, scale);
        if (dist >= best_dist)
            continue;
        const char *exts[3] = {sd->type == ICON_DIR_SCALABLE ? ".svg" : ".png",
                               sd->type == ICON_DIR_SCALABLE ? ".png" : ".svg", ".xpm"};
        for (uint32_t b = 0; b < dir_count; ++b) {
            for (unsigned e = 0; e < 3; ++e) {
                if (build_joined_path(candidate, dirs[b], ct->name, sd->path, stem, exts[e]) &&
                    regular_exists(candidate)) {
                    memcpy(out_path, candidate, strlen(candidate) + 1);
                    best_dist = dist;
                    found = true;
                    break;
                }
            }
            if (best_dist == dist && found)
                break;
        }
    }
    return found;
}

static bool resolve_icon_stem(struct gb_pixel_directory *d, const struct gb_bytes *dirs,
                              uint32_t dir_count, bool cacheable, struct gb_bytes extra_dir,
                              const char *req_theme, const char *stem, uint16_t size,
                              uint16_t scale, char out_path[1024])
{
    /* Direct flat IconThemePath lookup first when an app supplies a private icon directory */
    if (extra_dir.length) {
        const char *exts[4] = {".svg", ".png", ".xpm", ""};
        for (unsigned e = 0; e < 4; ++e)
            if (build_joined_path(out_path, extra_dir, stem, nullptr, nullptr, exts[e]) &&
                regular_exists(out_path))
                return true;
    }

    char queue[16][128];
    uint32_t q_head = 0, q_count = 0;
    if (req_theme && *req_theme && strlen(req_theme) < 128) {
        memcpy(queue[q_count], req_theme, strlen(req_theme) + 1);
        ++q_count;
    }
    bool saw_hicolor = false;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass == 1) {
            if (saw_hicolor || q_count >= 16)
                break;
            memcpy(queue[q_count++], "hicolor", 8);
        }
        while (q_head < q_count) {
            const char *cur = queue[q_head++];
            if (!strcmp(cur, "hicolor"))
                saw_hicolor = true;
            const struct cached_theme *ct = load_theme_spec(d, dirs, dir_count, cur, cacheable);
            if (!ct)
                continue;
            bool hit = lookup_in_theme(ct, dirs, dir_count, stem, size, scale, out_path);
            uint8_t inh_cnt = ct->inherit_count;
            char inh_local[8][128];
            memcpy(inh_local, ct->inherits, sizeof(inh_local));
            if (!cacheable)
                gb_pixel_pool_deallocate(d->pool, (void *)ct, ct->alloc_bytes);
            if (hit)
                return true;
            for (uint8_t i = 0; i < inh_cnt && q_count < 16; ++i) {
                bool seen = false;
                for (uint32_t k = 0; k < q_count; ++k)
                    if (!strcmp(queue[k], inh_local[i]))
                        seen = true;
                if (!seen)
                    memcpy(queue[q_count++], inh_local[i], strlen(inh_local[i]) + 1);
            }
        }
    }

    /* Freedesktop LookupFallbackIcon across base_dirs (e.g. /usr/share/pixmaps) */
    const char *exts[3] = {".svg", ".png", ".xpm"};
    for (uint32_t b = 0; b < dir_count; ++b)
        for (unsigned e = 0; e < 3; ++e)
            if (build_joined_path(out_path, dirs[b], stem, nullptr, nullptr, exts[e]) &&
                regular_exists(out_path))
                return true;
    return false;
}

static bool safe_rel_subpath(const char *s, size_t len)
{
    if (!len || len >= 768 || s[0] == '/')
        return false;
    size_t seg_start = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i == len || s[i] == '/') {
            size_t slen = i - seg_start;
            if (!slen || (slen == 1 && s[seg_start] == '.') ||
                (slen == 2 && s[seg_start] == '.' && s[seg_start + 1] == '.'))
                return false;
            seg_start = i + 1;
        } else if (!s[i] || s[i] == '\\') {
            return false;
        }
    }
    return true;
}

static int execute_cover_dir_query(struct gb_pixel_directory *d, const char *uri_ptr,
                                   uint16_t uri_len, const char *dir_ptr, uint16_t dir_len,
                                   uint8_t **file_bytes, size_t *file_len, uint32_t *out_px)
{
    *out_px = 0;
    if (!dir_len || !uri_len || !safe_rel_subpath(uri_ptr, uri_len))
        return -EINVAL;
    size_t dl = dir_len;
    while (dl > 1 && dir_ptr[dl - 1] == '/')
        --dl;
    if (!safe_abs_path(dir_ptr, dl))
        return -EINVAL;

    /* Extract song's parent directory within music_directory ("" if top-level file). */
    size_t slash = uri_len;
    while (slash > 0 && uri_ptr[slash - 1] != '/')
        --slash;
    char subdir[768] = {};
    if (slash > 0) {
        size_t sl = slash - 1;
        if (sl >= sizeof(subdir))
            return -EINVAL;
        memcpy(subdir, uri_ptr, sl);
        subdir[sl] = '\0';
    }

    static const char *const cover_names[] = {
        "cover.jpg",  "cover.jpeg",  "cover.png", "cover.webp", "folder.jpg", "folder.jpeg",
        "folder.png", "folder.webp", "front.jpg", "front.png",  "album.jpg",  "album.png"};
    struct gb_bytes base = {(const uint8_t *)dir_ptr, (uint32_t)dl};
    char candidate[1024];
    for (unsigned i = 0; i < sizeof(cover_names) / sizeof(cover_names[0]); ++i) {
        if (build_joined_path(candidate, base, slash > 0 ? subdir : nullptr, cover_names[i],
                              nullptr, nullptr) &&
            regular_exists(candidate)) {
            return read_regular_file(d->pool, candidate, 16u * 1024u * 1024u, file_bytes, file_len);
        }
    }
    return -ENOENT;
}

static int execute_icon_query(struct gb_pixel_directory *d, const uint8_t *buf, size_t len,
                              uint8_t **file_bytes, size_t *file_len, uint32_t *base_px,
                              uint32_t *scaled_px)
{
    if (len < GB_ICON_QUERY_HEADER)
        return -EPROTO;
    uint16_t size = (uint16_t)(buf[4] | ((uint16_t)buf[5] << 8));
    uint16_t scale = (uint16_t)(buf[6] | ((uint16_t)buf[7] << 8));
    uint8_t flags = buf[8], theme_len = buf[9];
    uint16_t name_len = (uint16_t)(buf[10] | ((uint16_t)buf[11] << 8));
    uint16_t extra_len = (uint16_t)(buf[12] | ((uint16_t)buf[13] << 8));
    uint16_t reserved = (uint16_t)(buf[14] | ((uint16_t)buf[15] << 8));
    if (flags > 1 || reserved || !size || size > 512 || !scale || scale > 16 || !name_len ||
        name_len > 1023 || theme_len > 127 || extra_len > 1023 ||
        (size_t)GB_ICON_QUERY_HEADER + theme_len + name_len + extra_len != len)
        return -EPROTO;

    const char *theme_ptr = (const char *)(buf + GB_ICON_QUERY_HEADER);
    const char *name_ptr = theme_ptr + theme_len;
    const char *extra_ptr = name_ptr + name_len;

    if (flags == 1) {
        if (theme_len)
            return -EPROTO;
        *base_px = 0;
        return execute_cover_dir_query(d, name_ptr, name_len, extra_ptr, extra_len, file_bytes,
                                       file_len, scaled_px);
    }

    uint32_t px = (uint32_t)size * (uint32_t)scale;
    if (px > 4096)
        px = 4096;
    *base_px = size;
    *scaled_px = px;

    char resolved[1024];
    if (name_ptr[0] == '/') {
        if (!safe_abs_path(name_ptr, name_len))
            return -EINVAL;
        memcpy(resolved, name_ptr, name_len);
        resolved[name_len] = '\0';
        return read_regular_file(d->pool, resolved, 4u * 1024u * 1024u, file_bytes, file_len);
    }

    if (name_len > 255 || !safe_rel_token(name_ptr, name_len) || memchr(name_ptr, '/', name_len))
        return -EINVAL;
    char stem[256];
    memcpy(stem, name_ptr, name_len);
    stem[name_len] = '\0';
    size_t slen = name_len;
    if (slen > 4 && (!memcmp(stem + slen - 4, ".png", 4) || !memcmp(stem + slen - 4, ".svg", 4) ||
                     !memcmp(stem + slen - 4, ".xpm", 4))) {
        stem[slen - 4] = '\0';
        slen -= 4;
    }

    char theme_name[128] = {};
    if (theme_len) {
        if (theme_len >= sizeof(theme_name) || !safe_rel_token(theme_ptr, theme_len) ||
            memchr(theme_ptr, '/', theme_len))
            return -EINVAL;
        memcpy(theme_name, theme_ptr, theme_len);
        theme_name[theme_len] = '\0';
    } else if (d->themes && d->themes->default_theme[0]) {
        memcpy(theme_name, d->themes->default_theme, sizeof(theme_name));
    } else {
        memcpy(theme_name, "hicolor", 8);
    }

    struct gb_bytes extra_dir = {};
    struct gb_bytes dirs[65];
    uint32_t dir_count = 0;
    bool cacheable = true;
    if (extra_len) {
        size_t el = extra_len;
        while (el > 1 && extra_ptr[el - 1] == '/')
            --el;
        if (!safe_abs_path(extra_ptr, el))
            return -EINVAL;
        extra_dir = (struct gb_bytes){(const uint8_t *)extra_ptr, (uint32_t)el};
        dirs[dir_count++] = extra_dir;
        cacheable = false;
    }
    if (d->themes) {
        for (uint32_t i = 0; i < d->themes->base_dir_count && dir_count < 65; ++i)
            dirs[dir_count++] = d->themes->base_dirs[i];
    }

    bool hit = resolve_icon_stem(d, dirs, dir_count, cacheable, extra_dir, theme_name, stem, size,
                                 scale, resolved);
    if (!hit && slen > 9 && !memcmp(stem + slen - 9, "-symbolic", 9)) {
        stem[slen - 9] = '\0';
        hit = resolve_icon_stem(d, dirs, dir_count, cacheable, extra_dir, theme_name, stem, size,
                                scale, resolved);
    }
    if (!hit)
        return -ENOENT;
    return read_regular_file(d->pool, resolved, 4u * 1024u * 1024u, file_bytes, file_len);
}
struct slot_reservation {
    struct pixel_slot *slots;
    uint32_t capacity, index;
};
static int prepare(struct gb_pixel_directory *d, struct slot_reservation *out)
{
    if (!d || !out)
        return -EINVAL;
    if (d->free_head != none) {
        *out = (struct slot_reservation){d->slots, d->capacity, d->free_head};
        return 0;
    }
    if (d->capacity == UINT32_MAX)
        return -EOVERFLOW;
    uint32_t capacity = d->capacity > UINT32_MAX / 2 ? UINT32_MAX
                        : d->capacity                ? d->capacity * 2
                                                     : 8;
    size_t bytes;
    if (ckd_mul(&bytes, capacity, sizeof(*d->slots)))
        return -EOVERFLOW;
    int error;
    struct pixel_slot *slots = gb_pixel_pool_allocate(d->pool, bytes, &error);
    if (!slots)
        return error;
    if (d->capacity)
        memcpy(slots, d->slots, (size_t)d->capacity * sizeof(*slots));
    for (uint32_t i = d->capacity; i < capacity; ++i)
        slots[i] = (struct pixel_slot){.next = i + 1 == capacity ? none : i + 1};
    *out = (struct slot_reservation){slots, capacity, d->capacity};
    return 0;
}
static void undo(struct gb_pixel_directory *d, const struct slot_reservation *r)
{
    if (r->slots != d->slots)
        gb_pixel_pool_deallocate(d->pool, r->slots, (size_t)r->capacity * sizeof(*r->slots));
}
static gb_pixel_handle commit(struct gb_pixel_directory *d, const struct slot_reservation *r,
                              uint64_t value, uint32_t kind)
{
    if (r->slots != d->slots) {
        gb_pixel_pool_deallocate(d->pool, d->slots, (size_t)d->capacity * sizeof(*d->slots));
        d->slots = r->slots;
        d->capacity = r->capacity;
    }
    struct pixel_slot *s = &d->slots[r->index];
    d->free_head = s->next;
    s->value = value;
    s->next = kind;
    ++s->generation;
    ++d->count;
    return (uint64_t)s->generation << 32 | ((uint64_t)r->index + 1);
}
int gb_pixel_directory_begin(struct gb_pixel_directory *d, uint64_t length, gb_pixel_handle *out)
{
    if (!d || !out)
        return -EINVAL;
    struct slot_reservation reserved;
    int r = prepare(d, &reserved);
    if (r)
        return r;
    struct gb_pixel_asset *asset;
    r = gb_pixel_upload_begin(d->pool, length, &asset);
    if (r) {
        undo(d, &reserved);
        return r;
    }
    *out = commit(d, &reserved, (uint64_t)(uintptr_t)asset, PIXEL_LOCAL);
    return 0;
}
int gb_pixel_directory_begin_encoded(struct gb_pixel_directory *d, uint64_t length,
                                     gb_media_decoder *decode, gb_pixel_handle *out)
{
    if (!d || !length || !decode || !out)
        return -EINVAL;
    size_t allocation;
    if (ckd_add(&allocation, length, sizeof(struct encoded_upload)))
        return -EOVERFLOW;
    struct slot_reservation reserved;
    int r = prepare(d, &reserved);
    if (r)
        return r;
    struct encoded_upload *u = gb_pixel_pool_allocate(d->pool, allocation, &r);
    if (!u) {
        undo(d, &reserved);
        return r;
    }
    u->length = (size_t)length;
    u->received = 0;
    u->decode = decode;
    *out = commit(d, &reserved, (uint64_t)(uintptr_t)u, PIXEL_ENCODED);
    return 0;
}
int gb_pixel_directory_put(struct gb_pixel_directory *d, struct gb_pixel_asset *asset,
                           gb_pixel_handle *out)
{
    if (!d || !out || !gb_pixel_asset_family(asset))
        return -EINVAL;
    if (!gb_pixel_asset_in_pool(asset, d->pool))
        return -EXDEV;
    struct slot_reservation reserved;
    int r = prepare(d, &reserved);
    if (r)
        return r;
    *out = commit(d, &reserved, (uint64_t)(uintptr_t)asset, PIXEL_LOCAL);
    return 0;
}
static struct pixel_slot *find(const struct gb_pixel_directory *d, gb_pixel_handle h)
{
    uint32_t index = (uint32_t)h - 1, generation = (uint32_t)(h >> 32);
    if (!d || !(uint32_t)h || !generation || index >= d->capacity)
        return nullptr;
    struct pixel_slot *s = &d->slots[index];
    return s->value && s->generation == generation ? s : nullptr;
}
static void retire(struct gb_pixel_directory *d, struct pixel_slot *s)
{
    s->value = 0;
    --d->count;
    if (s->generation != UINT32_MAX) {
        s->next = d->free_head;
        d->free_head = (uint32_t)(s - d->slots);
    }
}
int gb_pixel_directory_append(struct gb_pixel_directory *d, gb_pixel_handle handle,
                              struct gb_bytes bytes)
{
    struct pixel_slot *s = find(d, handle);
    if (s && s->next == PIXEL_ENCODED) {
        struct encoded_upload *u = (struct encoded_upload *)(uintptr_t)s->value;
        if (!bytes.data || !bytes.length)
            return -EINVAL;
        if (bytes.length > u->length - u->received)
            return -EMSGSIZE;
        memcpy(u->bytes + u->received, bytes.data, bytes.length);
        u->received += bytes.length;
        return 0;
    }
    return !s                       ? -ESTALE
           : s->next != PIXEL_LOCAL ? -EPERM
                                    : gb_pixel_upload_append(slot_asset(s), bytes);
}
int gb_pixel_directory_get(const struct gb_pixel_directory *d, gb_pixel_handle handle,
                           struct gb_pixel_asset **out)
{
    if (!out)
        return -EINVAL;
    struct pixel_slot *s = find(d, handle);
    if (!s)
        return -ESTALE;
    if (s->next != PIXEL_LOCAL || !gb_pixel_asset_family(slot_asset(s)))
        return -EAGAIN;
    *out = slot_asset(s);
    return 0;
}
struct decode_target {
    struct gb_pixel_pool *pool;
    struct gb_pixel_asset *asset;
    uint32_t width, height;
    void *pixels;
    enum gb_pixel_order order;
    uint8_t *scratch;
    size_t scratch_bytes;
    bool compact_only, retry_compact;
};
static int orient_plane(void *context, size_t bitmap_bytes, void **destination, uint8_t **bitmap)
{
    struct decode_target *target = context;
    if (!destination || !bitmap)
        return -EINVAL;
    if (!target->asset) {
        if (!target->scratch)
            return -EINVAL;
        int r = gb_pixel_upload_plane(target->pool, target->width, target->height, target->order,
                                      &target->asset, destination);
        if (!r)
            target->pixels = *destination;
        target->retry_compact = r == -ENOMEM || r == -EMFILE || r == -ENOSPC;
        *bitmap = nullptr;
        return r;
    }
    if (target->scratch)
        return -EINVAL;
    if (bitmap_bytes) {
        int r;
        target->scratch = gb_pixel_pool_allocate(target->pool, bitmap_bytes, &r);
        if (r)
            return r;
        target->scratch_bytes = bitmap_bytes;
    }
    *destination = target->pixels;
    *bitmap = target->scratch;
    return 0;
}
static int allocate_plane(void *context, uint32_t width, uint32_t height, enum gb_pixel_order order,
                          size_t scratch, bool defer_file, struct gb_media_plane *out)
{
    struct decode_target *target = context;
    if (target->asset || target->scratch || !out || !width || !height)
        return -EINVAL;
    struct gb_media_plane plane = {.orient_plane = orient_plane};
    target->width = width;
    target->height = height;
    target->order = order;
    int r;
    if (defer_file && !target->compact_only && !scratch) {
        size_t bytes, length, file;
        struct gb_pixel_pool_usage usage = gb_pixel_pool_usage(target->pool);
        if (!ckd_mul(&bytes, (uint64_t)width * height, gb_pixel_size(order)) &&
            !ckd_add(&length, bytes, GB_PIXELS_HEADER + GB_PIXELS_RECORD) &&
            !gb_pixel_file_room(target->pool, length, &file) &&
            bytes <= usage.limit - usage.bytes - file) {
            target->scratch = gb_pixel_pool_allocate(target->pool, bytes, &r);
            if (target->scratch) {
                target->scratch_bytes = bytes;
                plane.pixels = target->scratch;
                plane.decode_budget = usage.limit - usage.bytes - bytes;
                *out = plane;
                return 0;
            }
        }
    }
    r = gb_pixel_upload_plane(target->pool, width, height, order, &target->asset, &plane.pixels);
    if (r)
        return r;
    target->pixels = plane.pixels;
    if (scratch) {
        target->scratch = gb_pixel_pool_allocate(target->pool, scratch, &r);
        if (r) {
            gb_pixel_upload_abort(&target->asset);
            return r;
        }
        target->scratch_bytes = scratch;
        plane.scratch = target->scratch;
    }
    struct gb_pixel_pool_usage usage = gb_pixel_pool_usage(target->pool);
    plane.decode_budget = usage.limit - usage.bytes;
    if (!plane.decode_budget) {
        gb_pixel_pool_deallocate(target->pool, target->scratch, target->scratch_bytes);
        target->scratch = nullptr;
        target->scratch_bytes = 0;
        gb_pixel_upload_abort(&target->asset);
        return -ENOSPC;
    }
    *out = plane;
    return 0;
}
static int pack_dual_planes(struct gb_pixel_pool *pool, const struct decode_target *lo,
                            const struct decode_target *hi, struct gb_pixel_asset **upload)
{
    uint64_t b0, b1, off1, total;
    uint32_t bpp = gb_pixel_size(lo->order);
    const uint64_t off0 = GB_PIXELS_HEADER + 2u * GB_PIXELS_RECORD;
    if (!lo->pixels || !hi->pixels || lo->order != hi->order ||
        ckd_mul(&b0, (uint64_t)lo->width * lo->height, bpp) ||
        ckd_mul(&b1, (uint64_t)hi->width * hi->height, bpp) || ckd_add(&off1, off0, b0) ||
        ckd_add(&total, off1, b1) || b0 > UINT32_MAX || b1 > UINT32_MAX)
        return -EINVAL;
    struct gb_pixel_asset *a = nullptr;
    int r = gb_pixel_upload_begin(pool, total, &a);
    if (r)
        return r;
    uint8_t meta[GB_PIXELS_HEADER + 2u * GB_PIXELS_RECORD] = {};
    gb_put_u32(meta, GB_PIXELS_MAGIC);
    gb_put_u32(meta + 4, lo->order);
    gb_put_u64(meta + 8, total);
    gb_put_u32(meta + 16, 2);
    gb_put_u32(meta + GB_PIXELS_HEADER, lo->width);
    gb_put_u32(meta + GB_PIXELS_HEADER + 4, lo->height);
    gb_put_u64(meta + GB_PIXELS_HEADER + 8, off0);
    gb_put_u32(meta + GB_PIXELS_HEADER + 16, 0);
    gb_put_u32(meta + GB_PIXELS_HEADER + GB_PIXELS_RECORD, hi->width);
    gb_put_u32(meta + GB_PIXELS_HEADER + GB_PIXELS_RECORD + 4, hi->height);
    gb_put_u64(meta + GB_PIXELS_HEADER + GB_PIXELS_RECORD + 8, off1);
    gb_put_u32(meta + GB_PIXELS_HEADER + GB_PIXELS_RECORD + 16, 1);
    r = gb_pixel_upload_append(a, (struct gb_bytes){meta, sizeof(meta)});
    if (!r)
        r = gb_pixel_upload_append(a, (struct gb_bytes){lo->pixels, (uint32_t)b0});
    if (!r)
        r = gb_pixel_upload_append(a, (struct gb_bytes){hi->pixels, (uint32_t)b1});
    if (r) {
        gb_pixel_upload_abort(&a);
        return r;
    }
    *upload = a;
    return 0;
}
int gb_pixel_directory_finish(struct gb_pixel_directory *d, gb_pixel_handle handle,
                              struct gb_pixel_asset **out, struct gb_pixel_error *error)
{
    if (!out)
        return -EINVAL;
    struct pixel_slot *s = find(d, handle);
    if (!s)
        return -ESTALE;
    if (s->next == PIXEL_ENCODED) {
        struct encoded_upload *u = (struct encoded_upload *)(uintptr_t)s->value;
        if (u->received != u->length) {
            if (error)
                *error = (struct gb_pixel_error){-EINPROGRESS, u->received, UINT32_MAX};
            return -EINPROGRESS;
        }
        struct decode_target target = {.pool = d->pool};
        int r = 0;
        if (u->length >= GB_ICON_QUERY_HEADER && gb_get_u32(u->bytes) == GB_ICON_QUERY_MAGIC) {
            uint8_t *icon_bytes = nullptr;
            size_t icon_len = 0;
            uint32_t base_px = 24, target_px = 24;
            r = execute_icon_query(d, u->bytes, u->length, &icon_bytes, &icon_len, &base_px,
                                   &target_px);
            if (!r) {
                uint32_t first_px =
                    (d->decode_sized && base_px && base_px < target_px) ? base_px : target_px;
                r = d->decode_sized ? d->decode_sized(icon_bytes, icon_len, first_px, first_px,
                                                      allocate_plane, &target)
                                    : u->decode(icon_bytes, icon_len, allocate_plane, &target);
                if (target.retry_compact) {
                    gb_pixel_pool_deallocate(d->pool, target.scratch, target.scratch_bytes);
                    target = (struct decode_target){.pool = d->pool, .compact_only = true};
                    r = d->decode_sized ? d->decode_sized(icon_bytes, icon_len, first_px, first_px,
                                                          allocate_plane, &target)
                                        : u->decode(icon_bytes, icon_len, allocate_plane, &target);
                }
                if (!r && d->decode_sized && first_px < target_px && target.width == first_px &&
                    target.height == first_px) {
                    struct decode_target hi = {.pool = d->pool, .compact_only = true};
                    if (!d->decode_sized(icon_bytes, icon_len, target_px, target_px, allocate_plane,
                                         &hi) &&
                        (hi.width != target.width || hi.height != target.height)) {
                        struct gb_pixel_asset *combined = nullptr;
                        if (!pack_dual_planes(d->pool, &target, &hi, &combined)) {
                            gb_pixel_upload_abort(&target.asset);
                            target.asset = combined;
                        }
                    }
                    gb_pixel_pool_deallocate(d->pool, hi.scratch, hi.scratch_bytes);
                    gb_pixel_upload_abort(&hi.asset);
                }
                gb_pixel_pool_deallocate(d->pool, icon_bytes, icon_len);
            }
        } else {
            r = u->decode(u->bytes, u->length, allocate_plane, &target);
            if (target.retry_compact) {
                gb_pixel_pool_deallocate(d->pool, target.scratch, target.scratch_bytes);
                target = (struct decode_target){.pool = d->pool, .compact_only = true};
                r = u->decode(u->bytes, u->length, allocate_plane, &target);
            }
        }
        gb_pixel_pool_deallocate(d->pool, target.scratch, target.scratch_bytes);
        release_slot(d, s);
        retire(d, s);
        if (!r)
            r = gb_pixel_upload_finish(&target.asset, out, error);
        else if (error)
            *error = (struct gb_pixel_error){r, 0, UINT32_MAX};
        gb_pixel_upload_abort(&target.asset);
        return r;
    }
    if (s->next != PIXEL_LOCAL)
        return -EPERM;
    struct gb_pixel_asset *asset = slot_asset(s);
    int r = gb_pixel_upload_finish(&asset, out, error);
    if (!asset)
        retire(d, s);
    return r;
}
int gb_pixel_directory_drop(struct gb_pixel_directory *d, gb_pixel_handle handle)
{
    struct pixel_slot *s = find(d, handle);
    if (!s)
        return -ESTALE;
    release_slot(d, s);
    retire(d, s);
    return 0;
}
uint32_t gb_pixel_directory_count(const struct gb_pixel_directory *d)
{
    return d ? d->count : 0;
}
int gb_pixel_directory_reserve(struct gb_pixel_directory *d, gb_pixel_handle *out)
{
    if (!d || !out)
        return -EINVAL;
    struct slot_reservation reserved;
    int r = prepare(d, &reserved);
    if (r)
        return r;
    *out = commit(d, &reserved, remote_pending, PIXEL_REMOTE);
    return 0;
}
int gb_pixel_directory_bind(struct gb_pixel_directory *d, gb_pixel_handle handle,
                            gb_pixel_handle remote)
{
    if (!(uint32_t)remote || !(remote >> 32))
        return -EINVAL;
    struct pixel_slot *s = find(d, handle);
    if (!s)
        return -ESTALE;
    if (s->next != PIXEL_REMOTE || s->value != remote_pending)
        return -EALREADY;
    s->value = remote;
    return 0;
}
int gb_pixel_directory_remote(const struct gb_pixel_directory *d, gb_pixel_handle handle,
                              gb_pixel_handle *remote)
{
    if (!remote)
        return -EINVAL;
    struct pixel_slot *s = find(d, handle);
    if (!s)
        return -ESTALE;
    if (s->next != PIXEL_REMOTE)
        return -EALREADY;
    if (s->value == remote_pending)
        return -EAGAIN;
    *remote = s->value;
    return 0;
}
int gb_pixel_directory_promote(struct gb_pixel_directory *d, gb_pixel_handle handle,
                               gb_pixel_handle remote, struct gb_pixel_asset *asset)
{
    if (!d || !gb_pixel_asset_family(asset) || !(uint32_t)remote || !(remote >> 32))
        return -EINVAL;
    if (!gb_pixel_asset_in_pool(asset, d->pool))
        return -EXDEV;
    struct pixel_slot *s = find(d, handle);
    if (!s)
        return -ESTALE;
    if (s->next != PIXEL_REMOTE)
        return -EALREADY;
    if (s->value != remote)
        return -ESTALE;
    s->value = (uint64_t)(uintptr_t)asset;
    s->next = PIXEL_LOCAL;
    return 0;
}
int gb_pixel_directory_drain(struct gb_pixel_directory *d, uint32_t *cursor, uint32_t steps)
{
    if (!d || !cursor || !steps || *cursor > d->capacity)
        return -EINVAL;
    while (steps-- && *cursor < d->capacity) {
        struct pixel_slot *s = &d->slots[(*cursor)++];
        if (s->value) {
            release_slot(d, s);
            retire(d, s);
        }
    }
    return *cursor == d->capacity ? 1 : 0;
}
