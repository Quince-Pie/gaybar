#include "address.h"
#include "worker/wire.h"
#include <errno.h>
#include <netinet/in.h>
#include <string.h>

int gb_ip_address_encode(uint8_t out[GB_IP_ADDRESS_BYTES], const struct sockaddr *address,
                         socklen_t length)
{
    if (!out || !address || length < sizeof(sa_family_t))
        return -EINVAL;
    uint8_t bytes[GB_IP_ADDRESS_BYTES] = {};
    sa_family_t family;
    memcpy(&family, address, sizeof(family));
    if (family == AF_INET && length == sizeof(struct sockaddr_in)) {
        struct sockaddr_in a;
        memcpy(&a, address, sizeof(a));
        bytes[0] = 4;
        memcpy(bytes + 2, &a.sin_port, 2);
        memcpy(bytes + 12, &a.sin_addr, 4);
    } else if (family == AF_INET6 && length == sizeof(struct sockaddr_in6)) {
        struct sockaddr_in6 a;
        memcpy(&a, address, sizeof(a));
        bytes[0] = 6;
        memcpy(bytes + 2, &a.sin6_port, 2);
        gb_put_u32(bytes + 4, a.sin6_scope_id);
        memcpy(bytes + 8, &a.sin6_flowinfo, 4);
        memcpy(bytes + 12, &a.sin6_addr, 16);
    } else
        return -EAFNOSUPPORT;
    memcpy(out, bytes, sizeof(bytes));
    return 0;
}
int gb_ip_address_decode(struct gb_bytes bytes, struct sockaddr_storage *address, socklen_t *length)
{
    if (!address || !length || !bytes.data || bytes.length != GB_IP_ADDRESS_BYTES)
        return -EINVAL;
    const uint8_t *p = bytes.data;
    if (p[1] || (p[0] != 4 && p[0] != 6))
        return -EPROTO;
    struct sockaddr_storage result = {};
    socklen_t size;
    if (p[0] == 4) {
        for (unsigned i = 4; i < GB_IP_ADDRESS_BYTES; ++i)
            if ((i < 12 || i >= 16) && p[i])
                return -EPROTO;
        struct sockaddr_in a = {.sin_family = AF_INET};
        memcpy(&a.sin_port, p + 2, 2);
        memcpy(&a.sin_addr, p + 12, 4);
        memcpy(&result, &a, sizeof(a));
        size = sizeof(a);
    } else {
        struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_scope_id = gb_get_u32(p + 4)};
        memcpy(&a.sin6_port, p + 2, 2);
        memcpy(&a.sin6_flowinfo, p + 8, 4);
        memcpy(&a.sin6_addr, p + 12, 16);
        memcpy(&result, &a, sizeof(a));
        size = sizeof(a);
    }
    *address = result;
    *length = size;
    return 0;
}
