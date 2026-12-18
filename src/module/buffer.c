#include "buffer.h"
#include "protocol/error.h"

#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

int gb_buffer_reserve(struct gb_buffer *buffer, uint32_t length)
{
    if (!buffer)
        return -GB_EINVAL;
    if (length > buffer->limit)
        return -GB_EMSGSIZE;
    if (length <= buffer->capacity)
        return 0;
    uint32_t capacity = buffer->capacity ? buffer->capacity : 256;
    if (capacity > buffer->limit)
        capacity = buffer->limit;
    while (capacity < length) {
        if (capacity > buffer->limit / 2) {
            capacity = buffer->limit;
            break;
        }
        capacity *= 2;
    }
    void *grown = realloc(buffer->data, capacity);
    if (!grown)
        return -GB_ENOMEM;
    buffer->data = grown;
    buffer->capacity = capacity;
    return 0;
}

int gb_buffer_append(struct gb_buffer *buffer, const void *bytes, uint32_t length)
{
    if (!buffer || (length && !bytes))
        return -GB_EINVAL;
    uint32_t total;
    if (ckd_add(&total, buffer->length, length))
        return -GB_EOVERFLOW;
    bool alias = buffer->data && (uintptr_t)bytes >= (uintptr_t)buffer->data &&
                 (uintptr_t)bytes - (uintptr_t)buffer->data < buffer->capacity;
    uint32_t offset = alias ? (uint32_t)((uintptr_t)bytes - (uintptr_t)buffer->data) : 0;
    if (alias && (offset > buffer->length || length > buffer->length - offset))
        return -GB_EINVAL;
    int result = gb_buffer_reserve(buffer, total);
    if (result < 0)
        return result;
    if (length)
        memmove(buffer->data + buffer->length, alias ? buffer->data + offset : bytes, length);
    buffer->length = total;
    return 0;
}
void gb_buffer_free(struct gb_buffer *buffer)
{
    if (buffer) {
        free(buffer->data);
        *buffer = (struct gb_buffer){};
    }
}
