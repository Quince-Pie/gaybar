#ifndef GAYBAR_NET_ADDRESS_H
#define GAYBAR_NET_ADDRESS_H
#include "protocol/address.h"
#include "protocol/value.h"
#include <sys/socket.h>

/* Canonical wire address: family byte (4 or 6), zero byte, network-order
 * port[2], little-endian scope u32, flowinfo[4] in network order, address[16].
 * IPv4 occupies the first four address bytes; all inapplicable bytes are zero.
 * NSS preference order is preserved after stable duplicate removal. */
int gb_ip_address_encode(uint8_t out[GB_IP_ADDRESS_BYTES], const struct sockaddr *address,
                         socklen_t length);
int gb_ip_address_decode(struct gb_bytes bytes, struct sockaddr_storage *address,
                         socklen_t *length);
#endif
