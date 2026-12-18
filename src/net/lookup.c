#include "lookup.h"
#include "protocol/utf8.h"
#include "worker/wire.h"
#include <errno.h>
#include <idn2.h>
#include <netdb.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The ordinal is private sorting scratch. Compact in place after stable
 * deduplication, so no second full address vector is alive during emission. */
struct candidate {
    uint8_t address[GB_IP_ADDRESS_BYTES];
    uint32_t ordinal;
};
static_assert(sizeof(struct candidate) == 32);
static int address_order(const void *left, const void *right)
{
    const struct candidate *a = left, *b = right;
    int order = memcmp(a->address, b->address, sizeof(a->address));
    return order ? order : (a->ordinal > b->ordinal) - (a->ordinal < b->ordinal);
}
static int source_order(const void *left, const void *right)
{
    const struct candidate *a = left, *b = right;
    return (a->ordinal > b->ordinal) - (a->ordinal < b->ordinal);
}
static int lookup_error(int error, int system_error)
{
    switch (error) {
    case EAI_SYSTEM:
        return system_error ? -system_error : -EIO;
    case EAI_AGAIN:
        return -EAGAIN;
    case EAI_MEMORY:
        return -ENOMEM;
    case EAI_NONAME:
        return -ENOENT;
    case EAI_FAMILY:
        return -EAFNOSUPPORT;
    case EAI_OVERFLOW:
        return -EOVERFLOW;
    case EAI_BADFLAGS:
    case EAI_SERVICE:
    case EAI_SOCKTYPE:
        return -EINVAL;
    default:
        return -EIO;
    }
}
int gb_lookup(struct gb_bytes host, uint16_t port, size_t budget, uint32_t output_limit,
              struct gb_lookup_reply *out, int *gai_error)
{
    if (!out || !gai_error || !host.data || !host.length || !port ||
        memchr(host.data, 0, host.length))
        return -EINVAL;
    *gai_error = 0;
    size_t name_bytes = (size_t)host.length + 1;
    if (name_bytes > budget || output_limit < GB_LOOKUP_HEADER + GB_IP_ADDRESS_BYTES)
        return -ENOSPC;
    char *name = malloc(name_bytes);
    if (!name)
        return -ENOMEM;
    memcpy(name, host.data, host.length);
    name[host.length] = 0;
    bool unicode = false;
    for (uint32_t i = 0; i < host.length; ++i)
        unicode |= host.data[i] >= 128;
    bool literal = memchr(host.data, ':', host.length) != nullptr;
    uint8_t *ascii = nullptr;
    int r = unicode && literal && gb_utf8_portable_prefix(host.data, host.length) != host.length
                ? -EILSEQ
                : 0;
    if (unicode && !literal) {
        int idn = idn2_lookup_u8((const uint8_t *)name, &ascii, IDN2_NONTRANSITIONAL);
        if (idn)
            r = idn == IDN2_MALLOC ? -ENOMEM : -EILSEQ;
        else {
            size_t converted = strlen((const char *)ascii) + 1;
            if (converted == 1)
                r = -EILSEQ;
            else if (converted > budget - name_bytes)
                r = -ENOSPC;
            else
                name_bytes += converted;
        }
    }
    /* Explicit hints avoid glibc's implicit AI_ADDRCONFIG/AI_V4MAPPED defaults.
     * ASCII NSS names and numeric IPv6 %zones retain system resolver semantics. */
    const struct addrinfo hints = {.ai_flags = AI_NUMERICSERV | (literal ? AI_NUMERICHOST : 0),
                                   .ai_family = AF_UNSPEC,
                                   .ai_socktype = SOCK_STREAM,
                                   .ai_protocol = IPPROTO_TCP};
    char service[6];
    (void)snprintf(service, sizeof(service), "%u", (unsigned)port);
    struct addrinfo *addresses = nullptr;
    if (!r) {
        int error = getaddrinfo(ascii ? (const char *)ascii : name, service, &hints, &addresses);
        int saved = errno;
        if (error) {
            *gai_error = error;
            r = lookup_error(error, saved);
        }
    }
    uint32_t count = 0;
    size_t capacity = GB_LOOKUP_HEADER;
    for (const struct addrinfo *a = addresses; !r && a; a = a->ai_next) {
        if (count == UINT32_MAX || ckd_add(&capacity, capacity, sizeof(struct candidate)))
            r = -EOVERFLOW;
        else if (capacity > budget - name_bytes)
            r = -ENOSPC;
        else
            ++count;
    }
    if (!r && !count)
        r = -ENOENT;
    uint8_t *bytes = !r ? malloc(capacity) : nullptr;
    if (!r && !bytes)
        r = -ENOMEM;
    struct candidate *items = bytes ? (void *)(bytes + GB_LOOKUP_HEADER) : nullptr;
    uint32_t i = 0;
    for (const struct addrinfo *a = addresses; !r && a; a = a->ai_next) {
        if (a->ai_socktype != SOCK_STREAM || a->ai_protocol != IPPROTO_TCP || !a->ai_addr ||
            a->ai_addrlen < sizeof(sa_family_t) || a->ai_family != a->ai_addr->sa_family)
            r = -EPROTO;
        else
            r = gb_ip_address_encode(items[i].address, a->ai_addr, a->ai_addrlen);
        if (!r) {
            if (items[i].address[2] != (uint8_t)(port >> 8) || items[i].address[3] != (uint8_t)port)
                r = -EPROTO;
            items[i].ordinal = i;
            ++i;
        }
    }
    if (!r) {
        qsort(items, count, sizeof(*items), address_order);
        uint32_t unique = 0;
        for (i = 0; i < count; ++i)
            if (!unique || memcmp(items[unique - 1].address, items[i].address, GB_IP_ADDRESS_BYTES))
                items[unique++] = items[i];
        qsort(items, unique, sizeof(*items), source_order);
        uint64_t length = GB_LOOKUP_HEADER + (uint64_t)unique * GB_IP_ADDRESS_BYTES;
        if (length > output_limit)
            r = -ENOSPC;
        else {
            for (i = 0; i < unique; ++i)
                memmove(bytes + GB_LOOKUP_HEADER + (size_t)i * GB_IP_ADDRESS_BYTES,
                        items[i].address, GB_IP_ADDRESS_BYTES);
            gb_put_u32(bytes, (uint32_t)length - 4);
            gb_put_u32(bytes + 4, 0);
            gb_put_u32(bytes + 8, 0);
            gb_put_u32(bytes + 12, unique);
            *out = (struct gb_lookup_reply){bytes, capacity, (uint32_t)length};
        }
    }
    if (r)
        free(bytes);
    if (addresses)
        freeaddrinfo(addresses);
    idn2_free(ascii);
    free(name);
    return r;
}
void gb_lookup_destroy(struct gb_lookup_reply *reply)
{
    if (reply) {
        if (reply->bytes)
            free_sized(reply->bytes, reply->capacity);
        *reply = (struct gb_lookup_reply){};
    }
}
