#ifndef GAYBAR_KEYBOARD_SEAT_H
#define GAYBAR_KEYBOARD_SEAT_H
#include "limits.h"
#include "system/epoch.h"
#include "wayland/pointer.h"
struct gb_reactor;
struct gb_keyboards;
struct gb_keyboard_change {
    struct gb_keyboard_limits limits;
    size_t worker_bytes;
    bool new_worker_policy, changed;
};
int gb_keyboards_prepare_limits(const struct gb_keyboards *keys,
                                const struct gb_keyboard_limits *limits,
                                struct gb_keyboard_change *change);
void gb_keyboards_commit_limits(struct gb_keyboards *keys, const struct gb_keyboard_change *change);
struct gb_key_device;
struct gb_key_event {
    struct gb_pointer_snapshot snapshot;
    uint64_t surface, seat, received_ns;
    uint32_t code, state, time_ms, serial;
    bool synthetic, text_commit;
};
typedef int (*gb_key_delivery)(void *owner, const struct gb_key_event *event,
                               const struct gb_key_result *result);
/* A positive delivery accepts the event. A positive refresh establishes that
 * the original binding still owns repeats and supplies the current snapshot. */
typedef int (*gb_key_refresh)(void *owner, const struct gb_key_event *original,
                              struct gb_pointer_snapshot *current);
int gb_keyboards_create(struct gb_keyboards **out, struct gb_reactor *reactor,
                        struct gb_epoch_allocator *epochs, const char *executable,
                        const struct gb_keyboard_limits *limits, gb_key_delivery deliver,
                        void *owner);
int gb_key_device_create(struct gb_keyboards *keys, uint64_t seat, gb_key_refresh refresh,
                         void *owner, struct gb_key_device **out);
/* The keymap descriptor is consumed, including on rejection. A negative fd
 * revokes the old layout. Focus zero, replacement and removal revoke repeats. */
void gb_key_device_map(struct gb_key_device *device, int fd, uint32_t extent);
void gb_key_device_focus(struct gb_key_device *device, uint64_t surface);
void gb_key_device_modifiers(struct gb_key_device *device, uint32_t depressed, uint32_t latched,
                             uint32_t locked, uint32_t group);
void gb_key_device_repeat(struct gb_key_device *device, int32_t rate, int32_t delay_ms);
int gb_key_device_event(struct gb_key_device *device, const struct gb_pointer_snapshot *snapshot,
                        uint32_t code, uint32_t state, uint32_t time_ms, uint32_t serial,
                        uint64_t now);
void gb_key_device_remove(struct gb_key_device **device);
/* A done group was accepted for this exact immutable target. Its text is
 * copied and ordered between physical inputs on the same seat. It needs no
 * keymap or physical-keyboard focus. */
int gb_key_device_text(struct gb_key_device *device, const struct gb_pointer_snapshot *snapshot,
                       uint64_t surface, struct gb_bytes text, uint64_t received_ns);
int gb_keyboards_progress(struct gb_keyboards *keys, uint32_t steps);
uint64_t gb_keyboards_deadline(const struct gb_keyboards *keys, uint64_t limit);
bool gb_keyboards_empty(const struct gb_keyboards *keys);
uint64_t gb_keyboards_space_revision(const struct gb_keyboards *keys);
int gb_keyboards_destroy(struct gb_keyboards **keys);
#endif
