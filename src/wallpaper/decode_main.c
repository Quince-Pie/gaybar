#include "source/content.h"
#include "wallpaper/cache.h"
#include "wallpaper/image.h"
#include "wallpaper/plan.h"
#include "wallpaper/protocol.h"
#include "worker/channel.h"

#include <errno.h>
#include <fcntl.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int preflight_cli(bool allow_missing)
{
    struct stat st = {};
    if (fstat(STDIN_FILENO, &st) < 0)
        return errno < 256 ? errno : EIO;
    if (st.st_size <= 0 || (uint64_t)st.st_size > GB_WALL_PREP_MAX_INPUT)
        return EPROTO;
    int seals = fcntl(STDIN_FILENO, F_GET_SEALS);
    constexpr int req_seals = F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    if (seals < 0 || (seals & req_seals) != req_seals)
        return EPROTO;

    size_t len = (size_t)st.st_size;
    const uint8_t *map = mmap(nullptr, len, PROT_READ, MAP_PRIVATE, STDIN_FILENO, 0);
    if (map == MAP_FAILED)
        return errno < 256 ? errno : EIO;

    int dir_fd = open(".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    int r = dir_fd < 0
                ? -errno
                : gb_wall_preflight((struct gb_bytes){map, (uint32_t)len}, dir_fd, allow_missing);
    if (dir_fd >= 0)
        close(dir_fd);
    (void)munmap((void *)map, len);
    return r < 0 && -r < 256 ? -r : r ? EIO : 0;
}

static int resolve_plan_request(const uint8_t *buf, uint32_t len, int dir_fd, int *out_fd,
                                struct gb_wall_decode_reply *reply)
{
    if (!buf || len < sizeof(struct gb_wall_plan_req) || dir_fd < 0)
        return -EPROTO;
    struct gb_wall_plan_req req = {};
    memcpy(&req, buf, sizeof req);
    if (req.magic != GB_WALL_PLAN_REQ_MAGIC ||
        len != sizeof(struct gb_wall_plan_req) + req.raw_plan_bytes)
        return -EPROTO;

    struct gb_wall_plan *plan = nullptr;
    int r = gb_wall_plan_resolve((struct gb_bytes){buf + sizeof req, req.raw_plan_bytes}, dir_fd,
                                 false, &plan);
    if (r) {
        snprintf(reply->error, sizeof reply->error, "%s", strerror(-r));
        return r;
    }
    r = gb_wall_plan_serialize_sealed(plan, out_fd);
    gb_wall_plan_destroy(&plan);
    if (r)
        snprintf(reply->error, sizeof reply->error, "%s", strerror(-r));
    return r;
}

static int decode_one(int cache_dir_fd, size_t max_bytes, const uint8_t *buf, uint32_t len,
                      int source_fd, int *out_fd, struct gb_wall_decode_reply *reply)
{
    if (!buf || len < 4u || source_fd < 0)
        return -EPROTO;
    uint32_t magic = 0;
    memcpy(&magic, buf, sizeof magic);
    if (magic == GB_WALL_PLAN_REQ_MAGIC)
        return resolve_plan_request(buf, len, source_fd, out_fd, reply);
    if (len != sizeof(struct gb_wall_decode_req))
        return -EPROTO;
    struct gb_wall_decode_req req_wire = {};
    memcpy(&req_wire, buf, sizeof req_wire);
    if (req_wire.magic != GB_WALL_DECODE_MAGIC || !req_wire.width || !req_wire.height)
        return -EPROTO;

    size_t pixels = 0, raw_sz = 0;
    if (ckd_mul(&pixels, (size_t)req_wire.width, (size_t)req_wire.height) ||
        ckd_mul(&raw_sz, pixels, 4u) || !raw_sz || raw_sz > max_bytes) {
        snprintf(reply->error, sizeof reply->error, "output extent exceeds addressable budget");
        return -EFBIG;
    }

    struct gb_content_id captured = {};
    int snapshot = gb_content_snapshot(source_fd, cache_dir_fd, UINT64_MAX, &captured);
    if (snapshot < 0) {
        snprintf(reply->error, sizeof reply->error, "%s", strerror(-snapshot));
        return snapshot;
    }

    struct gb_wall_cache cache = {
        .directory = cache_dir_fd,
        .low = max_bytes / 2u,
        .high = max_bytes,
    };
    char cache_key[GB_WALL_CACHE_NAME];
    gb_wall_cache_key(cache_key, &captured, req_wire.width, req_wire.height, req_wire.fit,
                      req_wire.crop);

    int hit = gb_wall_cache_read(&cache, cache_key, raw_sz);
    if (hit >= 0) {
        close(snapshot);
        reply->width = req_wire.width;
        reply->height = req_wire.height;
        reply->fit = req_wire.fit;
        reply->crop = req_wire.crop;
        reply->cache_backed = 0;
        reply->cache_hit = 1;
        reply->captured = captured;
        *out_fd = hit;
        return 0;
    }

    bool cache_backed = false;
    int fd = gb_wall_cache_allocate(&cache, raw_sz, &cache_backed);
    if (fd < 0) {
        int err = -errno;
        close(snapshot);
        snprintf(reply->error, sizeof reply->error, "%s", strerror(-err));
        return err;
    }

    uint8_t *map = mmap(nullptr, raw_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        int err = -errno;
        close(fd);
        close(snapshot);
        snprintf(reply->error, sizeof reply->error, "%s", strerror(-err));
        return err;
    }
    (void)madvise(map, raw_sz, MADV_SEQUENTIAL);

    struct gb_image_request img_req = {
        .fd = snapshot,
        .file_size = captured.size,
        .width = req_wire.width,
        .height = req_wire.height,
        .fit = (enum gb_image_fit)req_wire.fit,
        .crop = (enum gb_image_crop)req_wire.crop,
        .format = GB_IMAGE_OUT_OPAQUE_RGBA8,
        .threads = 1u,
        .memory_budget = 0,
    };
    int rc = gb_image_prepare(&img_req, map, reply->error);
    (void)munmap(map, raw_sz);
    close(snapshot);
    if (rc < 0) {
        close(fd);
        if (!reply->error[0])
            snprintf(reply->error, sizeof reply->error, "image preparation failed");
        return rc;
    }

    reply->width = req_wire.width;
    reply->height = req_wire.height;
    reply->fit = req_wire.fit;
    reply->crop = req_wire.crop;
    reply->cache_backed = cache_backed ? 1u : 0u;
    reply->cache_hit = 0;
    reply->captured = captured;
    *out_fd = fd;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--check") || !strcmp(argv[1], "--check-available")))
        return preflight_cli(!strcmp(argv[1], "--check-available"));

    pid_t parent = 0;
    struct gb_worker_header h = {};
    struct gb_native_limits limits = {};
    uint8_t wire[GB_WORKER_LIMIT_BYTES] = {};
    if (gb_child_parent(argc, argv, &parent) || gb_child_bootstrap(parent, &h, wire, &limits) ||
        gb_get_u32(wire + 20) != GB_WORKER_FILE_PREPARER || gb_get_u64(wire) ||
        gb_get_u32(wire + 16) || !limits.resource_bytes || limits.resource_bytes > SIZE_MAX ||
        gb_get_u32(wire + 12) < GB_WALL_DECODE_REPLY_WIRE)
        return 70;

    int cache_dir_fd = -1;
    struct stat st = {};
    if (fstat(4, &st) == 0 && S_ISDIR(st.st_mode))
        cache_dir_fd = 4;

    uint64_t epoch = h.epoch, sequence = 0;
    h.type = GB_WORKER_READY;
    h.status = 0;
    struct gb_wasm_error init_err = {.stage = GB_WASM_RUNTIME};
    if (gb_child_reply(&h, nullptr, 0, &init_err) < 0)
        return 70;

    uint8_t *buffer = nullptr;
    uint32_t capacity = 0;
    int exit_code = 70;
    for (;;) {
        uint8_t head[GB_WORKER_HEADER_BYTES];
        int in_fd = -1, out_fd = -1;
        int r = gb_child_receive_resource(head, sizeof head, &in_fd);
        if (r || gb_worker_decode(head, &h) || h.epoch != epoch || h.status ||
            sequence == UINT64_MAX || h.sequence != ++sequence || h.length > gb_get_u32(wire + 8)) {
            if (in_fd >= 0)
                close(in_fd);
            break;
        }
        if (h.type == GB_WORKER_STOP && !h.length && in_fd < 0) {
            exit_code = 0;
            break;
        }
        if (h.type != GB_WORKER_RESOURCE || in_fd < 0) {
            if (in_fd >= 0)
                close(in_fd);
            break;
        }
        if (h.length && (!buffer || h.length > capacity)) {
            void *grown = realloc(buffer, h.length);
            if (!grown) {
                close(in_fd);
                break;
            }
            buffer = grown;
            capacity = h.length;
        }
        if (gb_child_receive_resource(buffer, h.length, nullptr) < 0) {
            close(in_fd);
            break;
        }

        struct gb_wall_decode_reply reply = {};
        reply.status = decode_one(cache_dir_fd, (size_t)limits.resource_bytes, buffer, h.length,
                                  in_fd, &out_fd, &reply);
        close(in_fd);

        uint8_t out_wire[GB_WALL_DECODE_REPLY_WIRE];
        gb_put_u32(out_wire, (uint32_t)sizeof reply);
        memcpy(out_wire + 4, &reply, sizeof reply);
        h.status = 0;
        h.type = out_fd >= 0 ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
        r = out_fd >= 0 ? gb_child_reply_resource(&h, out_wire, sizeof out_wire, out_fd)
                        : gb_child_reply(&h, out_wire, sizeof out_wire, nullptr);
        if (out_fd >= 0)
            close(out_fd);
        if (r < 0)
            break;
    }

    if (cache_dir_fd >= 0)
        close(cache_dir_fd);
    free(buffer);
    return exit_code;
}
