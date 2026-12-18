#include "image.h"
#include "source/proof.h"
#include "source/seed.h"
#include "worker/channel.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int source_reply(struct gb_worker_header *h, int source, int directory,
                        const uint8_t request[GB_SOURCE_REQUEST])
{
    uint32_t mode = gb_get_u32(request + 4);
    uint64_t limit = gb_get_u64(request + 8);
    int fd = -1, err;
    struct gb_content_id id = {};
    if (mode == GB_SOURCE_IDENTIFY)
        err = gb_content_identify(source, limit, &id);
    else if (mode == GB_SOURCE_CAPTURE || mode == GB_SOURCE_CAPTURE_CLONE) {
        fd = mode == GB_SOURCE_CAPTURE_CLONE && directory < 0
                 ? -EBADF
                 : gb_content_snapshot(source, mode == GB_SOURCE_CAPTURE_CLONE ? directory : -1,
                                       limit, &id);
        err = fd < 0 ? fd : 0;
    } else
        err = -EINVAL;
    uint8_t reply[GB_SOURCE_REPLY] = {};
    gb_put_u32(reply, GB_SOURCE_REPLY - 4);
    gb_put_u32(reply + 4, (uint32_t)err);
    gb_put_u64(reply + 8, id.size);
    memcpy(reply + 16, id.bytes, sizeof(id.bytes));
    h->type = fd >= 0 ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
    int sent = fd >= 0 ? gb_child_reply_resource(h, reply, sizeof(reply), fd)
                       : gb_child_reply(h, reply, sizeof(reply), nullptr);
    if (fd >= 0)
        close(fd);
    return sent;
}

static int file_reply(struct gb_worker_header *header, int resource, int directory,
                      const uint8_t *input)
{
    if (!input)
        return -EPROTO;
    if (header->length == GB_SOURCE_REQUEST && gb_get_u32(input) == GB_SOURCE_PROOF_MAGIC)
        return source_reply(header, resource, directory, input);

    if (header->length < GB_SEED_HEADER || gb_get_u32(input) != GB_SEED_REQUEST_MAGIC)
        return -EPROTO;
    uint32_t first = gb_get_u32(input + 4), second = gb_get_u32(input + 8);
    bool source_error = false;
    int r = -EPROTO;
    if (first && second && GB_SEED_HEADER + (uint64_t)first + second == header->length) {
        const char *source = (const char *)input + GB_SEED_HEADER;
        const char *target = source + first;
        if (!source[first - 1] && !target[second - 1] && !memchr(source, 0, first - 1) &&
            !memchr(target, 0, second - 1))
            r = gb_seed_materialize(resource, source, directory, target, &source_error);
    }
    uint8_t reply[GB_SEED_REPLY];
    gb_put_u32(reply, sizeof(reply) - 4);
    gb_put_u32(reply + 4, (uint32_t)r);
    gb_put_u32(reply + 8, source_error);
    header->type = GB_WORKER_RESULT;
    return gb_child_reply(header, reply, sizeof(reply), nullptr);
}

int main(int argc, char **argv)
{
    pid_t parent;
    if (gb_child_parent(argc, argv, &parent) < 0)
        return 70;
    struct gb_worker_header header;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    if (gb_child_bootstrap(parent, &header, prefix, &native) < 0)
        return 70;
    uint32_t role = gb_get_u32(prefix + 20);
    if ((role != GB_WORKER_PREPARER && role != GB_WORKER_FILE_PREPARER) || gb_get_u64(prefix) ||
        gb_get_u32(prefix + 16) || !native.resource_bytes || native.resource_bytes > SIZE_MAX ||
        gb_get_u32(prefix + 8) < 12 || gb_get_u32(prefix + 12) < 12)
        return 70;
    /* A subsequent SCM_RIGHTS receive can reuse descriptor 4 when bootstrap
     * supplied no directory. Resolve the optional anchor before that receive. */
    int directory = -1;
    if (role == GB_WORKER_FILE_PREPARER) {
        struct stat st;
        if (!fstat(4, &st)) {
            if (!S_ISDIR(st.st_mode))
                return 70;
            directory = 4;
        } else if (errno != EBADF)
            return 70;
    }
    header.type = GB_WORKER_READY;
    if (gb_child_reply(&header, nullptr, 0, nullptr) < 0)
        return 70;
    uint64_t epoch = header.epoch, sequence = 0;
    uint8_t *input = nullptr;
    uint32_t capacity = 0;
    int result = 0;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        int resource = -1;
        if (gb_child_receive_resource(encoded, sizeof(encoded), &resource) < 0 ||
            gb_worker_decode(encoded, &header) < 0 || header.epoch != epoch || header.status ||
            sequence == UINT64_MAX || header.sequence != sequence + 1) {
            result = 70;
            break;
        }
        sequence = header.sequence;
        if (header.type == GB_WORKER_STOP && !header.length && resource < 0)
            break;
        bool file = header.type == GB_WORKER_RESOURCE;
        if ((file ? resource < 0
                  : resource >= 0 || role == GB_WORKER_FILE_PREPARER ||
                        header.type != GB_WORKER_INVOKE) ||
            header.length > gb_get_u32(prefix + 8)) {
            result = 70;
            break;
        }
        if (header.length && (!input || header.length > capacity)) {
            /* No consumer retains the previous input. Do not copy it while
             * growing storage for an unrelated invocation. */
            void *grown = malloc(header.length);
            if (!grown) {
                result = 70;
                break;
            }
            free(input);
            input = grown;
            capacity = header.length;
        }
        if (gb_child_receive(input, header.length) < 0) {
            result = 70;
            break;
        }
        if (role == GB_WORKER_FILE_PREPARER) {
            int sent = file_reply(&header, resource, directory, input);
            close(resource);
            if (sent < 0) {
                result = 70;
                break;
            }
            continue;
        }
        int fd = -1;
        struct gb_model_error error = {};
        bool valid_hdr = input && header.length >= 12;
        uint64_t budget = valid_hdr ? gb_get_u64(input) : 0;
        uint32_t name = valid_hdr ? gb_get_u32(input + 8) : 0;
        int prepared = !valid_hdr                       ? -EPROTO
                       : !budget                        ? -EINVAL
                       : budget > native.resource_bytes ? -EPERM
                       : name > header.length - 12      ? -EPROTO
                                                        : 0;
        if (!prepared) {
            if (name && !gb_model_identifier((struct gb_bytes){input + 12, name})) {
                prepared = -EILSEQ;
                error.offset = 4;
            } else if (file) {
                struct stat st;
                int seals = fcntl(resource, F_GET_SEALS);
                int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
                if (header.length - 12 - name != 8 || !name || seals < 0 ||
                    (seals & required) != required || fstat(resource, &st) ||
                    !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                    (uint64_t)st.st_size > native.resource_bytes)
                    prepared = -EPROTO;
                else {
                    uint32_t at = gb_get_u32(input + 12 + name);
                    uint32_t size = gb_get_u32(input + 16 + name);
                    long page = sysconf(_SC_PAGESIZE);
                    if (!size || size > budget || (uint64_t)at + size > (uint64_t)st.st_size ||
                        (uint64_t)size + name + 4 > UINT32_MAX || page <= 0)
                        prepared = -EPROTO;
                    else {
                        size_t delta = (size_t)at % (size_t)page, length = size + delta;
                        void *mapping = mmap(nullptr, length, PROT_READ, MAP_PRIVATE, resource,
                                             (off_t)(at - delta));
                        if (mapping == MAP_FAILED)
                            prepared = -errno;
                        else {
                            prepared = gb_model_prepare_file(&fd, (const uint8_t *)mapping + delta,
                                                             size, (size_t)budget, &error);
                            munmap(mapping, length);
                        }
                    }
                }
                if (prepared)
                    error.offset += 4 + name;
            } else {
                prepared = gb_model_prepare_file(&fd, input + 12 + name, header.length - 12 - name,
                                                 (size_t)budget, &error);
                if (prepared)
                    error.offset += 4 + name;
            }
        }
        if (resource >= 0)
            close(resource);
        /* Validation/resource rejection is a completed native operation, not
         * a crashed service. No descriptor accompanies a failed preparation. */
        uint8_t output[12];
        gb_put_u32(output, 8);
        gb_put_u32(output + 4, (uint32_t)prepared);
        gb_put_u32(output + 8, error.offset);
        header.type = prepared ? GB_WORKER_RESULT : GB_WORKER_RESOURCE;
        int sent = prepared ? gb_child_reply(&header, output, sizeof(output), nullptr)
                            : gb_child_reply_resource(&header, output, sizeof(output), fd);
        if (fd >= 0)
            (void)close(fd);
        if (sent < 0) {
            result = 70;
            break;
        }
    }
    free(input);
    (void)close(3);
    return result;
}
