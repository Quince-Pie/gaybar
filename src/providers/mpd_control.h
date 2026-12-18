#ifndef GAYBAR_PROVIDERS_MPD_CONTROL_H
#define GAYBAR_PROVIDERS_MPD_CONTROL_H
#include "protocol/action.h"
#include "protocol/mpd.h"

enum gb_mpd_control_kind : uint8_t {
    GB_MPD_PAUSE,
    GB_MPD_RESUME,
    GB_MPD_TOGGLE,
    GB_MPD_STOP,
    GB_MPD_NEXT,
    GB_MPD_PREVIOUS,
    GB_MPD_PLAY_ID,
    GB_MPD_SEEK_ID,
    GB_MPD_DELETE_ID,
    GB_MPD_SET_VOLUME,
    GB_MPD_SET_REPEAT,
    GB_MPD_SET_RANDOM,
    GB_MPD_SET_SINGLE,
    GB_MPD_SET_CONSUME,
    GB_MPD_ENABLE_OUTPUT,
    GB_MPD_DISABLE_OUTPUT,
    GB_MPD_TOGGLE_OUTPUT,
    GB_MPD_RECONNECT,
    GB_MPD_VOLUME_DELTA,
    GB_MPD_SEEK_DELTA,
    GB_MPD_VOLUME_SCROLL,
    GB_MPD_CONTROL_COUNT
};
/* Prepared scalar intent. No strings or borrowed argument image survive parsing.
 * Session/connection identify the observed endpoint and command stream; song ID
 * is required only for operations whose protocol semantics target a song.
 * Parsing establishes song_connection == connection before discarding that
 * duplicate provenance field. Later consumers use the canonical connection. */
struct gb_mpd_control {
    uint64_t session, connection, song_id, value;
    union {
        int64_t delta;
        double scroll_delta;
    };
    enum gb_mpd_control_kind kind;
};
struct gb_bytes gb_mpd_decimal(uint8_t bytes[32], uint64_t value);
int gb_mpd_control_parse(const struct gb_action *action, struct gb_mpd_control *control);
struct gb_bytes gb_mpd_control_command(enum gb_mpd_control_kind kind);
bool gb_mpd_control_has_song(enum gb_mpd_control_kind kind);
bool gb_mpd_control_has_output(enum gb_mpd_control_kind kind);
bool gb_mpd_control_coalesces(const struct gb_mpd_control *older,
                              const struct gb_mpd_control *newer);
void gb_mpd_control_merge(struct gb_mpd_control *older, const struct gb_mpd_control *newer);
/* Appends one complete command, using exact decimal nanoseconds for seek.
 * Input/control does not overlap output. Reconnect/deltas have no raw wire command. */
int gb_mpd_control_encode(struct gb_buffer *output, const struct gb_mpd_control *control);
#endif
