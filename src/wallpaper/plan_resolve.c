#include "protocol/wallpaper.h"
#include "wallpaper/plan.h"
#include "wallpaper/protocol.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    INLINE_HEADERS = 16,
    HEADER_PREFIX = 4096,
    COMPLETE_HEADER = 32 * 1024,
};

constexpr uint64_t HEADER_DIRECT = UINT64_C(1) << 63;

struct checked_headers {
    struct gb_content_id local[INLINE_HEADERS];
    struct gb_content_id *grown;
    size_t capacity, count;
    bool multiple, saturated;
};

static struct gb_content_id *header_slot(struct gb_content_id *table, size_t capacity,
                                         const struct gb_content_id *key)
{
    size_t hash = 0;
    memcpy(&hash, key->bytes, sizeof hash);
    size_t i = hash & (capacity - 1u);
    while (table[i].size && ((table[i].size & ~HEADER_DIRECT) != (key->size & ~HEADER_DIRECT) ||
                             memcmp(table[i].bytes, key->bytes, sizeof key->bytes)))
        i = (i + 1u) & (capacity - 1u);
    return table + i;
}

static bool grow_headers(struct checked_headers *h, struct gb_content_id *old, size_t capacity)
{
    size_t next = 0;
    if (h->saturated || ckd_mul(&next, capacity, 2u))
        return false;
    struct gb_content_id *table = calloc(next, sizeof *table);
    if (!table) {
        h->saturated = true;
        return false;
    }
    for (size_t i = 0; i < capacity; ++i)
        if (old[i].size)
            *header_slot(table, next, old + i) = old[i];
    free(h->grown);
    h->grown = table;
    h->capacity = next;
    return true;
}

static struct gb_content_id *find_header(struct checked_headers *h, const struct gb_content_id *key)
{
    return header_slot(h->grown ? h->grown : h->local, h->grown ? h->capacity : INLINE_HEADERS,
                       key);
}

static void remember_header(struct checked_headers *h, struct gb_content_id key)
{
    size_t capacity = h->grown ? h->capacity : INLINE_HEADERS;
    if (h->count >= capacity - capacity / 4u &&
        !grow_headers(h, h->grown ? h->grown : h->local, capacity))
        return;
    *find_header(h, &key) = key;
    ++h->count;
}

static bool header_bytes(int fd, unsigned char *destination, size_t remaining, off_t offset)
{
    while (remaining) {
        ssize_t n = pread(fd, destination, remaining, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || (size_t)n > remaining)
            return false;
        remaining -= (size_t)n;
        destination += n;
        offset += n;
    }
    return true;
}

static bool remaining_header(struct checked_headers *h, int fd, uint64_t size, bool retain)
{
    if (size <= HEADER_PREFIX || size > COMPLETE_HEADER)
        return gb_image_probe_fd(fd, size);
    size_t total = (size_t)size;
    if (total > COMPLETE_HEADER)
        return false;
    unsigned char bytes[COMPLETE_HEADER] = {};
    if (!header_bytes(fd, bytes, total, 0))
        return false;
    struct gb_content_id key = {};
    gb_content_memory(bytes, total, &key);
    if (find_header(h, &key)->size)
        return true;
    if (!gb_image_probe_prefix(bytes, total, size, nullptr))
        return false;
    if (retain)
        remember_header(h, key);
    return true;
}

static bool check_image_header(struct checked_headers *h, int fd, const struct stat *st,
                               bool may_alias)
{
    if (st->st_size <= 0)
        return false;
    uint64_t fsize = (uint64_t)st->st_size;
    bool retain = h->multiple || may_alias || st->st_nlink > 1;
    if (!retain && !h->count)
        return gb_image_probe_fd(fd, fsize);
    unsigned char bytes[HEADER_PREFIX] = {};
    size_t length = fsize > sizeof bytes ? sizeof bytes : (size_t)fsize;
    if (!header_bytes(fd, bytes, length, 0))
        return false;
    struct gb_content_id key = {};
    gb_content_memory(bytes, length, &key);
    key.size = fsize;
    const struct gb_content_id *found = find_header(h, &key);
    if (found->size) {
        if (found->size & HEADER_DIRECT)
            return remaining_header(h, fd, fsize, retain);
        return true;
    }
    bool need_fd = false;
    if (!gb_image_probe_prefix(bytes, length, fsize, &need_fd)) {
        if (!need_fd || length == fsize || !remaining_header(h, fd, fsize, retain))
            return false;
        key.size |= HEADER_DIRECT;
    }
    if (retain)
        remember_header(h, key);
    return true;
}

static int reserve_items(struct gb_wall_output_plan *out, size_t capacity)
{
    if (capacity <= out->item_cap)
        return 0;
    size_t bytes = 0;
    if (ckd_mul(&bytes, capacity, sizeof *out->items))
        return -EOVERFLOW;
    struct gb_wall_item *items = calloc(capacity, sizeof *items);
    if (!items)
        return -ENOMEM;
    if (out->items) {
        if (out->item_count)
            memcpy(items, out->items, out->item_count * sizeof *items);
        free_sized(out->items, out->item_cap * sizeof *out->items);
    }
    out->items = items;
    out->item_cap = capacity;
    return 0;
}

static int append_item(struct gb_wall_output_plan *out, char *filename, const struct stat *st,
                       enum gb_image_fit fit, enum gb_image_crop crop)
{
    if (out->item_count == out->item_cap) {
        size_t next = out->item_cap ? 0 : 8u;
        if (out->item_cap && ckd_mul(&next, out->item_cap, 2u))
            return -EOVERFLOW;
        int err = reserve_items(out, next);
        if (err)
            return err;
    }
    out->items[out->item_count++] = (struct gb_wall_item){
        .filename = filename,
        .source = {.device = st->st_dev, .inode = st->st_ino},
        .fit = fit,
        .crop = crop,
    };
    return 0;
}

static int compare_item_paths(const void *lhs, const void *rhs)
{
    const struct gb_wall_item *a = lhs;
    const struct gb_wall_item *b = rhs;
    return strcmp(a->filename, b->filename);
}

static int scan_directory(struct gb_wall_output_plan *out, DIR *dir, const char *path,
                          enum gb_image_fit fit, enum gb_image_crop crop,
                          struct checked_headers *headers)
{
    int r = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno)
                r = -errno;
            break;
        }
        if (entry->d_name[0] == '.' ||
            (entry->d_type != DT_REG && entry->d_type != DT_UNKNOWN && entry->d_type != DT_LNK))
            continue;
        int fd = openat(dirfd(dir), entry->d_name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
        if (fd < 0) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) {
                r = -errno;
                break;
            }
            continue;
        }
        struct stat st = {};
        bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                     check_image_header(headers, fd, &st, entry->d_type != DT_REG);
        close(fd);
        if (!valid)
            continue;
        char *full = nullptr;
        if (asprintf(&full, "%s/%s", path, entry->d_name) < 0) {
            r = -ENOMEM;
            break;
        }
        int append_err = append_item(out, full, &st, fit, crop);
        if (append_err) {
            free(full);
            r = append_err;
            break;
        }
        r = 1;
    }
    return r;
}

static int load_source(struct gb_wall_output_plan *out, int dir_fd, const char *base,
                       const char *path, struct gb_wall_image row, struct checked_headers *headers)
{
    static const enum gb_image_crop crops[] = {
        GB_IMAGE_CROP_CENTRE, GB_IMAGE_CROP_ATTENTION, GB_IMAGE_CROP_ENTROPY,
        GB_IMAGE_CROP_LOW,    GB_IMAGE_CROP_HIGH,
    };
    int fd = openat(dir_fd, path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) {
        int r = -errno;
        fprintf(stderr, "wallpaper source %s: %s\n", path, strerror(-r));
        return r;
    }
    struct stat st = {};
    int r = fstat(fd, &st) ? -errno : 0;
    if (r) {
        close(fd);
        fprintf(stderr, "wallpaper source %s: %s\n", path, strerror(-r));
        return r;
    }
    char *full = nullptr;
    if (path[0] == '/')
        full = strdup(path);
    else if (asprintf(&full, "%s/%s", base, path) < 0)
        full = nullptr;
    if (!full) {
        close(fd);
        return -ENOMEM;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *directory = fdopendir(fd);
        if (!directory) {
            r = -errno;
        } else {
            size_t begin = out->item_count;
            int n = scan_directory(out, directory, full, (enum gb_image_fit)row.fit,
                                   crops[row.crop], headers);
            closedir(directory);
            fd = -1;
            if (n <= 0)
                r = n ? n : -ENODATA;
            else
                qsort(out->items + begin, out->item_count - begin, sizeof *out->items,
                      compare_item_paths);
        }
    } else if (!S_ISREG(st.st_mode)) {
        r = -EINVAL;
    } else if (!check_image_header(headers, fd, &st, true)) {
        r = -EBADMSG;
    } else if (!(r = append_item(out, full, &st, (enum gb_image_fit)row.fit, crops[row.crop]))) {
        close(fd);
        return 0;
    }
    if (fd >= 0)
        close(fd);
    if (r)
        fprintf(stderr, "wallpaper source %s: %s\n", full, strerror(-r));
    free(full);
    return r;
}

int gb_wall_plan_resolve(struct gb_bytes raw_plan, int dir_fd, bool allow_missing,
                         struct gb_wall_plan **out)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (!raw_plan.data || raw_plan.length < sizeof(struct gb_wall_header) || dir_fd < 0)
        return -EPROTO;

    char dir_proc[64];
    snprintf(dir_proc, sizeof dir_proc, "/proc/self/fd/%d", dir_fd);
    char *base = realpath(dir_proc, nullptr);
    if (!base)
        return -errno;

    struct gb_bytes bytes = raw_plan;
    struct gb_wall_header h = {};
    struct checked_headers headers = {};
    struct gb_wall_plan *plan = calloc(1, sizeof *plan);
    int r = plan ? -EPROTO : -ENOMEM;
    const char *dev = nullptr;
    if (!plan)
        goto done;

    if (!gb_wall_take(&bytes, &h, sizeof h) || h.magic != GB_WALLPAPER_MAGIC ||
        h.bytes != raw_plan.length || !h.outputs || !(dev = gb_wall_string(&bytes, h.device_bytes)))
        goto done;
    plan->device = strdup(dev);
    if (!plan->device) {
        r = -ENOMEM;
        goto done;
    }
    plan->outputs = calloc(h.outputs, sizeof *plan->outputs);
    if (!plan->outputs) {
        r = -ENOMEM;
        goto done;
    }
    plan->output_count = h.outputs;

    for (uint32_t i = 0; i < h.outputs; ++i) {
        struct gb_wall_output v = {};
        const char *name = nullptr;
        if (!gb_wall_take(&bytes, &v, sizeof v) || !v.images || !v.duration_ns || v.style > 1 ||
            v.appearance > 2 || v.motion > 1 || v.flags > 15 || v.reserved ||
            !isfinite(v.tint_amount) || v.tint_amount < 0.f || v.tint_amount > 1.f ||
            !(name = gb_wall_string(&bytes, v.name_bytes)) ||
            v.images > bytes.length / (sizeof(struct gb_wall_image) + 2u))
            goto done;
        headers.multiple = h.outputs > 1 || v.images > 1;
        struct gb_wall_output_plan *o = &plan->outputs[i];
        int allocation = reserve_items(o, v.images);
        if (allocation) {
            r = allocation;
            goto done;
        }
        o->output_name = strdup(name);
        if (!o->output_name) {
            r = -ENOMEM;
            goto done;
        }
        o->interval_ns = v.interval_ns;
        o->duration_ns = v.duration_ns;
        o->randomize = (v.flags & GB_WALL_SHUFFLE) != 0;
        o->gamemode = (v.flags & GB_WALL_GAME) != 0;
        o->transition_on = (v.flags & GB_WALL_TRANSITION) != 0;
        o->tint.present = (v.flags & GB_WALL_TINT) != 0;
        o->tint_amount = v.tint_amount;
        memcpy(o->tint.srgb, v.tint, 4);
        o->style = v.style;
        o->appearance = v.appearance;
        o->motion = v.motion;
        for (uint32_t k = 0; k < v.images; ++k) {
            struct gb_wall_image im = {};
            const char *path = nullptr;
            if (!gb_wall_take(&bytes, &im, sizeof im) || im.fit > 2 || im.crop > 4 ||
                (im.fit && im.crop) || im.reserved[0] || im.reserved[1] ||
                !(path = gb_wall_string(&bytes, im.path_bytes)))
                goto done;
            int e = load_source(o, dir_fd, base, path, im, &headers);
            if (e && !(e == -ENOENT && allow_missing)) {
                r = e;
                goto done;
            }
        }
    }
    if (!bytes.length)
        r = 0;

done:
    free(headers.grown);
    free(base);
    if (r)
        gb_wall_plan_destroy(&plan);
    else
        *out = plan;
    return r;
}

int gb_wall_preflight(struct gb_bytes raw_plan, int dir_fd, bool allow_missing)
{
    struct gb_wall_plan *plan = nullptr;
    int r = gb_wall_plan_resolve(raw_plan, dir_fd, allow_missing, &plan);
    gb_wall_plan_destroy(&plan);
    return r;
}

int gb_wall_plan_serialize_sealed(const struct gb_wall_plan *plan, int *out_fd)
{
    if (!out_fd)
        return -EINVAL;
    *out_fd = -1;
    if (!plan || !plan->device || !plan->output_count || plan->output_count > UINT32_MAX)
        return -EINVAL;

    size_t dev_len = strlen(plan->device) + 1u;
    if (dev_len > UINT32_MAX)
        return -EOVERFLOW;
    size_t total = sizeof(struct gb_wall_resolved_header);
    if (ckd_add(&total, total, dev_len))
        return -EOVERFLOW;

    for (size_t i = 0; i < plan->output_count; ++i) {
        const struct gb_wall_output_plan *o = &plan->outputs[i];
        size_t nlen = strlen(o->output_name) + 1u;
        if (nlen > UINT32_MAX || o->item_count > UINT32_MAX ||
            ckd_add(&total, total, sizeof(struct gb_wall_resolved_output)) ||
            ckd_add(&total, total, nlen))
            return -EOVERFLOW;
        for (size_t k = 0; k < o->item_count; ++k) {
            size_t plen = strlen(o->items[k].filename) + 1u;
            if (plen > UINT32_MAX || ckd_add(&total, total, sizeof(struct gb_wall_resolved_item)) ||
                ckd_add(&total, total, plen))
                return -EOVERFLOW;
        }
    }
    if (total > UINT32_MAX || total > 64u * 1024u * 1024u)
        return -EMSGSIZE;

    int fd =
        memfd_create("gaybar-wall-resolved", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    if (fd < 0 && errno == EINVAL)
        fd = memfd_create("gaybar-wall-resolved", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0)
        return -errno;
    if (ftruncate(fd, (off_t)total) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    uint8_t *map = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        int err = -errno;
        close(fd);
        return err;
    }

    uint8_t *dst = map;
    struct gb_wall_resolved_header hdr = {
        .magic = GB_WALL_RESOLVED_PLAN_MAGIC,
        .total_bytes = (uint32_t)total,
        .device_bytes = (uint32_t)dev_len,
        .output_count = (uint32_t)plan->output_count,
    };
    memcpy(dst, &hdr, sizeof hdr);
    dst += sizeof hdr;
    memcpy(dst, plan->device, dev_len);
    dst += dev_len;

    for (size_t i = 0; i < plan->output_count; ++i) {
        const struct gb_wall_output_plan *o = &plan->outputs[i];
        size_t nlen = strlen(o->output_name) + 1u;
        struct gb_wall_resolved_output wo = {
            .interval_ns = o->interval_ns,
            .duration_ns = o->duration_ns,
            .name_bytes = (uint32_t)nlen,
            .item_count = (uint32_t)o->item_count,
            .tint_present = o->tint.present ? 1u : 0u,
            .tint_amount = o->tint_amount,
            .style = o->style,
            .appearance = o->appearance,
            .motion = o->motion,
            .flags = (uint8_t)((o->randomize ? 1u : 0u) | (o->gamemode ? 2u : 0u) |
                               (o->transition_on ? 4u : 0u)),
        };
        memcpy(wo.tint_srgb, o->tint.srgb, 4);
        memcpy(dst, &wo, sizeof wo);
        dst += sizeof wo;
        memcpy(dst, o->output_name, nlen);
        dst += nlen;
        for (size_t k = 0; k < o->item_count; ++k) {
            const struct gb_wall_item *it = &o->items[k];
            size_t plen = strlen(it->filename) + 1u;
            struct gb_wall_resolved_item wi = {
                .device = (uint64_t)it->source.device,
                .inode = (uint64_t)it->source.inode,
                .path_bytes = (uint32_t)plen,
                .fit = (uint8_t)it->fit,
                .crop = (uint8_t)it->crop,
            };
            memcpy(dst, &wi, sizeof wi);
            dst += sizeof wi;
            memcpy(dst, it->filename, plen);
            dst += plen;
        }
    }

    (void)munmap(map, total);
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) < 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    *out_fd = fd;
    return 0;
}
