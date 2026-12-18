#ifndef GAYBAR_MODULE_BUFFER_H
#define GAYBAR_MODULE_BUFFER_H
#include <stdint.h>

struct gb_buffer {
    uint8_t *data;
    uint32_t length, capacity, limit;
};
[[nodiscard]] int gb_buffer_reserve(struct gb_buffer *buffer, uint32_t length);
[[nodiscard]] int gb_buffer_append(struct gb_buffer *buffer, const void *bytes, uint32_t length);
void gb_buffer_free(struct gb_buffer *buffer);
#endif
