#include "mpd_data.h"
#include "protocol/error.h"
#include "protocol/utf8.h"
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

static bool equal(struct gb_bytes text, const char *value)
{
    size_t length = strlen(value);
    return length == text.length && !memcmp(text.data, value, length);
}
int gb_mpd_seconds(struct gb_bytes value, uint64_t *out)
{
    if (!out || !value.data || !value.length)
        return -GB_EINVAL;
    uint32_t dot = 0;
    while (dot < value.length && value.data[dot] != '.')
        ++dot;
    uint64_t seconds, fractional = 0;
    int r = gb_mpd_u64((struct gb_bytes){value.data, dot}, &seconds);
    if (r)
        return r;
    if (dot < value.length) {
        if (dot + 1 == value.length)
            return -GB_EPROTO;
        unsigned digits = 0;
        for (uint32_t i = dot + 1; i < value.length; ++i) {
            uint8_t c = value.data[i];
            if (c < '0' || c > '9')
                return -GB_EPROTO;
            if (digits < 9) {
                fractional = fractional * 10 + (uint64_t)(c - '0');
                ++digits;
            } else if (c != '0')
                return -GB_ERANGE;
        }
        while (digits++ < 9)
            fractional *= 10;
    }
    uint64_t result;
    if (ckd_mul(&result, seconds, UINT64_C(1'000'000'000)) || ckd_add(&result, result, fractional))
        return -GB_EOVERFLOW;
    *out = result;
    return 0;
}
static int status_pair(struct gb_mpd_status_data *s, struct gb_bytes key, struct gb_bytes value,
                       uint64_t observed, struct gb_bytes partition)
{
    if (!s || (key.length && !key.data) || (value.length && !value.data) ||
        (partition.length && !partition.data))
        return -GB_EINVAL;
    if (equal(key, "error")) {
        if (s->present & GB_MPD_PLAYER_ERROR)
            return -GB_EPROTO;
        int r = gb_mpd_display_text(&s->error, value);
        if (!r)
            s->present |= GB_MPD_PLAYER_ERROR;
        return r;
    }
    struct gb_mpd_status_data candidate = *s;
    uint32_t bit = 0;
    uint64_t number;
    int r = 0;
    if (equal(key, "partition")) {
        bit = GB_MPD_PARTITION;
        if (!partition.length || value.length != partition.length ||
            memcmp(value.data, partition.data, partition.length))
            return -GB_EPROTO;
    } else if (equal(key, "state")) {
        bit = GB_MPD_STATE;
        if (equal(value, "play"))
            candidate.state = GB_MPD_PLAYING;
        else if (equal(value, "pause"))
            candidate.state = GB_MPD_PAUSED;
        else if (equal(value, "stop"))
            candidate.state = GB_MPD_STOPPED;
        else
            return -GB_EPROTO;
    } else if (equal(key, "playlist")) {
        bit = GB_MPD_QUEUE;
        r = gb_mpd_u64(value, &candidate.queue);
    } else if (equal(key, "playlistlength")) {
        bit = GB_MPD_QUEUE_LENGTH;
        r = gb_mpd_u64(value, &candidate.queue_length);
    } else if (equal(key, "songid")) {
        bit = GB_MPD_SONG_ID;
        r = gb_mpd_u64(value, &candidate.song_id);
    } else if (equal(key, "song")) {
        bit = GB_MPD_POSITION;
        r = gb_mpd_u64(value, &candidate.position);
    } else if (equal(key, "elapsed")) {
        bit = GB_MPD_ELAPSED;
        r = gb_mpd_seconds(value, &candidate.elapsed_ns);
        candidate.observed_ns = observed;
    } else if (equal(key, "duration")) {
        bit = GB_MPD_DURATION;
        r = gb_mpd_seconds(value, &candidate.duration_ns);
    } else if (equal(key, "volume")) {
        bit = GB_MPD_VOLUME;
        r = gb_mpd_u64(value, &number);
        if (!r && number > 100)
            r = -GB_ERANGE;
        if (!r)
            candidate.volume = (uint8_t)number;
    } else if (equal(key, "repeat") || equal(key, "random")) {
        bit = equal(key, "repeat") ? GB_MPD_REPEAT : GB_MPD_RANDOM;
        r = gb_mpd_u64(value, &number);
        if (!r && number > 1)
            r = -GB_ERANGE;
        if (!r) {
            if (bit == GB_MPD_REPEAT)
                candidate.repeat = number;
            else
                candidate.random = number;
        }
    } else if (equal(key, "single") || equal(key, "consume")) {
        bit = equal(key, "single") ? GB_MPD_SINGLE_MODE : GB_MPD_CONSUME;
        if (equal(value, "oneshot"))
            number = 2;
        else {
            r = gb_mpd_u64(value, &number);
            if (!r && number > 1)
                r = -GB_ERANGE;
        }
        if (!r) {
            if (bit == GB_MPD_SINGLE_MODE)
                candidate.single = (uint8_t)number;
            else
                candidate.consume = (uint8_t)number;
        }
    } else
        return 0; /* Unknown status fields do not change established semantics. */
    if (r)
        return r;
    if (s->present & bit)
        return -GB_EPROTO;
    candidate.present |= bit;
    *s = candidate;
    return 0;
}
int gb_mpd_status_pair(struct gb_mpd_status_data *s, struct gb_bytes key, struct gb_bytes value,
                       uint64_t observed, struct gb_bytes partition)
{
    if (!s)
        return -GB_EINVAL;
    if (s->parse_error)
        return s->parse_error;
    int r = status_pair(s, key, value, observed, partition);
    if (r)
        s->parse_error = r;
    return r;
}
void gb_mpd_status_init(struct gb_mpd_status_data *s, uint32_t limit)
{
    *s = (struct gb_mpd_status_data){.error.limit = limit};
}
void gb_mpd_status_reset(struct gb_mpd_status_data *s)
{
    struct gb_buffer error = s->error;
    error.length = 0;
    *s = (struct gb_mpd_status_data){.error = error};
}
void gb_mpd_status_destroy(struct gb_mpd_status_data *s)
{
    gb_buffer_free(&s->error);
    *s = (struct gb_mpd_status_data){};
}
int gb_mpd_status_finish(const struct gb_mpd_status_data *s)
{
    if (!s)
        return -GB_EINVAL;
    if (s->parse_error)
        return s->parse_error;
    constexpr uint32_t required =
        GB_MPD_STATE | GB_MPD_QUEUE | GB_MPD_QUEUE_LENGTH | GB_MPD_PARTITION;
    if ((s->present & required) != required ||
        ((s->present & GB_MPD_POSITION) && s->position >= s->queue_length) ||
        (!s->queue_length && (s->present & (GB_MPD_SONG_ID | GB_MPD_POSITION))))
        return -GB_EPROTO;
    return 0;
}
uint64_t gb_mpd_elapsed(const struct gb_mpd_status_data *s, uint64_t now)
{
    uint64_t value = s->elapsed_ns;
    if ((s->present & GB_MPD_ELAPSED) && s->state == GB_MPD_PLAYING && now > s->observed_ns)
        if (ckd_add(&value, value, now - s->observed_ns))
            value = UINT64_MAX;
    if ((s->present & GB_MPD_DURATION) && value > s->duration_ns)
        value = s->duration_ns;
    return value;
}
void gb_mpd_song_init(struct gb_mpd_song *s, uint32_t budget)
{
    *s = (struct gb_mpd_song){.budget = budget, .text.limit = budget};
}
void gb_mpd_song_reset(struct gb_mpd_song *s)
{
    s->text.length = s->count = s->invalid_utf8 = s->title = s->artist = s->album = s->file = 0;
    s->modified = 0;
    s->id = s->position = s->duration_ns = s->present = 0;
    s->parse_error = 0;
    s->uri = (struct gb_mpd_span){};
}
void gb_mpd_song_destroy(struct gb_mpd_song *s)
{
    if (s) {
        free(s->tags);
        gb_buffer_free(&s->text);
        *s = (struct gb_mpd_song){};
    }
}
struct gb_bytes gb_mpd_song_text(const struct gb_mpd_song *s, struct gb_mpd_span span)
{
    return (struct gb_bytes){span.length ? s->text.data + span.offset : nullptr, span.length};
}
struct gb_bytes gb_mpd_song_tag(const struct gb_mpd_song *s, uint32_t ordinal)
{
    return ordinal && ordinal <= s->count ? gb_mpd_song_text(s, s->tags[ordinal - 1].value)
                                          : (struct gb_bytes){};
}
static int reserve_pair(struct gb_mpd_song *s, uint32_t extra)
{
    uint32_t minimum_text;
    if (ckd_add(&minimum_text, s->text.length, extra) || minimum_text > s->budget)
        return -GB_EMSGSIZE;
    uint32_t capacity = s->capacity ? s->capacity : 16;
    if (s->count == capacity && ckd_mul(&capacity, capacity, 2))
        capacity = UINT32_MAX;
    uint32_t available = (s->budget - minimum_text) / sizeof(*s->tags);
    if (capacity > available)
        capacity = available;
    if (capacity <= s->count)
        return -GB_EMSGSIZE;
    uint32_t text_limit = s->budget - capacity * (uint32_t)sizeof(*s->tags);
    if (s->text.capacity > text_limit) {
        void *next = text_limit ? realloc(s->text.data, text_limit) : nullptr;
        if (text_limit && !next)
            return -GB_ENOMEM;
        if (!text_limit)
            free(s->text.data);
        s->text.data = next;
        s->text.capacity = text_limit;
    }
    if (capacity != s->capacity) {
        void *next = realloc(s->tags, (size_t)capacity * sizeof(*s->tags));
        if (!next)
            return -GB_ENOMEM;
        s->tags = next;
        s->capacity = capacity;
    }
    s->text.limit = text_limit;
    return gb_buffer_reserve(&s->text, minimum_text);
}
static bool aliases(struct gb_bytes input, const void *base, size_t size)
{
    if (!input.length || !size)
        return false;
    uintptr_t p = (uintptr_t)input.data, b = (uintptr_t)base;
    return p >= b ? p - b < size : b - p < input.length;
}
struct text_plan {
    const uint8_t *data;
    uint32_t input_length, length, invalid, prefix;
};
static int prepare_text(struct gb_bytes input, struct text_plan *out)
{
    *out = (struct text_plan){.data = input.data,
                              .input_length = input.length,
                              .length = input.length,
                              .prefix = gb_utf8_portable_prefix(input.data, input.length)};
    for (uint32_t i = out->prefix; i < input.length;) {
        if (gb_utf8_ascii16(input.data + i, input.length - i)) {
            i += 16;
            continue;
        }
        uint32_t n = gb_utf8_scalar(input.data + i, input.length - i);
        if (!n) {
            n = gb_utf8_invalid_subpart(input.data + i, input.length - i);
            if (ckd_add(&out->length, out->length, 3 - n))
                return -GB_EOVERFLOW;
            ++out->invalid;
        }
        i += n;
    }
    return 0;
}
static void copy_text(uint8_t *dest, const struct text_plan *plan)
{
    struct gb_bytes input = {plan->data, plan->input_length};
    if (!plan->invalid) {
        if (input.length)
            memcpy(dest, input.data, input.length);
    } else {
        if (plan->prefix) {
            memcpy(dest, input.data, plan->prefix);
            dest += plan->prefix;
        }
        for (uint32_t i = plan->prefix; i < input.length;) {
            uint32_t n = gb_utf8_portable_prefix(input.data + i, input.length - i);
            if (n) {
                memcpy(dest, input.data + i, n);
                dest += n;
                i += n;
            } else {
                memcpy(dest, "\xef\xbf\xbd", 3);
                dest += 3;
                i += gb_utf8_invalid_subpart(input.data + i, input.length - i);
            }
        }
    }
}
int gb_mpd_display_text(struct gb_buffer *out, struct gb_bytes input)
{
    if (!out || (input.length && !input.data) || aliases(input, out->data, out->capacity))
        return -GB_EINVAL;
    struct text_plan plan;
    int r = prepare_text(input, &plan);
    if (!r)
        r = gb_buffer_reserve(out, plan.length);
    if (r)
        return r;
    copy_text(out->data, &plan);
    out->length = plan.length;
    return 0;
}
static struct gb_mpd_span append_text(struct gb_mpd_song *s, const struct text_plan *plan)
{
    struct gb_mpd_span out = {s->text.length, plan->length};
    copy_text(s->text.data + s->text.length, plan);
    s->text.length += plan->length;
    s->invalid_utf8 += plan->invalid;
    return out;
}
static int song_pair(struct gb_mpd_song *s, struct gb_bytes key, struct gb_bytes value)
{
    if (!s || !key.data || !key.length || (value.length && !value.data) ||
        aliases(key, s->text.data, s->text.capacity) ||
        aliases(value, s->text.data, s->text.capacity) ||
        aliases(key, s->tags, (size_t)s->capacity * sizeof(*s->tags)) ||
        aliases(value, s->tags, (size_t)s->capacity * sizeof(*s->tags)))
        return -GB_EINVAL;
    uint8_t bit = 0;
    uint64_t number = 0;
    int r = 0;
    if (equal(key, "Id")) {
        bit = GB_MPD_META_ID;
        r = gb_mpd_u64(value, &number);
    } else if (equal(key, "Pos")) {
        bit = GB_MPD_META_POSITION;
        r = gb_mpd_u64(value, &number);
    } else if (equal(key, "duration")) {
        bit = GB_MPD_META_DURATION;
        r = gb_mpd_seconds(value, &number);
    } else if (equal(key, "file"))
        bit = GB_MPD_META_URI;
    if (bit == GB_MPD_META_URI && (!value.length || memchr(value.data, 0, value.length) ||
                                   memchr(value.data, '\n', value.length)))
        return -GB_EPROTO;
    if (r)
        return r;
    if (bit && (s->present & bit))
        return -GB_EPROTO;
    struct text_plan k, v;
    if ((r = prepare_text(key, &k)) || (r = prepare_text(value, &v)))
        return r;
    uint32_t extra;
    if (ckd_add(&extra, k.length, v.length) ||
        (bit == GB_MPD_META_URI && v.invalid && ckd_add(&extra, extra, value.length)))
        return -GB_EOVERFLOW;
    if ((r = reserve_pair(s, extra)))
        return r;
    struct gb_mpd_tag tag = {.key = append_text(s, &k), .value = append_text(s, &v)};
    if (bit == GB_MPD_META_URI) {
        s->uri = tag.value;
        if (v.invalid) {
            s->uri = (struct gb_mpd_span){s->text.length, value.length};
            if (value.length)
                memcpy(s->text.data + s->text.length, value.data, value.length);
            s->text.length += value.length;
        }
    }
    s->tags[s->count++] = tag;
    if (equal(key, "Title") && !s->title)
        s->title = s->count;
    if (equal(key, "Artist") && !s->artist)
        s->artist = s->count;
    if (equal(key, "Album") && !s->album)
        s->album = s->count;
    /* MPD emits an ASCII timestamp. A malformed display tag remains in the
     * loss-aware metadata but cannot supply a file revision. */
    if (!s->modified && !v.invalid && equal(key, "Last-Modified"))
        s->modified = s->count;
    if (bit == GB_MPD_META_URI)
        s->file = s->count;
    if (bit == GB_MPD_META_ID)
        s->id = number;
    if (bit == GB_MPD_META_POSITION)
        s->position = number;
    if (bit == GB_MPD_META_DURATION)
        s->duration_ns = number;
    s->present |= bit;
    return 0;
}
int gb_mpd_song_pair(struct gb_mpd_song *s, struct gb_bytes key, struct gb_bytes value)
{
    if (!s)
        return -GB_EINVAL;
    if (s->parse_error)
        return s->parse_error;
    int r = song_pair(s, key, value);
    if (r)
        s->parse_error = r;
    return r;
}
bool gb_mpd_song_equal(const struct gb_mpd_song *a, const struct gb_mpd_song *b)
{
    static_assert(sizeof(struct gb_mpd_tag) == 4 * sizeof(uint32_t));
    /* Tag boundaries distinguish equal concatenated bytes with different keys or values.
     * Numeric fields and first-tag indexes are derived while parsing this same sequence. */
    return a->count == b->count && a->invalid_utf8 == b->invalid_utf8 &&
           a->text.length == b->text.length &&
           (!a->count || !memcmp(a->tags, b->tags, (size_t)a->count * sizeof(*a->tags))) &&
           (!a->text.length || !memcmp(a->text.data, b->text.data, a->text.length));
}
bool gb_mpd_snapshot_coherent(const struct gb_mpd_status_data *a, const struct gb_mpd_song *song,
                              const struct gb_mpd_status_data *b)
{
    if (gb_mpd_song_finish(song) || gb_mpd_status_finish(a) || gb_mpd_status_finish(b) ||
        a->queue != b->queue || a->queue_length != b->queue_length ||
        ((a->present ^ b->present) & (GB_MPD_SONG_ID | GB_MPD_POSITION)) ||
        ((a->present & GB_MPD_SONG_ID) && a->song_id != b->song_id) ||
        ((a->present & GB_MPD_POSITION) && a->position != b->position))
        return false;
    if (!(b->present & GB_MPD_SONG_ID))
        return !song->count;
    if (!(song->present & GB_MPD_META_ID) || !(song->present & GB_MPD_META_URI) ||
        song->id != b->song_id)
        return false;
    return !(b->present & GB_MPD_POSITION) ||
           ((song->present & GB_MPD_META_POSITION) && song->position == b->position);
}
int gb_mpd_song_finish(const struct gb_mpd_song *song)
{
    if (!song)
        return -GB_EINVAL;
    if (song->parse_error)
        return song->parse_error;
    constexpr uint8_t required = GB_MPD_META_ID | GB_MPD_META_POSITION | GB_MPD_META_URI;
    return song->count && (song->present & required) != required ? -GB_EPROTO : 0;
}

static int reserve_arena_items(struct gb_buffer *text, void **items, uint32_t *capacity,
                               uint32_t count, uint32_t limit, uint32_t budget, size_t item_size,
                               uint32_t extra_text, bool need_item)
{
    uint32_t minimum_text;
    if (ckd_add(&minimum_text, text->length, extra_text) || minimum_text > budget)
        return -GB_EMSGSIZE;
    uint32_t cap = *capacity;
    if (need_item && count == cap) {
        if (!cap)
            cap = limit < 16 ? limit : 16;
        else if (ckd_mul(&cap, cap, 2))
            cap = limit;
        if (cap > limit)
            cap = limit;
        uint32_t avail = (uint32_t)((budget - minimum_text) / item_size);
        if (cap > avail)
            cap = avail;
        if (cap <= count)
            return -GB_EMSGSIZE;
    }
    uint32_t item_bytes = cap * (uint32_t)item_size;
    if (item_bytes > budget - minimum_text)
        return -GB_EMSGSIZE;
    uint32_t text_limit = budget - item_bytes;
    if (text->capacity > text_limit) {
        void *next = text_limit ? realloc(text->data, text_limit) : nullptr;
        if (text_limit && !next)
            return -GB_ENOMEM;
        if (!text_limit)
            free(text->data);
        text->data = next;
        text->capacity = text_limit;
    }
    if (cap != *capacity) {
        void *next = realloc(*items, (size_t)cap * item_size);
        if (!next)
            return -GB_ENOMEM;
        *items = next;
        *capacity = cap;
    }
    text->limit = text_limit;
    return gb_buffer_reserve(text, minimum_text);
}

struct gb_bytes gb_mpd_uri_basename(struct gb_bytes uri)
{
    if (!uri.length)
        return uri;
    uint32_t end = uri.length;
    while (end > 1 && uri.data[end - 1] == '/')
        --end;
    uint32_t start = end;
    while (start > 0 && uri.data[start - 1] != '/')
        --start;
    struct gb_bytes base = {uri.data + start, end - start};
    return base.length ? base : uri;
}

void gb_mpd_queue_init(struct gb_mpd_queue *q, uint32_t limit, uint32_t budget)
{
    *q = (struct gb_mpd_queue){.limit = limit, .budget = budget, .text.limit = budget};
}
void gb_mpd_queue_reset(struct gb_mpd_queue *q)
{
    q->text.length = q->count = q->fallback_bytes = 0;
    q->version = q->start = q->end = 0;
    q->active = false;
    q->parse_error = 0;
}
void gb_mpd_queue_destroy(struct gb_mpd_queue *q)
{
    if (q) {
        free(q->items);
        gb_buffer_free(&q->text);
        *q = (struct gb_mpd_queue){};
    }
}
struct gb_bytes gb_mpd_queue_text(const struct gb_mpd_queue *q, struct gb_mpd_span span)
{
    return (struct gb_bytes){span.length ? q->text.data + span.offset : nullptr, span.length};
}
static int finish_queue_item(struct gb_mpd_queue *q, uint32_t idx)
{
    constexpr uint8_t req = GB_MPD_META_ID | GB_MPD_META_POSITION | GB_MPD_META_URI;
    struct gb_mpd_queue_item *it = &q->items[idx];
    if ((it->present & req) != req || it->position == UINT64_MAX)
        return -GB_EPROTO;
    if (idx > 0 && it->position <= q->items[idx - 1].position)
        return -GB_EPROTO;
    if (!it->title.length) {
        struct gb_bytes title = gb_mpd_uri_basename(gb_mpd_queue_text(q, it->uri));
        it->title = (struct gb_mpd_span){(uint32_t)(title.data - q->text.data), title.length};
        /* Each prepared fallback aliases its own nonempty URI exactly once. */
        q->fallback_bytes += title.length;
    }
    return 0;
}
static int queue_pair_impl(struct gb_mpd_queue *q, struct gb_bytes key, struct gb_bytes value)
{
    if (!q || !key.data || !key.length || (value.length && !value.data) ||
        aliases(key, q->text.data, q->text.capacity) ||
        aliases(value, q->text.data, q->text.capacity) ||
        aliases(key, q->items, (size_t)q->capacity * sizeof(*q->items)) ||
        aliases(value, q->items, (size_t)q->capacity * sizeof(*q->items)))
        return -GB_EINVAL;
    if (equal(key, "file")) {
        if (!value.length || memchr(value.data, 0, value.length) ||
            memchr(value.data, '\n', value.length))
            return -GB_EPROTO;
        if (q->active) {
            int r = finish_queue_item(q, q->count - 1);
            if (r)
                return r;
        }
        if (q->count >= q->limit)
            return -GB_EMSGSIZE;
        struct text_plan v;
        int r = prepare_text(value, &v);
        if (!r)
            r = reserve_arena_items(&q->text, (void **)&q->items, &q->capacity, q->count, q->limit,
                                    q->budget, sizeof(*q->items), v.length, true);
        if (r)
            return r;
        struct gb_mpd_span span = {q->text.length, v.length};
        copy_text(q->text.data + q->text.length, &v);
        q->text.length += v.length;
        q->items[q->count++] = (struct gb_mpd_queue_item){.uri = span, .present = GB_MPD_META_URI};
        q->active = true;
        return 0;
    }
    if (!q->active)
        return -GB_EPROTO;
    struct gb_mpd_queue_item *it = &q->items[q->count - 1];
    if (equal(key, "Id")) {
        if (it->present & GB_MPD_META_ID)
            return -GB_EPROTO;
        int r = gb_mpd_u64(value, &it->song_id);
        if (!r)
            it->present |= GB_MPD_META_ID;
        return r;
    }
    if (equal(key, "Pos")) {
        if (it->present & GB_MPD_META_POSITION)
            return -GB_EPROTO;
        int r = gb_mpd_u64(value, &it->position);
        if (!r)
            it->present |= GB_MPD_META_POSITION;
        return r;
    }
    if (equal(key, "duration")) {
        if (it->present & GB_MPD_META_DURATION)
            return -GB_EPROTO;
        int r = gb_mpd_seconds(value, &it->duration_ns);
        if (!r)
            it->present |= GB_MPD_META_DURATION;
        return r;
    }
    uint8_t tag_bit = equal(key, "Title")    ? GB_MPD_QUEUE_TITLE
                      : equal(key, "Artist") ? GB_MPD_QUEUE_ARTIST
                      : equal(key, "Album")  ? GB_MPD_QUEUE_ALBUM
                                             : 0;
    if (!tag_bit || (it->present & tag_bit))
        return 0;
    struct text_plan v;
    int r = prepare_text(value, &v);
    if (!r)
        r = reserve_arena_items(&q->text, (void **)&q->items, &q->capacity, q->count, q->limit,
                                q->budget, sizeof(*q->items), v.length, false);
    if (r)
        return r;
    struct gb_mpd_span span = {q->text.length, v.length};
    copy_text(q->text.data + q->text.length, &v);
    q->text.length += v.length;
    it = &q->items[q->count - 1];
    if (tag_bit == GB_MPD_QUEUE_TITLE) {
        if (span.length) {
            q->fallback_bytes -= it->title.length;
            it->title = span;
        }
    } else if (tag_bit == GB_MPD_QUEUE_ARTIST)
        it->artist = span;
    else
        it->album = span;
    it->present |= tag_bit;
    return 0;
}
int gb_mpd_queue_pair(struct gb_mpd_queue *q, struct gb_bytes key, struct gb_bytes value)
{
    if (!q)
        return -GB_EINVAL;
    if (q->parse_error)
        return q->parse_error;
    int r = queue_pair_impl(q, key, value);
    if (r)
        q->parse_error = r;
    return r;
}
int gb_mpd_queue_finish(struct gb_mpd_queue *q)
{
    if (!q)
        return -GB_EINVAL;
    if (q->parse_error)
        return q->parse_error;
    return q->count ? finish_queue_item(q, q->count - 1) : 0;
}

void gb_mpd_outputs_init(struct gb_mpd_outputs *o, uint32_t limit, uint32_t budget)
{
    *o = (struct gb_mpd_outputs){.limit = limit, .budget = budget, .text.limit = budget};
}
void gb_mpd_outputs_reset(struct gb_mpd_outputs *o)
{
    o->text.length = o->count = 0;
    o->active = false;
    o->parse_error = 0;
}
void gb_mpd_outputs_destroy(struct gb_mpd_outputs *o)
{
    if (o) {
        free(o->items);
        gb_buffer_free(&o->text);
        *o = (struct gb_mpd_outputs){};
    }
}
struct gb_bytes gb_mpd_outputs_text(const struct gb_mpd_outputs *o, struct gb_mpd_span span)
{
    return (struct gb_bytes){span.length ? o->text.data + span.offset : nullptr, span.length};
}
static int check_output_item(const struct gb_mpd_outputs *o, uint32_t idx)
{
    constexpr uint8_t req = GB_MPD_OUT_ID | GB_MPD_OUT_NAME | GB_MPD_OUT_ENABLED;
    return (o->items[idx].present & req) == req ? 0 : -GB_EPROTO;
}
static int outputs_pair_impl(struct gb_mpd_outputs *o, struct gb_bytes key, struct gb_bytes value)
{
    if (!o || !key.data || !key.length || (value.length && !value.data) ||
        aliases(key, o->text.data, o->text.capacity) ||
        aliases(value, o->text.data, o->text.capacity) ||
        aliases(key, o->items, (size_t)o->capacity * sizeof(*o->items)) ||
        aliases(value, o->items, (size_t)o->capacity * sizeof(*o->items)))
        return -GB_EINVAL;
    if (equal(key, "outputid")) {
        if (o->active) {
            int r = check_output_item(o, o->count - 1);
            if (r)
                return r;
        }
        if (o->count >= o->limit)
            return -GB_EMSGSIZE;
        uint64_t id = 0;
        int r = gb_mpd_u64(value, &id);
        if (!r && id > UINT32_MAX)
            r = -GB_ERANGE;
        if (!r)
            r = reserve_arena_items(&o->text, (void **)&o->items, &o->capacity, o->count, o->limit,
                                    o->budget, sizeof(*o->items), 0, true);
        if (r)
            return r;
        o->items[o->count++] = (struct gb_mpd_output_item){.id = id, .present = GB_MPD_OUT_ID};
        o->active = true;
        return 0;
    }
    if (!o->active)
        return -GB_EPROTO;
    struct gb_mpd_output_item *it = &o->items[o->count - 1];
    if (equal(key, "outputenabled")) {
        if (it->present & GB_MPD_OUT_ENABLED)
            return -GB_EPROTO;
        uint64_t en = 0;
        int r = gb_mpd_u64(value, &en);
        if (!r && en > 1)
            r = -GB_ERANGE;
        if (!r) {
            it->enabled = en != 0;
            it->present |= GB_MPD_OUT_ENABLED;
        }
        return r;
    }
    uint8_t bit = equal(key, "outputname") ? GB_MPD_OUT_NAME
                  : equal(key, "plugin")   ? GB_MPD_OUT_PLUGIN
                                           : 0;
    if (!bit)
        return 0;
    if (it->present & bit)
        return -GB_EPROTO;
    struct text_plan v;
    int r = prepare_text(value, &v);
    if (!r)
        r = reserve_arena_items(&o->text, (void **)&o->items, &o->capacity, o->count, o->limit,
                                o->budget, sizeof(*o->items), v.length, false);
    if (r)
        return r;
    struct gb_mpd_span span = {o->text.length, v.length};
    copy_text(o->text.data + o->text.length, &v);
    o->text.length += v.length;
    it = &o->items[o->count - 1];
    if (bit == GB_MPD_OUT_NAME)
        it->name = span;
    else
        it->plugin = span;
    it->present |= bit;
    return 0;
}
int gb_mpd_outputs_pair(struct gb_mpd_outputs *o, struct gb_bytes key, struct gb_bytes value)
{
    if (!o)
        return -GB_EINVAL;
    if (o->parse_error)
        return o->parse_error;
    int r = outputs_pair_impl(o, key, value);
    if (r)
        o->parse_error = r;
    return r;
}
int gb_mpd_outputs_finish(struct gb_mpd_outputs *o)
{
    if (!o)
        return -GB_EINVAL;
    if (o->parse_error)
        return o->parse_error;
    if (o->count) {
        int r = check_output_item(o, o->count - 1);
        if (r)
            return o->parse_error = r;
        for (uint32_t i = 1; i < o->count; ++i) {
            struct gb_mpd_output_item cur = o->items[i];
            uint32_t j = i;
            while (j > 0 && o->items[j - 1].id > cur.id) {
                o->items[j] = o->items[j - 1];
                --j;
            }
            o->items[j] = cur;
        }
        for (uint32_t i = 1; i < o->count; ++i)
            if (o->items[i].id == o->items[i - 1].id)
                return o->parse_error = -GB_EPROTO;
    }
    return 0;
}
