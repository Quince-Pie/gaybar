#ifndef GAYBAR_PROVIDERS_MPD_DATA_H
#define GAYBAR_PROVIDERS_MPD_DATA_H
#include "protocol/mpd.h"

enum gb_mpd_playback : uint8_t { GB_MPD_STOPPED, GB_MPD_PLAYING, GB_MPD_PAUSED };
enum gb_mpd_status_field : uint32_t {
    GB_MPD_STATE = 1u << 0,
    GB_MPD_QUEUE = 1u << 1,
    GB_MPD_QUEUE_LENGTH = 1u << 2,
    GB_MPD_SONG_ID = 1u << 3,
    GB_MPD_POSITION = 1u << 4,
    GB_MPD_ELAPSED = 1u << 5,
    GB_MPD_DURATION = 1u << 6,
    GB_MPD_VOLUME = 1u << 7,
    GB_MPD_REPEAT = 1u << 8,
    GB_MPD_RANDOM = 1u << 9,
    GB_MPD_SINGLE_MODE = 1u << 10,
    GB_MPD_CONSUME = 1u << 11,
    GB_MPD_PARTITION = 1u << 12,
    GB_MPD_PLAYER_ERROR = 1u << 13
};
struct gb_mpd_status_data {
    struct gb_buffer error;
    uint64_t queue, queue_length, song_id, position, elapsed_ns, duration_ns, observed_ns;
    uint32_t present;
    int parse_error;
    uint8_t volume, single, consume;
    enum gb_mpd_playback state;
    bool repeat, random;
};
void gb_mpd_status_init(struct gb_mpd_status_data *status, uint32_t text_limit);
void gb_mpd_status_reset(struct gb_mpd_status_data *status);
void gb_mpd_status_destroy(struct gb_mpd_status_data *status);
/* External, non-aliasing input; replaces the complete output with repaired UTF-8. */
int gb_mpd_display_text(struct gb_buffer *output, struct gb_bytes input);
struct gb_mpd_span {
    uint32_t offset, length;
};
struct gb_mpd_tag {
    struct gb_mpd_span key, value;
};
struct gb_mpd_song {
    struct gb_buffer text;
    struct gb_mpd_tag *tags;
    uint32_t count, capacity, budget, invalid_utf8;
    uint32_t title, artist, album, file, modified; /* Ordinal plus one; zero is absent. */
    uint64_t id, position, duration_ns;
    struct gb_mpd_span uri; /* Original bytes; request identity is never UTF-8 repaired. */
    uint8_t present;
    int parse_error;
};
enum : uint8_t {
    GB_MPD_META_ID = 1,
    GB_MPD_META_POSITION = 2,
    GB_MPD_META_DURATION = 4,
    GB_MPD_META_URI = 8
};
/* Compare the complete ordered wire identities and repaired display text. */
bool gb_mpd_song_equal(const struct gb_mpd_song *a, const struct gb_mpd_song *b);
void gb_mpd_song_init(struct gb_mpd_song *song, uint32_t budget);
void gb_mpd_song_reset(struct gb_mpd_song *song);
void gb_mpd_song_destroy(struct gb_mpd_song *song);
/* Input spans are borrowed, external to this song's storage. One response owns
 * all fields, including repeated/unknown tags, in arrival order. Partial failure
 * invalidates that candidate, never a separately retained committed song. */
int gb_mpd_song_pair(struct gb_mpd_song *song, struct gb_bytes key, struct gb_bytes value);
int gb_mpd_song_finish(const struct gb_mpd_song *song);
struct gb_bytes gb_mpd_song_text(const struct gb_mpd_song *song, struct gb_mpd_span span);
struct gb_bytes gb_mpd_song_tag(const struct gb_mpd_song *song, uint32_t ordinal);
int gb_mpd_status_pair(struct gb_mpd_status_data *status, struct gb_bytes key,
                       struct gb_bytes value, uint64_t observed_ns, struct gb_bytes partition);
int gb_mpd_status_finish(const struct gb_mpd_status_data *status);
bool gb_mpd_snapshot_coherent(const struct gb_mpd_status_data *first,
                              const struct gb_mpd_song *song,
                              const struct gb_mpd_status_data *last);
/* Decimal seconds, exactly representable as u64 nanoseconds. No float roundoff,
 * sign, exponent, deprecated integer Time field, or precision truncation. */
int gb_mpd_seconds(struct gb_bytes value, uint64_t *nanoseconds);
uint64_t gb_mpd_elapsed(const struct gb_mpd_status_data *status, uint64_t now);

enum : uint8_t {
    GB_MPD_QUEUE_TITLE = 1u << 4,
    GB_MPD_QUEUE_ARTIST = 1u << 5,
    GB_MPD_QUEUE_ALBUM = 1u << 6
};
struct gb_mpd_queue_item {
    uint64_t song_id, position, duration_ns;
    struct gb_mpd_span uri, title, artist, album;
    uint8_t present;
};
struct gb_mpd_queue {
    struct gb_buffer text;
    struct gb_mpd_queue_item *items;
    uint32_t count, capacity, limit, budget, fallback_bytes;
    uint64_t version, start, end;
    bool active;
    int parse_error;
};
struct gb_bytes gb_mpd_uri_basename(struct gb_bytes uri);
void gb_mpd_queue_init(struct gb_mpd_queue *queue, uint32_t limit, uint32_t budget);
void gb_mpd_queue_reset(struct gb_mpd_queue *queue);
void gb_mpd_queue_destroy(struct gb_mpd_queue *queue);
int gb_mpd_queue_pair(struct gb_mpd_queue *queue, struct gb_bytes key, struct gb_bytes value);
int gb_mpd_queue_finish(struct gb_mpd_queue *queue);
struct gb_bytes gb_mpd_queue_text(const struct gb_mpd_queue *queue, struct gb_mpd_span span);

enum : uint8_t {
    GB_MPD_OUT_ID = 1u << 0,
    GB_MPD_OUT_NAME = 1u << 1,
    GB_MPD_OUT_ENABLED = 1u << 2,
    GB_MPD_OUT_PLUGIN = 1u << 3
};
struct gb_mpd_output_item {
    uint64_t id;
    struct gb_mpd_span name, plugin;
    uint8_t present;
    bool enabled;
};
struct gb_mpd_outputs {
    struct gb_buffer text;
    struct gb_mpd_output_item *items;
    uint32_t count, capacity, limit, budget;
    bool active;
    int parse_error;
};
void gb_mpd_outputs_init(struct gb_mpd_outputs *outputs, uint32_t limit, uint32_t budget);
void gb_mpd_outputs_reset(struct gb_mpd_outputs *outputs);
void gb_mpd_outputs_destroy(struct gb_mpd_outputs *outputs);
int gb_mpd_outputs_pair(struct gb_mpd_outputs *outputs, struct gb_bytes key, struct gb_bytes value);
int gb_mpd_outputs_finish(struct gb_mpd_outputs *outputs);
struct gb_bytes gb_mpd_outputs_text(const struct gb_mpd_outputs *outputs, struct gb_mpd_span span);
#endif
