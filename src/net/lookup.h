#ifndef GAYBAR_NET_LOOKUP_H
#define GAYBAR_NET_LOOKUP_H
#include "address.h"
/* Blocking NSS/IDNA work: only the dedicated native resolver calls this in
 * production. No network lookup is performed by the reactor or a Wasm module.
 * Quota covers owned name and result/sort capacity, not NSS/libidn2 internals.
 * Success owns one allocation, with the complete framed reply in bytes[0..length).
 * Failure leaves out unchanged; gai_error distinguishes resolver diagnostics. */
struct gb_lookup_reply {
    uint8_t *bytes;
    size_t capacity;
    uint32_t length;
};
int gb_lookup(struct gb_bytes host, uint16_t port, size_t allocation_limit, uint32_t output_limit,
              struct gb_lookup_reply *out, int *gai_error);
void gb_lookup_destroy(struct gb_lookup_reply *reply);
#endif
