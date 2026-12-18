#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Qualification of the outgoing image's block storage. Like transition-benchmark.c it
 * includes the renderer of whichever checkout is first on the include path.
 *
 *   outgoing-blocks frames DEVICE W H SCALE A B STYLE MOTION OX OY DIRX FRAMES TINT SEQ ALT
 *     Prints index, progress and a 64-bit hash of the complete readback for every frame,
 *     rendered into two alternating present images. SEQ 0 runs forward, 1 probes the
 *     midpoint and restarts, 2 shuffles progress, 3 turns back part of the way. ALT 1
 *     selects the shader-side blending pipelines. A second switch follows with the images
 *     swapped and the direction reversed. The last line on stderr is a JSON summary.
 *   outgoing-blocks release DEVICE W H A B MOTION FRAMES
 *     Three transitions submitted back to back without completion waits.
 *
 * In both modes an oracle that shares nothing with the renderer's bookkeeping records the
 * buffers each command buffer binds through push descriptors and, whenever a buffer is
 * destroyed, asks the driver whether a submission binding it is still unsignalled.
 *
 * A and B are raw RGBA8 files of W x H, synth:SEED for an opaque procedural image, or
 * synthA:SEED for one carrying alpha, which the input contract excludes. Candidate
 * variants: -DGB_WALL_RETAIN_OUTGOING=1 never retires a block, -DOUTGOING_TEXTURE stores
 * the outgoing image in its texture fallback form, -DOUTGOING_NO_DESCRIPTOR drops the
 * retained layer descriptor so blocks cannot be released. */
#include <dirent.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <vulkan/vulkan.h>

struct oracle_cb {
    VkCommandBuffer cb;
    VkFence fence;
    bool submitted;
    size_t count, capacity;
    VkBuffer *buffers;
};
static struct oracle_cb *oracle;
static size_t oracle_count;
static bool oracle_live = true; /* teardown destroys fences before buffers */
static unsigned long oracle_destroys, oracle_referenced, oracle_violations;

static struct oracle_cb *oracle_of(VkCommandBuffer cb)
{
    for (size_t i = 0; i < oracle_count; ++i)
        if (oracle[i].cb == cb)
            return &oracle[i];
    struct oracle_cb *grown = realloc(oracle, (oracle_count + 1) * sizeof *oracle);
    if (!grown)
        abort();
    oracle = grown;
    oracle[oracle_count] = (struct oracle_cb){.cb = cb};
    return &oracle[oracle_count++];
}
static VkResult oracle_begin(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
    struct oracle_cb *o = oracle_of(cb);
    o->count = 0;
    o->submitted = false;
    return vkBeginCommandBuffer(cb, info);
}
static void oracle_push(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout,
                        uint32_t set, uint32_t count, const VkWriteDescriptorSet *writes)
{
    struct oracle_cb *o = oracle_of(cb);
    for (uint32_t i = 0; i < count; ++i) {
        VkDescriptorType type = writes[i].descriptorType;
        if (type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            continue;
        for (uint32_t j = 0; j < writes[i].descriptorCount; ++j) {
            if (o->count == o->capacity) {
                size_t capacity = o->capacity ? o->capacity * 2 : 256;
                VkBuffer *grown = realloc(o->buffers, capacity * sizeof *grown);
                if (!grown)
                    abort();
                o->buffers = grown;
                o->capacity = capacity;
            }
            o->buffers[o->count++] = writes[i].pBufferInfo[j].buffer;
        }
    }
    vkCmdPushDescriptorSet(cb, point, layout, set, count, writes);
}
static VkResult oracle_submit(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos,
                              VkFence fence)
{
    for (uint32_t i = 0; i < count; ++i)
        for (uint32_t j = 0; j < infos[i].commandBufferInfoCount; ++j) {
            struct oracle_cb *o = oracle_of(infos[i].pCommandBufferInfos[j].commandBuffer);
            o->fence = fence;
            o->submitted = fence != VK_NULL_HANDLE;
        }
    return vkQueueSubmit2(queue, count, infos, fence);
}
static VkResult oracle_reset_fences(VkDevice device, uint32_t count, const VkFence *fences)
{
    /* Resetting a fence is valid only after its submission completed. */
    for (uint32_t i = 0; i < count; ++i)
        for (size_t k = 0; k < oracle_count; ++k)
            if (oracle[k].submitted && oracle[k].fence == fences[i])
                oracle[k].submitted = false;
    return vkResetFences(device, count, fences);
}
static void oracle_destroy_buffer(VkDevice device, VkBuffer buffer,
                                  const VkAllocationCallbacks *allocator)
{
    if (buffer && oracle_live) {
        ++oracle_destroys;
        for (size_t k = 0; k < oracle_count; ++k) {
            const struct oracle_cb *o = &oracle[k];
            bool bound = false;
            for (size_t i = 0; o->submitted && i < o->count && !bound; ++i)
                bound = o->buffers[i] == buffer;
            if (!bound)
                continue;
            ++oracle_referenced;
            if (vkGetFenceStatus(device, o->fence) != VK_SUCCESS)
                ++oracle_violations;
        }
    }
    vkDestroyBuffer(device, buffer, allocator);
}
#define vkBeginCommandBuffer oracle_begin
#define vkCmdPushDescriptorSet oracle_push
#define vkQueueSubmit2 oracle_submit
#define vkResetFences oracle_reset_fences
#define vkDestroyBuffer oracle_destroy_buffer

#include "renderer.c"
#include "transition.h"

/* The changed renderer defines this control; earlier revisions do not. */
#if defined(GB_WALL_RETAIN_OUTGOING)
#define HAS_OUTGOING_BLOCKS 1
#else
#define HAS_OUTGOING_BLOCKS 0
#endif

static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    uint64_t h = UINT64_C(0x9e3779b97f4a7c15);
    size_t words = n / 8;
    for (size_t i = 0; i < words; ++i) {
        uint64_t v;
        memcpy(&v, p + i * 8, 8);
        h = (h ^ v) * UINT64_C(0xff51afd7ed558ccd);
        h = (h << 29) | (h >> 35);
    }
    for (size_t i = words * 8; i < n; ++i)
        h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h ^ (h >> 31);
}

/* VRAM of this process's DRM clients, each counted once. */
static uint64_t fdinfo_vram_kib(void)
{
    uint64_t vram = 0;
    unsigned long seen[64];
    unsigned n = 0;
    DIR *d = opendir("/proc/self/fdinfo");
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.')
            continue;
        char path[300], line[256];
        snprintf(path, sizeof path, "/proc/self/fdinfo/%s", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        unsigned long client = 0;
        unsigned long long value = 0, kib = 0;
        bool drm = false;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "drm-client-id: %lu", &client) == 1)
                drm = true;
            else if (sscanf(line, "drm-memory-vram: %llu", &value) == 1)
                kib = value;
        }
        fclose(f);
        bool dup = false;
        for (unsigned i = 0; i < n; ++i)
            dup |= seen[i] == client;
        if (!drm || dup || n == 64)
            continue;
        seen[n++] = client;
        vram += kib;
    }
    if (d)
        closedir(d);
    return vram;
}

static uint32_t mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ (x >> 16);
}

/* Every tile mode: flats, two- and four-colour patterns, planes, smooth noise and
 * incompressible noise, in 96-pixel cells that align with neither tiles nor blocks. */
static int synth_image(uint32_t w, uint32_t h, uint32_t seed, bool translucent)
{
    size_t bytes = (size_t)w * h * 4;
    int fd = memfd_create("synthetic-wallpaper", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)bytes))
        return -1;
    uint8_t *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        return -1;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t cell = mix32((x / 96) * 73856093u ^ (y / 96) * 19349663u ^ seed * 83492791u);
            uint32_t n = mix32(x * 2654435761u ^ y * 2246822519u ^ seed), r, g, b;
            switch (cell % 6u) {
            case 0:
                r = cell & 255u, g = (cell >> 8) & 255u, b = (cell >> 16) & 255u;
                break;
            case 1:
                r = g = b = ((x / 3 + y / 5) & 1u) ? 230u : 20u;
                b ^= cell & 127u;
                break;
            case 2: {
                uint32_t k = ((x >> 2) ^ (y >> 1)) & 3u;
                r = 40u + k * 60u, g = 200u - k * 50u, b = (cell >> 4 & 127u) + k * 30u;
                break;
            }
            case 3:
                r = (x * 3 + y) & 255u, g = (x + y * 2) & 255u, b = (x * 2 + 255u - y) & 255u;
                break;
            case 4: {
                uint32_t a = mix32((x / 16) * 374761393u ^ (y / 16) * 668265263u ^ seed) & 63u;
                uint32_t c = mix32((x / 16 + 1) * 374761393u ^ (y / 16) * 668265263u ^ seed) & 63u;
                uint32_t t = x % 16, v = (a * (16 - t) + c * t) / 16;
                r = 90u + v + (n & 3u), g = 80u + v + ((n >> 2) & 3u), b = 120u + v / 2;
                break;
            }
            default:
                r = n & 255u, g = (n >> 8) & 255u, b = (n >> 16) & 255u;
                break;
            }
            uint8_t *q = p + ((size_t)y * w + x) * 4;
            q[0] = (uint8_t)r;
            q[1] = (uint8_t)g;
            q[2] = (uint8_t)b;
            q[3] = translucent && (cell >> 20) % 3u == 0 ? (uint8_t)(64u + (n >> 24) % 160u) : 255;
        }
    munmap(p, bytes);
    return fd;
}

static int open_image(const char *spec, uint32_t w, uint32_t h)
{
    if (!strncmp(spec, "synth:", 6))
        return synth_image(w, h, (uint32_t)strtoul(spec + 6, nullptr, 0), false);
    if (!strncmp(spec, "synthA:", 7))
        return synth_image(w, h, (uint32_t)strtoul(spec + 7, nullptr, 0), true);
    int fd = open(spec, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size != (off_t)((size_t)w * h * 4))
        return -1;
    return fd;
}

struct run {
    struct gb_wall_vk_renderer *r;
    struct gb_wall_vk_output *o;
    struct gb_wall_transition *t;
    uint8_t *readback;
    size_t bytes;
    uint64_t peak_vram_kib, peak_source_bytes;
    unsigned index;
};

/* Storage variants of the candidate that must leave every pixel unchanged. */
static bool storage_variant(struct run *run, const struct gb_wall_vk_image_layer *current)
{
    (void)run;
    (void)current;
#if HAS_OUTGOING_BLOCKS && defined(OUTGOING_TEXTURE)
    destroy_outgoing(run->r->device, &run->o->outgoing);
    return upload_sampled_images(run->o, &current, 1, &run->o->current);
#elif HAS_OUTGOING_BLOCKS && defined(OUTGOING_NO_DESCRIPTOR)
    if (run->o->outgoing.blocks && run->o->outgoing.fd >= 0) {
        close(run->o->outgoing.fd);
        run->o->outgoing.fd = -1;
    }
    return true;
#elif defined(OUTGOING_TEXTURE) || defined(OUTGOING_NO_DESCRIPTOR)
    return false;
#else
    return true;
#endif
}

static enum gb_wall_vk_frame_status render(struct gb_wall_vk_output *o,
                                           struct gb_wall_transition *t,
                                           const struct gb_wall_vk_frame *borrowed,
                                           uint8_t *readback, size_t bytes, unsigned long *retries)
{
    struct gb_wall_vk_frame f = *borrowed;
    for (;;) {
        f.composition_readback = readback;
        f.composition_readback_size = readback ? bytes : 0;
        enum gb_wall_vk_frame_status status = gb_wall_vk_output_render(o, &f);
        if (status == GB_WALL_VK_FRAME_REPLAN) {
            if (!gb_wall_transition_recover_analytic(t, &borrowed))
                return GB_WALL_VK_FRAME_FATAL;
            f = *borrowed;
            continue;
        }
        if (status == GB_WALL_VK_FRAME_RETRY) {
            ++*retries;
            sched_yield();
            continue;
        }
        if (status == GB_WALL_VK_FRAME_OK)
            gb_wall_transition_commit(t);
        return status;
    }
}

static bool frame(struct run *run, double progress, double scene_time)
{
    const struct gb_wall_vk_frame *borrowed = nullptr;
    unsigned long retries = 0;
    if (!gb_wall_transition_build(run->t, progress, scene_time, false, &borrowed) ||
        render(run->o, run->t, borrowed, run->readback, run->bytes, &retries) !=
            GB_WALL_VK_FRAME_OK)
        return false;
    uint64_t vram = fdinfo_vram_kib(), sources = output_source_bytes(run->o);
    run->peak_vram_kib = vram > run->peak_vram_kib ? vram : run->peak_vram_kib;
    run->peak_source_bytes = sources > run->peak_source_bytes ? sources : run->peak_source_bytes;
    printf("%u %.6f %016llx\n", run->index++, progress,
           (unsigned long long)hash_bytes(run->readback, run->bytes));
    return true;
}

static int frames_mode(int argc, char **argv)
{
    if (argc != 17) {
        fprintf(stderr, "usage: outgoing-blocks frames DEVICE W H SCALE A B STYLE MOTION OX OY "
                        "DIRX FRAMES TINT_HEX SEQ ALT\n");
        return 2;
    }
    uint32_t w = (uint32_t)strtoul(argv[3], nullptr, 10),
             h = (uint32_t)strtoul(argv[4], nullptr, 10);
    double scale = atof(argv[5]);
    int a_fd = open_image(argv[6], w, h), b_fd = open_image(argv[7], w, h);
    int style = atoi(argv[8]), motion = atoi(argv[9]);
    double ox = atof(argv[10]), oy = atof(argv[11]), dirx = atof(argv[12]);
    unsigned frames = (unsigned)strtoul(argv[13], nullptr, 10);
    unsigned long tint = strtoul(argv[14], nullptr, 16);
    int seq = atoi(argv[15]);
    bool alt = atoi(argv[16]) != 0;
    if (a_fd < 0 || b_fd < 0 || frames < 8 || frames > 4096) {
        fprintf(stderr, "bad image or frame count\n");
        return 2;
    }
    struct run run = {.bytes = (size_t)w * h * 4};
    run.readback = malloc(run.bytes);
    if (!run.readback || !gb_wall_vk_renderer_create_offscreen(argv[2], &run.r) ||
        !gb_wall_vk_output_create_offscreen(run.r, w, h, &run.o) ||
        !try_present_slot(run.o, 1, run.o->preferred, 0))
        return 1;
    if (alt) {
        if (gb_wall_vk_renderer_compile_material(run.r, 255u, 1) != 0)
            return 1;
        run.o->draw_pipelines = run.r->alternate;
    }
    struct gb_wall_transition_options options = {
        .style = style ? WM_CLEAR : WM_REGULAR,
        .motion = motion ? GB_WALL_TRANSITION_LENS : GB_WALL_TRANSITION_SWEEP,
        .dark = tint != 0,
        .active = true,
        .origin = {ox, oy},
        .direction = {dirx, 0},
        .tint = {.present = tint != 0,
                 .srgb = {(uint8_t)(tint >> 24), (uint8_t)(tint >> 16), (uint8_t)(tint >> 8),
                          (uint8_t)tint}},
    };
    struct gb_wall_vk_image_layer current = {
        .size = run.bytes, .width = (int32_t)w, .height = (int32_t)h, .fd = a_fd};
    struct gb_wall_vk_image_layer incoming = current;
    incoming.fd = b_fd;
    if (!gb_wall_vk_output_prepare(run.o, &incoming, &current) ||
        !storage_variant(&run, &current) ||
        !gb_wall_transition_create(w, h, scale, &options, &run.t))
        return 1;

    const double origin = 5000.0, duration = 2.4;
    bool ok = true;
    if (seq == 1) {
        ok = frame(&run, .5, origin) && gb_wall_transition_update(run.t, w, h, scale, &options);
        for (unsigned f = 1; ok && f < frames; ++f)
            ok = frame(&run, (double)f / frames, origin + 10 + (double)f / frames * duration);
    } else if (seq == 2) {
        uint32_t state = 12345u;
        for (unsigned f = 1; ok && f < frames; ++f) {
            state = state * 1664525u + 1013904223u;
            ok = frame(&run, (double)(1 + (state >> 8) % (frames - 1)) / frames,
                       origin + (double)f / frames * duration);
        }
    } else if (seq == 3) {
        unsigned step = 0;
        for (unsigned f = 1; ok && f < frames * 6 / 10; ++f)
            ok = frame(&run, (double)f / frames, origin + (double)step++ / frames * duration);
        for (unsigned f = frames * 6 / 10; ok && f > frames * 15 / 100; --f)
            ok = frame(&run, (double)f / frames, origin + (double)step++ / frames * duration);
        for (unsigned f = frames * 15 / 100; ok && f < frames; ++f)
            ok = frame(&run, (double)f / frames, origin + (double)step++ / frames * duration);
    } else {
        for (unsigned f = 1; ok && f < frames; ++f)
            ok = frame(&run, (double)f / frames, origin + (double)f / frames * duration);
    }
    /* What the outgoing image still holds once the reveal is complete. */
    uint64_t final_sources = output_source_bytes(run.o);
    ok = ok && frame(&run, 1.0, origin + 20);
    uint64_t owned_peak = run.r->memory_stats.peak_bytes;
    uint64_t vram_peak = run.peak_vram_kib, source_peak = run.peak_source_bytes;
    if (ok) {
        gb_wall_vk_output_promote(run.o);
        options.direction[0] = -dirx;
        current.fd = b_fd;
        incoming.fd = a_fd;
        ok = gb_wall_vk_output_prepare(run.o, &incoming, &current) &&
             storage_variant(&run, &current) &&
             gb_wall_transition_update(run.t, w, h, scale, &options);
        for (unsigned f = 1; ok && f < 24; ++f)
            ok = frame(&run, (double)f / 24, origin + 40 + (double)f / 24 * duration);
        ok = ok && frame(&run, 1.0, origin + 60);
    }
    if (ok)
        gb_wall_vk_output_promote(run.o);
    bool validation = gb_wall_vk_renderer_validation_active(run.r);
    gb_wall_transition_destroy(run.t);
    oracle_live = false;
    gb_wall_vk_output_destroy(run.o);
    struct gb_wall_vk_memory_stats stats;
    uint64_t errors = gb_wall_vk_renderer_destroy_report(run.r, &stats);
    fprintf(stderr,
            "{\"ok\":%s,\"frames\":%u,\"first_switch_owned_peak_bytes\":%llu,"
            "\"first_switch_source_peak_bytes\":%llu,\"first_switch_final_source_bytes\":%llu,"
            "\"first_switch_vram_peak_kib\":%llu,"
            "\"validation_layer\":%s,\"validation_errors\":%llu,\"leaked_bytes\":%llu,"
            "\"oracle_destroys\":%lu,\"oracle_referenced\":%lu,\"oracle_violations\":%lu}\n",
            ok ? "true" : "false", run.index, (unsigned long long)owned_peak,
            (unsigned long long)source_peak, (unsigned long long)final_sources,
            (unsigned long long)vram_peak, validation ? "true" : "false",
            (unsigned long long)errors, (unsigned long long)stats.allocated_bytes, oracle_destroys,
            oracle_referenced, oracle_violations);
    return ok && !errors && !stats.allocated_bytes && !oracle_violations ? 0 : 1;
}

static int release_mode(int argc, char **argv)
{
#if HAS_OUTGOING_BLOCKS
    if (argc != 9) {
        fprintf(stderr, "usage: outgoing-blocks release DEVICE W H A B MOTION FRAMES\n");
        return 2;
    }
    uint32_t w = (uint32_t)strtoul(argv[3], nullptr, 10),
             h = (uint32_t)strtoul(argv[4], nullptr, 10);
    int a_fd = open_image(argv[5], w, h), b_fd = open_image(argv[6], w, h);
    int motion = atoi(argv[7]);
    unsigned frames = (unsigned)strtoul(argv[8], nullptr, 10);
    struct gb_wall_vk_renderer *r = nullptr;
    struct gb_wall_vk_output *o = nullptr;
    if (a_fd < 0 || b_fd < 0 || frames < 8 || !gb_wall_vk_renderer_create_offscreen(argv[2], &r) ||
        !create_output_internal(r, nullptr, false, w, h, false, false, &o) ||
        !try_present_slot(o, 1, o->preferred, 0))
        return 1;
    struct gb_wall_transition_options options = {.style = WM_CLEAR,
                                                 .motion = motion ? GB_WALL_TRANSITION_LENS
                                                                  : GB_WALL_TRANSITION_SWEEP,
                                                 .active = true,
                                                 .origin = {.5, .5},
                                                 .direction = {1, 0}};
    struct gb_wall_transition *t = nullptr;
    if (!gb_wall_transition_create(w, h, 1, &options, &t))
        return 1;
    struct gb_wall_vk_image_layer current = {
        .size = (size_t)w * h * 4, .width = (int32_t)w, .height = (int32_t)h, .fd = a_fd};
    struct gb_wall_vk_image_layer incoming = current;
    incoming.fd = b_fd;
    unsigned long retries = 0, deferred_frames = 0, deferred_blocks = 0, both_pending = 0;
    bool ok = true;
    for (unsigned rep = 0; ok && rep < 3; ++rep) {
        ok = gb_wall_vk_output_prepare(o, &incoming, &current) &&
             gb_wall_transition_update(t, w, h, 1, &options);
        const uint32_t count = o->outgoing.columns * o->outgoing.rows;
        for (unsigned f = 1; ok && f < frames; ++f) {
            double progress = (double)f / frames;
            const struct gb_wall_vk_frame *built = nullptr;
            ok = gb_wall_transition_build(t, progress, 50.0 + progress * 2.4, false, &built) &&
                 render(o, t, built, nullptr, 0, &retries) == GB_WALL_VK_FRAME_OK;
            if (!ok)
                break;
            /* The transition keeps the rendered frame, recovered or not, until the next build.
             * A block the frame retires but still holds is waiting for a submission. */
            both_pending += o->slots[0].pending && o->slots[1].pending;
            unsigned deferred = 0;
            for (uint32_t i = 0; o->outgoing.blocks && i < count; ++i)
                deferred +=
                    o->outgoing.blocks[i].buffer.handle && built->outgoing_retired[2] > 0 &&
                    rect_inside_disc(outgoing_block_rect(&o->outgoing, i), built->outgoing_retired);
            deferred_frames += deferred != 0;
            deferred_blocks += deferred;
        }
        gb_wall_vk_output_promote(o);
    }
    uint64_t validation = gb_wall_vk_renderer_validation_errors(r);
    bool layer = gb_wall_vk_renderer_validation_active(r);
    gb_wall_transition_destroy(t);
    oracle_live = false;
    gb_wall_vk_output_destroy(o);
    uint64_t errors = gb_wall_vk_renderer_destroy_checked(r);
    printf("{\"ok\":%s,\"frames\":%u,\"retries\":%lu,\"frames_with_both_slots_pending\":%lu,"
           "\"frames_deferring_release\":%lu,\"deferred_block_frames\":%lu,"
           "\"validation_layer\":%s,\"validation_errors\":%llu,\"oracle_destroys\":%lu,"
           "\"oracle_referenced\":%lu,\"oracle_violations\":%lu}\n",
           ok ? "true" : "false", 3 * (frames - 1), retries, both_pending, deferred_frames,
           deferred_blocks, layer ? "true" : "false", (unsigned long long)(validation + errors),
           oracle_destroys, oracle_referenced, oracle_violations);
    return ok && !validation && !errors && !oracle_violations ? 0 : 1;
#else
    (void)argc;
    (void)argv;
    fprintf(stderr, "release mode needs a renderer with outgoing blocks\n");
    return 2;
#endif
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "frames"))
        return frames_mode(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "release"))
        return release_mode(argc, argv);
    fprintf(stderr, "usage: outgoing-blocks frames|release ...\n");
    return 2;
}
