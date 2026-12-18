#include "wallpaper/plan.h"
#include "wallpaper/protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

int gb_wall_receive_status(int fd)
{
    int status = 0;
    ssize_t received;
    do
        received = recv(fd, &status, sizeof(status), MSG_DONTWAIT | MSG_TRUNC);
    while (received < 0 && errno == EINTR);
    return received == (ssize_t)sizeof(status) && status <= 0 && status >= -4095 ? status : -EPIPE;
}

void gb_wall_plan_destroy(struct gb_wall_plan **plan_ptr)
{
    if (!plan_ptr || !*plan_ptr)
        return;
    struct gb_wall_plan *p = *plan_ptr;
    for (size_t i = 0; i < p->output_count; ++i) {
        struct gb_wall_output_plan *o = &p->outputs[i];
        for (size_t k = 0; k < o->item_count; ++k)
            free(o->items[k].filename);
        free(o->items);
        free(o->output_name);
    }
    free(p->outputs);
    free(p->device);
    free(p);
    *plan_ptr = nullptr;
}

static bool take_slice(const uint8_t **cur, size_t *rem, void *dst, size_t len)
{
    if (*rem < len)
        return false;
    if (len)
        memcpy(dst, *cur, len);
    *cur += len;
    *rem -= len;
    return true;
}

static char *take_dup_cstr(const uint8_t **cur, size_t *rem, uint32_t bytes, bool allow_empty)
{
    if (!bytes || (!allow_empty && bytes < 2u) || *rem < bytes)
        return nullptr;
    const uint8_t *p = *cur;
    if (p[bytes - 1u] != 0 || memchr(p, 0, bytes - 1u) != nullptr)
        return nullptr;
    char *copy = malloc(bytes);
    if (!copy)
        return nullptr;
    memcpy(copy, p, bytes);
    *cur += bytes;
    *rem -= bytes;
    return copy;
}

int gb_wall_plan_deserialize_fd(int fd, struct gb_wall_plan **out)
{
    if (!out)
        return -EINVAL;
    *out = nullptr;
    if (fd < 0)
        return -EBADF;

    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0)
        return -errno;
    constexpr int required_seals = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    if ((seals & required_seals) != required_seals)
        return -EPERM;

    struct stat st = {};
    if (fstat(fd, &st) < 0)
        return -errno;
    if (st.st_size < (off_t)sizeof(struct gb_wall_resolved_header) ||
        (uint64_t)st.st_size > 64u * 1024u * 1024u)
        return -EPROTO;

    size_t map_len = (size_t)st.st_size;
    const uint8_t *map = mmap(nullptr, map_len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED)
        return -errno;

    const uint8_t *cur = map;
    size_t rem = map_len;
    struct gb_wall_resolved_header hdr = {};
    struct gb_wall_plan *plan = calloc(1, sizeof *plan);
    int r = plan ? -EPROTO : -ENOMEM;
    if (!plan)
        goto done;

    if (!take_slice(&cur, &rem, &hdr, sizeof hdr) || hdr.magic != GB_WALL_RESOLVED_PLAN_MAGIC ||
        hdr.total_bytes != map_len || !hdr.output_count)
        goto done;

    plan->device = take_dup_cstr(&cur, &rem, hdr.device_bytes, true);
    if (!plan->device) {
        r = -ENOMEM;
        goto done;
    }

    if (hdr.output_count > rem / sizeof(struct gb_wall_resolved_output))
        goto done;
    plan->outputs = calloc(hdr.output_count, sizeof *plan->outputs);
    if (!plan->outputs) {
        r = -ENOMEM;
        goto done;
    }
    plan->output_count = hdr.output_count;

    for (uint32_t i = 0; i < hdr.output_count; ++i) {
        struct gb_wall_resolved_output wo = {};
        if (!take_slice(&cur, &rem, &wo, sizeof wo) || !wo.duration_ns || wo.style > 1u ||
            wo.appearance > 2u || wo.motion > 1u || !isfinite(wo.tint_amount) ||
            wo.tint_amount < 0.f || wo.tint_amount > 1.f)
            goto done;

        struct gb_wall_output_plan *o = &plan->outputs[i];
        o->output_name = take_dup_cstr(&cur, &rem, wo.name_bytes, false);
        if (!o->output_name) {
            r = -ENOMEM;
            goto done;
        }
        o->interval_ns = wo.interval_ns;
        o->duration_ns = wo.duration_ns;
        memcpy(o->tint.srgb, wo.tint_srgb, 4);
        o->tint.present = wo.tint_present != 0;
        o->tint_amount = wo.tint_amount;
        o->style = wo.style;
        o->appearance = wo.appearance;
        o->motion = wo.motion;
        o->randomize = (wo.flags & 1u) != 0;
        o->gamemode = (wo.flags & 2u) != 0;
        o->transition_on = (wo.flags & 4u) != 0;

        if (wo.item_count) {
            if (wo.item_count > rem / sizeof(struct gb_wall_resolved_item))
                goto done;
            o->items = calloc(wo.item_count, sizeof *o->items);
            if (!o->items) {
                r = -ENOMEM;
                goto done;
            }
            o->item_cap = wo.item_count;
            o->item_count = wo.item_count;
            for (uint32_t k = 0; k < wo.item_count; ++k) {
                struct gb_wall_resolved_item wi = {};
                if (!take_slice(&cur, &rem, &wi, sizeof wi) || wi.fit > 2u || wi.crop > 4u)
                    goto done;
                char *fname = take_dup_cstr(&cur, &rem, wi.path_bytes, false);
                if (!fname) {
                    r = -ENOMEM;
                    goto done;
                }
                o->items[k] = (struct gb_wall_item){
                    .filename = fname,
                    .source = {.device = (dev_t)wi.device, .inode = (ino_t)wi.inode},
                    .fit = (enum gb_image_fit)wi.fit,
                    .crop = (enum gb_image_crop)wi.crop,
                };
            }
        }
    }
    if (rem == 0)
        r = 0;

done:
    (void)munmap((void *)map, map_len);
    if (r)
        gb_wall_plan_destroy(&plan);
    else
        *out = plan;
    return r;
}

const struct gb_wall_output_plan *gb_wall_plan_match_output(const struct gb_wall_plan *plan,
                                                            const char *output_name)
{
    if (!plan || !output_name)
        return nullptr;
    const struct gb_wall_output_plan *fallback = nullptr;
    for (size_t i = 0; i < plan->output_count; ++i) {
        const struct gb_wall_output_plan *o = &plan->outputs[i];
        if (strcmp(o->output_name, output_name) == 0)
            return o;
        if (!fallback && strcmp(o->output_name, "*") == 0)
            fallback = o;
    }
    return fallback;
}

struct gb_wall_output_plan *gb_wall_plan_match_output_mut(struct gb_wall_plan *plan,
                                                          const char *output_name)
{
    if (!plan || !output_name)
        return nullptr;
    struct gb_wall_output_plan *fallback = nullptr;
    for (size_t i = 0; i < plan->output_count; ++i) {
        struct gb_wall_output_plan *o = &plan->outputs[i];
        if (strcmp(o->output_name, output_name) == 0)
            return o;
        if (!fallback && strcmp(o->output_name, "*") == 0)
            fallback = o;
    }
    return fallback;
}

static bool same_entry(const struct gb_wall_item *a, const struct gb_wall_item *b, bool by_path)
{
    return by_path ? strcmp(a->filename, b->filename) == 0
                   : a->source.device == b->source.device && a->source.inode == b->source.inode;
}

static size_t retained_occurrence_inner(const struct gb_wall_item *old_items, size_t current,
                                        const struct gb_wall_output_plan *next, bool by_path)
{
    const struct gb_wall_item *image = old_items + current;
    size_t ordinal = 0;
    for (size_t i = 0; i < current; ++i)
        ordinal += (size_t)same_entry(image, old_items + i, by_path);
    size_t last = SIZE_MAX;
    for (size_t i = 0; i < next->item_count; ++i) {
        if (!same_entry(image, next->items + i, by_path))
            continue;
        last = i;
        if (!ordinal)
            break;
        --ordinal;
    }
    return last;
}

size_t gb_wall_plan_retain_occurrence(const struct gb_wall_item *old_items, size_t old_count,
                                      size_t old_index, const struct gb_wall_output_plan *next_out,
                                      struct gb_wall_rng *rng)
{
    if (!next_out || !next_out->item_count)
        return 0;
    size_t selected = SIZE_MAX;
    if (old_items && old_index < old_count) {
        selected = retained_occurrence_inner(old_items, old_index, next_out, false);
        if (selected == SIZE_MAX)
            selected = retained_occurrence_inner(old_items, old_index, next_out, true);
    }
    if (selected == SIZE_MAX) {
        selected = (next_out->randomize && rng)
                       ? (size_t)gb_wall_rng_bounded(rng, next_out->item_count)
                       : 0u;
    }
    return selected;
}
