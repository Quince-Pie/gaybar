#ifndef GAYBAR_SOURCE_CONTENT_H
#define GAYBAR_SOURCE_CONTENT_H

#include <stddef.h>
#include <stdint.h>

/* Identity of the encoded input. Raw bytes and fs-verity measurements occupy
 * separate domains. Callers can compare all 32 bytes within this version. */
struct gb_content_id {
    uint64_t size;
    unsigned char bytes[32];
};

/* Both operations accept a borrowed regular-file descriptor. The byte limit
 * is checked before reading or allocating, and includes empty files. A
 * concurrent length change fails with ESTALE. On error return negative errno
 * and leave the caller's identity untouched. */
void gb_content_memory(const void *encoded, size_t length, struct gb_content_id *out);
/* Query before reading source bytes. A positive return certifies their immutability and
 * supplies the identity; zero requests a digest of the actual private capture. */
int gb_content_certificate(int fd, uint64_t limit, struct gb_content_id *out);
int gb_content_identify(int fd, uint64_t limit, struct gb_content_id *out);

/* Return an owned read/seek descriptor containing exactly the bytes represented
 * by out. target_dirfd may be -1; a private writable directory on the source
 * filesystem enables its copy-on-write clone operation when supported. Large
 * captures also use an available file-backed temporary directory. Treat
 * the returned description as read-only. An fs-verity source can share its
 * seek position with the returned descriptor; callers retain sole access to
 * the input description while the decoder uses it. */
int gb_content_snapshot(int fd, int target_dirfd, uint64_t limit, struct gb_content_id *out);

#endif
