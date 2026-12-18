#include "broker/configured.h"
#include "broker/service.h"
#include "config/prepared.h"
#include "image/directory.h"
#include "image/pixels.h"
#include "image/service.h"
#include "model/image.h"
#include "model/image_keys.h"
#include "module/model_writer.h"
#include "protocol/error.h"
#include "protocol/image.h"
#include "protocol/pixels.h"
#include "reactor/dispatch.h"
#include "support.h"
#include "system/epoch.h"
#include "worker/wire.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned open_fd_count(void)
{
    DIR *d = opendir("/proc/self/fd");
    CHECK(d != nullptr);
    unsigned count = 0;
    while (readdir(d))
        ++count;
    CHECK(closedir(d) == 0);
    return count;
}

/* ---- 1. pixels_test (GPI1 wire encoder/decoder) -------------------------- */
static const uint8_t px_first[] = {128, 255, 0, 20, 0, 77, 33, 55};
static const uint8_t px_second[] = {255, 1, 2, 3};
static int px_at(const void *owner, uint32_t index, struct gb_pixel_representation *out)
{
    *out = ((const struct gb_pixel_representation *)owner)[index];
    return 0;
}
static void test_pixels_wire(void)
{
    struct gb_pixel_representation entries[] = {{px_first, sizeof(px_first), 2, 1, 0},
                                                {px_second, sizeof(px_second), 1, 1, 3},
                                                {px_first, sizeof(px_first), 2, 1, 5}};
    struct gb_pixel_source source = {entries, 3, GB_PIXELS_ARGB8, px_at};
    enum { LENGTH = 24 + 3 * 20 + 20 };
    uint8_t expected[LENGTH] = {}, output[LENGTH], damaged[LENGTH + 4];
    gb_put_u32(expected, 0x31495047);
    gb_put_u32(expected + 4, 2);
    gb_put_u64(expected + 8, LENGTH);
    gb_put_u32(expected + 16, 3);
    const uint32_t widths[] = {2, 1, 2}, ordinals[] = {0, 3, 5};
    const uint64_t offsets[] = {84, 92, 96};
    for (unsigned i = 0; i < 3; ++i) {
        gb_put_u32(expected + 24 + 20 * i, widths[i]);
        gb_put_u32(expected + 28 + 20 * i, 1);
        gb_put_u64(expected + 32 + 20 * i, offsets[i]);
        gb_put_u32(expected + 40 + 20 * i, ordinals[i]);
    }
    memcpy(expected + 84, px_first, sizeof(px_first));
    memcpy(expected + 92, px_second, sizeof(px_second));
    memcpy(expected + 96, px_first, sizeof(px_first));
    for (unsigned quantum = 1; quantum <= LENGTH + 1; ++quantum) {
        struct gb_pixel_encoder encoder;
        CHECK(!gb_pixels_encode_begin(&encoder, &source) && encoder.length == LENGTH);
        size_t written = 0;
        struct gb_bytes span;
        int r;
        while ((r = gb_pixels_encode_next(&encoder, quantum, &span)) == 1) {
            CHECK(span.length && span.length <= quantum && span.length <= LENGTH - written);
            struct gb_bytes again;
            CHECK(gb_pixels_encode_next(&encoder, quantum + 1, &again) == 1 &&
                  again.data == span.data && again.length == span.length);
            CHECK(gb_pixels_encode_consume(&encoder, span.length + 1) == -GB_EINVAL);
            if (span.length > 1)
                CHECK(gb_pixels_encode_next(&encoder, span.length - 1, &again) == -GB_EMSGSIZE);
            memcpy(output + written, span.data, span.length);
            written += span.length;
            CHECK(!gb_pixels_encode_consume(&encoder, span.length));
        }
        CHECK(!r && written == LENGTH && !memcmp(output, expected, LENGTH));
    }
    struct gb_pixel_family family;
    CHECK(!gb_pixels_open(&family, expected, LENGTH, nullptr));
    for (unsigned i = 0; i < 3; ++i) {
        struct gb_pixel_representation p;
        CHECK(!gb_pixels_at(&family, i, &p) && p.width == entries[i].width &&
              p.height == entries[i].height && p.ordinal == entries[i].ordinal &&
              p.bytes == entries[i].bytes && !memcmp(p.pixels, entries[i].pixels, (size_t)p.bytes));
    }
    CHECK(gb_pixels_at(&family, 3, &entries[0]) == -GB_ERANGE);
    struct gb_pixel_family before = family;
    for (size_t n = 0; n < LENGTH; ++n)
        CHECK(gb_pixels_open(&family, expected, n, nullptr) < 0 &&
              !memcmp(&family, &before, sizeof(family)));
    const unsigned fields[] = {0, 4, 8, 16, 20, 24, 28, 32, 44, 52, 60};
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        memcpy(damaged, expected, LENGTH);
        gb_put_u32(damaged + fields[i], fields[i] == 20 ? 1 : 0);
        CHECK(gb_pixels_open(&family, damaged, LENGTH, nullptr) < 0 &&
              !memcmp(&family, &before, sizeof(family)));
    }
    memcpy(damaged, expected, LENGTH);
    gb_put_u64(damaged + 8, LENGTH + 4);
    memset(damaged + LENGTH, 0, 4);
    CHECK(gb_pixels_open(&family, damaged, sizeof(damaged), nullptr) == -GB_EPROTO);
    struct gb_pixel_encoder encoder = {}, saved = encoder;
    entries[2].ordinal = 3;
    CHECK(gb_pixels_encode_begin(&encoder, &source) == -GB_EINVAL &&
          !memcmp(&encoder, &saved, sizeof(encoder)));
    entries[2].ordinal = 5;
    entries[2].width = UINT32_MAX;
    entries[2].height = UINT32_MAX;
    CHECK(gb_pixels_encode_begin(&encoder, &source) == -GB_EINVAL);
#if SIZE_MAX > UINT32_MAX
    size_t large = (size_t)UINT32_MAX + 5;
    void *mapping =
        mmap(nullptr, large, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(mapping != MAP_FAILED);
    struct gb_pixel_representation wide = {mapping, large, 1, 1'073'741'825, UINT32_MAX};
    struct gb_pixel_source wide_source = {&wide, 1, GB_PIXELS_RGBA8, px_at};
    CHECK(!gb_pixels_encode_begin(&encoder, &wide_source) && encoder.length == large + 44);
    struct gb_bytes span;
    CHECK(gb_pixels_encode_next(&encoder, 24, &span) == 1 && span.length == 24 &&
          gb_get_u64(span.data + 8) == large + 44 &&
          !gb_pixels_encode_consume(&encoder, span.length));
    CHECK(gb_pixels_encode_next(&encoder, 20, &span) == 1 && span.length == 20 &&
          !gb_pixels_encode_consume(&encoder, span.length));
    CHECK(gb_pixels_encode_next(&encoder, 1, &span) == 1 && span.length == 1 && *span.data == 0);
    CHECK(!munmap(mapping, large));
#endif
    puts("pixels: exact wire bytes, all chunk boundaries, repeated dimensions/ordinals, malformed "
         "directories and wide lengths passed");
}

/* ---- 2. pixel_asset_test ------------------------------------------------- */
static uint8_t pa_wire[24 + 20 * 2 + 12];
static void pa_setup(void)
{
    memset(pa_wire, 0, sizeof(pa_wire));
    gb_put_u32(pa_wire, GB_PIXELS_MAGIC);
    gb_put_u32(pa_wire + 4, GB_PIXELS_ARGB8);
    gb_put_u64(pa_wire + 8, sizeof(pa_wire));
    gb_put_u32(pa_wire + 16, 2);
    gb_put_u32(pa_wire + 24, 2);
    gb_put_u32(pa_wire + 28, 1);
    gb_put_u64(pa_wire + 32, 64);
    gb_put_u32(pa_wire + 44, 1);
    gb_put_u32(pa_wire + 48, 1);
    gb_put_u64(pa_wire + 52, 72);
    gb_put_u32(pa_wire + 60, 3);
    memcpy(pa_wire + 64, (uint8_t[]){128, 255, 0, 20, 0, 77, 33, 55, 255, 1, 2, 3}, 12);
}
static struct gb_pixel_asset *pa_upload(struct gb_pixel_pool *pool, uint32_t quantum)
{
    struct gb_pixel_asset *pending = nullptr, *asset = nullptr;
    CHECK(!gb_pixel_upload_begin(pool, sizeof(pa_wire), &pending));
    CHECK(gb_pixel_asset_fd(pending) == -1 && !gb_pixel_asset_family(pending));
    CHECK(gb_pixel_upload_finish(&pending, &asset, nullptr) == -EINPROGRESS && pending && !asset);
    for (uint32_t i = 0; i < sizeof(pa_wire);) {
        uint32_t n = (uint32_t)sizeof(pa_wire) - i;
        if (n > quantum)
            n = quantum;
        CHECK(!gb_pixel_upload_append(pending, (struct gb_bytes){pa_wire + i, n}));
        i += n;
    }
    CHECK(gb_pixel_upload_append(pending, (struct gb_bytes){pa_wire, 1}) == -EMSGSIZE);
    CHECK(!gb_pixel_upload_finish(&pending, &asset, nullptr) && !pending && asset);
    return asset;
}
static void pa_inspect(struct gb_pixel_asset *asset)
{
    const struct gb_pixel_family *family = gb_pixel_asset_family(asset);
    CHECK(family && family->order == GB_PIXELS_RGBA8 && family->count == 2);
    struct gb_pixel_family checked;
    CHECK(!gb_pixels_open(&checked, family->data, family->length, nullptr));
    struct gb_pixel_representation p;
    const uint8_t expected[] = {255, 0, 20, 128, 77, 33, 55, 0, 1, 2, 3, 255};
    CHECK(!gb_pixels_at(family, 0, &p) && p.ordinal == 0 && p.width == 2 && p.height == 1 &&
          p.bytes == 8 && !memcmp(p.pixels, expected, 8));
    CHECK(!gb_pixels_at(family, 1, &p) && p.ordinal == 3 && p.bytes == 4 &&
          !memcmp(p.pixels, expected + 8, 4));
    int fd = gb_pixel_asset_fd(asset);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) &&
          (fcntl(fd, F_GET_SEALS) & (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL)) ==
              (F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
    errno = 0;
    CHECK(pwrite(fd, pa_wire, 1, 0) == -1 && errno == EPERM);
}
static void test_pixel_asset(void)
{
    pa_setup();
    struct gb_pixel_pool *pool = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 4));
    struct gb_pixel_pool_usage base = gb_pixel_pool_usage(pool);
    for (uint32_t quantum = 1; quantum <= sizeof(pa_wire); ++quantum) {
        struct gb_pixel_asset *asset = pa_upload(pool, quantum), *mapped = nullptr;
        pa_inspect(asset);
        CHECK(!gb_pixel_asset_map(pool, gb_pixel_asset_fd(asset), &mapped, nullptr));
        struct gb_pixel_pool_usage live = gb_pixel_pool_usage(pool);
        CHECK(live.files == 2 &&
              live.bytes == base.bytes + gb_pixel_asset_allocation(asset) +
                                gb_pixel_asset_allocation(mapped) &&
              live.bytes <= live.peak && live.peak <= live.limit);
        gb_pixel_asset_acquire(mapped);
        gb_pixel_asset_release(asset);
        pa_inspect(mapped);
        gb_pixel_asset_release(mapped);
        pa_inspect(mapped);
        gb_pixel_asset_release(mapped);
        CHECK(gb_pixel_pool_usage(pool).bytes == base.bytes && !gb_pixel_pool_usage(pool).files);
    }
    struct gb_pixel_asset *pending = nullptr, *unchanged = (void *)(uintptr_t)1;
    CHECK(!gb_pixel_upload_begin(pool, sizeof(pa_wire), &pending));
    CHECK(gb_pixel_upload_append(pending, (struct gb_bytes){pa_wire, 0}) == -EINVAL);
    gb_pixel_upload_abort(&pending);
    CHECK(!pending && gb_pixel_pool_usage(pool).bytes == base.bytes);
    pa_wire[44] = 0;
    CHECK(!gb_pixel_upload_begin(pool, sizeof(pa_wire), &pending) &&
          !gb_pixel_upload_append(pending, (struct gb_bytes){pa_wire, sizeof(pa_wire)}));
    struct gb_pixel_error error;
    CHECK(gb_pixel_upload_finish(&pending, &unchanged, &error) == -EPROTO && !pending &&
          unchanged == (void *)(uintptr_t)1 && error.representation == 1 &&
          gb_pixel_pool_usage(pool).bytes == base.bytes);
    pa_setup();
    int fd = memfd_create("pixel-invalid", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && write(fd, pa_wire, sizeof(pa_wire)) == (ssize_t)sizeof(pa_wire));
    CHECK(gb_pixel_asset_map(pool, fd, &unchanged, nullptr) == -EPROTO);
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
    CHECK(gb_pixel_asset_map(pool, fd, &unchanged, nullptr) == -EPROTO &&
          unchanged == (void *)(uintptr_t)1 && gb_pixel_pool_usage(pool).bytes == base.bytes);
    CHECK(!close(fd));
    for (uint32_t byte = 0; byte < sizeof(pa_wire); ++byte) {
        for (unsigned bit = 0; bit < 8; ++bit) {
            pa_wire[byte] ^= (uint8_t)(1U << bit);
            struct gb_pixel_family original;
            int valid = gb_pixels_open(&original, pa_wire, sizeof(pa_wire), nullptr);
            const uint32_t chunks[] = {1, 3, sizeof(pa_wire)};
            for (unsigned c = 0; c < 3; ++c) {
                CHECK(!gb_pixel_upload_begin(pool, sizeof(pa_wire), &pending));
                for (uint32_t at = 0; at < sizeof(pa_wire);) {
                    uint32_t n = (uint32_t)sizeof(pa_wire) - at;
                    if (n > chunks[c])
                        n = chunks[c];
                    CHECK(!gb_pixel_upload_append(pending, (struct gb_bytes){pa_wire + at, n}));
                    at += n;
                }
                struct gb_pixel_asset *candidate = nullptr;
                int finished = gb_pixel_upload_finish(&pending, &candidate, nullptr);
                CHECK(!pending && (valid ? finished < 0 && !candidate : !finished && candidate));
                if (!valid) {
                    for (uint32_t i = 0; i < original.count; ++i) {
                        struct gb_pixel_representation a, b;
                        CHECK(!gb_pixels_at(&original, i, &a) &&
                              !gb_pixels_at(gb_pixel_asset_family(candidate), i, &b) &&
                              a.bytes == b.bytes && a.width == b.width && a.height == b.height &&
                              a.ordinal == b.ordinal);
                        for (uint64_t offset = 0; offset < a.bytes; ++offset) {
                            uint64_t src_off = original.order == GB_PIXELS_RGBA8
                                                   ? offset
                                                   : (offset & ~UINT64_C(3)) + ((offset + 1) % 4);
                            CHECK(b.pixels[offset] == a.pixels[src_off]);
                        }
                    }
                    gb_pixel_asset_release(candidate);
                }
                CHECK(gb_pixel_pool_usage(pool).bytes == base.bytes &&
                      !gb_pixel_pool_usage(pool).files);
            }
            pa_wire[byte] ^= (uint8_t)(1U << bit);
        }
    }
    struct gb_pixel_asset *asset = pa_upload(pool, 3);
    size_t charge = gb_pixel_asset_allocation(asset);
    gb_pixel_asset_release(asset);
    gb_pixel_pool_release(pool);
    CHECK(!gb_pixel_pool_create(&pool, base.bytes + charge, 1));
    asset = pa_upload(pool, 7);
    CHECK(gb_pixel_upload_begin(pool, sizeof(pa_wire), &unchanged) == -ENOSPC &&
          unchanged == (void *)(uintptr_t)1);
    gb_pixel_asset_release(asset);
    gb_pixel_pool_release(pool);
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 1));
    asset = pa_upload(pool, 7);
    CHECK(gb_pixel_upload_begin(pool, sizeof(pa_wire), &unchanged) == -EMFILE);
    gb_pixel_pool_release(pool);
    pa_inspect(asset);
    gb_pixel_asset_release(asset);
    puts("pixel assets: chunked upload, canonical channels/alpha, full validation, seals, shared "
         "quotas, transferred and retained lifetimes passed");
}

/* ---- 3. pixel_directory_test (public API, 0 .c includes) ----------------- */
static unsigned pd_decode_calls;
static int pd_prepare_orientation(const void *data, size_t length, gb_media_allocate reserve_image,
                                  void *owner)
{
    const uint8_t *mode = data;
    CHECK(length == 1);
    enum gb_pixel_order order = *mode < 2   ? GB_PIXELS_RGBA8
                                : *mode < 4 ? GB_PIXELS_BT2100_PQ_RGBA16
                                            : GB_PIXELS_SRGB_RGBA16;
    unsigned words = gb_pixel_size(order) / 4, policy = *mode % 2;
    struct gb_media_plane plane;
    int r = reserve_image(owner, 128, 96, order, 0, true, &plane);
    if (r)
        return r;
    ++pd_decode_calls;
    for (unsigned i = 0; i < 128 * 96 * words; ++i)
        ((uint32_t *)plane.pixels)[i] = i;
    void *destination;
    uint8_t *bitmap;
    r = plane.orient_plane(owner, 128 * 96 / 8, &destination, &bitmap);
    if (r)
        return r;
    CHECK((destination != plane.pixels) == (policy == 0) && (bitmap != nullptr) == (policy != 0));
    if (destination != plane.pixels)
        memcpy(destination, plane.pixels, 128 * 96 * 4 * words);
    return 0;
}
static void test_pixel_directory(void)
{
    for (uint8_t mode = 0; mode < 6; ++mode) {
        enum gb_pixel_order order = mode < 2   ? GB_PIXELS_RGBA8
                                    : mode < 4 ? GB_PIXELS_BT2100_PQ_RGBA16
                                               : GB_PIXELS_SRGB_RGBA16;
        unsigned words = gb_pixel_size(order) / 4, policy = mode % 2;
        struct gb_pixel_pool *pool = nullptr;
        struct gb_pixel_directory *d = nullptr;
        CHECK(!gb_pixel_pool_create(&pool, words * (policy == 1 ? 65536u : 200000u), 1) &&
              !gb_pixel_directory_create(&d, pool));
        gb_pixel_handle handle;
        struct gb_pixel_asset *asset = nullptr;
        CHECK(!gb_pixel_directory_begin_encoded(d, 1, pd_prepare_orientation, &handle) &&
              gb_pixel_directory_finish(d, handle, &asset, nullptr) == -EINPROGRESS && !asset &&
              !gb_pixel_directory_append(d, handle, (struct gb_bytes){&mode, 1}));
        pd_decode_calls = 0;
        CHECK(!gb_pixel_directory_finish(d, handle, &asset, nullptr) && pd_decode_calls == 1);
        struct gb_pixel_representation rep;
        CHECK(!gb_pixels_at(gb_pixel_asset_family(asset), 0, &rep) && rep.width == 128 &&
              rep.height == 96 && rep.bytes == 128 * 96 * 4 * words &&
              gb_pixel_asset_family(asset)->order == order);
        for (unsigned i = 0; i < 128 * 96 * words; ++i)
            CHECK(gb_get_u32(rep.pixels + i * 4) == i);
        CHECK(gb_pixel_directory_drop(d, handle) == -ESTALE);
        gb_pixel_asset_release(asset);
        gb_pixel_directory_destroy(&d);
        CHECK(!gb_pixel_pool_usage(pool).files);
        gb_pixel_pool_release(pool);
    }

    uint8_t wire[48] = {};
    gb_put_u32(wire, GB_PIXELS_MAGIC);
    gb_put_u32(wire + 4, GB_PIXELS_ARGB8);
    gb_put_u64(wire + 8, sizeof(wire));
    gb_put_u32(wire + 16, 1);
    gb_put_u32(wire + 24, 1);
    gb_put_u32(wire + 28, 1);
    gb_put_u64(wire + 32, 44);
    memcpy(wire + 44, (uint8_t[]){128, 255, 0, 20}, 4);
    struct gb_pixel_pool *pool = nullptr;
    struct gb_pixel_directory *d = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 23, 1024) && !gb_pixel_directory_create(&d, pool));
    gb_pixel_handle handles[257];
    for (unsigned i = 0; i < 257; ++i) {
        CHECK(!gb_pixel_directory_begin(d, sizeof(wire), &handles[i]) &&
              gb_pixel_directory_count(d) == i + 1);
    }
    for (unsigned i = 0; i < 257; i += 2) {
        CHECK(!gb_pixel_directory_drop(d, handles[i]));
        struct gb_pixel_asset *out = nullptr;
        CHECK(gb_pixel_directory_get(d, handles[i], &out) == -ESTALE && !out &&
              gb_pixel_directory_append(d, handles[i], (struct gb_bytes){wire, sizeof(wire)}) ==
                  -ESTALE);
    }
    CHECK(gb_pixel_directory_count(d) == 128);
    gb_pixel_handle current;
    CHECK(!gb_pixel_directory_begin(d, sizeof(wire), &current) && current != handles[256] &&
          (uint32_t)current == (uint32_t)handles[256]);
    struct gb_pixel_asset *asset = nullptr;
    CHECK(gb_pixel_directory_get(d, current, &asset) == -EAGAIN && !asset &&
          gb_pixel_directory_finish(d, current, &asset, nullptr) == -EINPROGRESS);
    CHECK(!gb_pixel_directory_append(d, current, (struct gb_bytes){wire, sizeof(wire)}) &&
          !gb_pixel_directory_finish(d, current, &asset, nullptr) && asset);
    struct gb_pixel_asset *borrowed = nullptr;
    CHECK(gb_pixel_directory_get(d, current, &borrowed) == -ESTALE);
    gb_pixel_handle completed;
    CHECK(!gb_pixel_directory_put(d, asset, &completed) && completed != current &&
          !gb_pixel_directory_get(d, completed, &borrowed) && borrowed == asset);
    gb_pixel_asset_acquire(borrowed);
    CHECK(!gb_pixel_directory_drop(d, completed) && gb_pixel_asset_family(borrowed));
    size_t retained = gb_pixel_pool_usage(pool).bytes;
    gb_pixel_handle proxy, replacement, remote = UINT64_C(1) << 32 | 55, observed = 777;
    CHECK(!gb_pixel_directory_reserve(d, &proxy) && gb_pixel_pool_usage(pool).bytes == retained &&
          gb_pixel_directory_remote(d, proxy, &observed) == -EAGAIN && observed == 777);
    struct gb_pixel_asset *unchanged = nullptr;
    CHECK(gb_pixel_directory_get(d, proxy, &unchanged) == -EAGAIN && !unchanged &&
          gb_pixel_directory_append(d, proxy, (struct gb_bytes){wire, sizeof(wire)}) == -EPERM &&
          gb_pixel_directory_finish(d, proxy, &unchanged, nullptr) == -EPERM && !unchanged);
    CHECK(!gb_pixel_directory_bind(d, proxy, remote) &&
          gb_pixel_directory_bind(d, proxy, remote) == -EALREADY &&
          !gb_pixel_directory_remote(d, proxy, &observed) && observed == remote &&
          gb_pixel_directory_promote(d, proxy, remote + 1, borrowed) == -ESTALE &&
          !gb_pixel_directory_drop(d, proxy));
    CHECK(!gb_pixel_directory_reserve(d, &replacement) && replacement != proxy &&
          (uint32_t)replacement == (uint32_t)proxy &&
          !gb_pixel_directory_bind(d, replacement, remote));
    CHECK(gb_pixel_directory_promote(d, proxy, remote, borrowed) == -ESTALE &&
          !gb_pixel_directory_remote(d, replacement, &observed) && observed == remote);
    gb_pixel_asset_acquire(borrowed);
    CHECK(!gb_pixel_directory_promote(d, replacement, remote, borrowed) &&
          !gb_pixel_directory_get(d, replacement, &unchanged) && unchanged == borrowed &&
          gb_pixel_directory_remote(d, replacement, &observed) == -EALREADY &&
          gb_pixel_directory_promote(d, replacement, remote, borrowed) == -EALREADY &&
          !gb_pixel_directory_drop(d, replacement) && gb_pixel_asset_family(borrowed));
    uint32_t cursor = 0;
    int drained;
    do {
        uint32_t previous = cursor;
        drained = gb_pixel_directory_drain(d, &cursor, 1);
        CHECK(drained >= 0 && cursor <= previous + 1);
    } while (!drained);
    CHECK(!gb_pixel_directory_count(d) && gb_pixel_pool_usage(pool).files == 1);
    gb_pixel_directory_destroy(&d);
    CHECK(!d && gb_pixel_pool_usage(pool).files == 1);
    gb_pixel_asset_release(borrowed);
    CHECK(!gb_pixel_pool_usage(pool).files);

    CHECK(!gb_pixel_directory_create(&d, pool));
    for (unsigned i = 0; i < 8; ++i)
        CHECK(!gb_pixel_directory_begin(d, sizeof(wire), &handles[i]));
    struct gb_pixel_pool_usage u = gb_pixel_pool_usage(pool);
    CHECK(!gb_pixel_pool_set_limit(pool, u.bytes + 255) &&
          gb_pixel_directory_begin(d, sizeof(wire), &current) == -ENOSPC &&
          gb_pixel_directory_count(d) == 8);
    CHECK(!gb_pixel_pool_set_limit(pool, u.bytes + 256) &&
          gb_pixel_directory_begin(d, sizeof(wire), &current) == -ENOSPC &&
          gb_pixel_directory_count(d) == 8);
    CHECK(!gb_pixel_pool_set_limit(pool, u.limit));
    gb_pixel_pool_release(pool);
    gb_pixel_directory_destroy(&d);
    CHECK(!d);
    puts("pixel directory: direct handles, growth, exact retirement, shared-quota rollback and "
         "retained assets passed");
}

/* ---- 4. image_config_test ------------------------------------------------ */
static int ic_compile(const char *options, const char *limits, struct gb_declarations **out)
{
    char source[2048];
    int n = snprintf(source, sizeof(source),
                     "schema 1\n"
                     "provider p module=p.wasm {\n"
                     "    limits %s\n"
                     "    grants { pixels kind=image-decode { config %s } }\n"
                     "}\n"
                     "view v type=text text=v\n"
                     "output view=v\n",
                     limits, options);
    CHECK(n > 0 && (size_t)n < sizeof(source));
    int fd;
    struct gb_schema_error error;
    int r = gb_declarations_prepare_file(
        &fd, (struct gb_bytes){(const uint8_t *)source, (uint32_t)n}, 1 << 24, &error);
    if (r)
        return r;
    r = gb_declarations_map_trusted(out, fd, 1 << 24);
    CHECK(!close(fd));
    return r;
}
static void test_image_config(void)
{
    struct gb_declarations *d = nullptr;
    CHECK(!ic_compile("", "", &d));
    const struct gb_decl_image *p = gb_declarations_image(d, 0, 0);
    CHECK(p && p->allocation_bytes == 16 << 20 && p->worker_bytes == 16 << 20 &&
          p->timeout_ns == 2'000'000'000 && p->files == 256 && p->chunk_bytes == 65536 &&
          gb_declarations_provider_plan(d, 0)->service_bytes == (UINT64_C(32) << 20) + 131120 &&
          !gb_declarations_image(d, 0, 1));
    gb_declarations_destroy(&d);
    CHECK(!ic_compile("allocation_bytes=\"123KiB\" worker_bytes=\"456KiB\" timeout=\"7ms\" files=3 "
                      "chunk_bytes=19",
                      "", &d));
    p = gb_declarations_image(d, 0, 0);
    CHECK(p && p->allocation_bytes == 123 * 1024 && p->worker_bytes == 456 * 1024 &&
          p->timeout_ns == 7'000'000 && p->files == 3 && p->chunk_bytes == 19);
    gb_declarations_destroy(&d);
    const char *invalid[] = {"unknown=1",
                             "files=0",
                             "files=4294967296",
                             "files=1.5",
                             "chunk_bytes=0",
                             "chunk_bytes=4294967295",
                             "chunk_bytes=\"0.5B\"",
                             "allocation_bytes=0",
                             "worker_bytes=0",
                             "timeout=0",
                             "timeout=\"0.1ns\"",
                             "allocation_bytes=\"18.446744073709551615EB\""};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        CHECK(ic_compile(invalid[i], "", &d) < 0);
    CHECK(ic_compile("", "output_bytes=92", &d) == -EMSGSIZE);
    CHECK(!ic_compile("", "output_bytes=93", &d));
    gb_declarations_destroy(&d);
    puts("image configuration: compact plans, exact quantities, budget reservations, strict fields "
         "and framing minima passed");
}

/* ---- 5. image_protocol_test ---------------------------------------------- */
static void test_image_protocol(void)
{
    struct gb_image_request request = {3, 5, 0, 48, GB_IMAGE_BEGIN, {}}, parsed;
    uint8_t wire[43] = {}, expected[40] = {};
    uint32_t size;
    CHECK(!gb_image_request_size(&request, &size) && size == 40);
    gb_image_request_header(wire, &request);
    expected[0] = 3;
    expected[8] = 5;
    expected[24] = 48;
    expected[32] = 1;
    CHECK(!memcmp(wire, expected, 40) &&
          !gb_image_request_read(&parsed, (struct gb_bytes){wire, 40}) &&
          parsed.command == GB_IMAGE_BEGIN && parsed.argument == 48);
    request = (struct gb_image_request){3, 5, 7, 0, GB_IMAGE_APPEND, {(const uint8_t *)"abc", 3}};
    CHECK(!gb_image_request_size(&request, &size) && size == 43);
    gb_image_request_header(wire, &request);
    memcpy(wire + 40, "abc", 3);
    CHECK(!gb_image_request_read(&parsed, (struct gb_bytes){wire, 43}) &&
          parsed.bytes.data == wire + 40 && parsed.bytes.length == 3 && parsed.resource == 7);
    struct gb_image_request saved = parsed;
    for (uint32_t n = 0; n <= 40; ++n)
        CHECK(gb_image_request_read(&parsed, (struct gb_bytes){wire, n}) == -GB_EPROTO &&
              !memcmp(&parsed, &saved, sizeof(saved)));
    const uint32_t bad[] = {0, 8, 16, 24, 32, 36};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        uint32_t old = gb_get_u32(wire + bad[i]);
        gb_put_u32(wire + bad[i], bad[i] == 24 || bad[i] == 36 ? 1 : 0);
        CHECK(gb_image_request_read(&parsed, (struct gb_bytes){wire, sizeof(wire)}) == -GB_EPROTO);
        gb_put_u32(wire + bad[i], old);
    }
    struct gb_image_result result = {GB_IMAGE_FINISH, 9, UINT64_MAX, UINT32_MAX, true}, decoded;
    uint8_t body[32];
    gb_image_result_write(body, &result);
    CHECK(!gb_image_result_read(&decoded, (struct gb_bytes){body, sizeof(body)}) &&
          decoded.command == GB_IMAGE_FINISH && decoded.resource == 9 &&
          decoded.error_offset == UINT64_MAX && decoded.representation == UINT32_MAX &&
          decoded.catalog_pressure);
    body[4] = 1;
    CHECK(gb_image_result_read(&decoded, (struct gb_bytes){body, sizeof(body)}) == -GB_EPROTO);
    puts("image protocol: exact framing, typed requests/results, borrowed append spans and "
         "malformed headers passed");
}

/* ---- 6. model_image_test ------------------------------------------------- */
static uint8_t *mi_input(uint32_t rows, uint32_t *length, struct gb_model_writer *writer,
                         struct gb_write_column fields[3])
{
    const struct gb_column_spec spec[] = {
        {GB_BYTES_LITERAL("label"), {}, GB_VALUE_TEXT, false},
        {GB_BYTES_LITERAL("value"), GB_BYTES_LITERAL("bytes"), GB_VALUE_U64, false},
        {GB_BYTES_LITERAL("ratio"), GB_BYTES_LITERAL("ratio"), GB_VALUE_F64, true}};
    CHECK(gb_model_size(spec, 3, rows, 256, length) == 0);
    uint8_t *bytes = malloc(*length);
    CHECK(bytes != nullptr);
    CHECK(gb_model_write_begin(writer, bytes, *length, spec, fields, 3, rows, 256, 90, 1234) == 0);
    memset(writer->text, 0xff, 256);
    for (uint32_t i = 0; i < 32; i += 4)
        memcpy(writer->text + i, "\xf0\x9f\x8c\x8d", 4);
    for (uint32_t i = 160; i < 192; i += 2)
        memcpy(writer->text + i, "\xc2\xa2", 2);
    for (uint32_t row = 0; row < rows; ++row) {
        CHECK(gb_model_write_id(writer, row, row == rows - 1 ? UINT64_MAX : (uint64_t)row * 7) ==
              0);
        CHECK(gb_model_write_u64(writer, row, 1, UINT64_MAX - row) == 0);
        if (row % 3)
            CHECK(gb_model_write_f64(writer, row, 2, (double)row / 4) == 0);
        uint8_t *cell = writer->values + (size_t)row * writer->stride + fields[0].offset;
        gb_put_u32(cell, row % 2 ? 160 : 0);
        gb_put_u32(cell + 4, 32);
    }
    return bytes;
}
static void mi_verify(struct gb_model *model, uint32_t rows)
{
    CHECK(gb_model_rows(model) == rows && gb_model_columns(model) == 3 &&
          gb_model_observed(model) == 90 && gb_model_source(model) == 1234);
    for (uint32_t col = 0; col < 3; ++col) {
        const char *names[] = {"label", "ratio", "value"};
        struct gb_column_spec spec;
        uint32_t found;
        struct gb_bytes name = {(const uint8_t *)names[col], (uint32_t)strlen(names[col])};
        CHECK(gb_model_find_column(model, name, &found) == 0 && found == col &&
              gb_model_column(model, col, &spec) == 0 && spec.name.length == name.length &&
              !memcmp(spec.name.data, name.data, name.length));
        CHECK(spec.unit.length == (col ? 5u : 0u));
        if (col)
            CHECK(!memcmp(spec.unit.data, col == 1 ? "ratio" : "bytes", 5));
    }
    for (uint32_t row = 0; row < rows; ++row) {
        uint64_t id = row == rows - 1 ? UINT64_MAX : (uint64_t)row * 7;
        uint32_t found;
        CHECK(gb_model_row_id(model, row) == id && gb_model_find_row(model, id, &found) == 0 &&
              found == row);
        struct gb_model_value value;
        CHECK(gb_model_get(model, row, 2, &value) == 0 && value.present &&
              value.integer == UINT64_MAX - row);
        CHECK(gb_model_get(model, row, 1, &value) == 0 && value.present == (row % 3 != 0));
        if (value.present)
            CHECK(value.real == (double)row / 4);
        CHECK(gb_model_get(model, row, 0, &value) == 0 && value.present && value.text.length == 32);
        for (uint32_t i = 0; i < 32; i += row % 2 ? 2 : 4)
            CHECK(!memcmp(value.text.data + i, row % 2 ? "\xc2\xa2" : "\xf0\x9f\x8c\x8d",
                          row % 2 ? 2 : 4));
    }
}
static int mi_file_copy(const uint8_t *bytes, size_t size, int seals)
{
    int fd = memfd_create("model-image-test", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(fd >= 0 && write(fd, bytes, size) == (ssize_t)size);
    if (seals)
        CHECK(fcntl(fd, F_ADD_SEALS, seals) == 0);
    return fd;
}
static void mi_cases(uint32_t rows, bool descriptor_zero)
{
    unsigned before = open_fd_count();
    struct gb_write_column fields[3];
    struct gb_model_writer writer;
    uint32_t length;
    uint8_t *bytes = mi_input(rows, &length, &writer, fields);
    struct gb_model_error error;
    struct gb_model *heap = nullptr, *mapped = nullptr;
    CHECK(gb_model_prepare(&heap, bytes, length, &error) == 0);
    size_t allocation = gb_model_allocation(heap);
    int fd;
    CHECK(gb_model_prepare_file(&fd, bytes, length, allocation - 1, &error) == -EMSGSIZE &&
          fd == -1);
    CHECK(gb_model_prepare_file(&fd, bytes, length, allocation, &error) == 0 && fd >= 0);
    CHECK(!descriptor_zero || fd == 0);
    constexpr int sealed = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    CHECK((fcntl(fd, F_GET_SEALS) & sealed) == sealed && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    struct stat info;
    CHECK(fstat(fd, &info) == 0 && info.st_size > GB_MODEL_IMAGE_HEADER);
    size_t image_size = (size_t)info.st_size;
    uint8_t *image = malloc(image_size);
    CHECK(image && pread(fd, image, image_size, 0) == (ssize_t)image_size);
    CHECK(pwrite(fd, "x", 1, 0) == -1 && errno == EPERM);
    CHECK(ftruncate(fd, 0) == -1 && errno == EPERM);
    CHECK(mmap(nullptr, image_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED &&
          errno == EPERM);
    CHECK(gb_model_map_trusted(&mapped, fd, allocation - 1, &error) == -EMSGSIZE && !mapped);
    CHECK(gb_model_map_trusted(&mapped, fd, allocation, &error) == 0);
    CHECK(gb_model_allocation(mapped) == allocation && gb_model_same_schema(heap, mapped));
    CHECK(close(fd) == 0);
    memset(bytes, 0xa5, length);
    free(bytes);
    gb_model_acquire(mapped);
    gb_model_release(mapped);
    mi_verify(heap, rows);
    mi_verify(mapped, rows);
    struct gb_model_row_changes changes;
    gb_model_changes_begin(&changes, heap, mapped);
    gb_model_release(heap);
    gb_model_release(mapped);
    struct gb_model_row_change change;
    CHECK(!gb_model_changes_next(&changes, &change));
    gb_model_changes_end(&changes);

    fd = mi_file_copy(image, image_size, F_SEAL_GROW | F_SEAL_SHRINK);
    CHECK(gb_model_map_trusted(&mapped, fd, SIZE_MAX, &error) == -EPERM && !mapped);
    CHECK(close(fd) == 0);
    for (unsigned word = 0; word < 8; ++word) {
        uint32_t saved = gb_get_u32(image + word * 4);
        gb_put_u32(image + word * 4, UINT32_MAX);
        fd = mi_file_copy(image, image_size, sealed);
        CHECK(gb_model_map_trusted(&mapped, fd, SIZE_MAX, &error) == -EPROTO && !mapped &&
              close(fd) == 0);
        gb_put_u32(image + word * 4, saved);
    }
    fd = mi_file_copy(image, image_size - 1, sealed);
    CHECK(gb_model_map_trusted(&mapped, fd, SIZE_MAX, &error) == -EPROTO && !mapped &&
          close(fd) == 0);
    free(image);

    bytes = mi_input(3, &length, &writer, fields);
    writer.text[0] = 0xff;
    struct gb_model_error heap_error, file_error;
    CHECK(gb_model_prepare(&heap, bytes, length, &heap_error) == -EILSEQ && !heap);
    CHECK(gb_model_prepare_file(&fd, bytes, length, SIZE_MAX, &file_error) == -EILSEQ && fd == -1);
    CHECK(heap_error.offset == file_error.offset);
    free(bytes);
    CHECK(open_fd_count() == before);
}
static void test_model_image(void)
{
    const uint32_t rows[] = {0, 1, 20, 512};
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i)
        mi_cases(rows[i], false);
    fflush(nullptr);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(close(0) == 0);
        mi_cases(20, true);
        _Exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("prepared model images: encoded construction, complete values, exact quota, readonly "
         "sealing, descriptor-zero and post-close lifetime passed");
}

/* ---- 7. model_image_keys_test -------------------------------------------- */
struct mik_expected {
    uint64_t key;
    uint32_t index;
};
static int mik_compare(const void *left, const void *right)
{
    const struct mik_expected *a = left, *b = right;
    return a->key != b->key ? (a->key > b->key) - (a->key < b->key)
                            : (a->index > b->index) - (a->index < b->index);
}
static uint64_t mik_rng = 1;
static uint64_t mik_random_word(void)
{
    mik_rng ^= mik_rng << 13;
    mik_rng ^= mik_rng >> 7;
    mik_rng ^= mik_rng << 17;
    return mik_rng;
}
static void mik_check(uint32_t n, unsigned pattern)
{
    uint32_t stride = pattern % 2 ? 8 : 16;
    uint8_t *data = malloc((size_t)n * stride + 1), *saved = malloc((size_t)n * stride + 1);
    uint32_t *scratch = malloc(((size_t)n * 2 + 1) * sizeof(*scratch));
    struct mik_expected *expected = malloc(((size_t)n + 1) * sizeof(*expected));
    CHECK(data && saved && scratch && expected);
    memset(data, 0xcc, (size_t)n * stride);
    uint64_t variation = 0, first = 0, previous = 0;
    uint32_t bad = UINT32_MAX, broken = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t key = pattern == 0   ? i + 1
                       : pattern == 1 ? n - i
                       : pattern == 2 ? i / 2 + 1
                       : pattern == 3 ? i % 7 + 1
                       : pattern == 4 ? (i % 2 ? i : n - i) + 1
                       : pattern == 5 ? (i % 31 ? i + 1 : 1)
                       : pattern == 6 ? UINT64_MAX
                       : pattern == 7 ? (i + 1) ^ UINT64_C(0x8000000000000000)
                       : pattern == 8 ? mik_random_word() % 64
                                      : mik_random_word();
        expected[i] = (struct mik_expected){key, i};
        gb_put_u64(data + (size_t)i * stride, key);
        if (!i)
            first = key;
        if (!key && bad == UINT32_MAX)
            bad = i;
        if (i && key <= previous && broken == UINT32_MAX)
            broken = i;
        previous = key;
        variation |= key ^ first;
    }
    memcpy(saved, data, (size_t)n * stride);
    uint32_t ordered_bad = broken < bad ? broken : bad;
    qsort(expected, n, sizeof(*expected), mik_compare);
    for (uint32_t i = 1; i < n; ++i)
        if (expected[i - 1].key == expected[i].key && expected[i].index < bad)
            bad = expected[i].index;
    const struct gb_image_keys keys = {.data = data, .stride = stride};
    for (unsigned algorithm = 0; algorithm < 5; ++algorithm) {
        CHECK(gb_image_keys_unique(keys, n, false, scratch,
                                   (enum gb_image_key_algorithm)algorithm) == bad);
        if (algorithm == GB_IMAGE_KEY_POWER && n > 1 && broken != UINT32_MAX &&
            image_key(keys, 0) && image_key(keys, 1) != image_key(keys, 0))
            for (uint32_t i = 0; i < n; ++i)
                CHECK(scratch[i] == expected[i].index);
        CHECK(gb_image_keys_unique(keys, n, true, scratch,
                                   (enum gb_image_key_algorithm)algorithm) == ordered_bad);
        if (algorithm < 4) {
            const uint32_t *order = image_key_order(keys, n, scratch, variation,
                                                    (enum gb_image_key_algorithm)algorithm);
            for (uint32_t i = 0; i < n; ++i)
                CHECK(order[i] == expected[i].index);
        }
        CHECK(!memcmp(data, saved, (size_t)n * stride));
    }
    free(expected);
    free(scratch);
    free(saved);
    free(data);
}
static void test_model_image_keys(void)
{
    for (unsigned bits = 4; bits <= 8; bits += 4)
        for (unsigned shift = 0; shift < 64; shift += bits)
            for (uint64_t value = 0; value < (UINT64_C(1) << bits); ++value)
                CHECK(image_key_digits(value << shift, bits) ==
                      (value ? UINT64_C(1) << (shift + bits - 1) : 0));
    for (unsigned pattern = 0; pattern < 12; ++pattern) {
        for (uint32_t n = 0; n < 130; ++n)
            mik_check(n, pattern);
        const uint32_t sizes[] = {255, 256, 257, 1023, 1024, 4095, 16384};
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i)
            mik_check(sizes[i], pattern);
    }
    for (unsigned run = 0; run < 100; ++run)
        mik_check((uint32_t)(mik_random_word() % 4096), 9);
    puts("image key candidates: heap/radix4/radix8/powersort permutations, stable duplicates, "
         "ordered validation and earliest source errors passed");
}

/* ---- 8. pixel_service_test ----------------------------------------------- */
enum ps_wait_for { PS_READY, PS_RESULT, PS_CLOSED };
static void ps_await(struct gb_reactor *reactor, struct gb_pixel_service *service,
                     enum ps_wait_for wanted)
{
    uint64_t end = test_deadline();
    for (;;) {
        struct gb_pixel_service_status status;
        CHECK(test_now() < end && !gb_pixel_service_progress(service) &&
              !gb_pixel_service_status(service, &status));
        if (wanted == PS_READY    ? status.ready
            : wanted == PS_RESULT ? status.pending
                                  : status.closed)
            return;
        CHECK(!status.closed);
        struct gb_io_event events[32];
        size_t count;
        CHECK(!gb_reactor_poll(reactor, events, 32, end, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
}
static struct gb_pixel_service_result ps_job(struct gb_reactor *r, struct gb_pixel_service *s,
                                             enum gb_pixel_job kind, gb_pixel_handle handle,
                                             uint64_t argument, struct gb_bytes bytes)
{
    uint64_t sequence;
    CHECK(!gb_pixel_service_submit(s, kind, handle, argument, bytes, test_deadline(), &sequence));
    uint64_t unchanged = 777;
    CHECK(gb_pixel_service_submit(s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){}, test_deadline(),
                                  &unchanged) == -EBUSY &&
          unchanged == 777);
    ps_await(r, s, PS_RESULT);
    struct gb_pixel_service_result result;
    CHECK(gb_pixel_service_next(s, &result) == 1 && result.sequence == sequence &&
          !gb_pixel_service_next(s, &result));
    return result;
}
static uint8_t ps_wire[48];
static void ps_check_asset(struct gb_pixel_asset *asset)
{
    struct gb_pixel_family checked;
    const struct gb_pixel_family *family = gb_pixel_asset_family(asset);
    CHECK(family && !gb_pixels_open(&checked, family->data, family->length, nullptr));
    struct gb_pixel_representation p;
    CHECK(!gb_pixels_at(family, 0, &p) && p.width == 1 && p.height == 1 && p.bytes == 4 &&
          !memcmp(p.pixels, (uint8_t[]){255, 0, 20, 128}, 4));
}
static void ps_send_image(struct gb_reactor *r, struct gb_pixel_service *s, gb_pixel_handle handle,
                          uint32_t chunk)
{
    for (uint32_t i = 0; i < sizeof(ps_wire);) {
        uint32_t n = sizeof(ps_wire) - i < chunk ? (uint32_t)sizeof(ps_wire) - i : chunk;
        struct gb_pixel_service_result reply =
            ps_job(r, s, GB_PIXEL_APPEND, handle, 0, (struct gb_bytes){ps_wire + i, n});
        CHECK(!reply.status && reply.handle == handle && !reply.asset);
        i += n;
    }
}
static void test_pixel_service(const char *pixels_bin)
{
    unsigned before = open_fd_count();
    memset(ps_wire, 0, sizeof(ps_wire));
    gb_put_u32(ps_wire, GB_PIXELS_MAGIC);
    gb_put_u32(ps_wire + 4, GB_PIXELS_ARGB8);
    gb_put_u64(ps_wire + 8, sizeof(ps_wire));
    gb_put_u32(ps_wire + 16, 1);
    gb_put_u32(ps_wire + 24, 1);
    gb_put_u32(ps_wire + 28, 1);
    gb_put_u64(ps_wire + 32, 44);
    memcpy(ps_wire + 44, (uint8_t[]){128, 255, 0, 20}, 4);
    struct gb_reactor *r = nullptr;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic));
    struct gb_pixel_pool *pool = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, 2));
    struct gb_preparer_limits limits = {1 << 20, 64, GB_PIXEL_JOB_REPLY};
    struct gb_pixel_service *s = nullptr;
    CHECK(!gb_pixel_service_start(&s, r, 101, pixels_bin, &limits, 2, pool, test_deadline()));
    uint64_t sequence = 777;
    CHECK(gb_pixel_service_submit(s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){}, test_deadline(),
                                  &sequence) == -EBUSY &&
          sequence == 777);
    ps_await(r, s, PS_READY);
    struct gb_pixel_service_result a = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    struct gb_pixel_service_result b = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    CHECK(!a.status && !b.status && a.handle != b.handle && !a.asset && !b.asset);
    struct gb_pixel_service_result reply = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    CHECK(reply.status == -EMFILE && !reply.handle && !reply.asset);
    reply = ps_job(r, s, GB_PIXEL_FINISH, a.handle, 0, (struct gb_bytes){});
    CHECK(reply.status == -EINPROGRESS && !reply.asset);
    for (uint32_t i = 0; i < sizeof(ps_wire); ++i) {
        reply = ps_job(r, s, GB_PIXEL_APPEND, a.handle, 0, (struct gb_bytes){ps_wire + i, 1});
        CHECK(!reply.status);
        reply = ps_job(r, s, GB_PIXEL_APPEND, b.handle, 0, (struct gb_bytes){ps_wire + i, 1});
        CHECK(!reply.status);
    }
    struct gb_pixel_asset *held[2];
    reply = ps_job(r, s, GB_PIXEL_FINISH, a.handle, 0, (struct gb_bytes){});
    CHECK(!reply.status && reply.asset);
    held[0] = reply.asset;
    reply = ps_job(r, s, GB_PIXEL_DROP, a.handle, 0, (struct gb_bytes){});
    CHECK(reply.status == -ESTALE);
    reply = ps_job(r, s, GB_PIXEL_FINISH, b.handle, 0, (struct gb_bytes){});
    CHECK(!reply.status && reply.asset);
    held[1] = reply.asset;
    ps_check_asset(held[0]);
    ps_check_asset(held[1]);
    a = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    CHECK(!a.status && a.handle != b.handle);
    ps_send_image(r, s, a.handle, 3);
    reply = ps_job(r, s, GB_PIXEL_FINISH, a.handle, 0, (struct gb_bytes){});
    CHECK(reply.status == -EMFILE && !reply.asset && reply.catalog_pressure);
    struct gb_pixel_service_status status;
    CHECK(!gb_pixel_service_status(s, &status) && !status.fatal && status.ready);
    gb_pixel_asset_release(held[0]);
    held[0] = nullptr;
    a = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    ps_wire[24] = 0;
    ps_send_image(r, s, a.handle, 7);
    ps_wire[24] = 1;
    reply = ps_job(r, s, GB_PIXEL_FINISH, a.handle, 0, (struct gb_bytes){});
    CHECK(reply.status == -EPROTO && reply.diagnostic.representation == 0 && !reply.asset);
    reply = ps_job(r, s, GB_PIXEL_DROP, a.handle, 0, (struct gb_bytes){});
    CHECK(reply.status == -ESTALE);
    ps_check_asset(held[1]);
    a = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    ps_send_image(r, s, a.handle, 40);
    CHECK(!gb_pixel_service_submit(s, GB_PIXEL_FINISH, a.handle, 0, (struct gb_bytes){},
                                   test_deadline(), &sequence));
    ps_await(r, s, PS_RESULT);
    CHECK(!gb_pixel_service_stop(s, test_deadline()));
    ps_await(r, s, PS_CLOSED);
    CHECK(gb_pixel_service_destroy(&s) == -EBUSY && gb_pixel_service_next(s, &reply) == 1 &&
          !reply.status && reply.asset && !gb_pixel_service_destroy(&s) && !s);
    held[0] = reply.asset;
    ps_check_asset(held[0]);
    ps_check_asset(held[1]);
    CHECK(!gb_pixel_service_start(&s, r, 102, pixels_bin, &limits, 2, pool, test_deadline()));
    ps_await(r, s, PS_READY);
    a = ps_job(r, s, GB_PIXEL_BEGIN, 0, 48, (struct gb_bytes){});
    CHECK(!a.status &&
          !gb_pixel_service_submit(s, GB_PIXEL_APPEND, a.handle, 0, (struct gb_bytes){ps_wire, 13},
                                   test_deadline(), &sequence) &&
          !gb_pixel_service_abort(s, -ECANCELED));
    ps_await(r, s, PS_CLOSED);
    CHECK(gb_pixel_service_next(s, &reply) == 1 && reply.sequence == sequence &&
          reply.status == -ECANCELED && !reply.asset && !gb_pixel_service_destroy(&s));
    gb_pixel_pool_release(pool);
    ps_check_asset(held[0]);
    ps_check_asset(held[1]);
    gb_pixel_asset_release(held[0]);
    gb_pixel_asset_release(held[1]);
    CHECK(!gb_reactor_destroy(&r) && !r && open_fd_count() == before);
    puts("pixel service: real supervised uploads, interleaved chunks, immutable FD adoption, local "
         "rejection/recovery, stale handles, cancellation and post-exit assets passed");
}

/* ---- 9. image_service_test + model image authority binding --------------- */
static uint64_t is_operation;
static void is_poll_services(struct gb_services *s, struct gb_reactor *reactor, uint64_t end)
{
    uint64_t when;
    CHECK(!gb_services_wait_deadline(s, end, &when));
    struct gb_io_event events[32];
    size_t count;
    CHECK(!gb_reactor_poll(reactor, events, 32, when, &count));
    for (size_t i = 0; i < count; ++i)
        CHECK(!gb_event_dispatch(&events[i]));
}
static struct gb_image_result is_await_image(struct gb_services *s, struct gb_reactor *r,
                                             uint64_t owner, gb_capability capability, uint64_t op,
                                             int expected, struct gb_service_result *held)
{
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_services_progress(s));
        struct gb_service_result result;
        int got = gb_services_next(s, &result);
        CHECK(got >= 0);
        if (got) {
            CHECK(result.owner == owner && result.capability == capability &&
                  result.operation == op && result.kind == GB_CAP_IMAGE &&
                  result.status == expected && !gb_services_validate_result(s, &result));
            struct gb_image_result image;
            CHECK(!gb_image_result_read(&image, result.bytes));
            if (held)
                *held = result;
            else
                CHECK(!gb_services_ack(s, owner, capability, op));
            return image;
        }
        is_poll_services(s, r, end);
    }
}
static uint64_t is_request(struct gb_services *s, uint64_t owner, gb_capability capability,
                           uint64_t source, enum gb_image_command command, uint64_t image,
                           const uint8_t *wire_buf, uint32_t wire_len, bool copy)
{
    struct gb_image_request req = {
        capability,
        source,
        image,
        command == GB_IMAGE_BEGIN ? wire_len : 0,
        command,
        command == GB_IMAGE_APPEND ? (struct gb_bytes){wire_buf, wire_len} : (struct gb_bytes){}};
    uint64_t op = ++is_operation;
    CHECK(!gb_services_image_prepare(s, owner, op, &req));
    if (copy && command == GB_IMAGE_APPEND) {
        for (uint32_t at = 0; at < wire_len;) {
            uint32_t n = wire_len - at;
            if (n > 7)
                n = 7;
            CHECK(!gb_services_image_part(s, owner, capability, op,
                                          (struct gb_bytes){wire_buf + at, n}));
            at += n;
        }
    }
    return op;
}
static uint64_t is_begin_image(struct gb_services *s, struct gb_reactor *r, uint64_t owner,
                               gb_capability cap, uint64_t source, uint32_t wire_len)
{
    uint64_t op = is_request(s, owner, cap, source, GB_IMAGE_BEGIN, 0, nullptr, wire_len, false);
    struct gb_image_result result = is_await_image(s, r, owner, cap, op, 0, nullptr);
    CHECK(result.command == GB_IMAGE_BEGIN && result.resource);
    return result.resource;
}
static void test_image_service_and_model_binding(const char *pixels_bin)
{
    unsigned before = open_fd_count();
    uint8_t wire[48] = {};
    gb_put_u32(wire, GB_PIXELS_MAGIC);
    gb_put_u32(wire + 4, GB_PIXELS_ARGB8);
    gb_put_u64(wire + 8, sizeof(wire));
    gb_put_u32(wire + 16, 1);
    gb_put_u32(wire + 24, 1);
    gb_put_u32(wire + 28, 1);
    gb_put_u64(wire + 32, 44);
    memcpy(wire + 44, (uint8_t[]){128, 255, 0, 20}, 4);

    struct gb_reactor *r = nullptr;
    struct gb_ring_config config = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&r, &config, &diagnostic));
    struct gb_services *s = nullptr;
    CHECK(!gb_services_create(&s, r));
    const struct gb_image_options options = {
        .allocation_bytes = 1 << 20,
        .worker_bytes = 1 << 20,
        .timeout_ns = 2'000'000'000,
        .files = 8,
        .chunk_bytes = 64,
    };
    gb_capability cap;
    CHECK(!gb_services_grant_image(s, 101, 201, pixels_bin, &options, &cap));
    struct gb_service_owner_lease old = {};
    CHECK(!gb_services_owner_hold(s, 101, &old));
    struct gb_service_grant description;
    CHECK(!gb_services_describe(s, 101, cap, &description) && description.kind == GB_CAP_IMAGE &&
          description.source == 201 && description.limit == 64 &&
          description.result_limit == GB_IMAGE_RESULT_BYTES);
    uint64_t a = is_begin_image(s, r, 101, cap, 201, sizeof(wire)),
             b = is_begin_image(s, r, 101, cap, 201, sizeof(wire));
    CHECK(a != b);
    struct gb_pixel_asset *asset = nullptr;
    CHECK(gb_services_image_capture(s, 102, cap, b, &asset) == -EPERM && !asset &&
          gb_services_image_capture(s, 101, cap, b, &asset) == -EAGAIN && !asset);
    uint64_t op = is_request(s, 101, cap, 201, GB_IMAGE_APPEND, a, wire, sizeof(wire), false);
    CHECK(!gb_services_image_part(s, 101, cap, op, (struct gb_bytes){wire, 13}) &&
          !gb_services_cancel_request(s, 101, cap, ++is_operation, op) &&
          gb_services_image_part(s, 101, cap, op, (struct gb_bytes){wire + 13, 35}) == -ECANCELED);
    (void)is_await_image(s, r, 101, cap, op, -ECANCELED, nullptr);
    CHECK(gb_services_image_capture(s, 101, cap, a, &asset) == -ESTALE);
    op = is_request(s, 101, cap, 201, GB_IMAGE_APPEND, b, wire, sizeof(wire), true);
    (void)is_await_image(s, r, 101, cap, op, 0, nullptr);
    op = is_request(s, 101, cap, 201, GB_IMAGE_FINISH, b, nullptr, 0, false);
    struct gb_image_result completed = is_await_image(s, r, 101, cap, op, 0, nullptr);
    CHECK(completed.resource == b && !gb_services_image_capture(s, 101, cap, b, &asset));
    ps_check_asset(asset);
    op = is_request(s, 101, cap, 201, GB_IMAGE_DROP, b, nullptr, 0, false);
    struct gb_pixel_asset *untouched = nullptr;
    CHECK(gb_services_image_capture(s, 101, cap, b, &untouched) == -ESTALE && !untouched &&
          !gb_services_cancel_request(s, 101, cap, ++is_operation, op));
    (void)is_await_image(s, r, 101, cap, op, -ECANCELED, nullptr);
    ps_check_asset(asset);
    uint64_t c = is_begin_image(s, r, 101, cap, 201, sizeof(wire)),
             neighbor = is_begin_image(s, r, 101, cap, 201, sizeof(wire));
    CHECK(c != b);
    struct gb_image_request stale = {cap, 201, b, 0, GB_IMAGE_FINISH, {}};
    CHECK(gb_services_image_prepare(s, 101, ++is_operation, &stale) == -ESTALE);
    op = is_request(s, 101, cap, 201, GB_IMAGE_APPEND, c, wire, sizeof(wire), true);
    struct gb_service_stats stats;
    CHECK(!gb_services_stats(s, &stats) && stats.image_jobs == 1 && !gb_services_progress(s) &&
          !gb_services_stats(s, &stats) && stats.image_jobs == 0 &&
          !gb_services_cancel_request(s, 101, cap, ++is_operation, op));
    (void)is_await_image(s, r, 101, cap, op, -ECANCELED, nullptr);
    op = is_request(s, 101, cap, 201, GB_IMAGE_APPEND, neighbor, wire, sizeof(wire), true);
    (void)is_await_image(s, r, 101, cap, op, 0, nullptr);
    op = is_request(s, 101, cap, 201, GB_IMAGE_FINISH, neighbor, nullptr, 0, false);
    CHECK(!gb_services_stats(s, &stats) && stats.image_jobs == 1 && !gb_services_progress(s) &&
          !gb_services_stats(s, &stats) && stats.image_jobs == 0 &&
          !gb_services_cancel_request(s, 101, cap, ++is_operation, op));
    (void)is_await_image(s, r, 101, cap, op, -ECANCELED, nullptr);
    CHECK(gb_services_image_capture(s, 101, cap, neighbor, &untouched) == -ESTALE);
    op = is_request(s, 101, cap, 201, GB_IMAGE_BEGIN, 0, nullptr, sizeof(wire), false);
    struct gb_service_result held;
    completed = is_await_image(s, r, 101, cap, op, 0, &held);
    uint8_t frozen[GB_IMAGE_RESULT_BYTES];
    memcpy(frozen, held.bytes.data, sizeof(frozen));
    CHECK(!gb_services_owner_revoke(&old));
    gb_capability replacement;
    CHECK(!gb_services_grant_image(s, 101, 202, pixels_bin, &options, &replacement));
    CHECK(gb_services_image_capture(s, 101, cap, completed.resource, &untouched) == -ESHUTDOWN);
    CHECK(!memcmp(frozen, held.bytes.data, sizeof(frozen)) &&
          !gb_services_validate_result(s, &held) && !gb_services_ack(s, 101, cap, op));
    bool active = false, drained = false;
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end && !gb_services_progress(s) &&
              !gb_services_owner_state(&old, &active, &drained));
        if (drained)
            break;
        is_poll_services(s, r, end);
    }
    CHECK(!active && !gb_services_owner_release(&old));
    struct gb_image_request wrong_source = {replacement, 201, 0, sizeof(wire), GB_IMAGE_BEGIN, {}};
    CHECK(gb_services_image_prepare(s, 101, ++is_operation, &wrong_source) == -ESTALE);

    /* Model image catalog authority, prefix-binding isolation & post-service survival */
    gb_capability foreign_cap, timer_cap;
    CHECK(!gb_services_grant_image(s, 102, 203, pixels_bin, &options, &foreign_cap) &&
          !gb_services_grant_timer(s, 101, 0, &timer_cap));
    uint64_t h0 = is_begin_image(s, r, 101, replacement, 202, sizeof(wire));
    uint64_t h1 = is_begin_image(s, r, 101, replacement, 202, sizeof(wire));
    op = is_request(s, 101, replacement, 202, GB_IMAGE_APPEND, h0, wire, sizeof(wire), true);
    (void)is_await_image(s, r, 101, replacement, op, 0, nullptr);
    op = is_request(s, 101, replacement, 202, GB_IMAGE_FINISH, h0, nullptr, 0, false);
    (void)is_await_image(s, r, 101, replacement, op, 0, nullptr);
    uint8_t wire2[48];
    memcpy(wire2, wire, sizeof(wire));
    wire2[45] = 99;
    op = is_request(s, 101, replacement, 202, GB_IMAGE_APPEND, h1, wire2, sizeof(wire2), true);
    (void)is_await_image(s, r, 101, replacement, op, 0, nullptr);
    op = is_request(s, 101, replacement, 202, GB_IMAGE_FINISH, h1, nullptr, 0, false);
    (void)is_await_image(s, r, 101, replacement, op, 0, nullptr);

    CHECK(gb_services_image_capture(s, 101, foreign_cap, h0, &untouched) == -EPERM &&
          gb_services_image_capture(s, 101, timer_cap, h0, &untouched) == -EPERM &&
          gb_services_image_capture(s, 101, replacement, h1 + (UINT64_C(1) << 32), &untouched) ==
              -ESTALE);

    const struct gb_column_spec fields[] = {
        {GB_BYTES_LITERAL("picture"), {}, GB_VALUE_IMAGE, false},
        {GB_BYTES_LITERAL("value"), {}, GB_VALUE_U64, false}};
    uint64_t handles[2] = {h0, h1};
    struct gb_model_image_group grp = {replacement, handles, 2};
    uint32_t msize = 0;
    CHECK(!gb_model_size_images(fields, 2, 1, 0, &grp, 1, &msize));
    uint8_t *mwire = malloc(msize);
    CHECK(mwire != nullptr);
    struct gb_model_writer mw;
    struct gb_write_column mcols[2];
    CHECK(
        !gb_model_write_begin_images(&mw, mwire, msize, fields, mcols, 2, 1, 0, &grp, 1, 1, 999) &&
        !gb_model_write_image(&mw, 0, 0, 1) && !gb_model_write_u64(&mw, 0, 1, 42));
    int mfd = -1;
    struct gb_model_error merr;
    CHECK(!gb_model_prepare_file(&mfd, mwire, msize, 1 << 20, &merr));
    free(mwire);
    struct gb_model *model = nullptr;
    CHECK(!gb_model_map_trusted(&model, mfd, 1 << 20, &merr) && !close(mfd));
    CHECK(gb_model_image_count(model) == 2 && gb_model_image(model, 0, &untouched) == -EAGAIN);
    struct gb_pixel_asset *a0 = nullptr, *a1 = nullptr;
    CHECK(!gb_services_image_capture(s, 101, replacement, h0, &a0));
    CHECK(!gb_model_bind_image(model, 0, a0, gb_pixel_asset_release));
    /* Partial prefix binding exposes no image until all catalog entries are bound. */
    CHECK(gb_model_image(model, 0, &untouched) == -EAGAIN);
    CHECK(!gb_services_image_capture(s, 101, replacement, h1, &a1));
    CHECK(!gb_model_bind_image(model, 1, a1, gb_pixel_asset_release));

    CHECK(!gb_services_revoke_owner(s, 101) && !gb_services_revoke_owner(s, 102));
    for (;;) {
        CHECK(test_now() < end && !gb_services_progress(s) && !gb_services_stats(s, &stats));
        if (!stats.capabilities)
            break;
        is_poll_services(s, r, end);
    }
    ps_check_asset(asset);
    gb_pixel_asset_release(asset);
    CHECK(!gb_services_destroy(&s) && !gb_reactor_destroy(&r));

    /* Bound model image assets survive both owner revocation and service destruction. */
    struct gb_pixel_asset *borrowed = nullptr;
    struct gb_pixel_representation rep;
    CHECK(!gb_model_image(model, 1, &borrowed) &&
          !gb_pixels_at(gb_pixel_asset_family(borrowed), 0, &rep) && rep.pixels[0] == 99);
    gb_model_release(model);
    CHECK(open_fd_count() == before);
    puts("image capability & model binding: scoped uploads, cancellation, owner revocation, "
         "authority checks, prefix binding isolation and retained model pixels passed");
}

/* ---- 10. image_provider_test (warm-cache WAMR image-decode) -------------- */
static uint64_t ip_number(const struct gb_model *m, const char *name)
{
    uint32_t column;
    struct gb_model_value value;
    CHECK(!gb_model_find_column(m, (struct gb_bytes){(const uint8_t *)name, (uint32_t)strlen(name)},
                                &column) &&
          !gb_model_get(m, 0, column, &value) && value.kind == GB_VALUE_U64 && value.present);
    return value.integer;
}
static void ip_inspect(struct gb_pixel_asset *asset)
{
    const struct gb_pixel_family *family = gb_pixel_asset_family(asset);
    struct gb_pixel_representation p;
    CHECK(family && family->count == 2 && family->order == GB_PIXELS_RGBA8 &&
          !gb_pixels_at(family, 0, &p) && p.width == 2 && p.height == 1 && p.ordinal == 0 &&
          p.bytes == 8 && !memcmp(p.pixels, (uint8_t[]){255, 0, 20, 128, 77, 33, 55, 0}, 8) &&
          !gb_pixels_at(family, 1, &p) && p.width == 1 && p.height == 1 && p.ordinal == 4 &&
          p.bytes == 4 && !memcmp(p.pixels, (uint8_t[]){1, 2, 3, 255}, 4));
}
static void ip_run(const char *compiler_bin, const char *worker_bin, const char *preparer_bin,
                   const char *pixels_bin, const char *wasm_path, unsigned chunk)
{
    char directory[] = "/tmp/gaybar-image-provider-XXXXXX";
    CHECK(mkdtemp(directory) != nullptr);
    int root = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(root >= 0);
    int cache = gb_test_open_seeded_cache(root, "cache");
    char *program = realpath(wasm_path, nullptr);
    CHECK(program != nullptr);
    char source[2048];
    int length =
        snprintf(source, sizeof(source),
                 "schema 1\n"
                 "provider p module=\"%s\" {\n"
                 "    limits memory_pages=32 pending_events=1 input_bytes=\"1KiB\" "
                 "output_bytes=\"512B\" call_timeout=\"5s\"\n"
                 "    grants { pixels kind=image-decode { config allocation_bytes=\"1MiB\" "
                 "worker_bytes=\"1MiB\" files=4 chunk_bytes=%u } }\n"
                 "}\n"
                 "view main type=text text=\"image probe\"\n"
                 "output view=main\n",
                 program, chunk);
    free(program);
    CHECK(length > 0 && (size_t)length < sizeof(source));
    int image;
    struct gb_schema_error error;
    CHECK(!gb_declarations_prepare_file(
        &image, (struct gb_bytes){(const uint8_t *)source, (uint32_t)length}, 1 << 24, &error));
    struct gb_declarations *declarations = nullptr;
    CHECK(!gb_declarations_map_trusted(&declarations, image, 1 << 24) && !close(image));
    struct gb_reactor *reactor = nullptr;
    struct gb_services *services = nullptr;
    struct gb_ring_config ring = gb_ring_default_config();
    struct gb_ring_diagnostic diagnostic;
    CHECK(!gb_reactor_create(&reactor, &ring, &diagnostic) &&
          !gb_services_create(&services, reactor));
    struct gb_epoch_allocator epochs;
    gb_epoch_init(&epochs, 100);
    uint64_t first;
    CHECK(!gb_epoch_reserve(&epochs, 5, &first));
    struct gb_configured_options options = {.compiler = compiler_bin,
                                            .worker = worker_bin,
                                            .preparer = preparer_bin,
                                            .pixels = pixels_bin,
                                            .epochs = &epochs,
                                            .config_directory = root,
                                            .bundle_directory = -1,
                                            .cache_directory = cache,
                                            .file_parallelism = 1,
                                            .allocation_budget = 1 << 24,
                                            .service_budget = 1 << 23,
                                            .first_epoch = first,
                                            .deadline_ns = test_now() + 15'000'000'000};
    struct gb_configured_module *module = nullptr;
    CHECK(!gb_configured_start(&module, reactor, services, declarations, 0, &options));
    struct gb_model *held = nullptr;
    struct gb_pixel_asset *asset = nullptr;
    uint64_t end = test_now() + 30'000'000'000;
    bool stopping = false;
    for (;;) {
        int progressed = gb_configured_progress(module), serviced = gb_services_progress(services);
        CHECK(test_now() < end && !progressed && !serviced);
        struct gb_service_result event;
        int got;
        while ((got = gb_services_next(services, &event)) > 0) {
            int r = gb_configured_deliver(module, &event);
            CHECK(!r || r == -EAGAIN);
            if (r) {
                CHECK(!gb_services_defer(services, event.owner, event.capability, event.operation));
                break;
            }
        }
        CHECK(got >= 0);
        struct gb_configured_status status;
        CHECK(!gb_configured_status(module, &status) && !status.error);
        if (!stopping) {
            struct gb_model *m = nullptr;
            int r = gb_configured_get_model(module, GB_BYTES_LITERAL("image_probe"), &m);
            CHECK(!r || r == -ENOENT || r == -EAGAIN);
            if (!r) {
                uint64_t cap = ip_number(m, "capability"), resource = ip_number(m, "resource");
                CHECK(ip_number(m, "source") == first + 4 && ip_number(m, "appends") >= 5 &&
                      !gb_services_image_capture(services, status.provider_epoch, cap, resource,
                                                 &asset));
                if (chunk == 1)
                    CHECK(ip_number(m, "appends") == 76);
                ip_inspect(asset);
                uint32_t image_column;
                struct gb_model_value value;
                struct gb_pixel_asset *bound = nullptr;
                CHECK(!gb_model_find_column(m, GB_BYTES_LITERAL("image"), &image_column) &&
                      !gb_model_get(m, 0, image_column, &value) && value.kind == GB_VALUE_IMAGE &&
                      value.present && !gb_model_image(m, value.image, &bound) && bound == asset);
                gb_pixel_asset_release(asset);
                asset = nullptr;
                held = m;
                CHECK(!gb_configured_stop(module));
                uint64_t wake;
                CHECK(!gb_configured_wait_deadline(module, end, &wake) && !wake);
                stopping = true;
            }
        }
        if (status.closed)
            break;
        uint64_t wake;
        CHECK(!gb_configured_wait_deadline(module, end, &wake) &&
              !gb_services_wait_deadline(services, wake, &wake));
        struct gb_io_event events[32];
        size_t count;
        CHECK(!gb_reactor_poll(reactor, events, 32, wake, &count));
        for (size_t i = 0; i < count; ++i)
            CHECK(!gb_event_dispatch(&events[i]));
    }
    CHECK(stopping && held && !asset && !gb_configured_destroy(&module));
    CHECK(!gb_services_destroy(&services) && !gb_reactor_destroy(&reactor));
    CHECK(!gb_model_image(held, 0, &asset));
    ip_inspect(asset);
    CHECK(ip_number(held, "resource") != 0);
    gb_model_release(held);
    gb_declarations_destroy(&declarations);
    gb_test_wipe_dir(cache);
    CHECK(close(cache) == 0 && unlinkat(root, "cache", AT_REMOVEDIR) == 0);
    gb_test_wipe_dir(root);
    CHECK(close(root) == 0 && rmdir(directory) == 0);
    printf("image provider: real WAMR, %u-byte chunks, one credit, typed image models and "
           "post-provider/service lifetime passed\n",
           chunk);
}

int main(void)
{
    test_pixels_wire();
    test_pixel_asset();
    test_pixel_directory();
    test_image_config();
    test_image_protocol();
    test_model_image();
    test_model_image_keys();

    char pixels_bin[512], compiler_bin[512], worker_bin[512], preparer_bin[512], wasm_path[512];
    gb_test_build_path(pixels_bin, sizeof(pixels_bin), "libexec/gaybar-pixels");
    gb_test_build_path(compiler_bin, sizeof(compiler_bin), "libexec/gaybar-compiler");
    gb_test_build_path(worker_bin, sizeof(worker_bin), "gaybar-worker");
    gb_test_build_path(preparer_bin, sizeof(preparer_bin), "libexec/gaybar-prepare");
    gb_test_build_path(wasm_path, sizeof(wasm_path), "tests/wasm/image_probe.wasm");
    CHECK(access(pixels_bin, X_OK) == 0);
    test_pixel_service(pixels_bin);
    test_image_service_and_model_binding(pixels_bin);

    CHECK(access(compiler_bin, X_OK) == 0 && access(worker_bin, X_OK) == 0 &&
          access(preparer_bin, X_OK) == 0 && access(wasm_path, R_OK) == 0);
    ip_run(compiler_bin, worker_bin, preparer_bin, pixels_bin, wasm_path, 17);
    ip_run(compiler_bin, worker_bin, preparer_bin, pixels_bin, wasm_path, 1);
    return 0;
}
