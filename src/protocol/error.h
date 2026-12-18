#ifndef GAYBAR_PROTOCOL_ERROR_H
#define GAYBAR_PROTOCOL_ERROR_H

/* Wire errors use the current Linux asm-generic numbers on both supported host
 * architectures. WASI libc's errno numbers must never leak into this ABI. */
enum {
    GB_EPERM = 1,
    GB_ENOENT = 2,
    GB_EIO = 5,
    GB_EAGAIN = 11,
    GB_ENOMEM = 12,
    GB_EACCES = 13,
    GB_EBUSY = 16,
    GB_EINVAL = 22,
    GB_EMFILE = 24,
    GB_ENOSPC = 28,
    GB_EROFS = 30,
    GB_EPIPE = 32,
    GB_ERANGE = 34,
    GB_EPROTO = 71,
    GB_EOVERFLOW = 75,
    GB_EILSEQ = 84,
    GB_EMSGSIZE = 90,
    GB_ENOTSUP = 95,
    GB_ECONNRESET = 104,
    GB_ESHUTDOWN = 108,
    GB_ETIMEDOUT = 110,
    GB_ECONNREFUSED = 111,
    GB_EALREADY = 114,
    GB_EINPROGRESS = 115,
    GB_ESTALE = 116,
    GB_ECANCELED = 125
};
#endif
