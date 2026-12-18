#ifndef GAYBAR_MODULE_BUS_WIRE_H
#define GAYBAR_MODULE_BUS_WIRE_H
#include "bus_transport.h"

struct gb_bus_span {
    uint32_t offset, length;
};
/* All spans refer to the transport's packet loan, including the original
 * signature spelling. No codec allocation or pointer survives preparation.
 * The body remains typed consumer work. present uses D-Bus header field bits. */
struct gb_bus_header {
    struct gb_bus_span path, interface, member, error, destination, sender, signature;
    uint32_t reply;
    uint16_t present, reserved;
};
static_assert(sizeof(struct gb_bus_header) == 64);
/* Requires a current packet loan produced by bus_transport_next. This extends
 * the fixed framing invariant to every header field, without repeating framing.
 * Failure leaves *out unchanged. Consume/disconnect invalidates all spans. */
int gb_bus_wire_header(const struct gb_bus_packet *packet, struct gb_bus_header *out);
#endif
