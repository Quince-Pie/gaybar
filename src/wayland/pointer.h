#ifndef GAYBAR_WAYLAND_POINTER_H
#define GAYBAR_WAYLAND_POINTER_H
#include "scene/text_target.h"
#include <stddef.h>
#include <stdint.h>

struct gb_shell;
struct gb_surface;
struct gb_pointer_frame;
enum gb_pointer_kind : uint8_t {
    GB_POINTER_ENTER,
    GB_POINTER_LEAVE,
    GB_POINTER_MOTION,
    GB_POINTER_WARP,
    GB_POINTER_BUTTON,
    GB_POINTER_AXIS,
    GB_POINTER_AXIS_STOP,
    GB_POINTER_VALUE120,
    GB_POINTER_CANCEL
};
enum gb_cursor_shape : uint32_t {
    GB_CURSOR_SHAPE_DEFAULT = 1,
    GB_CURSOR_SHAPE_POINTER = 4,
    GB_CURSOR_SHAPE_TEXT = 9
};
/* Coordinates and continuous axis values preserve Wayland's signed 24.8
 * representation. Button codes are Linux input codes; time_ms has the protocol's
 * unspecified base and may wrap. Direction 2 means not supplied. */
struct gb_pointer_event {
    enum gb_pointer_kind kind;
    uint8_t direction;
    uint16_t reserved;
    uint32_t serial, time_ms, code;
    int32_t x, y, value;
};
static_assert(sizeof(struct gb_pointer_event) == 28);
/* An origin pins the semantic snapshot at event receipt, even if rendering
 * commits another frame before wl_pointer.frame completes the input group.
 * Source callbacks return a borrowed snapshot; the input producer acquires it
 * only when it adds a distinct origin. All operations use the native owner
 * thread. Snapshot lifetime must be independent of the surface/source object. */
struct gb_pointer_snapshot {
    void *owner;
    void (*acquire)(void *owner);
    void (*release)(void *owner);
};
struct gb_pointer_origin {
    uint64_t surface, focus;
    struct gb_pointer_snapshot snapshot;
};
struct gb_pointer_source {
    void *owner;
    /* Return zero or a negative errno. An empty snapshot has all fields zero. */
    int (*capture)(void *owner, uint64_t content, uint64_t geometry,
                   struct gb_pointer_snapshot *snapshot);
    bool (*same_key_target)(void *previous, void *current, uint32_t keycode);
    struct gb_text_target (*text_target)(void *snapshot);
};
enum : uint32_t { GB_AXIS_SOURCE_TOUCH = 0xfffffffeu };
struct gb_pointer_frame_info {
    uint64_t sequence, seat, device, received_ns, completed_ns, events, origins;
    uint32_t axis_source;
};
struct gb_seat_info {
    uint64_t identity, device;
    const char *name;
    uint32_t capabilities;
    bool active;
};
struct gb_pointer_stats {
    size_t retained_bytes, budget;
    uint64_t frame_allocations, buffer_growths;
};
int gb_shell_pointer_stats(const struct gb_shell *shell, struct gb_pointer_stats *stats);
/* wl_seat/wl_pointer v11 only, including the distinct warp event. Cursor shape
 * manager v2 supplies cursors;
 * no legacy cursor-image or axis_discrete path. budget charges input metadata,
 * active/queued/externally retained frames and retained capacities, excluding
 * semantic snapshot owners and allocator internals. */
int gb_shell_pointer_start(struct gb_shell *shell, size_t budget);
uint64_t gb_shell_seat_revision(const struct gb_shell *shell);
int gb_shell_seats(struct gb_shell *shell, struct gb_seat_info *seats, uint32_t capacity,
                   uint32_t *count);
/* Source callback is a non-reentrant read-only capture, not an input handler.
 * Snapshot acquire/release callbacks only manage their owner lifetime and must
 * not reenter input/shell operations.
 * Call outside Wayland dispatch. Null removes the source for future events. */
int gb_surface_pointer_source(struct gb_surface *surface, const struct gb_pointer_source *source);
uint64_t gb_surface_identity(const struct gb_surface *surface);
/* Returns one owned complete frame (1), empty (0), or error. Adjacent motions
 * within one frame and semantic origin coalesce to their final position/time;
 * buttons, axes, warps and origin changes are ordering boundaries. A malformed or
 * over-budget group never publishes a partial frame. Earlier complete frames
 * remain available. Stop cancels undelivered input. Frames can outlive shell
 * destruction while retaining their semantic origins. */
int gb_shell_pointer_next(struct gb_shell *shell, struct gb_pointer_frame **frame);
bool gb_shell_pointer_owns_frame(const struct gb_shell *shell,
                                 const struct gb_pointer_frame *frame);
/* The origin is the opaque origin_index supplied by iteration, not an ordinal.
 * It binds cursor authority to an exact seat/device/focus. */
int gb_shell_pointer_cursor(struct gb_shell *shell, const struct gb_pointer_frame *frame,
                            uint64_t origin, uint32_t shape);
void gb_pointer_frame_acquire(struct gb_pointer_frame *frame);
void gb_pointer_frame_release(struct gb_pointer_frame *frame);
struct gb_pointer_frame_info gb_pointer_frame_info(const struct gb_pointer_frame *frame);
struct gb_pointer_cursor {
    uint64_t record, origin;
    uint8_t part;
};
struct gb_pointer_item {
    const struct gb_pointer_event *event;
    const struct gb_pointer_origin *origin;
    uint64_t origin_index;
    uint64_t event_index;
    int32_t screen_x, screen_y;
    bool screen_position;
};
struct gb_button_activation;
typedef void (*gb_activation_delivery)(void *owner, int error, const char *token);
/* Both indices come from one real button record. Delivery borrows token only
 * inside the callback. Cancelling detaches the observer immediately. */
int gb_shell_button_activation(struct gb_shell *shell, const struct gb_pointer_frame *frame,
                               uint64_t origin, uint64_t event, gb_activation_delivery done,
                               void *owner, struct gb_button_activation **out);
void gb_button_activation_cancel(struct gb_button_activation **request);
void gb_pointer_frame_begin(struct gb_pointer_cursor *cursor);
int gb_pointer_frame_next(const struct gb_pointer_frame *frame, struct gb_pointer_cursor *cursor,
                          struct gb_pointer_item *item);
const struct gb_pointer_origin *gb_pointer_frame_origin(const struct gb_pointer_frame *frame,
                                                        uint64_t index);
#endif
