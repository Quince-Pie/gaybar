#include "gpu/vulkan_internal.h"

extern "C" {
#include "config/prepared.h"
#include "config/schema.h"
#include "gpu/feedback.h"
#include "gpu/live.h"
#include "gpu/protocol.h"
#include "gpu/reply.h"
#include "model/model.h"
#include "module/model_writer.h"
#include "protocol/preedit.h"
#include "render/api.h"
#include "render/patch.h"
#include "render/service.h"
#include "scene/box_tree.h"
#include "scene/hit.h"
#include "scene/image.h"
#include "scene/paint.h"
#include "scene/presentation.h"
#include "scene/styles.h"
#include "scene/view.h"
#include "worker/wire.h"
}

#include "paint_fixture.h"
#include "scene_image_fixture.h"
#include "scene_pixel_fixture.h"
#include "style_fixture.h"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <link.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <set>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <xf86drm.h>

static void pin_loaded_vulkan_icds()
{
    dl_iterate_phdr(
        [](struct dl_phdr_info *info, size_t, void *) -> int {
            if (info->dlpi_name && info->dlpi_name[0] == '/' &&
                std::strstr(info->dlpi_name, "vulkan")) {
                (void)dlopen(info->dlpi_name, RTLD_NOLOAD | RTLD_LAZY | RTLD_NODELETE);
            }
            return 0;
        },
        nullptr);
}

/* ---- 1. Vulkan DMA-BUF preference, color & deferred-size planner --------- */
namespace suite_planner
{
using namespace gb_vk_detail;

struct Fixture {
    gb_gpu_feedback *builder = nullptr;
    gb_gpu_offer *offer = nullptr;
    gb_vk_inventory catalog;
    explicit Fixture(unsigned tranches, unsigned seed = 0)
    {
        CHECK(!gb_gpu_feedback_create(&builder, 8 << 20));
        struct Row {
            uint32_t format, pad;
            uint64_t mod;
        };
        std::array<Row, 512> rows{};
        for (unsigned i = 0; i < rows.size(); ++i)
            rows[i] = {i % 4 < 2 ? formats[i % 4].drm : 0x123400u + i % 4, 0, i / 4};
        int fd = memfd_create("planner-table", MFD_CLOEXEC);
        CHECK(fd >= 0 && write(fd, rows.data(), sizeof(rows)) == sizeof(rows) &&
              !gb_gpu_feedback_table(builder, fd, sizeof(rows)));
        for (unsigned i = 0; i < tranches; ++i) {
            unsigned group = i % 12, di = group % 3;
            const uint32_t types[] = {2, 1, 3, 18};
            uint32_t flags = types[group / 3];
            dev_t dev = (i / 12 % 2 && di != 2 ? 10u : 20u) + di;
            unsigned parts = (tranches - 1 - group) / 12 + 1;
            std::vector<uint16_t> members;
            for (unsigned k = 0; k < 512; ++k) {
                unsigned row = (k * 137 + 13 * seed) % 512;
                unsigned h = (row * 0x9e3779b9u + group * 0x85ebca6bu + seed) * 0x7feb352du;
                if (h % parts == i / 12 && (h >> 24) % 4)
                    members.push_back(static_cast<uint16_t>(row));
            }
            CHECK(!gb_gpu_feedback_device(builder, &dev, sizeof(dev)) &&
                  !gb_gpu_feedback_flags(builder, flags) &&
                  !gb_gpu_feedback_indices(builder, members.data(), members.size() * 2) &&
                  !gb_gpu_feedback_tranche(builder));
        }
        CHECK(!gb_gpu_feedback_done(builder, nullptr));
        offer = gb_gpu_feedback_capture(builder);
        for (uint32_t di = 0; di < 2; ++di) {
            auto card = std::make_unique<Card>();
            card->render = 20 + di;
            card->primary = 10 + di;
            for (unsigned f = 0; f < 2; ++f)
                for (unsigned m = 0; m < 75; ++m)
                    if ((m + di + f) % 3)
                        card->modifiers[f].push_back({m, 1});
            catalog.cards.push_back(std::move(card));
        }
    }
    ~Fixture()
    {
        gb_gpu_offer_release(offer);
        gb_gpu_feedback_destroy(&builder);
    }
};
using directory = std::vector<Choice>;
static bool ordered(const Choice &a, const Choice &b)
{
    return a.group() != b.group() ? a.group() < b.group() : a.modifier < b.modifier;
}
static directory nested(Fixture &f, dev_t pin)
{
    directory out;
    size_t nt = gb_gpu_offer_tranches(f.offer);
    std::set<std::tuple<uint32_t, dev_t, uint8_t, uint32_t>> emitted;
    for (size_t a = 0; a < nt; ++a) {
        const auto *at = gb_gpu_offer_tranche(f.offer, a);
        if (!(at->flags & 3))
            continue;
        for (uint8_t rank = 0; rank < 3; ++rank)
            for (size_t s = 0; s < nt; ++s) {
                const auto *st = gb_gpu_offer_tranche(f.offer, s);
                if (!(st->flags & 2))
                    continue;
                for (uint32_t di = 0; di < f.catalog.cards.size(); ++di) {
                    const auto &d = *f.catalog.cards[di];
                    if (pin && pin != d.render)
                        continue;
                    if (2 - d.matches(at->target) - d.matches(st->target) != rank)
                        continue;
                    for (uint8_t fi = 0; fi < 2; ++fi)
                        for (uint32_t m = 0; m < d.modifiers[fi].size(); ++m) {
                            auto value = d.modifiers[fi][m].value;
                            if (gb_gpu_offer_contains(f.offer, a, formats[fi].drm, value) &&
                                (s == a ||
                                 gb_gpu_offer_contains(f.offer, s, formats[fi].drm, value)) &&
                                emitted.emplace(di, canonical_node(&f.catalog, st->target), fi, m)
                                    .second)
                                out.push_back({a, s, di, m, fi, rank});
                        }
                }
            }
    }
    return out;
}
static directory per_modifier(Fixture &f, dev_t pin)
{
    directory out;
    size_t nt = gb_gpu_offer_tranches(f.offer);
    std::vector<dev_t> ids;
    std::vector<size_t> nodes(nt);
    std::vector<const gb_gpu_tranche *> tr;
    for (size_t t = 0; t < nt; ++t) {
        tr.push_back(gb_gpu_offer_tranche(f.offer, t));
        dev_t key = canonical_node(&f.catalog, tr[t]->target);
        auto found = std::find(ids.begin(), ids.end(), key);
        nodes[t] = static_cast<size_t>(found - ids.begin());
        if (found == ids.end())
            ids.push_back(key);
    }
    std::vector<size_t> first(ids.size());
    for (uint32_t di = 0; di < f.catalog.cards.size(); ++di) {
        const auto &d = *f.catalog.cards[di];
        if (pin && pin != d.render)
            continue;
        for (uint8_t fi = 0; fi < 2; ++fi)
            for (uint32_t m = 0; m < d.modifiers[fi].size(); ++m) {
                std::fill(first.begin(), first.end(), SIZE_MAX);
                size_t allocation = SIZE_MAX;
                for (size_t t = 0; t < nt; ++t) {
                    if (!(tr[t]->flags & 3) || !gb_gpu_offer_contains(f.offer, t, formats[fi].drm,
                                                                      d.modifiers[fi][m].value))
                        continue;
                    if (allocation == SIZE_MAX)
                        allocation = t;
                    if ((tr[t]->flags & 2) && first[nodes[t]] == SIZE_MAX)
                        first[nodes[t]] = t;
                }
                for (size_t s : first)
                    if (s != SIZE_MAX) {
                        auto rank = static_cast<uint8_t>(2 - d.matches(tr[allocation]->target) -
                                                         d.matches(tr[s]->target));
                        out.push_back({allocation, s, di, m, fi, rank});
                    }
            }
    }
    std::sort(out.begin(), out.end(), ordered);
    return out;
}
static gb_vk_plan *prepare_plan(Fixture &f, dev_t pin, dev_t sampler = 0)
{
    gb_vk_plan *p = nullptr;
    CHECK(!gb_vk_plan_create(&p, &f.catalog, f.offer, 641, 31, pin, sampler, 2 << 20));
    return p;
}
static void verify(unsigned tranches, unsigned seed)
{
    Fixture f(tranches, seed);
    size_t before = gb_gpu_feedback_bytes(f.builder);
    for (dev_t pin : {0, 21, 28}) {
        auto expected = nested(f, pin), other = per_modifier(f, pin);
        auto *p = prepare_plan(f, pin);
        CHECK(p->choices.size() == expected.size() && other.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            auto v = expected[i], w = p->choices[i], x = other[i];
            CHECK(v.group() == w.group() && v.modifier == w.modifier && v.group() == x.group() &&
                  v.modifier == x.modifier);
        }
        CHECK(!gb_vk_plan_stats(p).property_queries);
        gb_vk_plan_destroy(&p);
        CHECK(gb_gpu_feedback_bytes(f.builder) == before);
    }
    auto expected = nested(f, 0);
    for (dev_t sampler : {10, 21, 91}) {
        auto *p = prepare_plan(f, 0, sampler);
        size_t at = 0;
        for (const auto &choice : expected) {
            auto target = gb_gpu_offer_tranche(f.offer, choice.sampling)->target;
            if (canonical_node(&f.catalog, target) != canonical_node(&f.catalog, sampler))
                continue;
            CHECK(at < p->choices.size() && p->choices[at].group() == choice.group() &&
                  p->choices[at].modifier == choice.modifier);
            ++at;
        }
        CHECK(at == p->choices.size());
        gb_vk_plan_destroy(&p);
    }
    void *reservation;
    size_t charged = (8u << 20) - before - 128;
    CHECK(!gb_gpu_offer_allocate(f.offer, charged, &reservation));
    gb_vk_plan *p = nullptr;
    CHECK(gb_vk_plan_create(&p, &f.catalog, f.offer, 641, 31, 0, 0, 2u << 20) == -ENOSPC && !p);
    gb_gpu_offer_deallocate(f.offer, reservation, charged);
    CHECK(gb_gpu_feedback_bytes(f.builder) == before);
}
static void color_plans()
{
    struct Row {
        uint32_t format, pad;
        uint64_t modifier;
    };
    const Row rows[] = {{DRM_FORMAT_ARGB8888, 0, 0},
                        {DRM_FORMAT_ABGR2101010, 0, 0},
                        {DRM_FORMAT_ABGR16161616, 0, 0},
                        {DRM_FORMAT_ABGR16161616F, 0, 0},
                        {DRM_FORMAT_XBGR16161616F, 0, 0}};
    gb_gpu_feedback *builder = nullptr;
    CHECK(!gb_gpu_feedback_create(&builder, 1 << 18));
    int fd = memfd_create("color-quality", MFD_CLOEXEC);
    CHECK(fd >= 0 && write(fd, rows, sizeof(rows)) == sizeof(rows) &&
          !gb_gpu_feedback_table(builder, fd, sizeof(rows)));
    dev_t device = 20;
    const uint16_t low[] = {0, 1}, high[] = {2, 3, 4};
    for (unsigned tier = 0; tier < 2; ++tier)
        CHECK(!gb_gpu_feedback_device(builder, &device, sizeof(device)) &&
              !gb_gpu_feedback_flags(builder,
                                     tier ? GB_GPU_SAMPLING : GB_GPU_SAMPLING | GB_GPU_SCANOUT) &&
              !gb_gpu_feedback_indices(builder, tier ? high : low,
                                       tier ? sizeof(high) : sizeof(low)) &&
              !gb_gpu_feedback_tranche(builder));
    CHECK(!gb_gpu_feedback_done(builder, nullptr));
    auto *offer = gb_gpu_feedback_capture(builder);
    gb_vk_inventory catalog;
    auto card = std::make_unique<Card>();
    card->render = device;
    for (auto &mods : card->modifiers)
        mods.push_back({0, 1});
    catalog.cards.push_back(std::move(card));
    auto check = [&](uint32_t request, std::vector<uint32_t> expected) {
        gb_vk_plan *p = nullptr;
        CHECK(!gb_vk_plan_color(&p, &catalog, offer, 640, 32, device, 0, 1 << 20, request));
        std::vector<uint32_t> actual;
        for (const auto &choice : p->choices)
            actual.push_back(formats[choice.format].drm);
        CHECK(actual == expected);
        gb_vk_plan_destroy(&p);
    };
    check(gb_color_bit(GB_COLOR_SRGB),
          {DRM_FORMAT_ABGR16161616, DRM_FORMAT_ABGR16161616F, DRM_FORMAT_ARGB8888});
    check(gb_color_bit(GB_COLOR_SRGB) | GB_COLOR_TARGET_BYTE_SDR, {DRM_FORMAT_ARGB8888});
    check(gb_color_bit(GB_COLOR_BT2100) | gb_color_bit(GB_COLOR_LINEAR203),
          {DRM_FORMAT_ABGR16161616F, DRM_FORMAT_ABGR16161616});
    check(gb_color_bit(GB_COLOR_BT2100) | GB_COLOR_TARGET_OPAQUE,
          {DRM_FORMAT_ABGR16161616, DRM_FORMAT_ABGR16161616F, DRM_FORMAT_XBGR16161616F,
           DRM_FORMAT_ABGR2101010});
    gb_vk_plan *invalid = nullptr;
    CHECK(gb_vk_plan_color(&invalid, &catalog, offer, 640, 32, device, 0, 1 << 20,
                           gb_color_bit(GB_COLOR_SRGB) | gb_color_bit(GB_COLOR_BT2100)) ==
              -EINVAL &&
          !invalid);
    gb_gpu_offer_release(offer);
    gb_gpu_feedback_destroy(&builder);
    std::puts("GPU color selection: precision across tranches, opaque-only storage, explicit byte "
              "SDR and incompatible encodings passed");
}
static void deferred_order()
{
    uint32_t seed = 0xf32103a1;
    for (size_t count = 0; count <= 1025; count = count < 26 ? count + 1 : count * 2 - 1) {
        std::vector<Choice> values;
        for (size_t i = 0; i < count; ++i) {
            seed = seed * 1664525 + 1013904223;
            values.push_back({static_cast<size_t>((seed >> 16) % 31), i, 12, 3, 1, 0, 0, seed});
        }
        auto expected = values;
        std::stable_sort(expected.begin(), expected.end(), [](const Choice &a, const Choice &b) {
            return a.allocation < b.allocation;
        });
        sort_sizes(values.data(), values.size());
        for (size_t i = 0; i < count; ++i)
            CHECK(values[i].allocation == expected[i].allocation &&
                  values[i].sampling == expected[i].sampling &&
                  values[i].attempted == expected[i].attempted);
    }
}
static void run()
{
    color_plans();
    deferred_order();
    for (unsigned t : {1u, 4u, 9u, 18u, 48u})
        for (unsigned seed = 0; seed < 3; ++seed)
            verify(t, seed);
    std::puts("GPU planner: all ordered tuples agree across three traversals, device pins, "
              "aliases and empty intersections.");
}
} // namespace suite_planner

/* ---- 2. scene-frames + software/GPU damage_frames + color_frames --------- */
namespace suite_scene_frames
{
static unsigned frame_sample_bytes(uint32_t f)
{
    return f == DRM_FORMAT_ABGR16161616 || f == DRM_FORMAT_XBGR16161616 ||
                   f == DRM_FORMAT_ABGR16161616F || f == DRM_FORMAT_XBGR16161616F
               ? 8
               : 4;
}
struct fixture {
    uint32_t fourcc = 0, color_target = 0;
    uint32_t width = 0, height = 0, w = 0, h = 0, stride = 0;
    uint64_t scene = 0, slot = 0, *sequence = nullptr;
    gb_gpu_live *gpu = nullptr;
    gb_renderer *renderer = nullptr;
    gb_render_service *cpu = nullptr;
    int arena = -1, drm = -1, event = -1, dmabuf = -1;
    uint32_t acquire = 0, release = 0;
    uint8_t *reference = nullptr, *mapped = nullptr;
    gb_gpu_image_info info{};
    uint64_t seq = 0, point = 0, revision = 0;
    uint64_t gpu_time = 0, cpu_time = 0;
};
static gb_bytes invoke(fixture *f, const uint8_t *p, uint32_t len, int input, int *fd,
                       uint8_t *result)
{
    int local = input < 0 ? -1 : fcntl(input, F_DUPFD_CLOEXEC, 0);
    CHECK(input < 0 || local >= 0);
    *fd = -1;
    f->seq = ++*f->sequence;
    gb_bytes bytes = gb_gpu_live_invoke(f->gpu, p, len, &local, f->seq, fd, result);
    if (local >= 0)
        CHECK(!close(local));
    return bytes;
}
static gb_gpu_reply control(fixture *f, const uint8_t *p, uint32_t len, int input, int *fd)
{
    uint8_t out[GB_GPU_REPLY_BYTES];
    gb_bytes result = invoke(f, p, len, input, fd, out);
    gb_gpu_reply r;
    CHECK(!gb_gpu_reply_read(result.data, result.length, gb_get_u32(p), *fd >= 0, &r));
    return r;
}
static gb_gpu_reply op(fixture *f, uint32_t cmd, int *fd)
{
    uint8_t p[16] = {};
    gb_put_u32(p, cmd);
    gb_put_u64(p + 8, f->slot);
    return control(f, p, sizeof(p), -1, fd);
}
static void register_surface(fixture *f, dev_t target)
{
    uint8_t p[96] = {}, *piece = p + 24, *at = piece + GB_GPU_PACKET_HEADER;
    gb_put_u32(p, GB_GPU_UPLOAD);
    gb_put_u64(p + 8, f->scene);
    gb_put_u64(p + 16, 1);
    gb_put_u32(piece, GB_GPU_RECORDS);
    gb_put_u32(piece + 4, 7);
    gb_put_u32(piece + 8, 16);
    gb_put_u32(at, GB_GPU_DEVICE_EVENT);
    gb_put_u32(at + 4, sizeof(target));
    std::memcpy(at + 8, &target, sizeof(target));
    at += 8 + sizeof(target);
    gb_put_u32(at, GB_GPU_FLAGS_EVENT);
    gb_put_u32(at + 4, 4);
    gb_put_u32(at + 8, 2);
    at += 12;
    gb_put_u32(at, GB_GPU_INDICES_EVENT);
    gb_put_u32(at + 4, 2);
    at += 10;
    gb_put_u32(at, GB_GPU_TRANCHE_EVENT);
    at += 8;
    int table = memfd_create("admission", MFD_CLOEXEC), fd = -1;
    uint32_t row[] = {f->fourcc ? f->fourcc : static_cast<uint32_t>(DRM_FORMAT_ARGB8888), 0, 0, 0};
    CHECK(table >= 0 && write(table, row, 16) == 16 &&
          !control(f, p, static_cast<uint32_t>(at - p), table, &fd).status && !close(table));
}
static bool try_allocate_slot(fixture *f, dev_t target)
{
    uint8_t p[56] = {};
    int fd = -1;
    gb_put_u32(p, GB_GPU_ALLOCATE);
    gb_put_u32(p + 4, f->color_target ? f->color_target
                                      : (gb_color_bit(GB_COLOR_SRGB) | GB_COLOR_TARGET_BYTE_SDR));
    gb_put_u64(p + 8, f->slot);
    gb_put_u64(p + 16, f->scene);
    gb_put_u64(p + 24, 1);
    gb_put_u32(p + 32, f->w);
    gb_put_u32(p + 36, f->h);
    gb_put_u64(p + 40, UINT64_MAX);
    gb_gpu_reply candidate = control(f, p, sizeof(p), -1, &fd);
    if (candidate.status || fd < 0)
        return false;
    pin_loaded_vulkan_icds();
    for (;;) {
        CHECK(!candidate.status && fd >= 0 && candidate.image.renderer == target &&
              !candidate.image.modifier);
        f->info = candidate.image;
        f->mapped = static_cast<uint8_t *>(
            mmap(nullptr, f->info.allocation_bytes, PROT_READ, MAP_SHARED, fd, 0));
        if (f->mapped != MAP_FAILED)
            break;
        CHECK(errno == EPERM || errno == EACCES || errno == ENODEV || errno == EINVAL);
        candidate = op(f, GB_GPU_REJECT, &fd);
        if (candidate.status || fd < 0)
            return false;
    }
    f->dmabuf = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    CHECK(f->dmabuf >= 0);
    CHECK(!op(f, GB_GPU_ACQUIRE_FD, &fd).status && !drmSyncobjFDToHandle(f->drm, fd, &f->acquire));
    CHECK(!op(f, GB_GPU_RELEASE_FD, &fd).status && !drmSyncobjFDToHandle(f->drm, fd, &f->release));
    CHECK(!op(f, GB_GPU_EVENT_FD, &fd).status);
    f->event = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    CHECK(f->event >= 0);
    return true;
}
static gb_render_result render(fixture *f, const uint8_t *p, uint32_t n, int in, int *fd)
{
    uint8_t wire[GB_GPU_REPLY_BYTES];
    gb_bytes result = invoke(f, p, n, in, fd, wire);
    gb_render_result r;
    CHECK(!gb_render_result_read(result.data, result.length, f->seq, &r));
    if (r.positions.length) {
        static uint8_t saved[24];
        CHECK(r.positions.length == sizeof(saved));
        std::memcpy(saved, r.positions.data, sizeof(saved));
        r.positions.data = saved;
    }
    return r;
}
static void meta(fixture *f, uint32_t cmd, uint64_t id, uint64_t revision, int fd)
{
    uint8_t p[GB_RENDER_META_BYTES];
    int out = -1;
    CHECK(cmd == GB_RENDER_PIXELS_LOAD ? !gb_render_pixels_meta(p, cmd, id)
                                       : !gb_render_scene_meta(p, cmd, id, revision));
    gb_render_result cpu;
    if (f->gpu) {
        gb_render_result r = render(f, p, sizeof(p), fd, &out);
        CHECK(!r.error && out < 0);
    } else
        f->seq = ++*f->sequence;
    if (f->cpu) {
        gb_render_service_execute(f->cpu, f->arena, 1 << 20, p, sizeof(p), fd, f->seq, &cpu);
        CHECK(!cpu.error);
    }
}
static void load(fixture *f, const gb_scene_image_source *src)
{
    int fd = -1;
    CHECK(!gb_scene_image_prepare(&fd, src, f->scene, ++f->revision, 1 << 20, nullptr));
    meta(f, GB_RENDER_SCENE_LOAD, f->scene, f->revision, fd);
    CHECK(!close(fd));
}
static uint32_t frame_bytes(fixture *f, uint8_t *p, bool gpu, bool ime)
{
    gb_text_geometry geom{};
    geom.identity = f->scene;
    geom.width = f->width;
    geom.height = f->height;
    geom.pixel_width = f->w;
    geom.pixel_height = f->h;
    geom.scale = 150;
    geom.stride = gpu ? 0 : f->stride;
    geom.background = 0xff101010u;
    CHECK(!(gpu ? gb_render_gpu_frame(p, &geom, f->revision, f->slot)
                : gb_render_scene_frame(p, &geom, f->revision)));
    if (!ime)
        return GB_RENDER_FRAME_BYTES;
    const gb_bytes text = GB_BYTES_LITERAL("編");
    uint32_t n = 8 + GB_PREEDIT_HEADER + GB_PREEDIT_RUN + text.length;
    gb_put_u32(p + 4, GB_RENDER_FRAME_BYTES + n);
    gb_render_frame_anchor(p, {UINT64_MAX, 1, 0}, 1);
    uint8_t *tail = p + GB_RENDER_FRAME_BYTES;
    gb_put_u64(tail, 3);
    tail += 8;
    gb_put_u32(tail, GB_PREEDIT_MAGIC);
    gb_put_u32(tail + 4, n - 8);
    gb_put_u32(tail + 8, text.length);
    gb_put_u32(tail + 12, 1);
    gb_put_u32(tail + 16, 3);
    gb_put_u32(tail + 20, 3);
    gb_put_u32(tail + 24, 1);
    gb_put_u32(tail + 28, 1);
    gb_put_u32(tail + 32, 3);
    gb_put_u32(tail + 36, 1);
    gb_put_u32(tail + 40, 0);
    std::memcpy(tail + 44, text.data, text.length);
    return GB_RENDER_FRAME_BYTES + n;
}
static double pq_encode(double nits)
{
    double p = std::pow(std::fmax(0.0, nits) / 10000.0, 2610.0 / 16384.0);
    return std::pow((3424.0 / 4096.0 + (2413.0 / 128.0) * p) / (1.0 + (2392.0 / 128.0) * p),
                    2523.0 / 32.0);
}
static gb_pixel_asset *color_asset(gb_pixel_pool *pool)
{
    static const double patches[2][8][4] = {{{0, 0, 0, 1},
                                             {.1, .1, .1, 1},
                                             {20, 20, 20, 1},
                                             {100, 100, 100, 1},
                                             {203, 203, 203, 1},
                                             {1000, 1000, 1000, 1},
                                             {1000, 0, 0, 1},
                                             {500, 500, 500, .37}},
                                            {{.0001, .0001, .0001, 1},
                                             {.005, .005, .005, 1},
                                             {1, 1, 1, 1},
                                             {4000, 4000, 4000, 1},
                                             {10000, 10000, 10000, 1},
                                             {0, 1000, 0, 1},
                                             {0, 0, 4000, .125},
                                             {10000, 10000, 10000, 0}}};
    uint8_t p[GB_PIXELS_HEADER + GB_PIXELS_RECORD + 8 * 8 * 8] = {};
    gb_put_u32(p, GB_PIXELS_MAGIC);
    gb_put_u32(p + 4, GB_PIXELS_BT2100_PQ_RGBA16);
    gb_put_u64(p + 8, sizeof(p));
    gb_put_u32(p + 16, 1);
    gb_put_u32(p + 24, 8);
    gb_put_u32(p + 28, 8);
    gb_put_u64(p + 32, 44);
    for (unsigned i = 0; i < 64; ++i)
        for (unsigned c = 0; c < 4; ++c) {
            double v = patches[i / 32][i % 8][c];
            auto u = static_cast<uint32_t>(std::lround(65535.0 * (c == 3 ? v : pq_encode(v))));
            size_t at = 44 + 8 * i + 2 * c;
            p[at] = static_cast<uint8_t>(u);
            p[at + 1] = static_cast<uint8_t>(u >> 8);
        }
    gb_pixel_asset *upload = nullptr, *a = nullptr;
    CHECK(!gb_pixel_upload_begin(pool, sizeof(p), &upload));
    for (unsigned at = 0; at < sizeof(p);) {
        unsigned n = sizeof(p) - at < 13 ? static_cast<unsigned>(sizeof(p)) - at : 13;
        CHECK(!gb_pixel_upload_append(upload, {p + at, n}));
        at += n;
    }
    CHECK(!gb_pixel_upload_finish(&upload, &a, nullptr));
    return a;
}
static void consume(fixture *f)
{
    CHECK(!drmSyncobjTimelineSignal(f->drm, &f->release, &f->point, 1));
    uint64_t count = 0;
    while (count < 2) {
        pollfd poller = {f->event, POLLIN, 0};
        uint64_t value = 0;
        CHECK(poll(&poller, 1, 5000) == 1 && read(f->event, &value, 8) == 8 && value &&
              value <= 2 - count);
        count += value;
    }
}

enum { DAMAGE_SLOTS = 3 };
struct lane {
    fixture slots[DAMAGE_SLOTS];
    uint64_t sequence = 0, display = 0;
    uint8_t *shown[2] = {};
    uint8_t *gpu_row = nullptr;
    bool owns_workers = false;
};
struct observation {
    gb_render_result cpu, gpu;
    uint8_t cpu_positions[24], gpu_positions[24];
};
static bool lane_open(lane *l, int drm, dev_t device, uint32_t mode, lane *shared, uint32_t fourcc,
                      gb_color_encoding encoding)
{
    gb_native_limits limits = {16 << 20, 8 << 20, 16 << 20, 8 << 20};
    fixture *first = l->slots;
    *first = {};
    first->fourcc = fourcc;
    first->color_target = gb_color_bit(encoding);
    first->width = 641;
    first->height = 32;
    first->w = 802;
    first->h = 40;
    first->stride = 3264;
    first->scene = 17;
    first->slot = 311;
    first->sequence = &l->sequence;
    first->drm = drm;
    l->owns_workers = !shared;
    if (shared) {
        first->renderer = shared->slots->renderer;
        first->cpu = shared->slots->cpu;
        first->gpu = shared->slots->gpu;
        first->sequence = shared->slots->sequence;
        first->width = 511;
        first->height = 28;
        first->w = 639;
        first->h = 35;
        first->stride = 2560;
        first->scene = 18;
    } else {
        CHECK(!gb_renderer_create(&first->renderer, limits.resource_bytes) &&
              !gb_render_service_create(&first->cpu, first->renderer, limits.scene_bytes,
                                        limits.workspace_bytes));
        if (mode < GB_REDRAW_MODE_COUNT)
            gb_render_service_damage_mode(first->cpu, mode);
        if (drm >= 0) {
            if (gb_gpu_live_create(&first->gpu, &limits, 1 << 20) != 0) {
                gb_render_service_destroy(first->cpu);
                gb_renderer_destroy(first->renderer);
                return false;
            }
            if (mode < GB_REDRAW_MODE_COUNT)
                gb_gpu_live_damage_mode(first->gpu, mode);
        }
    }
    if (first->gpu)
        register_surface(first, device);
    for (unsigned i = 0; i < DAMAGE_SLOTS; ++i) {
        fixture *s = &l->slots[i];
        *s = *first;
        s->slot = 311 + i + (shared ? DAMAGE_SLOTS : 0);
        s->arena = memfd_create("damage-slot", MFD_CLOEXEC);
        CHECK(s->arena >= 0 && !ftruncate(s->arena, 1 << 20));
        s->reference = static_cast<uint8_t *>(
            mmap(nullptr, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, s->arena, 0));
        CHECK(s->reference != MAP_FAILED);
        std::memset(s->reference + GB_RENDER_CONTROL, 0xa5, static_cast<size_t>(s->stride) * s->h);
        if (s->gpu && !try_allocate_slot(s, device)) {
            for (unsigned k = 0; k <= i; ++k) {
                munmap(l->slots[k].reference, 1 << 20);
                close(l->slots[k].arena);
                if (k < i) {
                    int fd;
                    (void)op(&l->slots[k], GB_GPU_DROP_SLOT, &fd);
                    munmap(l->slots[k].mapped, l->slots[k].info.allocation_bytes);
                    drmSyncobjDestroy(l->slots[k].drm, l->slots[k].acquire);
                    drmSyncobjDestroy(l->slots[k].drm, l->slots[k].release);
                    close(l->slots[k].dmabuf);
                    close(l->slots[k].event);
                }
            }
            if (l->owns_workers) {
                gb_gpu_live_destroy(first->gpu);
                gb_render_service_destroy(first->cpu);
                gb_renderer_destroy(first->renderer);
            }
            return false;
        }
    }
    for (unsigned i = 0; i < (first->gpu ? 2u : 1u); ++i) {
        l->shown[i] = static_cast<uint8_t *>(std::calloc(static_cast<size_t>(first->w) * first->h,
                                                         i == 0 ? 4 : frame_sample_bytes(fourcc)));
        CHECK(l->shown[i]);
    }
    if (first->gpu) {
        l->gpu_row = static_cast<uint8_t *>(
            std::malloc(static_cast<size_t>(first->w) * frame_sample_bytes(fourcc)));
        CHECK(l->gpu_row);
    }
    return true;
}
static void lane_close(lane *l)
{
    fixture *f = l->slots;
    for (unsigned i = 0; i < DAMAGE_SLOTS; ++i) {
        fixture *s = &l->slots[i];
        if (s->gpu) {
            int fd = -1;
            CHECK(!op(s, GB_GPU_DROP_SLOT, &fd).status &&
                  !munmap(s->mapped, s->info.allocation_bytes));
            CHECK(!drmSyncobjDestroy(s->drm, s->acquire) && !drmSyncobjDestroy(s->drm, s->release));
            CHECK(!close(s->dmabuf) && !close(s->event));
        }
        if (s->cpu)
            CHECK(!munmap(s->reference, 1 << 20) && !close(s->arena));
    }
    if (l->owns_workers) {
        gb_gpu_live_destroy(f->gpu);
        gb_render_service_destroy(f->cpu);
        gb_renderer_destroy(f->renderer);
    }
    std::free(l->shown[0]);
    std::free(l->shown[1]);
    std::free(l->gpu_row);
}
static void save_positions(gb_render_result *r, uint8_t saved[24])
{
    if (r->positions.length) {
        CHECK(r->positions.length == 24);
        std::memcpy(saved, r->positions.data, 24);
        r->positions.data = saved;
    }
}
static uint32_t frame_request(fixture *f, uint8_t *request, bool gpu, bool ime, uint64_t buffer,
                              uint64_t displayed, uint32_t background)
{
    uint32_t n = frame_bytes(f, request, gpu, ime);
    if (ime)
        gb_put_u32(request + 64, 0);
    gb_put_u32(request + 52, background);
    gb_render_frame_bases(request, buffer, displayed);
    return n;
}
static void lane_draw(lane *l, unsigned slot, unsigned step, bool ime, uint32_t background,
                      observation *o)
{
    fixture *s = &l->slots[slot];
    s->revision = l->slots[0].revision;
    uint8_t request[256], wire[GB_RENDER_REPLY_BYTES];
    std::memset(request, 0xa5, sizeof(request));
    uint64_t buffer = step == 5 ? UINT64_MAX : s->point;
    uint64_t displayed = step == 8 ? UINT64_MAX : l->display;
    if (s->gpu) {
        uint32_t n = frame_request(s, request, true, ime, buffer, displayed, background);
        int fd = -1;
        o->gpu = render(s, request, n, -1, &fd);
        CHECK(!o->gpu.error);
        save_positions(&o->gpu, o->gpu_positions);
        CHECK(!drmSyncobjTimelineWait(s->drm, &s->acquire, &s->seq, 1,
                                      static_cast<int64_t>(test_deadline()), 0, nullptr));
    } else
        s->seq = ++*s->sequence;
    uint32_t n = frame_request(s, request, false, ime, buffer, displayed, background);
    gb_render_result raw;
    gb_render_service_execute(s->cpu, s->arena, 1 << 20, request, n, -1, s->seq, &raw);
    gb_bytes reply = gb_render_service_reply(s->cpu, &raw, wire);
    CHECK(!gb_render_result_read(reply.data, reply.length, s->seq, &o->cpu));
    CHECK(!o->cpu.error && gb_render_observe_scene(s->reference, s->scene) == s->seq);
    save_positions(&o->cpu, o->cpu_positions);
    s->point = s->seq;
}
static void metadata(const gb_render_result *a, const gb_render_result *b)
{
    CHECK(a->unresolved == b->unresolved && a->scene == b->scene && a->revision == b->revision &&
          (a->flags & (GB_RENDER_HIT_IMAGE | GB_RENDER_CARET)) ==
              (b->flags & (GB_RENDER_HIT_IMAGE | GB_RENDER_CARET)) &&
          (!(a->flags & GB_RENDER_HIT_IMAGE) || a->hit_geometry == b->hit_geometry) &&
          !std::memcmp(&a->cursor, &b->cursor, sizeof(a->cursor)) &&
          a->positions.length == b->positions.length &&
          (!a->positions.length ||
           !std::memcmp(a->positions.data, b->positions.data, a->positions.length)));
}
static void access_gpu(fixture *s, bool begin)
{
    dma_buf_sync sync{};
    sync.flags = (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ;
    CHECK(!ioctl(s->dmabuf, DMA_BUF_IOCTL_SYNC, &sync));
}
static const uint8_t *row_at(const fixture *s, bool gpu, unsigned y)
{
    if (gpu)
        return s->mapped + s->info.planes[0].offset +
               static_cast<size_t>(y) * s->info.planes[0].stride;
    return s->reference + GB_RENDER_CONTROL + static_cast<size_t>(y) * s->stride;
}
static void compare_damage(lane *candidate, lane *reference, unsigned slot, unsigned step, bool gpu,
                           bool commit, const gb_render_result *r)
{
    (void)step;
    fixture *a = candidate->slots + slot, *b = reference->slots + slot;
    if (gpu) {
        access_gpu(a, true);
        access_gpu(b, true);
    }
    CHECK(gb_damage_valid(&r->damage, a->w, a->h));
    size_t bpp = gpu ? frame_sample_bytes(a->info.format) : 4;
    for (unsigned y = 0; y < a->h; ++y) {
        const uint8_t *got = row_at(a, gpu, y), *want = row_at(b, gpu, y);
        size_t bytes = static_cast<size_t>(a->w) * bpp;
        if (gpu) {
            std::memcpy(candidate->gpu_row, got, bytes);
            std::memcpy(reference->gpu_row, want, bytes);
            got = candidate->gpu_row;
            want = reference->gpu_row;
        }
        uint8_t *shown = candidate->shown[gpu] + static_cast<size_t>(y) * a->w * bpp;
        CHECK(!std::memcmp(got, want, bytes));
        if (r->damage.count != GB_DAMAGE_FULL && std::memcmp(want, shown, bytes))
            for (unsigned x = 0; x < a->w; ++x) {
                if (std::memcmp(want + bpp * x, shown + bpp * x, bpp)) {
                    bool found = false;
                    for (uint32_t i = 0; !found && i < r->damage.count; ++i) {
                        gb_damage_rect v = r->damage.rects[i];
                        found = v.l <= static_cast<int32_t>(x) && static_cast<int32_t>(x) < v.r &&
                                v.t <= static_cast<int32_t>(y) && static_cast<int32_t>(y) < v.b;
                    }
                    CHECK(found);
                }
            }
        if (commit)
            std::memcpy(shown, want, bytes);
        if (!gpu)
            for (unsigned j = a->w * 4; j < a->stride; ++j)
                CHECK(got[j] == 0xa5);
    }
    if (gpu) {
        access_gpu(a, false);
        access_gpu(b, false);
    }
}
static gb_render_damage_metrics lane_metrics(const lane *l)
{
    return l->slots->gpu ? gb_gpu_live_damage_metrics(l->slots->gpu)
                         : gb_render_service_damage_metrics(l->slots->cpu);
}
static bool run_damage_frames(int drm, dev_t device, unsigned mode, unsigned steps)
{
    lane outputs[2] = {};
    if (!lane_open(&outputs[0], drm, device, mode, nullptr, DRM_FORMAT_ARGB8888, GB_COLOR_SRGB))
        return false;
    if (!lane_open(&outputs[1], drm, device, GB_REDRAW_FULL, nullptr, DRM_FORMAT_ARGB8888,
                   GB_COLOR_SRGB)) {
        lane_close(&outputs[0]);
        return false;
    }
    paint_layout layout;
    gb_geometry_frame *geometry = paint_geometry(&layout);
    scene_content content = make_scene_content();
    gb_scene_image_source text = scene_source(geometry, &content);
    text.hit_test = true;
    pixel_scene_content images{};
    images.references[0] = {123, 0};
    images.references[1] = {123, 1};
    gb_scene_image_source image = pixel_scene_source(&images);
    gb_pixel_pool *pool = nullptr;
    CHECK(!gb_pixel_pool_create(&pool, 1 << 20, UINT32_MAX));
    gb_pixel_asset *asset = color_asset(pool);
    for (unsigned j = 0; j < 2; ++j)
        meta(outputs[j].slots, GB_RENDER_PIXELS_LOAD, 123, 0, gb_pixel_asset_fd(asset));
    layout.styles[0].lengths[GB_BOX_WIDTH] = outputs[0].slots->width;
    layout.styles[0].lengths[GB_BOX_HEIGHT] = 32;
    layout.styles[1].lengths[GB_BOX_WIDTH] = 140;
    layout.styles[4].lengths[GB_BOX_WIDTH] = 165;
    content.backgrounds[0] = 0;
    content.backgrounds[2] = 0x60f01020u;
    content.backgrounds[3] = 0x8030f020u;
    content.backgrounds[4] = 0x404080ffu;
    content.fonts[0].slant = 1;
    content.fonts[0].decoration = 1;
    content.fonts[0].decoration_style = 4;
    const gb_bytes names[] = {GB_BYTES_LITERAL("jÁfi"), GB_BYTES_LITERAL("قائمة"),
                              GB_BYTES_LITERAL("CPU 71%"), GB_BYTES_LITERAL("時刻")};
    uint32_t rng = 0xda6a9e37u;
    bool ime = false;
    uint32_t bg = 0;
    for (unsigned i = 0; i < steps; ++i) {
        rng = rng * 1664525u + 1013904223u;
        unsigned slot = i < 3 ? i : i <= 5 ? 2 : ((i % 31 < 20) ? i % 2 : rng % 3);
        bool commit = i != 2 && (i < 9 || i % 19 < 15);
        bool icons = i >= 12 && i % 37 >= 31;
        bool update =
            i != 3 && i != 4 && i != 5 && (i < 9 || i % 7 != 4 || i % 37 == 0 || i % 37 == 31);
        if (update) {
            if (i == 1)
                content.texts[0] = names[0];
            else if (i == 2)
                content.texts[2] = names[1];
            else if (i >= 6) {
                if (i % 5)
                    content.texts[0] = names[rng >> 30];
                else
                    content.texts[2] = names[rng >> 30];
                content.backgrounds[3] = i % 13 == 0 ? 0 : (0x60000000u | (rng & 0xffffffu));
                if (i % 6 == 0)
                    layout.styles[4].lengths[GB_BOX_MARGIN_LEFT] =
                        static_cast<double>(rng % 257) + 0.25;
                if (i % 17 == 0)
                    layout.styles[2].lengths[GB_BOX_MARGIN_LEFT] = i % 34 ? -4.5 : 0.5;
                if (i % 9 == 0)
                    content.texts[1] = i % 18 ? GB_BYTES_LITERAL("") : GB_BYTES_LITERAL("Memory");
                if (i % 23 == 0)
                    bg = bg ? 0 : 0x39173157u;
                images.references[1].representation = 0;
            }
            ime = !icons && i >= 6 && i % 7 < 3;
            for (unsigned j = 0; j < 2; ++j)
                load(outputs[j].slots, icons ? &image : &text);
        }
        observation o[2] = {};
        gb_render_damage_metrics before = lane_metrics(&outputs[0]);
        for (unsigned j = 0; j < 2; ++j)
            lane_draw(&outputs[j], slot, i, ime, bg, &o[j]);
        fixture *s = &outputs[0].slots[slot];
        gb_render_damage_metrics after = lane_metrics(&outputs[0]);
        metadata(&o[0].cpu, &o[1].cpu);
        compare_damage(&outputs[0], &outputs[1], slot, i, false, commit, &o[0].cpu);
        if (s->gpu) {
            metadata(&o[0].gpu, &o[1].gpu);
            compare_damage(&outputs[0], &outputs[1], slot, i, true, commit, &o[0].gpu);
        }
        if (i == 3 && mode) {
            CHECK(after.empty_repairs == before.empty_repairs + 1 &&
                  after.painted == before.painted && after.copied == before.copied &&
                  o[0].cpu.damage.count && o[0].cpu.damage.count != GB_DAMAGE_FULL);
            if (s->gpu)
                CHECK(o[0].gpu.damage.count && o[0].gpu.damage.count != GB_DAMAGE_FULL);
        }
        if (i == 4 && mode)
            CHECK(!o[0].cpu.damage.count && (!s->gpu || !o[0].gpu.damage.count));
        if (i == 5) {
            uint64_t pixels = after.copied - before.copied;
            CHECK(pixels == static_cast<uint64_t>(s->w) * s->h);
        }
        if (i == 8)
            CHECK(o[0].cpu.damage.count == GB_DAMAGE_FULL);
        for (unsigned j = 0; j < 2; ++j) {
            fixture *out = &outputs[j].slots[slot];
            if (out->gpu)
                consume(out);
            if (commit)
                outputs[j].display = out->point;
        }
    }
    gb_geometry_frame_release(geometry);
    gb_pixel_asset_release(asset);
    gb_pixel_pool_release(pool);
    lane_close(&outputs[0]);
    lane_close(&outputs[1]);
    return true;
}

static void run()
{
    for (unsigned mode = 1; mode <= GB_REDRAW_MODE_COUNT; ++mode)
        CHECK(run_damage_frames(-1, 0, mode, 38));
    std::puts("damage_frames (software): all 11 redraw modes + PQ16 artwork + empty/unknown "
              "witnesses passed");
    gb_renderer_purge_caches();
}
} // namespace suite_scene_frames

/* ---- 3. Graphite Vulkan + software Wave 1-6 scene parity ----------------- */
namespace suite_gpu_wave1
{
static void put_f32_le(uint8_t *p, float v)
{
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(bits));
    gb_put_u32(p, bits);
}
static size_t build_gwp1_badge(uint8_t *buf, float r_col, float g_col, float b_col)
{
    std::memset(buf, 0, 256);
    gb_put_u32(buf + 0, GB_PROVIDER_SUBTREE_MAGIC);
    put_f32_le(buf + 8, 28.0f);
    put_f32_le(buf + 12, 36.0f);
    put_f32_le(buf + 16, 48.0f);
    put_f32_le(buf + 20, 16.0f);
    put_f32_le(buf + 24, 20.0f);
    put_f32_le(buf + 28, 24.0f);
    gb_put_u32(buf + 40, 1);
    gb_put_u32(buf + 44, 2);
    gb_put_u32(buf + 48, 0);
    gb_provider_node node{};
    node.parent = UINT32_MAX;
    node.width = 36.0f;
    node.height = 20.0f;
    node.radius = 5.0f;
    node.clip = 1;
    std::memcpy(buf + GB_PROVIDER_SUBTREE_HEADER, &node, sizeof(node));
    gb_provider_cmd cmds[2]{};
    cmds[0].node = 0;
    cmds[0].kind = GB_PROV_CMD_RECT;
    cmds[0].w = 36.0f;
    cmds[0].h = 20.0f;
    cmds[0].radius = 5.0f;
    cmds[0].color = {r_col, g_col, b_col, 1.0f};
    cmds[1].node = 0;
    cmds[1].kind = GB_PROV_CMD_LINE;
    cmds[1].x = 4.0f;
    cmds[1].y = 10.0f;
    cmds[1].w = 32.0f;
    cmds[1].h = 10.0f;
    cmds[1].stroke_width = 2.0f;
    cmds[1].color = {1.0f, 1.0f, 1.0f, 0.9f};
    std::memcpy(buf + GB_PROVIDER_SUBTREE_HEADER + sizeof(node), cmds, sizeof(cmds));
    return GB_PROVIDER_SUBTREE_HEADER + sizeof(node) + sizeof(cmds);
}
static gb_view_snapshot *make_snapshot(gb_declarations *d, const char *name,
                                       gb_epoch_allocator *epochs)
{
    uint32_t source = style_member(d, style_member(d, 0, "views"), name), view = 0;
    while (view < gb_declarations_view_count(d) && gb_declarations_view(d, view)->source != source)
        ++view;
    CHECK(view < gb_declarations_view_count(d));
    gb_view_program *p = nullptr;
    CHECK(gb_view_program_create(&p, d, 1 << 26, nullptr) == 0);
    uint32_t ns = gb_view_program_sources(p);
    CHECK(ns <= 8);
    gb_view_input inputs[8]{};
    for (uint32_t i = 0; i < ns; ++i)
        inputs[i].owner = 77;
    gb_view_state *state = nullptr;
    CHECK(gb_view_state_create(&state, p, view, epochs, 1 << 26) == 0);
    CHECK(gb_view_state_begin(state, ns ? inputs : nullptr, ns) == 0);
    int r;
    do {
        r = gb_view_state_progress(state, 10000);
    } while (!r);
    CHECK(r == 1);
    gb_view_snapshot *s = gb_view_state_snapshot(state);
    gb_view_state_destroy(&state);
    gb_view_program_release(p);
    return s;
}
static int build_scene_fd(const char *kdl_src, uint64_t scene_id, uint64_t rev,
                          const uint8_t *prov_blob, uint32_t prov_len, uint64_t prov_view)
{
    gb_epoch_allocator ep{};
    gb_epoch_init(&ep, 1);
    gb_declarations *decl = style_compile(kdl_src);
    gb_view_snapshot *vsnap = make_snapshot(decl, "main", &ep);
    gb_style_engine *se = nullptr;
    CHECK(gb_style_engine_create(&se, decl, nullptr, 0, 1 << 22) == 0);
    gb_style_sheet *sheet = nullptr;
    CHECK(gb_style_sheet_prepare(se, vsnap, &sheet, nullptr) == 0);
    gb_box_tree *bt = nullptr;
    CHECK(gb_box_tree_prepare(sheet, 1 << 20, &bt, nullptr) == 0);
    gb_presentation_program *pp = nullptr;
    CHECK(gb_presentation_program_create(&pp, bt, vsnap, 1 << 22, nullptr) == 0);
    gb_text_budget *tb = nullptr;
    CHECK(gb_text_budget_create(&tb, 1 << 20) == 0);
    gb_presentation_state *ps = nullptr;
    CHECK(gb_presentation_state_create(&ps, pp, &ep, tb, 4096, 1 << 22) == 0);
    if (prov_blob && prov_len)
        CHECK(gb_presentation_set_provider_subtree(ps, prov_view, {prov_blob, prov_len}) == 0);
    CHECK(gb_presentation_begin(ps, vsnap) == 0);
    while (!gb_presentation_progress(ps, 256)) {
    }
    gb_presentation_snapshot *psnap = gb_presentation_capture(ps);
    gb_scene_image_source isrc = gb_presentation_image_source(psnap);
    int fd = -1;
    CHECK(gb_scene_image_prepare(&fd, &isrc, scene_id, rev, 1 << 22, nullptr) == 0);
    gb_presentation_snapshot_release(psnap);
    gb_presentation_state_destroy(&ps);
    gb_text_budget_release(tb);
    gb_presentation_program_release(pp);
    gb_box_tree_release(bt);
    gb_style_sheet_release(sheet);
    gb_style_engine_destroy(&se);
    gb_view_snapshot_release(vsnap);
    gb_declarations_destroy(&decl);
    return fd;
}
static void format_step_scene(char *buf, size_t cap, unsigned step)
{
    const char *card_bg = (step % 2 == 0) ? "#2b59c3" : "oklch(0.62 0.19 35)";
    const char *shadow_c = (step == 2) ? "rgba(255, 60, 20, 0.70)" : "rgba(0, 0, 0, 0.65)";
    unsigned radius = (step >= 4) ? 12 : 7;
    unsigned scroll_y = (step * 11) % 30;
    const char *ov_opacity = (step == 3) ? "0.65" : "0.90";
    int n = std::snprintf(
        buf, cap,
        "schema 1\n"
        "provider w module=w.wasm\n"
        "view main layout=grid {\n"
        "    style column_gap=10 padding=8 background=\"#141820\" { columns 84 \"1fr\" 92 }\n"
        "    overlay {\n"
        "        style height=48 border_radius=%u background=\"%s\" {\n"
        "            box_shadow {\n"
        "                - x=3 y=5 blur=10 spread=2 color=\"%s\"\n"
        "                - x=0 y=2 blur=4 spread=1 inset=#true color=\"rgba(255,255,255,0.35)\"\n"
        "            }\n"
        "        }\n"
        "        text \"Card%u\" { style foreground=\"#ffffff\" margin_left=6 align_self=center }\n"
        "        row {\n"
        "            style width=24 height=16 border_radius=4 opacity=%s "
        "background=\"linear-gradient(90deg, #ff5500, #ffcc00)\" align_self=end\n"
        "            (array)children\n"
        "        }\n"
        "    }\n"
        "    scroll {\n"
        "        style height=48 scroll_y=%u border_radius=8 border_width=2 "
        "border_color=\"#4a608a\" background=\"#1d2432\" padding=4\n"
        "        text \"Row Alpha 01\" { style height=22 foreground=\"#d8e2f0\" }\n"
        "        text \"Row Beta 02\" { style height=22 foreground=\"#90e0ef\" }\n"
        "        text \"Row Gamma 03\" { style height=22 foreground=\"#ffb703\" }\n"
        "    }\n"
        "    column {\n"
        "        style height=48 row_gap=4\n"
        "        provider w\n"
        "        text OverflowingLongStatusLabel { style width=84 height=18 overflow=ellipsis "
        "foreground=\"#e0fbfc\" }\n"
        "    }\n"
        "}\n"
        "output view=main\n",
        radius, card_bg, shadow_c, step, ov_opacity, scroll_y);
    CHECK(n > 0 && static_cast<size_t>(n) < cap);
}
struct gpu_harness {
    int drm, dmabuf, event;
    uint32_t acquire, release;
    uint32_t w, h;
    uint64_t scene, slot, seq, point;
    gb_gpu_live *gpu;
    gb_gpu_image_info info;
    uint8_t *mapped;
};
static gb_bytes gpu_call(gpu_harness *g, const uint8_t *p, uint32_t len, int in_fd, int *out_fd,
                         uint8_t *ordinary)
{
    int local = in_fd < 0 ? -1 : fcntl(in_fd, F_DUPFD_CLOEXEC, 0);
    *out_fd = -1;
    gb_bytes r = gb_gpu_live_invoke(g->gpu, p, len, &local, ++g->seq, out_fd, ordinary);
    if (local >= 0)
        close(local);
    return r;
}
static bool gpu_harness_init(gpu_harness *g, int drm_fd, dev_t rdev, uint32_t mode,
                             uint32_t width = 320, uint32_t height = 68)
{
    std::memset(g, 0, sizeof(*g));
    g->drm = drm_fd;
    g->dmabuf = -1;
    g->event = -1;
    g->w = width;
    g->h = height;
    g->scene = 77;
    g->slot = 401;
    gb_native_limits limits{32 << 20, 16 << 20, 32 << 20, 16 << 20};
    if (gb_gpu_live_create(&g->gpu, &limits, 1 << 20) != 0)
        return false;
    gb_gpu_live_damage_mode(g->gpu, mode);

    uint8_t p[96]{}, *piece = p + 24, *at = piece + GB_GPU_PACKET_HEADER, ord[GB_GPU_REPLY_BYTES];
    gb_put_u32(p, GB_GPU_UPLOAD);
    gb_put_u64(p + 8, g->scene);
    gb_put_u64(p + 16, 1);
    gb_put_u32(piece, GB_GPU_RECORDS);
    gb_put_u32(piece + 4, 7);
    gb_put_u32(piece + 8, 16);
    gb_put_u32(at, GB_GPU_DEVICE_EVENT);
    gb_put_u32(at + 4, sizeof(rdev));
    std::memcpy(at + 8, &rdev, sizeof(rdev));
    at += 8 + sizeof(rdev);
    gb_put_u32(at, GB_GPU_FLAGS_EVENT);
    gb_put_u32(at + 4, 4);
    gb_put_u32(at + 8, 2);
    at += 12;
    gb_put_u32(at, GB_GPU_INDICES_EVENT);
    gb_put_u32(at + 4, 2);
    at += 10;
    gb_put_u32(at, GB_GPU_TRANCHE_EVENT);
    at += 8;
    int table = memfd_create("gpu-adm", MFD_CLOEXEC), fd = -1;
    uint32_t row[] = {DRM_FORMAT_ARGB8888, 0, 0, 0};
    CHECK(table >= 0 && write(table, row, 16) == 16);
    gb_bytes rb = gpu_call(g, p, static_cast<uint32_t>(at - p), table, &fd, ord);
    close(table);
    gb_gpu_reply rep{};
    CHECK(gb_gpu_reply_read(rb.data, rb.length, GB_GPU_UPLOAD, fd >= 0, &rep) == 0 && !rep.status);

    {
        uint8_t bad_ap[56]{};
        gb_put_u32(bad_ap, GB_GPU_ALLOCATE);
        gb_put_u32(bad_ap + 4, gb_color_bit(GB_COLOR_BT2100));
        gb_put_u64(bad_ap + 8, g->slot + 999);
        gb_put_u64(bad_ap + 16, g->scene);
        gb_put_u64(bad_ap + 24, 1);
        gb_put_u32(bad_ap + 32, g->w);
        gb_put_u32(bad_ap + 36, g->h);
        gb_put_u64(bad_ap + 40, UINT64_MAX);
        int bfd = -1;
        gb_bytes brb = gpu_call(g, bad_ap, sizeof(bad_ap), -1, &bfd, ord);
        gb_gpu_reply brep{};
        if (!gb_gpu_reply_read(brb.data, brb.length, GB_GPU_ALLOCATE, bfd >= 0, &brep) &&
            brep.status == -ENOTSUP)
            CHECK(brep.image.device_name[0] != '\0');
    }

    uint8_t ap[56]{};
    gb_put_u32(ap, GB_GPU_ALLOCATE);
    gb_put_u32(ap + 4, gb_color_bit(GB_COLOR_SRGB) | GB_COLOR_TARGET_BYTE_SDR);
    gb_put_u64(ap + 8, g->slot);
    gb_put_u64(ap + 16, g->scene);
    gb_put_u64(ap + 24, 1);
    gb_put_u32(ap + 32, g->w);
    gb_put_u32(ap + 36, g->h);
    gb_put_u64(ap + 40, UINT64_MAX);
    rb = gpu_call(g, ap, sizeof(ap), -1, &fd, ord);
    if (gb_gpu_reply_read(rb.data, rb.length, GB_GPU_ALLOCATE, fd >= 0, &rep) || rep.status ||
        fd < 0) {
        gb_gpu_live_destroy(g->gpu);
        return false;
    }
    pin_loaded_vulkan_icds();
    for (;;) {
        g->info = rep.image;
        g->mapped = static_cast<uint8_t *>(
            mmap(nullptr, g->info.allocation_bytes, PROT_READ, MAP_SHARED, fd, 0));
        if (g->mapped != MAP_FAILED)
            break;
        uint8_t rj[16]{};
        gb_put_u32(rj, GB_GPU_REJECT);
        gb_put_u64(rj + 8, g->slot);
        rb = gpu_call(g, rj, sizeof(rj), -1, &fd, ord);
        if (gb_gpu_reply_read(rb.data, rb.length, GB_GPU_REJECT, fd >= 0, &rep) || rep.status ||
            fd < 0) {
            gb_gpu_live_destroy(g->gpu);
            return false;
        }
    }
    g->dmabuf = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    uint8_t op[16]{};
    gb_put_u64(op + 8, g->slot);
    gb_put_u32(op, GB_GPU_ACQUIRE_FD);
    rb = gpu_call(g, op, sizeof(op), -1, &fd, ord);
    CHECK(!gb_gpu_reply_read(rb.data, rb.length, GB_GPU_ACQUIRE_FD, fd >= 0, &rep) && !rep.status &&
          !drmSyncobjFDToHandle(g->drm, fd, &g->acquire));
    gb_put_u32(op, GB_GPU_RELEASE_FD);
    rb = gpu_call(g, op, sizeof(op), -1, &fd, ord);
    CHECK(!gb_gpu_reply_read(rb.data, rb.length, GB_GPU_RELEASE_FD, fd >= 0, &rep) && !rep.status &&
          !drmSyncobjFDToHandle(g->drm, fd, &g->release));
    gb_put_u32(op, GB_GPU_EVENT_FD);
    rb = gpu_call(g, op, sizeof(op), -1, &fd, ord);
    CHECK(!gb_gpu_reply_read(rb.data, rb.length, GB_GPU_EVENT_FD, fd >= 0, &rep) && !rep.status);
    g->event = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    return true;
}
static void gpu_harness_step(gpu_harness *g, int sfd, uint64_t rev, uint64_t *prev_seq,
                             uint8_t *out_rows)
{
    uint8_t meta_cmd[GB_RENDER_META_BYTES], ord[GB_GPU_REPLY_BYTES];
    int out_fd = -1;
    CHECK(gb_render_scene_meta(meta_cmd, GB_RENDER_SCENE_LOAD, g->scene, rev) == 0);
    gb_bytes rb = gpu_call(g, meta_cmd, sizeof(meta_cmd), sfd, &out_fd, ord);
    gb_render_result rr{};
    CHECK(gb_render_result_read(rb.data, rb.length, g->seq, &rr) == 0 && rr.error == 0);

    gb_text_geometry geom{};
    geom.identity = g->scene;
    geom.width = g->w;
    geom.height = g->h;
    geom.pixel_width = g->w;
    geom.pixel_height = g->h;
    geom.scale = 120;
    geom.background = 0xff141820u;
    uint8_t fcmd[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_gpu_frame(fcmd, &geom, rev, g->slot) == 0);
    CHECK(gb_render_frame_set_subpixel(fcmd, GB_SUBPIXEL_HORIZONTAL_RGB) == 0);
    gb_render_frame_bases(fcmd, *prev_seq, *prev_seq);
    rb = gpu_call(g, fcmd, sizeof(fcmd), -1, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, g->seq, &rr) == 0 && rr.error == 0);
    g->point = g->seq;
    *prev_seq = g->seq;
    CHECK(drmSyncobjTimelineWait(g->drm, &g->acquire, &g->point, 1, INT64_MAX, 0, nullptr) == 0);

    dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    CHECK(ioctl(g->dmabuf, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    for (uint32_t y = 0; y < g->h; ++y)
        std::memcpy(out_rows + static_cast<size_t>(y) * g->w * 4,
                    g->mapped + g->info.planes[0].offset +
                        static_cast<size_t>(y) * g->info.planes[0].stride,
                    static_cast<size_t>(g->w) * 4);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    CHECK(ioctl(g->dmabuf, DMA_BUF_IOCTL_SYNC, &sync) == 0);

    CHECK(drmSyncobjTimelineSignal(g->drm, &g->release, &g->point, 1) == 0);
    uint64_t count = 0;
    while (count < 2) {
        pollfd pfd{g->event, POLLIN, 0};
        uint64_t val = 0;
        CHECK(poll(&pfd, 1, 5000) == 1 && read(g->event, &val, 8) == 8 && val > 0);
        count += val;
    }
}
static void gpu_harness_destroy(gpu_harness *g)
{
    if (g->mapped && g->mapped != MAP_FAILED)
        munmap(g->mapped, g->info.allocation_bytes);
    if (g->acquire)
        drmSyncobjDestroy(g->drm, g->acquire);
    if (g->release)
        drmSyncobjDestroy(g->drm, g->release);
    if (g->dmabuf >= 0)
        close(g->dmabuf);
    if (g->event >= 0)
        close(g->event);
    gb_gpu_live_destroy(g->gpu);
}
static void test_gpu_live_gsp2_allowlist_and_fractional_parity()
{
    /* 1. Verify gb_gpu_live_invoke() routes GB_RENDER_SCENE_PATCH (GSP2) to gb_render_service! */
    const char *kdl = "schema 1\n"
                      "view main layout=triband {\n"
                      "    style background=\"#101820\"\n"
                      "    row {\n"
                      "        style gap=0\n"
                      "        row {\n"
                      "            style width=31 height=31 background=\"#ff0000\"\n"
                      "            (array)children\n"
                      "        }\n"
                      "        row {\n"
                      "            style width=29 height=31 background=\"#00ff00\"\n"
                      "            (array)children\n"
                      "        }\n"
                      "    }\n"
                      "    row {\n"
                      "        style background=\"#203040\" { padding 2 6 }\n"
                      "        text \"GPU 10%\" { style firewall=tabular foreground=\"#ffffff\" }\n"
                      "    }\n"
                      "    row {\n"
                      "        style width=36 height=31 background=\"#0060ff\"\n"
                      "        (array)children\n"
                      "    }\n"
                      "}\n"
                      "output view=main\n";

    gb_native_limits limits{16 << 20, 8 << 20, 16 << 20, 8 << 20};
    gb_gpu_live *gpu = nullptr;
    CHECK(gb_gpu_live_create(&gpu, &limits, 1 << 20) == 0 && gpu != nullptr);
    int sfd = build_scene_fd(kdl, 501, 1, nullptr, 0, 0);
    gb_scene_image *img = nullptr;
    CHECK(gb_scene_image_map(&img, sfd, 1 << 22, nullptr) == 0);
    const gb_layout_input *lin = gb_scene_image_layout(img);
    uint64_t text_node = UINT64_MAX;
    for (uint64_t i = 0; i < lin->count; ++i)
        if ((lin->kinds[i] & GB_LAYOUT_KIND_MASK) == GB_VIEW_TEXT)
            text_node = i;
    CHECK(text_node != UINT64_MAX);
    gb_scene_image_release(img);

    uint64_t seq = 0;
    uint8_t ord[GB_GPU_REPLY_BYTES];
    int out_fd = -1;
    /* Attach raster arena and promote rev 1 to active via GSF4 through gb_gpu_live_invoke(). */
    const uint32_t lw0 = 241, lh0 = 31;
    const uint32_t pw0 = gb_scale_extent(160u, lw0), ph0 = gb_scale_extent(160u, lh0);
    const uint32_t stride0 = ((pw0 * 4u) + 63u) & ~63u;
    const size_t cap0 = GB_RENDER_CONTROL + static_cast<size_t>(stride0) * ph0 + 4096u;
    int rfd = memfd_create("gpu-live-arena", MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL);
    CHECK(rfd >= 0 && ftruncate(rfd, static_cast<off_t>(cap0)) == 0 &&
          fcntl(rfd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK) == 0);
    uint8_t acmd[16];
    gb_put_u32(acmd, GB_RENDER_RASTER_ARENA);
    gb_put_u32(acmd + 4, 16u);
    gb_put_u64(acmd + 8, cap0);
    int in_fd = rfd;
    gb_bytes rb = gb_gpu_live_invoke(gpu, acmd, sizeof(acmd), &in_fd, ++seq, &out_fd, ord);
    if (in_fd >= 0)
        close(in_fd);
    gb_render_result rr{};
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    uint8_t lcmd[GB_RENDER_META_BYTES];
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 501, 1) == 0);
    in_fd = fcntl(sfd, F_DUPFD_CLOEXEC, 0);
    CHECK(in_fd >= 0);
    rb = gb_gpu_live_invoke(gpu, lcmd, sizeof(lcmd), &in_fd, ++seq, &out_fd, ord);
    if (in_fd >= 0)
        close(in_fd);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    /* GSP2 while pending must route to gb_render_service and return -ESTALE (not GPU -EPROTO). */
    uint8_t pbuf[256];
    gb_render_patch_op op{};
    op.node = text_node;
    op.kind = GB_PATCH_TEXT;
    op.text = GB_BYTES_LITERAL("GPU 99%");
    uint32_t wrote = 0;
    CHECK(gb_render_patch_op_write(pbuf + GB_RENDER_PATCH_BYTES,
                                   sizeof(pbuf) - GB_RENDER_PATCH_BYTES, &op, &wrote) == 0);
    gb_render_patch_header patch_hdr{501, 2, 1, GB_RENDER_PATCH_BYTES + wrote, 1, 0};
    CHECK(gb_render_patch_header_write(pbuf, &patch_hdr) == 0);
    in_fd = -1;
    rb = gb_gpu_live_invoke(gpu, pbuf, patch_hdr.total_length, &in_fd, ++seq, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == -ESTALE);

    /* Promote rev 1 to active via GSF4 through gb_gpu_live_invoke (verifies unconditional
     * regions!).
     */
    gb_text_geometry t0{};
    t0.identity = 501;
    t0.width = lw0;
    t0.height = lh0;
    t0.pixel_width = pw0;
    t0.pixel_height = ph0;
    t0.stride = stride0;
    t0.scale = 160u;
    t0.background = 0xff101820u;
    uint8_t fcmd0[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_scene_frame(fcmd0, &t0, 1) == 0);
    rb = gb_gpu_live_invoke(gpu, fcmd0, sizeof(fcmd0), &in_fd, ++seq, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0 &&
          (rr.flags & GB_RENDER_REGIONS));

    /* Route live GSP2 rev 2 text patch through gb_gpu_live_invoke -> must succeed! */
    rb = gb_gpu_live_invoke(gpu, pbuf, patch_hdr.total_length, &in_fd, ++seq, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0 &&
          rr.scene == 501 && rr.revision == 2);

    /* Stale GSP2 must also route to gb_render_service and return -ESTALE (not -EPROTO). */
    patch_hdr.revision = 3;
    patch_hdr.base_revision = 1;
    CHECK(gb_render_patch_header_write(pbuf, &patch_hdr) == 0);
    rb = gb_gpu_live_invoke(gpu, pbuf, patch_hdr.total_length, &in_fd, ++seq, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == -ESTALE);

    /* GSM1 measure on patched revision 2 must succeed cleanly through gb_gpu_live_invoke. */
    uint8_t mcmd[GB_RENDER_MEASURE_BYTES];
    CHECK(gb_render_scene_measure(mcmd, 501, 2, 320, 64, 160) == 0);
    rb = gb_gpu_live_invoke(gpu, mcmd, sizeof(mcmd), &in_fd, ++seq, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_DROP, 501, 2) == 0);
    rb = gb_gpu_live_invoke(gpu, lcmd, sizeof(lcmd), &in_fd, ++seq, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);
    gb_gpu_live_destroy(gpu);

    /* 2. Fractional scales (4/3, 5/3, 1.25x, 1.5x, 1.234567) zero-seam & FULL==partial parity. */
    const gb_raster_scale scales[] = {160u, 200u, 150u, 180u, gb_scale_from_factor(1.234567)};
    const uint32_t lw = 241, lh = 31;
    for (gb_raster_scale sc : scales) {
        uint32_t pw = gb_scale_extent(sc, lw), ph = gb_scale_extent(sc, lh);
        uint32_t stride = ((pw * 4u) + 63u) & ~63u;
        size_t cap = GB_RENDER_CONTROL + static_cast<size_t>(stride) * ph + 4096u;
        gb_renderer *rf = nullptr, *rp = nullptr;
        gb_render_service *sf = nullptr, *sp = nullptr;
        CHECK(gb_renderer_create(&rf, 8 << 20) == 0 && gb_renderer_create(&rp, 8 << 20) == 0);
        CHECK(gb_render_service_create(&sf, rf, 4 << 20, 8 << 20) == 0 &&
              gb_render_service_create(&sp, rp, 4 << 20, 8 << 20) == 0);
        gb_render_service_damage_mode(sf, GB_REDRAW_FULL);
        gb_render_service_damage_mode(sp, GB_REDRAW_ADAPTIVE);

        int af = memfd_create("gpu-frac-f", MFD_CLOEXEC),
            ap = memfd_create("gpu-frac-p", MFD_CLOEXEC);
        CHECK(af >= 0 && ap >= 0 && ftruncate(af, static_cast<off_t>(cap)) == 0 &&
              ftruncate(ap, static_cast<off_t>(cap)) == 0);
        auto *pxf =
            static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, af, 0));
        auto *pxp =
            static_cast<uint8_t *>(mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_SHARED, ap, 0));
        CHECK(pxf != MAP_FAILED && pxp != MAP_FAILED);

        uint64_t qf = 0, qp = 0;
        int d1 = fcntl(sfd, F_DUPFD_CLOEXEC, 0), d2 = fcntl(sfd, F_DUPFD_CLOEXEC, 0);
        CHECK(d1 >= 0 && d2 >= 0);
        CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 501, 1) == 0);
        gb_render_service_execute(sf, af, cap, lcmd, sizeof(lcmd), d1, ++qf, &rr);
        CHECK(rr.error == 0);
        gb_render_service_execute(sp, ap, cap, lcmd, sizeof(lcmd), d2, ++qp, &rr);
        CHECK(rr.error == 0);
        close(d1);
        close(d2);

        gb_text_geometry target{};
        target.identity = 501;
        target.width = lw;
        target.height = lh;
        target.pixel_width = pw;
        target.pixel_height = ph;
        target.stride = stride;
        target.scale = sc;
        target.background = 0xff101820u;

        uint8_t fcmd[GB_RENDER_FRAME_BYTES];
        CHECK(gb_render_scene_frame(fcmd, &target, 1) == 0);
        gb_render_service_execute(sf, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
        CHECK(rr.error == 0 && (rr.flags & GB_RENDER_REGIONS));
        gb_render_service_execute(sp, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
        CHECK(rr.error == 0 && (rr.flags & GB_RENDER_REGIONS));
        uint64_t base_p = qp;

        /* Apply GSP2 rev 2 and compare FULL vs ADAPTIVE partial pixels! */
        patch_hdr.revision = 2;
        patch_hdr.base_revision = 1;
        CHECK(gb_render_patch_header_write(pbuf, &patch_hdr) == 0);
        gb_render_service_execute(sf, af, cap, pbuf, patch_hdr.total_length, -1, ++qf, &rr);
        CHECK(rr.error == 0);
        gb_render_service_execute(sp, ap, cap, pbuf, patch_hdr.total_length, -1, ++qp, &rr);
        CHECK(rr.error == 0);

        CHECK(gb_render_scene_frame(fcmd, &target, 2) == 0);
        gb_render_service_execute(sf, af, cap, fcmd, sizeof(fcmd), -1, ++qf, &rr);
        CHECK(rr.error == 0);
        gb_render_frame_bases(fcmd, base_p, base_p);
        gb_render_service_execute(sp, ap, cap, fcmd, sizeof(fcmd), -1, ++qp, &rr);
        CHECK(rr.error == 0);

        for (uint32_t y = 0; y < ph; ++y)
            CHECK(std::memcmp(pxf + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride,
                              pxp + GB_RENDER_CONTROL + static_cast<size_t>(y) * stride,
                              static_cast<size_t>(pw) * 4u) == 0);
        if (!(sc & gb_scale_tag)) {
            uint32_t span =
                static_cast<uint32_t>(gb_layout_ref_snap_sp120(60 * 120, static_cast<int32_t>(sc)));
            for (uint32_t x = 0; x < span; ++x) {
                uint32_t c = gb_get_u32(pxf + GB_RENDER_CONTROL +
                                        static_cast<size_t>(ph / 2u) * stride + x * 4u);
                CHECK(c == 0xffff0000u || c == 0xff00ff00u);
            }
        }
        munmap(pxf, cap);
        munmap(pxp, cap);
        close(af);
        close(ap);
        gb_render_service_destroy(sf);
        gb_render_service_destroy(sp);
        gb_renderer_destroy(rf);
        gb_renderer_destroy(rp);
    }
    close(sfd);
}
#include "glass_fixture.h"

static int make_wallpaper_fd(uint32_t w, uint32_t h)
{
    int fd = memfd_create("gpu-wall-rgba", MFD_CLOEXEC);
    CHECK(fd >= 0);
    size_t bytes = static_cast<size_t>(w) * h * 4u;
    auto *buf = static_cast<uint8_t *>(std::malloc(bytes));
    CHECK(buf != nullptr);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = buf + (static_cast<size_t>(y) * w + x) * 4u;
            if (x < w / 2u) {
                p[0] = 245;
                p[1] = 40;
                p[2] = 25;
                p[3] = 255;
            } else {
                p[0] = 20;
                p[1] = 100;
                p[2] = 245;
                p[3] = 255;
            }
        }
    }
    CHECK(write(fd, buf, bytes) == static_cast<ssize_t>(bytes));
    std::free(buf);
    return fd;
}
static void test_gpu_live_gsb1_allowlist()
{
    /* Verify gb_gpu_live_invoke() routes GB_RENDER_SCENE_BACKDROP (GSB1) with and without FDs! */
    const char *kdl = "schema 1\n"
                      "view main layout=row {\n"
                      "    style background=\"#00000000\" align=center { padding 0 12 }\n"
                      "    row {\n"
                      "        style width=80 height=32 glass=capsule\n"
                      "        text \"GPU Glass\" { style foreground=\"#101418\" }\n"
                      "    }\n"
                      "}\n"
                      "output view=main height=48 {\n"
                      "    glass style=regular appearance=light elements=view spacing=32\n"
                      "}\n";
    gb_native_limits limits{16 << 20, 8 << 20, 16 << 20, 8 << 20};
    gb_gpu_live *gpu = nullptr;
    CHECK(gb_gpu_live_create(&gpu, &limits, 1 << 20) == 0 && gpu != nullptr);
    gb_surface_face face{};
    int sfd = build_glass_scene_fd(kdl, 601, 1, 320, 48, 120, &face);
    uint64_t seq = 0;
    uint8_t lcmd[GB_RENDER_META_BYTES], bcmd[GB_RENDER_BACKDROP_BYTES], ord[GB_GPU_REPLY_BYTES];
    int out_fd = -1;
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, 601, 1) == 0);
    gb_bytes rb = gb_gpu_live_invoke(gpu, lcmd, sizeof(lcmd), &sfd, ++seq, &out_fd, ord);
    if (sfd >= 0)
        close(sfd);
    gb_render_result rr{};
    CHECK(out_fd < 0 && gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    /* Bind wallpaper FD via GSB1: */
    int wfd = make_wallpaper_fd(640, 360);
    gb_surface_backdrop bd{-1, 1, 640, 360, 640, 360, 120, 0.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, 601, &bd) == 0);
    rb = gb_gpu_live_invoke(gpu, bcmd, sizeof(bcmd), &wfd, ++seq, &out_fd, ord);
    if (wfd >= 0)
        close(wfd);
    CHECK(out_fd < 0 && gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    /* Update bar placement on same revision without FD: */
    bd.bar_wl_x = 120.0;
    CHECK(gb_render_scene_backdrop(bcmd, 601, &bd) == 0);
    int no_fd = -1;
    rb = gb_gpu_live_invoke(gpu, bcmd, sizeof(bcmd), &no_fd, ++seq, &out_fd, ord);
    CHECK(out_fd < 0 && gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    /* Detach wallpaper via GSB1: */
    gb_surface_backdrop det{-1, 0, 0, 0, 0, 0, 0, 0.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, 601, &det) == 0);
    rb = gb_gpu_live_invoke(gpu, bcmd, sizeof(bcmd), &no_fd, ++seq, &out_fd, ord);
    CHECK(out_fd < 0 && gb_render_result_read(rb.data, rb.length, seq, &rr) == 0 && rr.error == 0);

    gb_gpu_live_destroy(gpu);
}
static void gpu_glass_frame(gpu_harness *g, const gb_surface_face &face, uint64_t rev,
                            uint64_t *prev_seq, uint8_t *out_rows,
                            gb_hit_context *hit_context = nullptr, uint64_t *owner = nullptr,
                            uint32_t expected_controls = 3, uint32_t index = 0)
{
    uint8_t ord[GB_GPU_REPLY_BYTES];
    int out_fd = -1;
    gb_text_geometry geom{};
    geom.identity = g->scene;
    geom.width = face.width;
    geom.height = face.height;
    geom.pixel_width = g->w;
    geom.pixel_height = g->h;
    geom.scale = face.backing;
    geom.background = 0x00000000u;
    geom.face = face;
    uint8_t fcmd[GB_RENDER_FRAME_BYTES];
    CHECK(gb_render_gpu_frame(fcmd, &geom, rev, g->slot) == 0);
    gb_render_frame_bases(fcmd, *prev_seq, *prev_seq);
    gb_bytes rb = gpu_call(g, fcmd, sizeof(fcmd), -1, &out_fd, ord);
    gb_render_result rr{};
    CHECK(gb_render_result_read(rb.data, rb.length, g->seq, &rr) == 0 && rr.error == 0);
    if (hit_context) {
        CHECK(owner);
        *owner = glass_hit_owner(*hit_context, out_fd, rr.hit_geometry, expected_controls, index);
    }
    g->point = g->seq;
    *prev_seq = g->seq;
    CHECK(drmSyncobjTimelineWait(g->drm, &g->acquire, &g->point, 1, INT64_MAX, 0, nullptr) == 0);

    dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
    CHECK(ioctl(g->dmabuf, DMA_BUF_IOCTL_SYNC, &sync) == 0);
    for (uint32_t y = 0; y < g->h; ++y)
        std::memcpy(out_rows + static_cast<size_t>(y) * g->w * 4u,
                    g->mapped + g->info.planes[0].offset +
                        static_cast<size_t>(y) * g->info.planes[0].stride,
                    static_cast<size_t>(g->w) * 4u);
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    CHECK(ioctl(g->dmabuf, DMA_BUF_IOCTL_SYNC, &sync) == 0);

    CHECK(drmSyncobjTimelineSignal(g->drm, &g->release, &g->point, 1) == 0);
    uint64_t count = 0;
    while (count < 2) {
        pollfd pfd{g->event, POLLIN, 0};
        uint64_t val = 0;
        CHECK(poll(&pfd, 1, 5000) == 1 && read(g->event, &val, 8) == 8 && val > 0);
        count += val;
    }
}

static void graphite_glass_fixtures(int drm_fd, dev_t device, const char *directory)
{
    glass_targets([&](glass_target output) {
        unsigned scale = output.scale;
        gpu_harness g{};
        CHECK(gpu_harness_init(&g, drm_fd, device, GB_REDRAW_ADAPTIVE, gb_scale_extent(scale, 320),
                               gb_scale_extent(scale, output.height)));
        uint64_t previous = 0;
        auto command = [&](const uint8_t *buffer, uint32_t len, int fd) {
            int out_fd = -1;
            uint8_t reply[GB_GPU_REPLY_BYTES];
            gb_render_result rr{};
            gb_bytes result = gpu_call(&g, buffer, len, fd, &out_fd, reply);
            CHECK(out_fd < 0 && !gb_render_result_read(result.data, result.length, g.seq, &rr) &&
                  !rr.error);
        };
        glass_fixtures(
            g.scene, output, "graphite", directory,
            [&](int sfd, int wfd, const gb_surface_face &face, const gb_surface_backdrop &bd,
                uint8_t *pixels) {
                uint8_t op[GB_RENDER_BACKDROP_BYTES];
                CHECK(!gb_render_scene_meta(op, GB_RENDER_SCENE_LOAD, g.scene, bd.revision));
                command(op, GB_RENDER_META_BYTES, sfd);
                CHECK(!gb_render_scene_backdrop(op, g.scene, &bd));
                command(op, sizeof(op), wfd);
                for (unsigned frame = 0; frame < (output.settled ? 8u : 1u); ++frame) {
                    gb_gpu_live_set_time(g.gpu, output.settled ? bd.revision * 2'000'000'000 +
                                                                     frame * 150'000'000ull
                                                               : 0);
                    gpu_glass_frame(&g, face, bd.revision, &previous, pixels);
                }
            });
        gpu_harness_destroy(&g);
    });
}

static void test_gpu_graphite_liquid_glass(int drm_fd, dev_t rdev)
{
    gpu_harness full_h{}, part_h{};
    if (!gpu_harness_init(&full_h, drm_fd, rdev, GB_REDRAW_FULL))
        return;
    if (!gpu_harness_init(&part_h, drm_fd, rdev, GB_REDRAW_ADAPTIVE)) {
        gpu_harness_destroy(&full_h);
        return;
    }
    const char *kdl =
        "schema 1\n"
        "view main layout=row {\n"
        "    style background=\"#00000000\" opacity=0.9 align=center { padding 0 16 }\n"
        "    row {\n"
        "        style width=48 height=36 glass=capsule align=center justify=center "
        "margin_right=18\n"
        "        text \"L1\" { style width=20 height=16 foreground=\"#101418\" "
        "background=\"#00ff00\" }\n"
        "    }\n"
        "    row {\n"
        "        style width=48 height=36 glass=capsule align=center justify=center "
        "margin_right=132\n"
        "        text \"M2\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "    row {\n"
        "        style width=42 height=36 glass=capsule align=center justify=center\n"
        "        text \"R3\" { style foreground=\"#101418\" }\n"
        "    }\n"
        "}\n"
        "output view=main height=68 {\n"
        "    glass style=regular appearance=light elements=view spacing=40 backdrop=auto\n"
        "}\n";
    gb_surface_face face{};
    gb_hit_context hit_context{};
    int sfd =
        build_glass_scene_fd(kdl, full_h.scene, 1, full_h.w, full_h.h, 120, &face, &hit_context);
    uint8_t lcmd[GB_RENDER_META_BYTES], bcmd[GB_RENDER_BACKDROP_BYTES], ord[GB_GPU_REPLY_BYTES];
    int out_fd = -1;
    CHECK(gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, full_h.scene, 1) == 0);
    gb_render_result rr{};
    gb_bytes rb = gpu_call(&full_h, lcmd, sizeof(lcmd), sfd, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, full_h.seq, &rr) == 0 && rr.error == 0);
    rb = gpu_call(&part_h, lcmd, sizeof(lcmd), sfd, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, part_h.seq, &rr) == 0 && rr.error == 0);
    close(sfd);

    size_t row_bytes = static_cast<size_t>(full_h.w) * full_h.h * 4u;
    auto *full_px = static_cast<uint8_t *>(std::malloc(row_bytes));
    auto *part_px = static_cast<uint8_t *>(std::malloc(row_bytes));
    CHECK(full_px && part_px);

    auto px_at = [&](const uint8_t *base, uint32_t x, uint32_t y) -> uint32_t {
        return gb_get_u32(base + (static_cast<size_t>(y) * full_h.w + x) * 4u);
    };

    /* 1. Live-blur analytic SDF on Graphite Vulkan: */
    uint64_t pf = 0, pp = 0;
    uint64_t owner = 0;
    gpu_glass_frame(&full_h, face, 1, &pf, full_px, &hit_context, &owner);
    gpu_glass_frame(&part_h, face, 1, &pp, part_px);
    CHECK(std::memcmp(full_px, part_px, row_bytes) == 0);
    /* sdfUnion bridge at (73, 34) covered; wide inter-capsule gap at (196, 34) transparent! */
    CHECK(((px_at(full_px, 73, 34) >> 24) & 0xffu) > 64u && px_at(full_px, 196, 34) == 0x00000000u);

    /* 2. Wallpaper optical refraction on Graphite Vulkan: */
    int wfd = make_wallpaper_fd(320, 180);
    gb_surface_backdrop bd{-1, 1, 320, 180, 320, 180, 120, 0.0, 0.0};
    CHECK(gb_render_scene_backdrop(bcmd, full_h.scene, &bd) == 0);
    rb = gpu_call(&full_h, bcmd, sizeof(bcmd), wfd, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, full_h.seq, &rr) == 0 && rr.error == 0);
    rb = gpu_call(&part_h, bcmd, sizeof(bcmd), wfd, &out_fd, ord);
    CHECK(gb_render_result_read(rb.data, rb.length, part_h.seq, &rr) == 0 && rr.error == 0);
    close(wfd);

    pf = 0;
    gpu_glass_frame(&full_h, face, 1, &pf, full_px);
    gpu_glass_frame(&part_h, face, 1, &pp, part_px);
    CHECK(std::memcmp(full_px, part_px, row_bytes) == 0);
    uint32_t c_left = px_at(full_px, 28, 20), c_right = px_at(full_px, 283, 20);
    CHECK(((c_left >> 16) & 0xffu) > (c_left & 0xffu) + 30u &&
          (c_right & 0xffu) > ((c_right >> 16) & 0xffu) + 30u &&
          px_at(full_px, 196, 34) == 0x00000000u);

    // The opacity layer encloses both controls. A transform on the
    // entire layer would also move the untouched sibling.
    auto replay = [&] {
        gpu_glass_frame(&full_h, face, 1, &pf, full_px);
        gpu_glass_frame(&part_h, face, 1, &pp, part_px);
        CHECK(!std::memcmp(full_px, part_px, row_bytes));
    };
    std::vector<uint8_t> rest(full_px, full_px + row_bytes);
    face.feedback = {GB_GLASS_DOWN, 24, 34, 24, 34, 1, 1, 1, owner};
    replay();
    std::vector<uint8_t> fixed(full_px, full_px + row_bytes);
    face.interactive = true;
    replay();
    check_label_lift(fixed.data(), full_px, full_h.w, full_h.h);
    face.feedback = {};
    replay();
    CHECK(!std::memcmp(rest.data(), full_px, row_bytes));
    check_delegated_popup(face, owner, full_px, full_h.w, full_h.h,
                          [&](gb_glass_feedback feedback) {
                              face.feedback = feedback;
                              replay();
                          });

    gb_gpu_live_set_time(full_h.gpu, 0);
    gb_gpu_live_set_time(part_h.gpu, 0);
    for (uint64_t rev : {2u, 3u}) {
        auto src = glass_control_scene(rev == 3, true);
        int fd = build_glass_scene_fd(src.c_str(), full_h.scene, rev, full_h.w, full_h.h, 120,
                                      &face, &hit_context);
        CHECK(!gb_render_scene_meta(lcmd, GB_RENDER_SCENE_LOAD, full_h.scene, rev));
        for (auto *g : {&full_h, &part_h}) {
            rb = gpu_call(g, lcmd, sizeof(lcmd), fd, &out_fd, ord);
            CHECK(!gb_render_result_read(rb.data, rb.length, g->seq, &rr) && !rr.error);
        }
        close(fd);
        gpu_glass_frame(&full_h, face, rev, &pf, full_px, rev == 3 ? &hit_context : nullptr, &owner,
                        2, 1);
        gpu_glass_frame(&part_h, face, rev, &pp, part_px);
        CHECK(!std::memcmp(full_px, part_px, row_bytes));
        if (rev == 2)
            rest.assign(full_px, full_px + row_bytes);
        else
            CHECK(!std::memcmp(rest.data(), full_px, row_bytes));
    }
    check_glass_controls(rest, owner, [&](gb_glass_feedback f) {
        face.feedback = f;
        gpu_glass_frame(&full_h, face, 3, &pf, full_px);
        gpu_glass_frame(&part_h, face, 3, &pp, part_px);
        CHECK(!std::memcmp(full_px, part_px, row_bytes));
        return std::vector<uint8_t>(full_px, full_px + row_bytes);
    });

    std::free(full_px);
    std::free(part_px);
    gpu_harness_destroy(&full_h);
    gpu_harness_destroy(&part_h);
}
static void run()
{
    test_gpu_live_gsp2_allowlist_and_fractional_parity();
    test_gpu_live_gsb1_allowlist();
    DIR *dir = opendir("/dev/dri");
    unsigned tested_devices = 0;
    if (dir) {
        dirent *ent;
        while ((ent = readdir(dir)) != nullptr) {
            if (std::strncmp(ent->d_name, "renderD", 7) != 0)
                continue;
            char path[64];
            std::snprintf(path, sizeof(path), "/dev/dri/%s", ent->d_name);
            int drm_fd = open(path, O_RDWR | O_CLOEXEC);
            if (drm_fd < 0)
                continue;
            struct stat st{};
            if (fstat(drm_fd, &st) != 0 || drmGetNodeTypeFromFd(drm_fd) != DRM_NODE_RENDER) {
                close(drm_fd);
                continue;
            }
            const uint32_t modes[] = {GB_REDRAW_BOX,     GB_REDRAW_LAYER,      GB_REDRAW_HYBRID,
                                      GB_REDRAW_TILES,   GB_REDRAW_COPY_RECTS, GB_REDRAW_DRAW_RECTS,
                                      GB_REDRAW_ADAPTIVE};
            bool device_ok = false;
            for (uint32_t mode : modes) {
                gpu_harness full_h{}, part_h{};
                if (!gpu_harness_init(&full_h, drm_fd, st.st_rdev, GB_REDRAW_FULL))
                    break;
                if (!gpu_harness_init(&part_h, drm_fd, st.st_rdev, mode)) {
                    gpu_harness_destroy(&full_h);
                    break;
                }
                device_ok = true;
                size_t row_bytes = static_cast<size_t>(full_h.w) * full_h.h * 4;
                auto *full_px = static_cast<uint8_t *>(std::malloc(row_bytes));
                auto *part_px = static_cast<uint8_t *>(std::malloc(row_bytes));
                CHECK(full_px && part_px);
                uint64_t prev_full = 0, prev_part = 0;
                for (unsigned step = 0; step < 6; ++step) {
                    char kdl[2048];
                    format_step_scene(kdl, sizeof(kdl), step);
                    uint8_t gwp[256];
                    size_t glen = build_gwp1_badge(gwp, step % 2 ? 0.8f : 0.2f, 0.4f, 0.9f);
                    int sfd =
                        build_scene_fd(kdl, 77, step + 1, gwp, static_cast<uint32_t>(glen), 9);
                    prev_full = 0;
                    gpu_harness_step(&full_h, sfd, step + 1, &prev_full, full_px);
                    gpu_harness_step(&part_h, sfd, step + 1, &prev_part, part_px);
                    close(sfd);
                    CHECK(std::memcmp(full_px, part_px, row_bytes) == 0);
                }
                std::free(full_px);
                std::free(part_px);
                gpu_harness_destroy(&full_h);
                gpu_harness_destroy(&part_h);
            }
            if (device_ok) {
                (void)suite_scene_frames::run_damage_frames(drm_fd, st.st_rdev, GB_REDRAW_ADAPTIVE,
                                                            20);
                test_gpu_graphite_liquid_glass(drm_fd, st.st_rdev);
                graphite_glass_fixtures(drm_fd, st.st_rdev, nullptr);
            }
            close(drm_fd);
            if (device_ok) {
                ++tested_devices;
                break;
            }
        }
        closedir(dir);
    }
    gb_renderer_purge_caches();
    std::printf("gpu_skia_suite: planner + GSP2 allowlist + fractional zero-seam parity + "
                "software/Graphite Vulkan partial-damage parity (%u DRM render device(s)) passed\n",
                tested_devices);
}
} // namespace suite_gpu_wave1

int main(int argc, char **argv)
{
    if (argc == 4 && !std::strcmp(argv[1], "--glass-frames")) {
        int fd = open(argv[3], O_RDWR | O_CLOEXEC);
        struct stat st{};
        CHECK(fd >= 0 && !fstat(fd, &st) && drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER);
        suite_gpu_wave1::test_gpu_graphite_liquid_glass(fd, st.st_rdev);
        suite_gpu_wave1::graphite_glass_fixtures(fd, st.st_rdev, argv[2]);
        close(fd);
        gb_renderer_purge_caches();
        return 0;
    }
    CHECK(argc == 1);
    suite_planner::run();
    suite_scene_frames::run();
    suite_gpu_wave1::run();
    return 0;
}
