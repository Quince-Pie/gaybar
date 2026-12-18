#include "../src/app/graphics.c"
#include "gpu/capture.h"
#include "gpu/feedback.h"
#include "gpu/protocol.h"
#include "gpu/reply.h"
#include "support.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* ---- 1. GPU device loss & bad-fence identity isolation ------------------- */
struct id_observation {
    unsigned wakes, invalidations, displayed;
    int error;
};
static void id_wake(void *owner, bool space)
{
    (void)space;
    ++((struct id_observation *)owner)->wakes;
}
static void id_invalid(void *owner, bool displayed, int error)
{
    struct id_observation *o = owner;
    ++o->invalidations;
    o->displayed += displayed;
    o->error = error;
}
static void test_gpu_identities(void)
{
    struct gb_graphics g = {};
    struct id_observation oa = {}, ob = {};
    struct gb_graphics_view a = {.g = &g,
                                 .active = 2,
                                 .ctx = &oa,
                                 .wake = id_wake,
                                 .lost = id_invalid,
                                 .displayed_point = 20,
                                 .displayed_device = {7, 2}};
    struct gb_graphics_view b = {.g = &g,
                                 .active = 1,
                                 .ctx = &ob,
                                 .wake = id_wake,
                                 .lost = id_invalid,
                                 .displayed_point = 30,
                                 .displayed_device = {9, 1}};
    struct gb_graphics_slot
        old = {.v = &a, .id = 10, .last = 10, .info = {.renderer = 7, .device_epoch = 1}},
        current = {.v = &a, .id = 11, .last = 20, .info = {.renderer = 7, .device_epoch = 2}},
        peer = {.v = &b, .id = 12, .last = 30, .info = {.renderer = 9, .device_epoch = 1}};
    g.views = &a;
    a.next = &b;
    a.slots = &old;
    old.next = &current;
    b.slots = &peer;
    CHECK(!gb_graphics_device_lost(&g, 7, 1) && old.retire && old.lost && !current.retire &&
          !peer.retire && oa.wakes == 1 && !oa.invalidations && !ob.wakes && !ob.invalidations &&
          a.displayed_point == 20 && a.active == 1);
    CHECK(!gb_graphics_device_lost(&g, 7, 1) && oa.wakes == 1 && g.loss_count == 1 &&
          gb_graphics_device_lost(&g, 0, 1) == -EPROTO &&
          gb_graphics_device_lost(&g, 7, 0) == -EPROTO);
    CHECK(gb_graphics_bad_fence(&current, 11, 20, -EIO) == -EPROTO);
    current.rendering = true;
    CHECK(gb_graphics_bad_fence(&current, 10, 20, -EIO) == -EPROTO &&
          gb_graphics_bad_fence(&current, 11, 10, -EIO) == -EPROTO && !current.retire &&
          !gb_graphics_bad_fence(&current, 11, 20, -EIO) && current.bad_fence && !current.lost &&
          oa.invalidations == 1 && oa.displayed == 1 && oa.error == -EIO && !a.displayed_point);
    CHECK(!gb_graphics_device_lost(&g, 9, 1) && peer.retire && peer.lost && ob.invalidations == 1 &&
          ob.displayed == 1 && ob.error == -EOWNERDEAD && oa.invalidations == 1 &&
          g.loss_count == 2);
    free(g.losses);
    puts("GPU identities: old incarnation, same-number peer, duplicate loss and exact displayed "
         "fence point passed");
}

/* ---- 2. Graphite GPU buffer-credit pacing & syncobj release wakeups ------ */
static const struct gb_gpu_capture *mock_capture;
static bool mock_import_writable;

const struct gb_gpu_capture *__wrap_gb_dmabuf_view_feedback(const struct gb_dmabuf_view *view);
const struct gb_gpu_capture *__wrap_gb_dmabuf_view_feedback(const struct gb_dmabuf_view *view)
{
    return view ? mock_capture : nullptr;
}
bool __wrap_gb_dmabuf_import_writable(const struct gb_dmabuf_import *image);
bool __wrap_gb_dmabuf_import_writable(const struct gb_dmabuf_import *image)
{
    return image && mock_import_writable;
}

struct pace_observation {
    unsigned wakes, space_wakes;
};
static void pace_wake(void *owner, bool space)
{
    struct pace_observation *o = owner;
    ++o->wakes;
    o->space_wakes += space;
}
static void pace_lost(void *owner, bool displayed, int error)
{
    (void)owner;
    (void)displayed;
    (void)error;
}
static void test_gpu_pacing(void)
{
    struct gb_gpu_capture_pool *pool = nullptr;
    CHECK(!gb_gpu_capture_pool_create(&pool, 65536));
    struct gb_gpu_capture *capture = nullptr;
    CHECK(!gb_gpu_capture_create(&capture, pool, 4096));
    mock_capture = capture;
    mock_import_writable = false;
    struct gb_dmabuf_view *dmabuf = (struct gb_dmabuf_view *)&mock_capture;
    struct gb_dmabuf_import *import_handle = (struct gb_dmabuf_import *)&mock_import_writable;
    struct gb_graphics g = {.limit = 1u << 24, .max_slots = 2};
    struct pace_observation obs = {};
    struct gb_graphics_view v = {
        .g = &g, .view = dmabuf, .ctx = &obs, .wake = pace_wake, .lost = pace_lost};
    struct gb_frame frame = {.geometry = 1, .pixel_width = 320, .pixel_height = 48};

    CHECK(!gb_graphics_writable(&v, &frame));
    int table_fd = memfd_create("gpu-pacing-table", MFD_CLOEXEC);
    CHECK(table_fd >= 0 && !ftruncate(table_fd, 16));
    gb_gpu_capture_table(capture, table_fd, 16);
    dev_t dev = makedev(226, 128);
    uint16_t index = 0;
    gb_gpu_capture_event(capture, GB_GPU_DEVICE_EVENT, &dev, sizeof(dev));
    gb_gpu_capture_event(capture, GB_GPU_INDICES_EVENT, &index, sizeof(index));
    gb_gpu_capture_event(capture, GB_GPU_TRANCHE_EVENT, nullptr, 0);
    gb_gpu_capture_done(capture);
    uint64_t gen = gb_graphics_generation(&v);
    CHECK(gen == 1 && !gb_gpu_capture_error(capture) && !gb_graphics_writable(&v, &frame));

    v.uploaded = gen;
    v.revision = 1;
    CHECK(gb_graphics_writable(&v, &frame));

    struct gb_graphics_slot first = {.v = &v,
                                     .id = 1,
                                     .image = import_handle,
                                     .width = 320,
                                     .height = 48,
                                     .revision = 1,
                                     .phase = ALLOCATE};
    v.slots = &first;
    v.building = &first;
    v.active = 1;
    CHECK(!gb_graphics_writable(&v, &frame));
    v.building = nullptr;
    first.phase = READY;
    first.rendering = true;
    CHECK(gb_graphics_writable(&v, &frame));

    struct gb_graphics_slot second = {.v = &v,
                                      .id = 2,
                                      .image = import_handle,
                                      .width = 320,
                                      .height = 48,
                                      .revision = 1,
                                      .phase = READY,
                                      .last = 9};
    first.next = &second;
    first.rendering = false;
    first.last = 8;
    v.active = 2;
    mock_import_writable = false;
    CHECK(!v.free && !gb_graphics_writable(&v, &frame));

    slot_idle(&second);
    CHECK(obs.wakes == 1 && obs.space_wakes == 1 && v.free == &second &&
          !gb_graphics_writable(&v, &frame));
    mock_import_writable = true;
    CHECK(gb_graphics_writable(&v, &frame));

    struct gb_frame resized = {.geometry = 2, .pixel_width = 400, .pixel_height = 48};
    CHECK(!gb_graphics_writable(&v, &resized));
    retire_slot(&first);
    CHECK(v.active == 1 && gb_graphics_writable(&v, &resized));

    v.need_geometry = resized.geometry;
    v.need_revision = v.revision;
    v.needed = (1u << 24) + 4096;
    CHECK(!gb_graphics_writable(&v, &resized));
    struct gb_frame shrunk = {.geometry = 3, .pixel_width = 200, .pixel_height = 32};
    CHECK(gb_graphics_writable(&v, &shrunk));
    v.needed = 0;
    CHECK(gb_graphics_writable(&v, &resized));
    gb_gpu_capture_done(capture);
    v.uploaded = gb_graphics_generation(&v);
    CHECK(gb_gpu_capture_error(capture) < 0 && !gb_graphics_writable(&v, &resized));

    gb_gpu_capture_destroy(&capture);
    gb_gpu_capture_pool_release(pool);
    puts("Graphite GPU buffer-credit pacing and syncobj release wakeups passed");
}

/* ---- 3. linux-dmabuf-v1 feedback offers, histories & capture quotas ------ */
struct fb_row {
    uint32_t format, padding;
    uint64_t modifier;
};
static int fb_table(unsigned n)
{
    int fd = memfd_create("feedback-fixture", MFD_CLOEXEC);
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)n * 16));
    for (unsigned i = 0; i < n && i < 256; ++i) {
        struct fb_row r = {3 + (i % 3), 99, ((uint64_t)(i / 5) << 32) | i};
        CHECK(pwrite(fd, &r, sizeof(r), (off_t)i * 16) == (ssize_t)sizeof(r));
    }
    return fd;
}
static void fb_group(struct gb_gpu_feedback *b, dev_t dev, uint32_t flags, const uint16_t *rows,
                     size_t n)
{
    CHECK(!gb_gpu_feedback_device(b, &dev, sizeof(dev)) &&
          !gb_gpu_feedback_indices(b, rows, n * 2) && !gb_gpu_feedback_flags(b, flags) &&
          !gb_gpu_feedback_tranche(b));
}
static dev_t fb_alias(void *ctx, dev_t target)
{
    (void)ctx;
    return target == 8 ? 7 : target;
}
static void fb_prepare(void)
{
    const size_t limit = 2u << 20;
    struct gb_gpu_feedback *b = nullptr;
    CHECK(!gb_gpu_feedback_create(&b, limit));
    int fd = fb_table(65538);
    CHECK(!gb_gpu_feedback_table(b, fd, 65538 * 16) && fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    uint16_t a[] = {7, 1, 3, 2}, c[] = {8, 9, 65535};
    fb_group(b, 7, GB_GPU_SAMPLING, a, 4);
    fb_group(b, 7, GB_GPU_SAMPLING, c, 3);
    fb_group(b, 8, GB_GPU_SAMPLING, a, 4);
    CHECK(!gb_gpu_feedback_done(b, nullptr));
    struct gb_gpu_offer *original = gb_gpu_feedback_capture(b);
    size_t n = 0;
    const struct gb_gpu_pair *pairs = gb_gpu_offer_pairs(original, 0, &n);
    CHECK(n == 4 && pairs[0].format == 3 && pairs[0].lo == 3);
    CHECK(gb_gpu_offer_contains(original, 1, 0, 0) &&
          gb_gpu_offer_contains(original, 0, 4, UINT64_C(1) << 32 | 7) &&
          !gb_gpu_offer_contains(original, 0, 1, 0));
    struct gb_gpu_batch_error err = {};
    CHECK(gb_gpu_offer_validate_devices(original, fb_alias, nullptr, &err) == -EPROTO &&
          err.tranche == 2);
    uint16_t reverse[] = {2, 3, 1, 7};
    fb_group(b, 7, 2, reverse, 4);
    fb_group(b, 7, 2, c, 3);
    fb_group(b, 8, 2, a, 4);
    CHECK(!gb_gpu_feedback_done(b, nullptr));
    struct gb_gpu_offer *same = gb_gpu_feedback_capture(b);
    CHECK(same == original);
    gb_gpu_offer_release(same);

    struct gb_gpu_feedback *legacy = nullptr;
    CHECK(!gb_gpu_feedback_create(&legacy, 65536));
    CHECK(!gb_gpu_feedback_table(legacy, fb_table(1), 16));
    dev_t primary = 7;
    uint16_t root = 0;
    CHECK(!gb_gpu_feedback_main_device(legacy, &primary, sizeof(primary)));
    fb_group(legacy, 8, 0, &root, 1);
    CHECK(!gb_gpu_feedback_complete(legacy, 4, fb_alias, nullptr, nullptr));
    struct gb_gpu_offer *v4 = gb_gpu_feedback_capture(legacy);
    dev_t main = 0;
    CHECK(gb_gpu_offer_main_device(v4, &main) && main == primary);
    CHECK(!gb_gpu_feedback_main_device(legacy, &primary, sizeof(primary)));
    fb_group(legacy, 9, 0, &root, 1);
    CHECK(gb_gpu_feedback_complete(legacy, 5, fb_alias, nullptr, &err) == -EPROTO);
    fb_group(legacy, 8, GB_GPU_SAMPLING, &root, 1);
    CHECK(gb_gpu_feedback_complete(legacy, 4, fb_alias, nullptr, &err) == -EPROTO);
    same = gb_gpu_feedback_capture(legacy);
    CHECK(same == v4);
    gb_gpu_offer_release(same);
    gb_gpu_offer_release(v4);
    gb_gpu_feedback_destroy(&legacy);

    fd = fb_table(3);
    struct fb_row copied;
    CHECK(pread(fd, &copied, 16, 0) == 16 && pwrite(fd, &copied, 16, 32) == 16);
    CHECK(!gb_gpu_feedback_table(b, fd, 48));
    uint16_t zero = 0, two = 2;
    fb_group(b, 1, 2, &zero, 1);
    fb_group(b, 1, 2, &two, 1);
    CHECK(gb_gpu_feedback_done(b, &err) == -EPROTO && err.tranche == 1 && err.entry == 0);
    dev_t dev = 1;
    CHECK(!gb_gpu_feedback_device(b, &dev, sizeof(dev)) && !gb_gpu_feedback_flags(b, 2) &&
          !gb_gpu_feedback_indices(b, (uint16_t[]){0, 2}, 4) &&
          gb_gpu_feedback_tranche(b) == -EPROTO && gb_gpu_feedback_done(b, &err) == -EPROTO);
    CHECK(!gb_gpu_feedback_device(b, &dev, sizeof(dev)) &&
          gb_gpu_feedback_indices(b, a, 8) == -EPROTO && gb_gpu_feedback_done(b, &err) == -EPROTO &&
          !err.entry);
    CHECK(!gb_gpu_feedback_device(b, &dev, sizeof(dev)) &&
          gb_gpu_feedback_done(b, &err) == -EPROTO);
    same = gb_gpu_feedback_capture(b);
    CHECK(same == original && gb_gpu_offer_revision(same) == 1);
    gb_gpu_offer_release(same);
    fb_group(b, 1, 2, &two, 1);
    fb_group(b, 1, 1 | 16, &zero, 1);
    CHECK(!gb_gpu_feedback_done(b, nullptr));
    same = gb_gpu_feedback_capture(b);
    CHECK(gb_gpu_offer_revision(same) == 2 && gb_gpu_offer_tranche(same, 1)->flags == 17);
    gb_gpu_offer_release(same);
    fd = fb_table(1);
    CHECK(gb_gpu_feedback_table(b, fd, 32) == -EPROTO && gb_gpu_feedback_done(b, &err) == -EPROTO);
    CHECK(gb_gpu_feedback_indices(b, &zero, 2) == -EPROTO &&
          gb_gpu_feedback_done(b, &err) == -EPROTO);
    CHECK(gb_gpu_feedback_peak(b) <= limit);
    gb_gpu_feedback_destroy(&b);
    CHECK(gb_gpu_offer_contains(original, 1, 0, 0));
    gb_gpu_offer_release(original);
}
static uint32_t fb_rng(uint32_t *state)
{
    return *state = *state * 1664525u + 1013904223u;
}
static void fb_histories(void)
{
    struct gb_gpu_feedback *b = nullptr;
    CHECK(!gb_gpu_feedback_create(&b, 1 << 20) && !gb_gpu_feedback_table(b, fb_table(200), 3200));
    uint32_t state = 49812;
    for (unsigned h = 0; h < 500; ++h) {
        bool seen[5][200] = {};
        bool duplicate = false;
        for (unsigned t = 0; t < 25; ++t) {
            unsigned dev = fb_rng(&state) % 5;
            unsigned n = fb_rng(&state) % 6;
            uint16_t keys[6];
            for (unsigned j = 0; j < n; ++j) {
                uint16_t value = (uint16_t)(fb_rng(&state) % 200);
                for (unsigned k = 0; k < j; ++k)
                    if (keys[k] == value) {
                        value = (uint16_t)((value + 1) % 200);
                        k = UINT32_MAX;
                    }
                keys[j] = value;
                duplicate |= seen[dev][value];
                seen[dev][value] = true;
            }
            fb_group(b, (dev_t)(dev + 1), 2, keys, n);
        }
        CHECK(gb_gpu_feedback_done(b, nullptr) == (duplicate ? -EPROTO : 0));
    }
    gb_gpu_feedback_destroy(&b);
}
static void fb_capture(void)
{
    struct gb_gpu_capture_pool *pool = nullptr;
    struct gb_gpu_capture *c = nullptr;
    CHECK(!gb_gpu_capture_pool_create(&pool, 65536));
    size_t base = gb_gpu_capture_pool_bytes(pool);
    CHECK(!gb_gpu_capture_create(&c, pool, 48));
    int f1 = fb_table(128), f2 = fb_table(1);
    dev_t dev = 19;
    uint32_t flags = 2;
    uint16_t ix[64];
    for (unsigned i = 0; i < 64; ++i)
        ix[i] = (uint16_t)i;
    gb_gpu_capture_event(c, GB_GPU_DEVICE_EVENT, &dev, sizeof(dev));
    gb_gpu_capture_table(c, f1, 2048);
    gb_gpu_capture_event(c, GB_GPU_INDICES_EVENT, ix, 2);
    gb_gpu_capture_event(c, GB_GPU_INDICES_EVENT, ix + 1, sizeof(ix) - 2);
    gb_gpu_capture_table(c, f2, 16);
    gb_gpu_capture_event(c, GB_GPU_INDICES_EVENT, ix, 2);
    gb_gpu_capture_event(c, GB_GPU_FLAGS_EVENT, &flags, 4);
    gb_gpu_capture_event(c, GB_GPU_TRANCHE_EVENT, nullptr, 0);
    gb_gpu_capture_done(c);
    CHECK(gb_gpu_capture_generation(c) == 1 && !gb_gpu_capture_error(c));
    struct gb_gpu_batch *batch = gb_gpu_capture_latest(c);
    CHECK(batch);
    gb_gpu_capture_event(c, GB_GPU_INDICES_EVENT, ix, 1);
    gb_gpu_capture_done(c);
    CHECK(gb_gpu_capture_generation(c) == 2 && gb_gpu_capture_error(c) == -EPROTO &&
          !gb_gpu_capture_latest(c));
    gb_gpu_capture_destroy(&c);
    int active = -1;
    unsigned keys = 0, tables = 0, packets = 0;
    for (const struct gb_gpu_piece *p = gb_gpu_batch_first(batch); p; p = gb_gpu_piece_next(p)) {
        struct gb_gpu_piece_view v = gb_gpu_piece_view(p);
        CHECK(v.length <= 48 && gb_get_u32(v.bytes) == GB_GPU_RECORDS);
        uint32_t bits = gb_get_u32(v.bytes + 4);
        CHECK(!!(bits & GB_GPU_FIRST) == !packets &&
              !!(bits & GB_GPU_LAST) == !gb_gpu_piece_next(p));
        CHECK(!!(bits & GB_GPU_TABLE) == (v.table_fd >= 0));
        if (v.table_fd >= 0) {
            active = v.table_fd;
            CHECK(fcntl(active, F_GETFD) >= 0);
            ++tables;
        }
        if (!packets)
            CHECK(active == f1);
        ++packets;
        for (uint32_t at = 12; at < v.length;) {
            CHECK(at + 8 <= v.length);
            uint32_t event = gb_get_u32(v.bytes + at), size = gb_get_u32(v.bytes + at + 4);
            at += 8;
            CHECK(size <= v.length - at);
            if (event == GB_GPU_INDICES_EVENT)
                for (uint32_t k = 0; k < size; k += 2) {
                    uint16_t index;
                    memcpy(&index, v.bytes + at + k, 2);
                    CHECK((active == f1 && (unsigned)index == keys && keys < 64) ||
                          (active == f2 && keys == 64 && !index));
                    ++keys;
                }
            at += size;
        }
    }
    CHECK(keys == 65 && tables == 2 && packets >= 3);
    gb_gpu_batch_release(batch);
    CHECK(gb_gpu_capture_pool_bytes(pool) == base && fcntl(f1, F_GETFD) < 0 &&
          fcntl(f2, F_GETFD) < 0);
    gb_gpu_capture_pool_release(pool);
    CHECK(!gb_gpu_capture_pool_create(&pool, 256) && !gb_gpu_capture_create(&c, pool, 48));
    int f = fb_table(8);
    gb_gpu_capture_table(c, f, 128);
    for (unsigned i = 0; i < 50; ++i)
        gb_gpu_capture_event(c, GB_GPU_DEVICE_EVENT, &dev, sizeof(dev));
    gb_gpu_capture_done(c);
    CHECK(gb_gpu_capture_error(c) == -ENOSPC);
    gb_gpu_capture_destroy(&c);
    CHECK(fcntl(f, F_GETFD) < 0);
    gb_gpu_capture_pool_release(pool);
    puts("GPU feedback: table replacements, immutable offers, alias groups, 500 reference "
         "histories, packet FD ownership and quotas passed");
}

int main(void)
{
    test_gpu_identities();
    test_gpu_pacing();
    fb_prepare();
    fb_histories();
    fb_capture();
    return 0;
}
