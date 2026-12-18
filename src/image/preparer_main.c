#include "directory.h"
#include "protocol.h"
#include "system/address_space.h"
#include "worker/channel.h"
#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    pid_t parent;
    if (gb_child_parent(argc, argv, &parent) < 0)
        return 70;
    struct gb_worker_header header;
    uint8_t limits[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    if (gb_child_bootstrap(parent, &header, limits, &native) < 0 ||
        gb_get_u32(limits + 20) != GB_WORKER_PREPARER || gb_get_u64(limits) ||
        gb_get_u32(limits + 16) || !native.resource_bytes || native.resource_bytes > SIZE_MAX ||
        gb_get_u32(limits + 8) < GB_PIXEL_JOB_HEADER ||
        gb_get_u32(limits + 12) < GB_PIXEL_JOB_REPLY)
        return 70;
    header.type = GB_WORKER_READY;
    uint64_t ceiling;
    int codec_limit = gb_address_space_current(&ceiling);
    if (!codec_limit && (ckd_add(&ceiling, ceiling, native.resource_bytes) ||
                         ckd_add(&ceiling, ceiling, 2 * (uint64_t)gb_get_u32(limits + 8))))
        codec_limit = -EOVERFLOW;
    bool codec_capped = false;
    if (gb_child_reply(&header, nullptr, 0, nullptr) < 0)
        return 70;
    uint64_t epoch = header.epoch, sequence = 0;
    uint8_t *input = nullptr;
    uint32_t capacity = 0;
    struct gb_pixel_pool *pool = nullptr;
    struct gb_pixel_directory *directory = nullptr;
    int result = 0;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        if (gb_child_receive(encoded, sizeof(encoded)) < 0 ||
            gb_worker_decode(encoded, &header) < 0 || header.epoch != epoch || header.status ||
            sequence == UINT64_MAX || header.sequence != sequence + 1) {
            result = 70;
            break;
        }
        sequence = header.sequence;
        if (header.type == GB_WORKER_STOP && !header.length)
            break;
        if (header.type != GB_WORKER_INVOKE || header.length > gb_get_u32(limits + 8)) {
            result = 70;
            break;
        }
        if (header.length && (!input || header.length > capacity)) {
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
        struct gb_pixel_asset *asset = nullptr;
        struct gb_pixel_error error = {};
        bool valid_hdr = input && header.length >= GB_PIXEL_JOB_HEADER;
        gb_pixel_handle handle = valid_hdr ? gb_get_u64(input + 8) : 0;
        uint64_t argument = valid_hdr ? gb_get_u64(input + 16) : 0;
        enum gb_pixel_job kind = valid_hdr ? (enum gb_pixel_job)gb_get_u32(input + 4) : 0;
        int status = !valid_hdr || gb_get_u32(input) != GB_PIXEL_JOB_MAGIC ? -EPROTO : 0;
        bool has_body = kind == GB_PIXEL_APPEND || kind == GB_PIXEL_THEME_APPEND;
        if (!status && ((!has_body && header.length != GB_PIXEL_JOB_HEADER) ||
                        (has_body && header.length == GB_PIXEL_JOB_HEADER)))
            status = -EPROTO;
        if (!status && kind == GB_PIXEL_CONFIG) {
            if (handle || !argument || argument > UINT32_MAX)
                status = -EINVAL;
            else if (directory)
                status = -EALREADY;
            else {
                status =
                    gb_pixel_pool_create(&pool, (size_t)native.resource_bytes, (uint32_t)argument);
                if (!status)
                    status = gb_pixel_directory_create(&directory, pool);
                if (!status)
                    gb_pixel_directory_set_sized_decoder(directory, gb_media_decode_sized);
                if (status) {
                    gb_pixel_pool_release(pool);
                    pool = nullptr;
                }
            }
        } else if (!status && !directory)
            status = -EAGAIN;
        else if (!status && kind == GB_PIXEL_THEME_APPEND) {
            if (handle)
                status = -EINVAL;
            else {
                if (!codec_capped && !codec_limit) {
                    struct gb_address_space_limit applied;
                    status = gb_address_space_apply(ceiling, &applied);
                    codec_capped = !status;
                }
                if (!status)
                    status = gb_pixel_directory_append_theme_config(
                        directory, argument,
                        (struct gb_bytes){input + GB_PIXEL_JOB_HEADER,
                                          header.length - GB_PIXEL_JOB_HEADER});
            }
        } else if (!status && gb_pixel_job_is_begin(kind)) {
            if (handle)
                status = -EINVAL;
            else if (kind == GB_PIXEL_BEGIN)
                status = gb_pixel_directory_begin(directory, argument, &handle);
            else {
                status = codec_limit;
                if (!codec_capped && !status) {
                    struct gb_address_space_limit applied;
                    status = gb_address_space_apply(ceiling, &applied);
                    codec_capped = !status;
                }
                if (!status)
                    status = gb_pixel_directory_begin_encoded(directory, argument, gb_media_decode,
                                                              &handle);
            }
        } else if (!status && argument)
            status = -EINVAL;
        else if (!status && kind == GB_PIXEL_APPEND)
            status =
                gb_pixel_directory_append(directory, handle,
                                          (struct gb_bytes){input + GB_PIXEL_JOB_HEADER,
                                                            header.length - GB_PIXEL_JOB_HEADER});
        else if (!status && kind == GB_PIXEL_FINISH)
            status = gb_pixel_directory_finish(directory, handle, &asset, &error);
        else if (!status && kind == GB_PIXEL_DROP)
            status = gb_pixel_directory_drop(directory, handle);
        else if (!status)
            status = -EPROTO;
        uint8_t output[GB_PIXEL_JOB_REPLY] = {};
        gb_put_u32(output, GB_PIXEL_JOB_REPLY - 4);
        gb_put_u32(output + 4, (uint32_t)status);
        gb_put_u64(output + 8, handle);
        gb_put_u64(output + 16, error.offset);
        gb_put_u32(output + 24, error.representation);
        header.type = asset ? GB_WORKER_RESOURCE : GB_WORKER_RESULT;
        int sent = asset ? gb_child_reply_resource(&header, output, sizeof(output),
                                                   gb_pixel_asset_fd(asset))
                         : gb_child_reply(&header, output, sizeof(output), nullptr);
        gb_pixel_asset_release(asset);
        if (sent < 0) {
            result = 70;
            break;
        }
    }
    gb_pixel_directory_destroy(&directory);
    gb_pixel_pool_release(pool);
    free(input);
    (void)close(3);
    return result;
}
