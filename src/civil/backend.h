#ifndef GAYBAR_CIVIL_BACKEND_H
#define GAYBAR_CIVIL_BACKEND_H
#include "client.h"

enum : uint32_t { GB_CIVIL_BACKEND_ABI = 1 };
struct gb_civil_backend_api {
    uint32_t abi, bytes;
    int (*start)(size_t icu_bytes);
    int (*create)(struct gb_civil_client **out, const struct gb_civil_client_limits *limits);
    void (*destroy)(struct gb_civil_client **client);
    int64_t (*call)(struct gb_civil_client *client, struct gb_bytes input, uint8_t *output,
                    uint32_t capacity);
};
/* One current native ABI, loaded only from the trusted built-in path. This is
 * not an arbitrary native-plugin interface exposed to Wasm or configuration. */
extern const struct gb_civil_backend_api gb_civil_backend_v1;
#endif
