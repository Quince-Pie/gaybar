#include "child.h"
#include "artifact/artifact.h"
#include "channel.h"
#include "system/address_space.h"
#include "system/affinity.h"

#include <errno.h>
#include <gaybar_wamr_build.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

struct group_slot {
    uint64_t epoch;
    struct gb_wasm_module *module;
    struct gb_wasm_limits limits;
};

static int receive_with_optional_fd(void *bytes, size_t size, int *out_fd)
{
    if (out_fd)
        *out_fd = -1;
    uint8_t *position = bytes;
    while (size) {
        struct iovec iov = {position, size};
        alignas(struct cmsghdr) uint8_t control[CMSG_SPACE(sizeof(int) * 2)] = {};
        struct msghdr msg = {.msg_iov = &iov,
                             .msg_iovlen = 1,
                             .msg_control = control,
                             .msg_controllen = sizeof(control)};
        ssize_t n = recvmsg(3, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (out_fd && *out_fd >= 0) {
                (void)close(*out_fd);
                *out_fd = -1;
            }
            return -errno;
        }
        bool bad = !n || (msg.msg_flags & MSG_CTRUNC);
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
                bad = true;
                continue;
            }
            size_t payload = c->cmsg_len - CMSG_LEN(0);
            size_t count = payload / sizeof(int);
            const int *fds = (const int *)CMSG_DATA(c);
            for (size_t i = 0; i < count; ++i) {
                if (!bad && out_fd && *out_fd < 0)
                    *out_fd = fds[i];
                else {
                    (void)close(fds[i]);
                    bad = true;
                }
            }
        }
        if (bad) {
            if (out_fd && *out_fd >= 0) {
                (void)close(*out_fd);
                *out_fd = -1;
            }
            return !n ? -ECONNRESET : -EPROTO;
        }
        position += (size_t)n;
        size -= (size_t)n;
    }
    return 0;
}

static int reply_group_status(struct gb_worker_header *header, int status,
                              const struct gb_wasm_error *error, const uint8_t *payload,
                              uint32_t payload_length)
{
    header->type = GB_WORKER_RESULT;
    header->status = 0;
    if (status < 0) {
        size_t detail_len = strnlen(error->detail, sizeof(error->detail) - 1);
        uint32_t rec_len = 12 + (uint32_t)detail_len;
        uint8_t buf[276];
        gb_put_u32(buf, rec_len);
        gb_put_u32(buf + 4, (uint32_t)status);
        gb_put_u32(buf + 8, error->stage);
        gb_put_u32(buf + 12, (uint32_t)error->guest_status);
        if (detail_len)
            memcpy(buf + 16, error->detail, detail_len);
        return gb_child_reply(header, buf, 4 + rec_len, nullptr);
    }
    uint32_t rec_len;
    size_t total;
    if (ckd_add(&rec_len, payload_length, 4u) || ckd_add(&total, (size_t)rec_len, 4u))
        return -EOVERFLOW;
    uint8_t *buf = malloc(total);
    if (!buf)
        return -ENOMEM;
    gb_put_u32(buf, rec_len);
    gb_put_u32(buf + 4, (uint32_t)status);
    if (payload_length)
        memcpy(buf + 8, payload, payload_length);
    int r = gb_child_reply(header, buf, (uint32_t)total, nullptr);
    free(buf);
    return r;
}

static int run_group_child(struct gb_worker_header *header,
                           const struct gb_wasm_limits *host_limits)
{
    static constexpr uint8_t runtime_identity[32] = GB_WAMR_BUILD_SHA256;
    struct gb_wasm_error error = {};
    int result = 0;
    if (host_limits->address_bytes) {
        struct gb_address_space_limit address;
        result = gb_address_space_apply(host_limits->address_bytes, &address);
        if (result < 0) {
            error.stage = GB_WASM_RUNTIME;
            error.error = result;
            memcpy(error.detail, "worker RLIMIT_AS ceiling below initial address space",
                   sizeof("worker RLIMIT_AS ceiling below initial address space"));
        }
    }
    bool started = false;
    if (!result) {
        result = gb_wasm_start();
        started = !result;
        if (result) {
            error.stage = GB_WASM_RUNTIME;
            error.error = result;
            memcpy(error.detail, "worker group runtime initialization failed",
                   sizeof("worker group runtime initialization failed"));
        }
    }
    header->type = GB_WORKER_READY;
    header->status = result;
    if (gb_child_reply(header, nullptr, 0, &error) < 0 || result) {
        if (started)
            (void)gb_wasm_stop();
        (void)close(3);
        return 70;
    }
    uint64_t group_epoch = header->epoch, sequence = 0;
    struct group_slot *slots = nullptr;
    size_t slot_count = 0, slot_capacity = 0;
    uint8_t *input = nullptr;
    uint32_t input_capacity = 0;
    int exit_code = 0;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        int fd = -1;
        if (receive_with_optional_fd(encoded, sizeof(encoded), &fd) < 0) {
            exit_code = 70;
            break;
        }
        if (gb_worker_decode(encoded, header) < 0 || header->epoch != group_epoch ||
            header->status || sequence == UINT64_MAX || header->sequence != sequence + 1) {
            if (fd >= 0)
                (void)close(fd);
            exit_code = 70;
            break;
        }
        sequence = header->sequence;
        if (header->type == GB_WORKER_STOP && !header->length && fd < 0)
            break;
        bool is_attach = header->type == GB_WORKER_RESOURCE;
        if ((!is_attach && (header->type != GB_WORKER_INVOKE || fd >= 0)) ||
            header->length > host_limits->max_input_bytes ||
            (is_attach && (header->length != 44 || fd < 0)) ||
            (!is_attach && header->length < 12)) {
            if (fd >= 0)
                (void)close(fd);
            exit_code = 70;
            break;
        }
        if (header->length > input_capacity) {
            void *grown = realloc(input, header->length);
            if (!grown) {
                if (fd >= 0)
                    (void)close(fd);
                exit_code = 70;
                break;
            }
            input = grown;
            input_capacity = header->length;
        }
        int extra_fd = -1;
        if (receive_with_optional_fd(input, header->length,
                                     is_attach && fd < 0 ? &extra_fd : nullptr) < 0) {
            if (fd >= 0)
                (void)close(fd);
            exit_code = 70;
            break;
        }
        if (extra_fd >= 0)
            fd = extra_fd;
        if (is_attach) {
            uint64_t member_epoch = gb_get_u64(input);
            struct gb_wasm_limits m_limits = {.stack_bytes = gb_get_u32(input + 8),
                                              .max_memory_pages = gb_get_u32(input + 12),
                                              .max_input_bytes = gb_get_u32(input + 16),
                                              .max_output_bytes = gb_get_u32(input + 20),
                                              .capabilities = gb_get_u32(input + 24),
                                              .address_bytes = gb_get_u64(input + 28),
                                              .icu_bytes = gb_get_u64(input + 36)};
            error = (struct gb_wasm_error){};
            int load_res = !member_epoch || member_epoch == group_epoch ? -EINVAL : 0;
            if (!load_res && (m_limits.capabilities & (GB_WASM_CAP_CALENDAR | GB_WASM_CAP_ENTROPY)))
                load_res = -EPERM;
            for (size_t i = 0; !load_res && i < slot_count; ++i)
                if (slots[i].epoch == member_epoch)
                    load_res = -EEXIST;
            if (!load_res && slot_count == slot_capacity) {
                size_t next_cap = slot_capacity ? slot_capacity * 2 : 8, alloc_bytes;
                if (ckd_mul(&alloc_bytes, next_cap, sizeof(*slots)))
                    load_res = -EOVERFLOW;
                else {
                    void *grown = realloc(slots, alloc_bytes);
                    if (!grown)
                        load_res = -ENOMEM;
                    else {
                        slots = grown;
                        slot_capacity = next_cap;
                    }
                }
            }
            struct gb_artifact_mapping artifact = {};
            struct gb_wasm_module *mod = nullptr;
            if (!load_res)
                load_res = gb_artifact_map_trusted(fd, runtime_identity, &artifact);
            (void)close(fd);
            if (!load_res) {
                load_res = gb_affinity_check_domain(artifact.view.cpus, artifact.view.cpu_count);
                if (load_res < 0) {
                    error.stage = GB_WASM_ARTIFACT;
                    error.error = load_res;
                    memcpy(error.detail, "artifact CPU domain does not cover worker affinity",
                           sizeof("artifact CPU domain does not cover worker affinity"));
                }
            }
            if (!load_res)
                load_res = gb_wasm_adopt_prepared(&mod, &artifact, &m_limits, &error);
            gb_artifact_unmap(&artifact);
            if (load_res < 0 && !error.error) {
                error.stage = GB_WASM_LOAD;
                error.error = load_res;
                memcpy(error.detail, "grouped module initialization failed",
                       sizeof("grouped module initialization failed"));
            }
            const uint8_t *init_out = nullptr;
            uint32_t init_len = 0;
            if (!load_res)
                load_res = gb_wasm_initial_output(mod, &init_out, &init_len);
            int attach_status = load_res < 0 ? load_res : (int)gb_wasm_memory_pages(mod);
            if (!load_res)
                slots[slot_count++] =
                    (struct group_slot){.epoch = member_epoch, .module = mod, .limits = m_limits};
            else if (mod)
                (void)gb_wasm_unload(&mod);
            if (reply_group_status(header, attach_status, &error, init_out, init_len) < 0) {
                exit_code = 70;
                break;
            }
            continue;
        }
        uint64_t member_epoch = gb_get_u64(input);
        uint32_t op = gb_get_u32(input + 8);
        size_t idx = slot_count;
        for (size_t i = 0; i < slot_count; ++i)
            if (slots[i].epoch == member_epoch) {
                idx = i;
                break;
            }
        if (idx == slot_count) {
            exit_code = 70;
            break;
        }
        if (op == 1) {
            if (header->length != 12 || gb_wasm_unload(&slots[idx].module) < 0) {
                exit_code = 70;
                break;
            }
            slots[idx] = slots[--slot_count];
            error = (struct gb_wasm_error){};
            if (reply_group_status(header, 0, &error, nullptr, 0) < 0) {
                exit_code = 70;
                break;
            }
            continue;
        }
        if (op != 0 || header->length - 12 > slots[idx].limits.max_input_bytes) {
            exit_code = 70;
            break;
        }
        const uint8_t *output = nullptr;
        uint32_t output_length = 0;
        error = (struct gb_wasm_error){};
        int inv = gb_wasm_invoke(slots[idx].module, input + 12, header->length - 12, &output,
                                 &output_length, &error);
        header->type = GB_WORKER_RESULT;
        header->status = inv < 0 ? inv : (int32_t)gb_wasm_memory_pages(slots[idx].module);
        if (gb_child_reply(header, output, output_length, &error) < 0 || inv < 0) {
            exit_code = 70;
            break;
        }
    }
    for (size_t i = 0; i < slot_count; ++i)
        if (slots[i].module && gb_wasm_unload(&slots[i].module) < 0)
            exit_code = 70;
    free(slots);
    free(input);
    if (gb_wasm_stop() < 0)
        exit_code = 70;
    (void)close(3);
    return exit_code;
}

int gb_worker_child(pid_t parent)
{
    struct gb_worker_header header;
    struct gb_wasm_limits limits;
    enum gb_worker_image image;
    if (gb_child_hello(parent, &header, &limits, &image, nullptr) < 0 ||
        image == GB_WORKER_COMPILER)
        return 70;
    if (image == GB_WORKER_GROUP)
        return run_group_child(&header, &limits);
    uint8_t *source = nullptr, *input = nullptr;
    size_t source_length = 0;
    uint32_t input_capacity = 0, output_length = 0;
    const uint8_t *output = nullptr;
    struct gb_wasm_module *module = nullptr;
    struct gb_wasm_error error = {};
    struct gb_artifact_mapping artifact = {};
    static constexpr uint8_t runtime_identity[32] = GB_WAMR_BUILD_SHA256;
    bool started = false;
    int result = 0;
    if (limits.address_bytes) {
        struct gb_address_space_limit address;
        result = gb_address_space_apply(limits.address_bytes, &address);
        if (result < 0) {
            error.stage = GB_WASM_RUNTIME;
            error.error = result;
            memcpy(error.detail, "worker RLIMIT_AS ceiling below initial address space",
                   sizeof("worker RLIMIT_AS ceiling below initial address space"));
        } else {
            limits.address_bytes = address.limit_bytes;
        }
    }
    if (!result)
        result = image == GB_WORKER_SOURCE
                     ? gb_child_source(4, &source, &source_length)
                     : gb_artifact_map_trusted(4, runtime_identity, &artifact);
    if (!result && image == GB_WORKER_AOT) {
        result = gb_affinity_check_domain(artifact.view.cpus, artifact.view.cpu_count);
        if (result < 0) {
            error.stage = GB_WASM_ARTIFACT;
            error.error = result;
            memcpy(error.detail, "artifact CPU domain does not cover worker affinity",
                   sizeof("artifact CPU domain does not cover worker affinity"));
        }
    }
    (void)close(4);
    if (!result) {
        result = gb_wasm_start();
        started = !result;
    }
    if (!result) {
        result = image == GB_WORKER_SOURCE
                     ? gb_wasm_load(&module, source, source_length, &limits, &error)
                     : gb_wasm_adopt_prepared(&module, &artifact, &limits, &error);
    }
    free(source);
    gb_artifact_unmap(&artifact);
    if (result && !error.error) {
        error.error = result;
        memcpy(error.detail, "worker initialization failed",
               sizeof("worker initialization failed"));
    }
    if (!result)
        result = gb_wasm_initial_output(module, &output, &output_length);
    header.type = GB_WORKER_READY;
    header.status = result < 0 ? result : (int32_t)gb_wasm_memory_pages(module);
    int sent = gb_child_reply(&header, output, output_length, &error);
    if (result < 0 || sent < 0) {
        result = 70;
        goto done;
    }
    uint64_t epoch = header.epoch, sequence = 0;
    uint8_t encoded[GB_WORKER_HEADER_BYTES];
    for (;;) {
        if (gb_child_receive(encoded, sizeof(encoded)) < 0 ||
            gb_worker_decode(encoded, &header) < 0 || header.epoch != epoch || header.status ||
            sequence == UINT64_MAX || header.sequence != sequence + 1) {
            result = 70;
            break;
        }
        sequence = header.sequence;
        if (header.type == GB_WORKER_STOP && !header.length)
            break;
        if (header.type != GB_WORKER_INVOKE || header.length > limits.max_input_bytes) {
            result = 70;
            break;
        }
        if (header.length > input_capacity) {
            void *grown = realloc(input, header.length);
            if (!grown) {
                result = 70;
                break;
            }
            input = grown;
            input_capacity = header.length;
        }
        if (header.length && gb_child_receive(input, header.length) < 0) {
            result = 70;
            break;
        }
        int inv = gb_wasm_invoke(module, input, header.length, &output, &output_length, &error);
        header.type = GB_WORKER_RESULT;
        header.status = inv < 0 ? inv : (int32_t)gb_wasm_memory_pages(module);
        if (gb_child_reply(&header, output, output_length, &error) < 0 || inv < 0) {
            result = 70;
            break;
        }
    }
done:
    if (module && gb_wasm_unload(&module) < 0)
        result = 70;
    if (started && gb_wasm_stop() < 0)
        result = 70;
    free(input);
    (void)close(3);
    return result;
}
