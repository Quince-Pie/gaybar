#ifndef GAYBAR_CIVIL_CLIENT_H
#define GAYBAR_CIVIL_CLIENT_H
#include "protocol/value.h"

struct gb_civil_client;
struct gb_civil_client_limits {
    uint64_t epoch; /* Trusted, nonzero, never-reused worker/module identity. */
    uint64_t address_bytes, icu_bytes;
    uint32_t input_bytes, output_bytes, work;
};
/* The process domain must already be initialized. Clients own independent
 * context registries. Tokens carry epoch as well as index/generation. */
int gb_civil_client_create(struct gb_civil_client **out,
                           const struct gb_civil_client_limits *limits);
void gb_civil_client_destroy(struct gb_civil_client **client);
/* Output capacity is checked before any effect, including the declared maximum
 * text size for BEGIN. Input may overlap output: all input is consumed before
 * output publication. Structural/capacity failures return negative errno and
 * preserve output. Logical failures are encoded replies. No guest pointer is
 * retained. Positive reply size fits uint32_t but the return type is signed64. */
int64_t gb_civil_client_call(struct gb_civil_client *client, struct gb_bytes input, uint8_t *output,
                             uint32_t capacity);
#endif
