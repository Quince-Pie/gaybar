#include "datetime_clock.h"
#include "datetime_frame.h"
#include "module/calendar.h"
#include "module/model_writer.h"
#include "protocol/action.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum : uint32_t {
    CONTROL_BYTES = 3 * (GB_RECORD_HEADER + 32) + GB_RECORD_HEADER + 4,
    GRID_MAGIC = 0x314c4347,
    GRID_HEADER_BYTES = 40,
    GRID_CELL_BYTES = 16,
    GRID_CELLS = 42,
    GRID_MIN_BYTES = GRID_HEADER_BYTES + GRID_CELLS * GRID_CELL_BYTES
};
enum : uint32_t { CURRENT_ERROR = 1, FORECAST_ERROR, COPY_ERROR };
struct diagnostic {
    uint64_t at, generation;
    int32_t code, library;
    uint32_t phase, stage, domain, start, end, origin;
};
struct snapshot {
    struct diagnostic error;
    uint64_t at, generation;
    bool present, stale, future;
};
struct picture {
    struct gb_bytes name, secondary_name;
    struct gb_bytes spec_pattern, static_locale, static_zone;
    uint64_t format_bytes, zone_bytes;
    uint32_t output_bytes;
    struct gb_module_calendar_context context;
    struct gb_buffer current, candidate;
    uint32_t frame_table, secondary_frame_table;
    bool is_grid, ambient_locale, ambient_zone;
    uint16_t active_zone_len, active_locale_len;
    uint8_t active_zone[GB_DATETIME_TZ_MAX], active_locale[GB_DATETIME_LOCALE_MAX];
    struct diagnostic ambient_error;
    struct snapshot published, prepared;
    union {
        uint64_t next_at, base_at;
    }; /* Publication/heap insertion vs active search. */
    bool text_changed, planned;
};
static struct {
    struct gb_datetime_clock clock;
    struct gb_datetime_frame frame;
    struct gb_module_calendar calendar;
    struct picture *pictures;
    uint64_t *deadlines, *cookies;
    uint32_t *heap, *search, *render;
    struct gb_frame_target *changes;
    uint32_t *positions;
    uint32_t change_count;
    uint32_t count, table_slots, heap_count, search_count, search_cursor, render_count,
        render_cursor, work;
    uint32_t grid_index;
    int32_t month_offset;
    uint32_t required_ambient;
    uint8_t grid_pattern_buf[268];
    struct gb_clock_observation render_sample;
    uint64_t minimum, retry, next_allowed, seen_generation, seen_realtime, invocation;
    bool fresh, frame_mode, frame_selected, has_grid;
} client;

static bool equal(struct gb_bytes bytes, const char *literal)
{
    size_t length = strlen(literal);
    return bytes.length == length && !memcmp(bytes.data, literal, length);
}
static uint64_t after(uint64_t at, uint64_t period)
{
    return at > INT64_MAX || period > (uint64_t)INT64_MAX - at ? UINT64_MAX : at + period;
}
static int compare_bytes(struct gb_bytes x, struct gb_bytes y)
{
    uint32_t length = x.length < y.length ? x.length : y.length;
    int r = memcmp(x.data, y.data, length);
    return r ? r : (x.length > y.length) - (x.length < y.length);
}
static void frame_change_slot(uint32_t table, uint32_t tag, uint64_t deadline, uint64_t cookie)
{
    uint32_t at = client.positions[table];
    if (at == UINT32_MAX) {
        at = client.change_count++;
        client.positions[table] = at;
    }
    client.changes[at] = (struct gb_frame_target){table, tag, cookie, deadline};
    client.frame.dirty = true;
}
static void frame_change(uint32_t picture, uint64_t deadline, uint64_t cookie)
{
    const struct picture *p = &client.pictures[picture];
    frame_change_slot(p->frame_table, picture, deadline, cookie);
    if (p->is_grid)
        frame_change_slot(p->secondary_frame_table, picture, deadline, cookie);
}
static void heap_push(uint32_t picture)
{
    uint64_t deadline = client.pictures[picture].next_at;
    if (deadline == UINT64_MAX) {
        if (client.frame_mode && client.pictures[picture].planned) {
            frame_change(picture, GB_FRAME_DROP, 0);
            client.pictures[picture].planned = false;
        }
        return; /* Quiescent formats are revisited by global clock invalidation. */
    }
    if (client.frame_mode) {
        client.cookies[picture] = client.invocation;
        client.pictures[picture].planned = true;
        frame_change(picture, deadline, client.invocation);
        return;
    }
    uint32_t at = client.heap_count++;
    while (at) {
        uint32_t parent = (at - 1) / 4;
        if (client.deadlines[parent] <= deadline)
            break;
        client.heap[at] = client.heap[parent];
        client.deadlines[at] = client.deadlines[parent];
        at = parent;
    }
    client.heap[at] = picture;
    client.deadlines[at] = deadline;
}
static uint32_t heap_pop(void)
{
    uint32_t result = client.heap[0], last = client.heap[--client.heap_count], at = 0;
    uint64_t deadline = client.deadlines[client.heap_count];
    while ((uint64_t)at * 4 + 1 < client.heap_count) {
        uint32_t first = at * 4 + 1, child = first;
        for (uint32_t i = 1; i < 4 && i < client.heap_count - first; ++i)
            if (client.deadlines[first + i] < client.deadlines[child])
                child = first + i;
        if (client.deadlines[child] >= deadline)
            break;
        client.heap[at] = client.heap[child];
        client.deadlines[at] = client.deadlines[child];
        at = child;
    }
    if (client.heap_count) {
        client.heap[at] = last;
        client.deadlines[at] = deadline;
    }
    return result;
}
static void frame_remove(uint32_t picture)
{
    client.cookies[picture] = 0;
    /* The host has already made a selected plan dormant. Keep its reference
     * through forecasting; SET rearms it, or a quiescent forecast sends DROP. */
}
static int names_order(const void *a, const void *b)
{
    struct gb_bytes x = client.pictures[*(const uint32_t *)a].name;
    struct gb_bytes y = client.pictures[*(const uint32_t *)b].name;
    return compare_bytes(x, y);
}
static void canonical_tables(void)
{
    for (uint32_t i = 0; i < client.count; ++i)
        client.render[i] = i;
    qsort(client.render, client.count, sizeof(*client.render), names_order);
    /* Constructors already ran in source order. Privately permute their value
     * handles once, in cycles, before publishing any model or native request.
     * Thereafter picture index is the ABI's canonical native table identity. */
    for (uint32_t start = 0; start < client.count; ++start) {
        if (client.render[start] == start)
            continue;
        struct picture saved = client.pictures[start];
        uint32_t hole = start;
        while (client.render[hole] != start) {
            uint32_t from = client.render[hole];
            client.pictures[hole] = client.pictures[from];
            client.render[hole] = hole;
            hole = from;
        }
        client.pictures[hole] = saved;
        client.render[hole] = hole;
    }
    for (uint32_t i = 0; i < client.table_slots; ++i)
        client.positions[i] = UINT32_MAX;
    /* The primary names are now in canonical order. Only the grid header
     * needs insertion. Configuration already proved that all names are distinct. */
    uint32_t header = client.count;
    if (client.has_grid) {
        uint32_t grid = 0;
        while (!client.pictures[grid].is_grid)
            ++grid;
        client.grid_index = grid;
        struct gb_bytes name = client.pictures[grid].secondary_name;
        uint32_t lo = 0;
        while (lo < header) {
            uint32_t mid = lo + (header - lo) / 2;
            if (compare_bytes(client.pictures[mid].name, name) < 0)
                lo = mid + 1;
            else
                header = mid;
        }
        client.pictures[grid].secondary_frame_table = header;
    }
    for (uint32_t i = 0; i < client.count; ++i)
        client.pictures[i].frame_table = i + (i >= header);
}
static struct diagnostic native_error(const struct gb_civil_reply *reply, uint32_t phase)
{
    return (struct diagnostic){.at = reply->at,
                               .generation = client.clock.observation.generation,
                               .code = reply->status,
                               .library = reply->library_error,
                               .phase = phase,
                               .stage = reply->stage,
                               .domain = reply->format_domain,
                               .start = reply->start,
                               .end = reply->end,
                               .origin = reply->metadata_origin};
}
static bool same_error(const struct diagnostic *a, const struct diagnostic *b)
{
    if (a->code != b->code)
        return false;
    if (!a->code)
        return true;
    return a->at == b->at && a->generation == b->generation && a->library == b->library &&
           a->phase == b->phase && a->stage == b->stage && a->domain == b->domain &&
           a->start == b->start && a->end == b->end && a->origin == b->origin;
}
static int picture_model_size(uint32_t text_bytes, uint32_t *size);
static int grid_models_max_size(uint32_t output_bytes, uint32_t *grid_size, uint32_t *hdr_size);
#include "datetime_config.h"
#include "datetime_model.h"

static void destroy(void)
{
    for (uint32_t i = 0; i < client.count; ++i) {
        struct picture *p = &client.pictures[i];
        if (p->context.handle) {
            struct gb_civil_reply reply;
            (void)gb_module_calendar_drop(&client.calendar, &p->context, &reply);
        }
        gb_buffer_free(&p->current);
        gb_buffer_free(&p->candidate);
    }
    if (client.pictures)
        free(client.pictures);
    gb_module_calendar_free(&client.calendar);
    client = (typeof(client)){};
}
static int sync_ambient_pictures(bool *rebuilt_out)
{
    *rebuilt_out = false;
    if (!client.required_ambient)
        return 0;
    for (uint32_t i = 0; i < client.count; ++i) {
        struct picture *p = &client.pictures[i];
        if (!p->ambient_locale && !p->ambient_zone)
            continue;
        struct gb_bytes eff_loc =
            p->ambient_locale ? (struct gb_bytes){client.clock.locale, client.clock.locale_len}
                              : p->static_locale;
        struct gb_bytes eff_zone =
            p->ambient_zone ? (struct gb_bytes){client.clock.timezone, client.clock.timezone_len}
                            : p->static_zone;
        bool same_loc =
            !p->ambient_locale ||
            (eff_loc.length == p->active_locale_len &&
             (!eff_loc.length || !memcmp(eff_loc.data, p->active_locale, eff_loc.length)));
        bool same_zone =
            !p->ambient_zone ||
            (eff_zone.length == p->active_zone_len &&
             (!eff_zone.length || !memcmp(eff_zone.data, p->active_zone, eff_zone.length)));
        if (same_loc && same_zone && (p->context.handle || p->ambient_error.code))
            continue;
        if (p->context.handle) {
            struct gb_civil_reply drop_reply;
            int dr = gb_module_calendar_drop(&client.calendar, &p->context, &drop_reply);
            if (dr)
                return dr;
        }
        p->ambient_error = (struct diagnostic){};
        if (p->ambient_locale) {
            if (eff_loc.length)
                memcpy(p->active_locale, eff_loc.data, eff_loc.length);
            p->active_locale_len = (uint16_t)eff_loc.length;
        }
        if (p->ambient_zone) {
            if (eff_zone.length)
                memcpy(p->active_zone, eff_zone.data, eff_zone.length);
            p->active_zone_len = (uint16_t)eff_zone.length;
        }
        const struct gb_module_calendar_options opts = {.pattern = p->spec_pattern,
                                                        .locale = eff_loc,
                                                        .zone = eff_zone,
                                                        .format_bytes = p->format_bytes,
                                                        .zone_bytes = p->zone_bytes,
                                                        .output_bytes = p->output_bytes};
        struct gb_civil_reply reply = {};
        int r = gb_module_calendar_create(&client.calendar, &opts, &p->context, &reply);
        if (r)
            return r;
        if (reply.status)
            p->ambient_error = native_error(&reply, CURRENT_ERROR);
        *rebuilt_out = true;
    }
    return 0;
}
static int render_one(uint32_t index)
{
    struct picture *p = &client.pictures[index];
    const struct gb_clock_observation *sample = &client.render_sample;
    p->prepared = p->published;
    p->prepared.error = (struct diagnostic){};
    p->prepared.future = false;
    p->text_changed = false;
    p->base_at = sample->realtime;
    if (p->ambient_error.code) {
        p->prepared.error = p->ambient_error;
        p->prepared.error.at = sample->realtime;
        p->prepared.error.generation = sample->generation;
        p->prepared.stale = true;
        p->next_at = after(sample->realtime, client.retry);
        return 0;
    }
    struct gb_civil_reply reply = {
        .status = -GB_ERANGE, .at = sample->realtime, .metadata_origin = UINT32_MAX};
    int r = 0;
    uint64_t limit = p->is_grid ? (uint64_t)(uint32_t)client.month_offset : INT64_MAX;
    if (sample->realtime <= INT64_MAX)
        r = gb_module_calendar_begin(&client.calendar, &p->context, sample->realtime, limit,
                                     &reply);
    if (r)
        return r;
    if (reply.status) {
        p->prepared.error = native_error(&reply, CURRENT_ERROR);
        p->prepared.stale = true;
        p->next_at = after(sample->realtime, client.retry);
        return 0;
    }
    p->text_changed =
        reply.payload.length != p->current.length ||
        (reply.payload.length && memcmp(reply.payload.data, p->current.data, reply.payload.length));
    if (p->text_changed) {
        r = gb_buffer_reserve(&p->candidate, reply.payload.length);
        if (r) {
            p->prepared.error = (struct diagnostic){.at = sample->realtime,
                                                    .generation = sample->generation,
                                                    .code = r,
                                                    .phase = COPY_ERROR,
                                                    .origin = UINT32_MAX};
            p->prepared.stale = true;
            p->text_changed = false;
            p->next_at = after(sample->realtime, client.retry);
            return 0;
        }
        if (reply.payload.length)
            memcpy(p->candidate.data, reply.payload.data, reply.payload.length);
        p->candidate.length = reply.payload.length;
    }
    p->prepared.at = sample->realtime;
    p->prepared.generation = sample->generation;
    p->prepared.present = true;
    p->prepared.stale = false;
    return 0;
}
static int observe(void)
{
    if (!client.fresh || !client.clock.observed)
        return 0;
    if ((client.required_ambient & ~client.clock.seen_formatting) != 0)
        return 0; /* Wait for the formatted clock grant to supply this generation's trailer. */
    bool ambient_rebuilt = false;
    int r = sync_ambient_pictures(&ambient_rebuilt);
    if (r)
        return r;
    const struct gb_clock_observation *now = &client.clock.observation;
    bool invalid = ambient_rebuilt || !client.seen_generation ||
                   now->generation != client.seen_generation ||
                   now->realtime < client.seen_realtime;
    if (!invalid && client.render_count && !client.frame_selected)
        return 0; /* Finish an atomic current-value batch before a later ordinary observation. */
    if (invalid) {
        client.heap_count = client.search_count = client.search_cursor = 0;
        client.change_count = 0;
        client.frame.dirty = true;
        client.frame.replace = true;
        client.render_count = client.count;
        for (uint32_t i = 0; i < client.count; ++i) {
            client.render[i] = i;
            if (client.frame_mode) {
                client.cookies[i] = 0;
                client.pictures[i].planned = false;
            }
        }
        if (client.frame_mode)
            for (uint32_t i = 0; i < client.table_slots; ++i)
                client.positions[i] = UINT32_MAX;
    } else if (!client.frame_mode && now->realtime >= client.next_allowed) {
        while (client.heap_count && client.deadlines[0] <= now->realtime)
            client.render[client.render_count++] = heap_pop();
    }
    client.seen_generation = now->generation;
    client.seen_realtime = now->realtime;
    client.fresh = false;
    client.frame_selected = false;
    if (client.render_count) {
        client.render_sample = *now;
        client.render_cursor = 0;
        client.next_allowed = after(now->realtime, client.minimum);
    }
    return 0;
}
static int progress(void)
{
    for (uint32_t work = 0; work < client.work; ++work) {
        if (client.render_count) {
            int r = render_one(client.render[client.render_cursor++]);
            if (r)
                return r;
            if (client.render_cursor == client.render_count) {
                r = publish(client.render, client.render_count,
                            client.render_sample.monotonic_after);
                if (r)
                    return r;
                for (uint32_t i = 0; i < client.render_count; ++i) {
                    uint32_t index = client.render[i];
                    if (!client.pictures[index].prepared.error.code)
                        client.search[client.search_count++] = index;
                    else
                        heap_push(index);
                }
                client.render_count = client.render_cursor = 0;
                break; /* Never emit the same named model twice in one transaction. */
            }
        } else if (client.search_count) {
            uint32_t index = client.search[client.search_cursor];
            struct picture *p = &client.pictures[index];
            struct gb_civil_reply reply;
            int r = gb_module_calendar_advance(&client.calendar, &p->context, 1, &reply);
            if (r)
                return r;
            if (reply.status || (reply.flags & GB_CIVIL_READY)) {
                if (reply.status) {
                    p->prepared = p->published;
                    p->prepared.error = native_error(&reply, FORECAST_ERROR);
                    p->prepared.future = reply.at > client.clock.observation.realtime;
                    p->prepared.stale = !p->prepared.future;
                    p->next_at = reply.at > p->base_at
                                     ? reply.at
                                     : after(client.clock.observation.realtime, client.retry);
                    r = publish(&index, 1, client.clock.observation.monotonic_after);
                    if (r)
                        return r;
                } else
                    p->next_at = reply.flags & GB_CIVIL_CHANGE ? reply.at : UINT64_MAX;
                heap_push(index);
                client.search[client.search_cursor] = client.search[--client.search_count];
            } else
                ++client.search_cursor;
            if (client.search_cursor >= client.search_count)
                client.search_cursor = 0;
        } else
            break;
    }
    return 0;
}
static int init(const struct gb_module_call *call)
{
    int r = configure();
    if (!r && client.count) {
        r = gb_datetime_clock_init(&client.clock, call);
        for (uint32_t i = 0; !r && i < client.count; ++i) {
            if (client.pictures[i].ambient_zone)
                client.required_ambient |= GB_DATETIME_FMT_TIMEZONE;
            if (client.pictures[i].ambient_locale)
                client.required_ambient |= GB_DATETIME_FMT_LOCALE;
        }
        if (!r && (client.required_ambient & ~client.clock.formatting) != 0)
            r = -GB_EINVAL;
    }
    if (!r && client.count)
        r = gb_module_calendar_open(&client.calendar);
    if (!r && client.count && client.frame_mode) {
        r = gb_datetime_frame_init(&client.frame, call);
        if (!r && (client.frame.grant.source != client.clock.grants[0].source ||
                   client.frame.grant.capability == client.clock.grants[0].capability ||
                   client.frame.grant.capability == client.clock.grants[1].capability))
            r = -GB_EINVAL;
        if (!r && GB_FRAME_RESULT_HEADER + (uint64_t)client.table_slots * GB_FRAME_RESULT_BYTES >
                      client.frame.grant.limit)
            r = -GB_EMSGSIZE;
    }
    for (uint32_t i = 0; !r && i < client.count; ++i) {
        struct gb_civil_reply reply;
        struct picture *p = &client.pictures[i];
        struct gb_bytes init_loc = p->ambient_locale ? GB_BYTES_LITERAL("en-US") : p->static_locale;
        struct gb_bytes init_zone = p->ambient_zone ? GB_BYTES_LITERAL("UTC") : p->static_zone;
        const struct gb_module_calendar_options opts = {.pattern = p->spec_pattern,
                                                        .locale = init_loc,
                                                        .zone = init_zone,
                                                        .format_bytes = p->format_bytes,
                                                        .zone_bytes = p->zone_bytes,
                                                        .output_bytes = p->output_bytes};
        r = gb_module_calendar_create(&client.calendar, &opts, &p->context, &reply);
        if (!r)
            r = reply.status;
        if (!r) {
            if (p->ambient_locale) {
                memcpy(p->active_locale, init_loc.data, init_loc.length);
                p->active_locale_len = (uint16_t)init_loc.length;
            }
            if (p->ambient_zone) {
                memcpy(p->active_zone, init_zone.data, init_zone.length);
                p->active_zone_len = (uint16_t)init_zone.length;
            }
        }
    }
    if (!r && client.count && client.frame_mode)
        canonical_tables();
    if (!r && client.count)
        r = gb_module_more(); /* Observe only after an optional paused SAVE/RESTORE handoff. */
    if (r)
        destroy();
    return r;
}
static int frame_event(const struct gb_record_view *record)
{
    struct gb_module_frame_result result;
    int r = gb_datetime_frame_event(&client.frame, record, &result);
    if (r <= 0)
        return r;
    if (result.batch.count > client.table_slots)
        return -GB_EPROTO;
    for (uint32_t i = 0; i < result.batch.count; ++i) {
        struct gb_frame_result_entry entry;
        r = gb_frame_result_entry(&result.batch, i, &entry);
        if (r || entry.table >= client.table_slots || entry.tag >= client.count)
            return -GB_EPROTO;
        const struct picture *p = &client.pictures[entry.tag];
        if (entry.table != p->frame_table &&
            (!p->is_grid || entry.table != p->secondary_frame_table))
            return -GB_EPROTO;
        if (entry.status && entry.status != -GB_ESTALE)
            return entry.status;
    }
    r = gb_datetime_clock_observe(&client.clock, &result.batch.observation);
    if (r < 0)
        return r;
    const struct gb_clock_observation *now = &client.clock.observation;
    bool sample = r && !client.render_count && now->generation == client.seen_generation &&
                  now->realtime >= client.seen_realtime;
    for (uint32_t i = 0; i < result.batch.count; ++i) {
        struct gb_frame_result_entry entry;
        if (gb_frame_result_entry(&result.batch, i, &entry))
            return -GB_EPROTO;
        uint32_t pic = entry.tag;
        uint64_t cookie = client.cookies[pic];
        if (!cookie || cookie != entry.cookie)
            continue; /* A canceled query may complete after this plan was superseded. */
        if (entry.status || !sample) {
            /* The native result consumed this plan even when its observation
             * cannot be used. next_at is live while the cookie is nonzero;
             * rendering clears the cookie before reusing that word as base_at. */
            frame_change(pic, client.pictures[pic].next_at, cookie);
            continue;
        }
        frame_remove(pic);
        client.render[client.render_count++] = pic;
    }
    client.frame_selected |= sample && client.render_count != 0;
    return r;
}
static void queue_grid_refresh(void)
{
    if (!client.has_grid || client.grid_index >= client.count || !client.clock.observed)
        return;
    uint32_t g = client.grid_index;
    for (uint32_t i = client.render_cursor; i < client.render_count; ++i)
        if (client.render[i] == g)
            return;
    for (uint32_t i = 0; i < client.search_count; ++i)
        if (client.search[i] == g) {
            client.search[i] = client.search[--client.search_count];
            break;
        }
    if (!client.frame_mode) {
        for (uint32_t i = 0; i < client.heap_count; ++i)
            if (client.heap[i] == g) {
                uint32_t keep = client.heap_count;
                client.heap_count = 0;
                for (uint32_t j = 0; j < keep; ++j)
                    if (j != i)
                        heap_push(client.heap[j]);
                break;
            }
    } else
        frame_remove(g);
    if (!client.render_count) {
        client.render_sample = client.clock.observation;
        client.render_cursor = 0;
    }
    client.render[client.render_count++] = g;
}
static int parse_signed_arg(const struct gb_config *args, uint32_t id, int64_t *out)
{
    struct gb_config_value v;
    if (gb_config_get(args, id, &v))
        return -GB_EPROTO;
    if (v.kind == GB_CONFIG_I64) {
        *out = (int64_t)v.bits;
        return 0;
    }
    if (v.kind == GB_CONFIG_U64 && v.bits <= INT64_MAX) {
        *out = (int64_t)v.bits;
        return 0;
    }
    return -GB_EINVAL;
}
static int action_event(const struct gb_record_view *record)
{
    struct gb_action action;
    int r = gb_module_action_event(record, &action);
    if (r)
        return r;
    if (!client.has_grid || !equal(action.name, "calendar_offset")) {
        const struct gb_action_result unsupported = {GB_ACTION_NOT_SENT, -GB_ENOTSUP, 0};
        return gb_module_action_result(record->operation, &unsupported);
    }
    struct gb_config_value root;
    r = gb_config_get(&action.arguments, 0, &root);
    if (r || root.kind != GB_CONFIG_TABLE || root.children.count != 1) {
        const struct gb_action_result bad = {GB_ACTION_NOT_SENT, r ? r : -GB_EINVAL, 0};
        return gb_module_action_result(record->operation, &bad);
    }
    uint32_t child = root.children.first;
    struct gb_config_value kv;
    if (gb_config_get(&action.arguments, child, &kv))
        return -GB_EPROTO;
    int64_t val = 0, next = client.month_offset;
    r = parse_signed_arg(&action.arguments, child, &val);
    if (!r) {
        if (equal(kv.key, "delta")) {
            if (ckd_add(&next, (int64_t)client.month_offset, val))
                r = -GB_ERANGE;
        } else if (equal(kv.key, "offset"))
            next = val;
        else
            r = -GB_EINVAL;
    }
    if (!r && (next < -12000 || next > 12000))
        r = -GB_ERANGE;
    if (r) {
        const struct gb_action_result bad = {GB_ACTION_NOT_SENT, r, 0};
        return gb_module_action_result(record->operation, &bad);
    }
    if ((int32_t)next != client.month_offset) {
        client.month_offset = (int32_t)next;
        queue_grid_refresh();
    }
    const struct gb_action_result ok = {GB_ACTION_SUCCEEDED, 0, 0};
    return gb_module_action_result(record->operation, &ok);
}
static int events(const struct gb_module_call *call)
{
    if (!client.count)
        return call->header.records == 1 ? 0 : -GB_EPROTO;
    client.invocation = call->header.sequence;
    for (uint32_t i = 1; i < call->header.records; ++i) {
        const struct gb_record_view *record = &call->records[i];
        if (record->kind == GB_EVENT_ACTION) {
            int r = action_event(record);
            if (r < 0)
                return r;
            continue;
        }
        bool frame = client.frame_mode && record->kind == GB_EVENT_FRAME;
        if (client.frame_mode && record->kind == GB_EVENT_CANCEL) {
            struct gb_module_cancel_result canceled;
            int r = gb_module_cancel_event(record, &canceled);
            if (r)
                return r;
            frame = canceled.capability == client.frame.grant.capability;
        }
        int r = frame ? frame_event(record) : gb_datetime_clock_event(&client.clock, record);
        if (r < 0)
            return r;
        client.fresh |= r != 0;
    }
    int r = observe();
    if (r < 0)
        return r;
    r = gb_datetime_clock_drive(&client.clock);
    if (r < 0)
        return r;
    r = progress();
    if (r)
        return r;
    bool ambient_ready = (client.required_ambient & ~client.clock.seen_formatting) == 0;
    if (!client.frame_mode && client.clock.observed && ambient_ready && !client.fresh) {
        uint64_t deadline = client.heap_count ? client.deadlines[0] : UINT64_MAX;
        if (deadline < client.next_allowed)
            deadline = client.next_allowed;
        if (deadline != UINT64_MAX) {
            r = gb_datetime_clock_deadline(&client.clock, deadline);
            if (r)
                return r;
        } else
            client.clock.wanted = false;
    } else if (client.frame_mode && !client.clock.grants[GB_DATETIME_CHANGES].capability &&
               client.clock.observed && ambient_ready && !client.fresh &&
               !client.clock.pending[GB_DATETIME_TIME]) {
        r = gb_datetime_clock_deadline(&client.clock, UINT64_MAX);
        if (r)
            return r;
    }
    bool continuation = false;
    r = gb_datetime_clock_drive(&client.clock);
    if (r < 0)
        return r;
    continuation = r != 0;
    if (client.frame_mode && client.clock.observed && ambient_ready) {
        uint64_t issued = client.frame.issued;
        r = gb_datetime_frame_drive(&client.frame, client.clock.observation.generation,
                                    client.changes, client.change_count, client.render_count != 0);
        if (r < 0)
            return r;
        if (client.frame.issued != issued && client.frame.pending == client.frame.issued) {
            /* SDK emission copied these values. Provider commit finishes request
             * admission before another invocation can issue its cancellation. */
            for (uint32_t i = 0; i < client.change_count; ++i)
                client.positions[client.changes[i].table] = UINT32_MAX;
            client.change_count = 0;
        }
        continuation |= r != 0;
    }
    if (continuation)
        return gb_module_continue(true);
    return (client.fresh && ambient_ready) || client.render_count || client.search_count
               ? gb_module_more()
               : 0;
}
static int save(const struct gb_module_call *call)
{
    (void)call;
    uint8_t *p;
    if (client.has_grid && client.month_offset != 0) {
        int r = gb_module_record(GB_COMMAND_STATE, 0, 8, &p);
        if (!r) {
            gb_put_u32(p, 0x32544447);
            gb_put_u32(p + 4, (uint32_t)client.month_offset);
        }
        return r;
    }
    int r = gb_module_record(GB_COMMAND_STATE, 0, 4, &p);
    if (!r)
        gb_put_u32(p, 0x31544447); /* GDT1: configuration is authoritative; no native leases. */
    return r;
}
static int restore(const struct gb_module_call *call)
{
    if (call->header.records != 2 || call->records[1].kind != GB_COMMAND_STATE)
        return -GB_EPROTO;
    struct gb_bytes s = call->records[1].payload;
    if (s.length < 4)
        return -GB_EPROTO;
    uint32_t format = gb_get_u32(s.data);
    if (format != 0x31544447 && format != 0x32544447)
        return -GB_ENOTSUP;
    if (s.length == 4 && format == 0x31544447) {
        client.month_offset = 0;
        return 0;
    }
    if (s.length == 8 && format == 0x32544447) {
        int32_t off = (int32_t)gb_get_u32(s.data + 4);
        if (off < -12000 || off > 12000)
            return -GB_EPROTO;
        client.month_offset = client.has_grid ? off : 0;
        return 0;
    }
    return -GB_EPROTO;
}
static int shutdown(const struct gb_module_call *call)
{
    (void)call;
    destroy(); /* Native revocation owns clock cancellation and result retirement. */
    return 0;
}
const struct gb_module_hooks gb_module_hooks = {
    .init = init, .events = events, .save = save, .restore = restore, .shutdown = shutdown};
