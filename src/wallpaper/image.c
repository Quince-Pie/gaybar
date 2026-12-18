#include "wallpaper/image.h"
#include "media/decode.h"

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <lcms2.h>
#include <limits.h>
#include <math.h>
#include <png.h>
#include <sched.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <tiffio.h>
#include <unistd.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <zlib.h>

/* jpeglib.h requires stdio.h/stddef.h before inclusion. */
#include <jerror.h>
#include <jpeglib.h>

enum {
    TRANSFORM_SCALE = 64,
    MAX_KERNEL_POINTS = 65,
    IO_CHUNK = 65536,
    MAX_IMAGE_COORD = 10000000,
};

/* CC0 ICCv4 sRGB profile (480 bytes) with D50 PCS, Bradford chad, and parametric type-3 sRGB TRC.
 * Matches libvips's built-in "srgb" output profile bit-for-bit. */
static const uint8_t srgb_icm_bytes[480] = {
    0x00, 0x00, 0x01, 0xe0, 0x6c, 0x63, 0x6d, 0x73, 0x04, 0x20, 0x00, 0x00, 0x6d, 0x6e, 0x74, 0x72,
    0x52, 0x47, 0x42, 0x20, 0x58, 0x59, 0x5a, 0x20, 0x07, 0xe2, 0x00, 0x03, 0x00, 0x14, 0x00, 0x09,
    0x00, 0x0e, 0x00, 0x1d, 0x61, 0x63, 0x73, 0x70, 0x4d, 0x53, 0x46, 0x54, 0x00, 0x00, 0x00, 0x00,
    0x73, 0x61, 0x77, 0x73, 0x63, 0x74, 0x72, 0x6c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf6, 0xd6, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0xd3, 0x2d,
    0x68, 0x61, 0x6e, 0x64, 0x79, 0xe9, 0xbf, 0x56, 0x5a, 0x3e, 0x01, 0xb6, 0x83, 0x23, 0x85, 0x55,
    0x46, 0xf7, 0x4f, 0xaa, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x0a, 0x64, 0x65, 0x73, 0x63, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x00, 0x00, 0x24,
    0x63, 0x70, 0x72, 0x74, 0x00, 0x00, 0x01, 0x20, 0x00, 0x00, 0x00, 0x22, 0x77, 0x74, 0x70, 0x74,
    0x00, 0x00, 0x01, 0x44, 0x00, 0x00, 0x00, 0x14, 0x63, 0x68, 0x61, 0x64, 0x00, 0x00, 0x01, 0x58,
    0x00, 0x00, 0x00, 0x2c, 0x72, 0x58, 0x59, 0x5a, 0x00, 0x00, 0x01, 0x84, 0x00, 0x00, 0x00, 0x14,
    0x67, 0x58, 0x59, 0x5a, 0x00, 0x00, 0x01, 0x98, 0x00, 0x00, 0x00, 0x14, 0x62, 0x58, 0x59, 0x5a,
    0x00, 0x00, 0x01, 0xac, 0x00, 0x00, 0x00, 0x14, 0x72, 0x54, 0x52, 0x43, 0x00, 0x00, 0x01, 0xc0,
    0x00, 0x00, 0x00, 0x20, 0x67, 0x54, 0x52, 0x43, 0x00, 0x00, 0x01, 0xc0, 0x00, 0x00, 0x00, 0x20,
    0x62, 0x54, 0x52, 0x43, 0x00, 0x00, 0x01, 0xc0, 0x00, 0x00, 0x00, 0x20, 0x6d, 0x6c, 0x75, 0x63,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0c, 0x65, 0x6e, 0x55, 0x53,
    0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x73, 0x00, 0x52, 0x00, 0x47, 0x00, 0x42,
    0x6d, 0x6c, 0x75, 0x63, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0c,
    0x65, 0x6e, 0x55, 0x53, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x43, 0x00, 0x43,
    0x00, 0x30, 0x00, 0x00, 0x58, 0x59, 0x5a, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf6, 0xd6,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0xd3, 0x2d, 0x73, 0x66, 0x33, 0x32, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x0c, 0x3f, 0x00, 0x00, 0x05, 0xdd, 0xff, 0xff, 0xf3, 0x26, 0x00, 0x00, 0x07, 0x90,
    0x00, 0x00, 0xfd, 0x92, 0xff, 0xff, 0xfb, 0xa1, 0xff, 0xff, 0xfd, 0xa2, 0x00, 0x00, 0x03, 0xdc,
    0x00, 0x00, 0xc0, 0x71, 0x58, 0x59, 0x5a, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6f, 0xa0,
    0x00, 0x00, 0x38, 0xf2, 0x00, 0x00, 0x03, 0x8f, 0x58, 0x59, 0x5a, 0x20, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x62, 0x96, 0x00, 0x00, 0xb7, 0x89, 0x00, 0x00, 0x18, 0xda, 0x58, 0x59, 0x5a, 0x20,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0xa0, 0x00, 0x00, 0x0f, 0x85, 0x00, 0x00, 0xb6, 0xc4,
    0x70, 0x61, 0x72, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x66, 0x69,
    0x00, 0x00, 0xf2, 0xa7, 0x00, 0x00, 0x0d, 0x59, 0x00, 0x00, 0x13, 0xd0, 0x00, 0x00, 0x0a, 0x5b,
};

static _Atomic uint8_t g_tables_state = 0;
static float g_srgb_to_lin8[256];
static float g_srgb8_upper[256];
static uint8_t g_srgb8_base[4096];
static double g_bicubic_tab[TRANSFORM_SCALE + 1][4];
static int g_bicubic_tabi[TRANSFORM_SCALE + 1][4];

#define LAB_QUANT_ELEMENTS 100000

static inline float lab_cbrt_entry(int i)
{
    float y = (float)((double)i / (double)LAB_QUANT_ELEMENTS);
    return y < 0.008856f ? 7.787f * y + (16.0f / 116.0f) : cbrtf(y);
}

static inline float srgb_u16_to_linear_scalar(uint16_t v)
{
    double f = (double)v / 65535.0;
    return (float)(f <= 0.04045 ? f / 12.92 : pow((f + 0.055) / 1.055, 2.4));
}

static void silent_lcms_log([[maybe_unused]] cmsContext ctx, [[maybe_unused]] cmsUInt32Number code,
                            [[maybe_unused]] const char *text)
{
}

static void compute_catmull_coeffs(double c[static 4], double x)
{
    const double cr1 = 1.0 - x;
    const double cr2 = -0.5 * x;
    const double cr3 = cr1 * cr2;
    const double cone = cr1 * cr3;
    const double cfou = x * cr3;
    const double cr4 = cfou - cone;
    const double ctwo = cr1 - cone + cr4;
    const double cthr = x - cfou - cr4;
    c[0] = cone;
    c[1] = ctwo;
    c[2] = cthr;
    c[3] = cfou;
}

static inline float srgb_encode_scalar_init(float linear)
{
    if (!(linear > 0.0f))
        return 0.0f;
    if (linear >= 1.0f)
        return 1.0f;
    return linear <= 0.0031308f ? linear * 12.92f : 1.055f * powf(linear, 1.0f / 2.4f) - 0.055f;
}

static inline uint8_t srgb_quantize_u8_ref(float linear)
{
    float s = srgb_encode_scalar_init(linear) * 255.0f;
    int q = (int)rint((double)s);
    return (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
}

static void init_tables(void)
{
    TIFFSetErrorHandler(nullptr);
    TIFFSetWarningHandler(nullptr);
    cmsSetLogErrorHandler(silent_lcms_log);

    for (int i = 0; i < 256; ++i) {
        double f = (double)i / 255.0;
        g_srgb_to_lin8[i] = (float)(f <= 0.04045 ? f / 12.92 : pow((f + 0.055) / 1.055, 2.4));
    }
    /* Exact IEEE-754 bit-space thresholds for O(1) powf-free linear -> sRGB8 quantization. */
    for (int k = 0; k < 255; ++k) {
        uint32_t lo = 0u, hi = 0x3f800000u; /* [0.0f, 1.0f] in IEEE-754 binary32 */
        while (lo < hi) {
            uint32_t mid = lo + ((hi - lo + 1u) >> 1);
            float v = 0.0f;
            memcpy(&v, &mid, sizeof(v));
            if ((int)srgb_quantize_u8_ref(v) <= k)
                lo = mid;
            else
                hi = mid - 1u;
        }
        memcpy(&g_srgb8_upper[k], &lo, sizeof(float));
    }
    g_srgb8_upper[255] = INFINITY;
    for (uint32_t b = 0; b < 4096u; ++b)
        g_srgb8_base[b] = srgb_quantize_u8_ref((float)b * (1.0f / 4096.0f));

    for (int t = 0; t <= TRANSFORM_SCALE; ++t) {
        double x = (double)((float)t / (float)TRANSFORM_SCALE);
        compute_catmull_coeffs(g_bicubic_tab[t], x);
        for (int k = 0; k < 4; ++k)
            g_bicubic_tabi[t][k] = (int)(g_bicubic_tab[t][k] * 4096.0);
    }
}

static void ensure_tables_initialized(void)
{
    if (atomic_load_explicit(&g_tables_state, memory_order_acquire) == 2u)
        return;
    uint8_t expected = 0u;
    if (atomic_compare_exchange_strong_explicit(&g_tables_state, &expected, 1u,
                                                memory_order_acq_rel, memory_order_acquire)) {
        init_tables();
        atomic_store_explicit(&g_tables_state, 2u, memory_order_release);
        return;
    }
    while (atomic_load_explicit(&g_tables_state, memory_order_acquire) != 2u)
        sched_yield();
}

static inline uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
}

static inline uint32_t get_le32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

static inline uint64_t get_tiff64(const uint8_t *p, bool big_endian)
{
    if (big_endian)
        return ((uint64_t)get_be32(p) << 32) | get_be32(p + 4);
    return ((uint64_t)get_le32(p + 4) << 32) | get_le32(p);
}

static bool pread_exact(int fd, void *buf, size_t len, uint64_t off)
{
    if (off > (uint64_t)INT64_MAX || len > (uint64_t)INT64_MAX - off)
        return false;
    uint8_t *dst = buf;
    while (len > 0) {
        ssize_t n = pread(fd, dst, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        dst += (size_t)n;
        len -= (size_t)n;
        off += (uint64_t)n;
    }
    return true;
}

/* Parse EXIF TIFF payload (starting at "II\x2a\x00" or "MM\x00\x2a") for Orientation tag 0x0112. */
static int parse_exif_orientation(const uint8_t *tiff, size_t len)
{
    if (len < 14)
        return 1;
    bool be = false;
    if (tiff[0] == 'I' && tiff[1] == 'I' && tiff[2] == 42 && tiff[3] == 0)
        be = false;
    else if (tiff[0] == 'M' && tiff[1] == 'M' && tiff[2] == 0 && tiff[3] == 42)
        be = true;
    else
        return 1;
    uint32_t ifd_off = be ? get_be32(tiff + 4) : get_le32(tiff + 4);
    if (ifd_off < 8 || (size_t)ifd_off + 2 > len)
        return 1;
    uint16_t entries = be ? get_be16(tiff + ifd_off) : get_le16(tiff + ifd_off);
    size_t pos = (size_t)ifd_off + 2;
    for (uint16_t i = 0; i < entries; ++i, pos += 12) {
        if (pos + 12 > len)
            break;
        uint16_t tag = be ? get_be16(tiff + pos) : get_le16(tiff + pos);
        uint16_t type = be ? get_be16(tiff + pos + 2) : get_le16(tiff + pos + 2);
        uint32_t count = be ? get_be32(tiff + pos + 4) : get_le32(tiff + pos + 4);
        if (tag == 0x0112 && type == 3 && count >= 1) {
            uint16_t val = be ? get_be16(tiff + pos + 8) : get_le16(tiff + pos + 8);
            if (val >= 1 && val <= 8)
                return (int)val;
        }
    }
    return 1;
}

/* =========================================================================
 * 1. Zero-Warning Binary Header Probes (Prefix & FD)
 * ========================================================================= */

static bool valid_png_ihdr(const uint8_t *bytes, size_t available, uint64_t file_size)
{
    static const uint8_t sig[8] = {137, 'P', 'N', 'G', 13, 10, 26, 10};
    if (file_size < 45 || available < 33 || memcmp(bytes, sig, 8) != 0)
        return false;
    uint32_t ihdr_len = get_be32(bytes + 8);
    if (ihdr_len != 13 || memcmp(bytes + 12, "IHDR", 4) != 0)
        return false;
    uint32_t expected_crc = get_be32(bytes + 29);
    uLong actual_crc = crc32(0L, Z_NULL, 0);
    actual_crc = crc32(actual_crc, bytes + 12, 17);
    if ((uint32_t)actual_crc != expected_crc)
        return false;
    uint32_t w = get_be32(bytes + 16);
    uint32_t h = get_be32(bytes + 20);
    uint8_t depth = bytes[24];
    uint8_t ctype = bytes[25];
    uint8_t comp = bytes[26];
    uint8_t filt = bytes[27];
    uint8_t interlace = bytes[28];
    if (!w || !h || w > MAX_IMAGE_COORD || h > MAX_IMAGE_COORD || comp != 0 || filt != 0 ||
        interlace > 1)
        return false;
    switch (ctype) {
    case 0:
        return depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
    case 2:
    case 4:
    case 6:
        return depth == 8 || depth == 16;
    case 3:
        return depth == 1 || depth == 2 || depth == 4 || depth == 8;
    default:
        return false;
    }
}

static bool probe_png(const uint8_t *prefix, size_t available, uint64_t file_size, int fd,
                      bool *need_fd)
{
    if (!valid_png_ihdr(prefix, available, file_size))
        return false;
    uint64_t pos = 33;
    for (unsigned chunks = 0; chunks < 65536 && pos + 12 <= file_size; ++chunks) {
        uint8_t hdr[8];
        if (pos + 8 <= available) {
            memcpy(hdr, prefix + pos, 8);
        } else if (fd >= 0) {
            if (!pread_exact(fd, hdr, 8, pos))
                return false;
        } else {
            if (need_fd)
                *need_fd = true;
            return false;
        }
        uint32_t clen = get_be32(hdr);
        if (clen > 0x7fffffffU || pos + 12 + (uint64_t)clen > file_size)
            return false;
        for (int k = 0; k < 4; ++k)
            if (!isalpha(hdr[4 + k]))
                return false;
        if (memcmp(hdr + 4, "IDAT", 4) == 0 && clen > 0)
            return true;
        if (memcmp(hdr + 4, "IEND", 4) == 0)
            return false;
        pos += 12 + (uint64_t)clen;
    }
    return false;
}

static bool is_jpeg_sof(uint8_t m)
{
    return (m >= 0xC0 && m <= 0xCF) && m != 0xC4 && m != 0xC8 && m != 0xCC;
}

static bool probe_jpeg(const uint8_t *prefix, size_t available, uint64_t file_size, int fd,
                       bool *need_fd)
{
    if (file_size < 16 || available < 4 || prefix[0] != 0xFF || prefix[1] != 0xD8 ||
        prefix[2] != 0xFF)
        return false;
    uint64_t pos = 2;
    bool saw_sof = false;
    for (unsigned steps = 0; steps < 65536 && pos < file_size; ++steps) {
        uint8_t b = 0;
        if (pos < available)
            b = prefix[pos];
        else if (fd >= 0) {
            if (!pread_exact(fd, &b, 1, pos))
                return false;
        } else {
            if (need_fd)
                *need_fd = true;
            return false;
        }
        if (b != 0xFF)
            return false;
        while (b == 0xFF) {
            ++pos;
            if (pos >= file_size)
                return false;
            if (pos < available)
                b = prefix[pos];
            else if (fd >= 0) {
                if (!pread_exact(fd, &b, 1, pos))
                    return false;
            } else {
                if (need_fd)
                    *need_fd = true;
                return false;
            }
        }
        ++pos;
        if (b == 0x00 || b == 0xD9)
            return false;
        if (b == 0x01 || (b >= 0xD0 && b <= 0xD8))
            continue;
        uint8_t seg[9];
        size_t need = is_jpeg_sof(b) ? 8u : 2u;
        if (pos + need > file_size)
            return false;
        if (pos + need <= available) {
            memcpy(seg, prefix + pos, need);
        } else if (fd >= 0) {
            if (!pread_exact(fd, seg, need, pos))
                return false;
        } else {
            if (need_fd)
                *need_fd = true;
            return false;
        }
        uint16_t slen = get_be16(seg);
        if (slen < 2 || pos + slen > file_size)
            return false;
        if (is_jpeg_sof(b)) {
            uint8_t prec = seg[2];
            uint16_t h = get_be16(seg + 3);
            uint16_t w = get_be16(seg + 5);
            uint8_t comps = seg[7];
            if ((prec != 8 && prec != 12) || w == 0 || h == 0 ||
                (comps != 1 && comps != 3 && comps != 4) || slen != (uint16_t)(8 + 3 * comps))
                return false;
            saw_sof = true;
        } else if (b == 0xDA) {
            return saw_sof && pos + slen < file_size;
        }
        pos += slen;
    }
    return false;
}

static bool probe_webp(const uint8_t *prefix, size_t available, uint64_t file_size, int fd,
                       bool *need_fd)
{
    if (file_size < 20 || available < 12 || memcmp(prefix, "RIFF", 4) != 0 ||
        memcmp(prefix + 8, "WEBP", 4) != 0)
        return false;
    uint32_t riff_size = get_le32(prefix + 4);
    if ((uint64_t)riff_size + 8 > file_size)
        return false;
    WebPBitstreamFeatures feat = {};
    VP8StatusCode st = WebPGetFeatures(prefix, available, &feat);
    if (st == VP8_STATUS_OK)
        return feat.width > 0 && feat.height > 0 && feat.width <= MAX_IMAGE_COORD &&
               feat.height <= MAX_IMAGE_COORD;
    if (st == VP8_STATUS_NOT_ENOUGH_DATA && file_size > available) {
        if (fd < 0) {
            if (need_fd)
                *need_fd = true;
            return false;
        }
        uint8_t extra[4096];
        size_t n = file_size < sizeof(extra) ? (size_t)file_size : sizeof(extra);
        if (!pread_exact(fd, extra, n, 0))
            return false;
        return WebPGetFeatures(extra, n, &feat) == VP8_STATUS_OK && feat.width > 0 &&
               feat.height > 0;
    }
    return false;
}

static uint64_t tiff_tag_u64(uint16_t type, uint64_t count, const uint8_t *val, bool be,
                             bool bigtiff)
{
    if (count != 1)
        return 0;
    if (type == 3)
        return be ? get_be16(val) : get_le16(val);
    if (type == 4)
        return be ? get_be32(val) : get_le32(val);
    if (bigtiff && type == 16)
        return get_tiff64(val, be);
    return 0;
}

static bool probe_tiff(const uint8_t *prefix, size_t available, uint64_t file_size, int fd,
                       bool *need_fd)
{
    if (file_size < 16 || available < 8)
        return false;
    bool be = false, big = false;
    if (prefix[0] == 'I' && prefix[1] == 'I')
        be = false;
    else if (prefix[0] == 'M' && prefix[1] == 'M')
        be = true;
    else
        return false;
    uint16_t ver = be ? get_be16(prefix + 2) : get_le16(prefix + 2);
    if (ver == 42)
        big = false;
    else if (ver == 43)
        big = true;
    else
        return false;

    uint64_t ifd_off = 0;
    if (!big) {
        ifd_off = be ? get_be32(prefix + 4) : get_le32(prefix + 4);
    } else {
        if (available < 16 || file_size < 24)
            return false;
        uint16_t off_sz = be ? get_be16(prefix + 4) : get_le16(prefix + 4);
        uint16_t pad = be ? get_be16(prefix + 6) : get_le16(prefix + 6);
        if (off_sz != 8 || pad != 0)
            return false;
        ifd_off = get_tiff64(prefix + 8, be);
    }
    size_t cnt_sz = big ? 8u : 2u;
    size_t ent_sz = big ? 20u : 12u;
    if (ifd_off < (big ? 16u : 8u) || ifd_off + cnt_sz > file_size)
        return false;

    uint8_t cnt_buf[8];
    if (ifd_off + cnt_sz <= available)
        memcpy(cnt_buf, prefix + ifd_off, cnt_sz);
    else if (fd >= 0) {
        if (!pread_exact(fd, cnt_buf, cnt_sz, ifd_off))
            return false;
    } else {
        if (need_fd)
            *need_fd = true;
        return false;
    }
    uint64_t n_entries =
        big ? get_tiff64(cnt_buf, be) : (be ? get_be16(cnt_buf) : get_le16(cnt_buf));
    if (n_entries == 0 || n_entries > 4096 || ifd_off + cnt_sz + n_entries * ent_sz > file_size)
        return false;

    uint64_t w = 0, h = 0;
    uint64_t pos = ifd_off + cnt_sz;
    for (uint64_t i = 0; i < n_entries; ++i, pos += ent_sz) {
        uint8_t ent[20];
        if (pos + ent_sz <= available)
            memcpy(ent, prefix + pos, ent_sz);
        else if (fd >= 0) {
            if (!pread_exact(fd, ent, ent_sz, pos))
                return false;
        } else {
            if (need_fd)
                *need_fd = true;
            return false;
        }
        uint16_t tag = be ? get_be16(ent) : get_le16(ent);
        uint16_t type = be ? get_be16(ent + 2) : get_le16(ent + 2);
        uint64_t count =
            big ? get_tiff64(ent + 4, be) : (be ? get_be32(ent + 4) : get_le32(ent + 4));
        const uint8_t *val = ent + (big ? 12 : 8);
        if (tag == 256)
            w = tiff_tag_u64(type, count, val, be, big);
        else if (tag == 257)
            h = tiff_tag_u64(type, count, val, be, big);
    }
    return w > 0 && h > 0 && w <= MAX_IMAGE_COORD && h <= MAX_IMAGE_COORD;
}

static bool parse_pnm_header(const uint8_t *buf, size_t len, uint32_t *out_w, uint32_t *out_h,
                             uint32_t *out_maxval, uint32_t *out_bands, size_t *out_data_off)
{
    if (len < 7 || buf[0] != 'P' || (buf[1] != '5' && buf[1] != '6') || !isspace(buf[2]))
        return false;
    *out_bands = buf[1] == '6' ? 3u : 1u;
    size_t i = 2;
    uint32_t fields[3] = {};
    for (int f = 0; f < 3; ++f) {
        while (i < len) {
            if (isspace(buf[i])) {
                ++i;
            } else if (buf[i] == '#') {
                while (i < len && buf[i] != '\n' && buf[i] != '\r')
                    ++i;
            } else {
                break;
            }
        }
        if (i >= len || !isdigit(buf[i]))
            return false;
        uint64_t v = 0;
        while (i < len && isdigit(buf[i])) {
            v = v * 10u + (uint64_t)(buf[i] - '0');
            if (v > MAX_IMAGE_COORD)
                return false;
            ++i;
        }
        fields[f] = (uint32_t)v;
    }
    if (i >= len || !isspace(buf[i]))
        return false;
    ++i;
    if (!fields[0] || !fields[1] || !fields[2] || fields[2] > 65535u)
        return false;
    *out_w = fields[0];
    *out_h = fields[1];
    *out_maxval = fields[2];
    *out_data_off = i;
    return true;
}

static bool probe_pnm(const uint8_t *prefix, size_t available, uint64_t file_size)
{
    uint32_t w = 0, h = 0, maxval = 0, bands = 0;
    size_t off = 0;
    if (!parse_pnm_header(prefix, available, &w, &h, &maxval, &bands, &off))
        return false;
    uint64_t bps = maxval > 255u ? 2u : 1u;
    uint64_t pixels, bytes;
    if (ckd_mul(&pixels, (uint64_t)w, (uint64_t)h) ||
        ckd_mul(&bytes, pixels, (uint64_t)bands * bps))
        return false;
    return file_size >= (uint64_t)off + bytes;
}

static bool looks_like_svg_prefix(const uint8_t *prefix, size_t available)
{
    if (available >= 3 && prefix[0] == 0x1f && prefix[1] == 0x8b && prefix[2] == 0x08)
        return true;
    size_t i = 0;
    if (available >= 3 && prefix[0] == 0xEF && prefix[1] == 0xBB && prefix[2] == 0xBF)
        i = 3;
    while (i < available &&
           (prefix[i] == ' ' || prefix[i] == '\t' || prefix[i] == '\r' || prefix[i] == '\n'))
        ++i;
    return i < available && prefix[i] == '<';
}

static bool probe_svg(const uint8_t *prefix, size_t available, uint64_t file_size, int fd,
                      bool *need_fd)
{
    if (!looks_like_svg_prefix(prefix, available) || file_size > 32u * 1024u * 1024u)
        return false;
    double w = 0, h = 0;
    if ((uint64_t)available == file_size)
        return gb_media_svg_probe(prefix, available, &w, &h) == 0;
    if (fd < 0) {
        if (need_fd)
            *need_fd = true;
        return false;
    }
    void *map = mmap(nullptr, (size_t)file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED)
        return false;
    bool ok = gb_media_svg_probe(map, (size_t)file_size, &w, &h) == 0;
    munmap(map, (size_t)file_size);
    return ok;
}

bool gb_image_probe_prefix(const uint8_t *bytes, size_t available, uint64_t file_size,
                           bool *need_fd)
{
    if (need_fd)
        *need_fd = false;
    if (!bytes || !available || !file_size)
        return false;
    if (bytes[0] == 0xFF && available >= 2 && bytes[1] == 0xD8)
        return probe_jpeg(bytes, available, file_size, -1, need_fd);
    if (bytes[0] == 137 && available >= 8)
        return probe_png(bytes, available, file_size, -1, need_fd);
    if (bytes[0] == 'R' && available >= 12)
        return probe_webp(bytes, available, file_size, -1, need_fd);
    if ((bytes[0] == 'I' || bytes[0] == 'M') && available >= 8)
        return probe_tiff(bytes, available, file_size, -1, need_fd);
    if (bytes[0] == 'P' && available >= 7)
        return probe_pnm(bytes, available, file_size);
    if (looks_like_svg_prefix(bytes, available))
        return probe_svg(bytes, available, file_size, -1, need_fd);
    return false;
}

bool gb_image_probe_fd(int fd, uint64_t file_size)
{
    if (fd < 0 || !file_size)
        return false;
    uint8_t prefix[4096] = {};
    size_t n = file_size < sizeof(prefix) ? (size_t)file_size : sizeof(prefix);
    if (!pread_exact(fd, prefix, n, 0))
        return false;
    if (prefix[0] == 0xFF && n >= 2 && prefix[1] == 0xD8)
        return probe_jpeg(prefix, n, file_size, fd, nullptr);
    if (prefix[0] == 137 && n >= 8)
        return probe_png(prefix, n, file_size, fd, nullptr);
    if (prefix[0] == 'R' && n >= 12)
        return probe_webp(prefix, n, file_size, fd, nullptr);
    if ((prefix[0] == 'I' || prefix[0] == 'M') && n >= 8)
        return probe_tiff(prefix, n, file_size, fd, nullptr);
    if (prefix[0] == 'P' && n >= 7)
        return probe_pnm(prefix, n, file_size);
    if (looks_like_svg_prefix(prefix, n))
        return probe_svg(prefix, n, file_size, fd, nullptr);
    return false;
}

/* =========================================================================
 * 2. Scratch Arena (Single Anonymous mmap -> Zero Retained Heap Pages)
 * ========================================================================= */

struct arena {
    uint8_t *base;
    size_t size;
    size_t used;
};

static int arena_init(struct arena *a, size_t bytes, uint64_t budget)
{
    *a = (struct arena){};
    if (!bytes)
        return 0;
    size_t page = 4096;
    size_t aligned;
    if (ckd_add(&aligned, bytes, page - 1u))
        return -ENOMEM;
    aligned &= ~(page - 1u);
    if (budget && aligned > budget)
        return -ENOMEM;
    void *p = mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        return -ENOMEM;
    a->base = p;
    a->size = aligned;
    return 0;
}

static void arena_destroy(struct arena *a)
{
    if (a->base)
        munmap(a->base, a->size);
    *a = (struct arena){};
}

static void *arena_alloc(struct arena *a, size_t bytes)
{
    size_t aligned = (bytes + 63u) & ~(size_t)63u;
    if (aligned > a->size - a->used)
        return nullptr;
    void *p = a->base + a->used;
    a->used += aligned;
    return p;
}

/* =========================================================================
 * 3. Exact Linear-Light Resampler (Lanczos3 + Gap-2 Box + Catmull-Rom)
 * ========================================================================= */

static double sinc_val(double x)
{
    if (x == 0.0)
        return 1.0;
    double px = x * 3.14159265358979323846;
    return sin(px) / px;
}

static double lanczos3_val(double x)
{
    if (x >= -3.0 && x <= 3.0)
        return sinc_val(x) * sinc_val(x / 3.0);
    return 0.0;
}

struct reduce_axis {
    bool active;
    uint32_t in_size;
    uint32_t box_shrink;
    uint32_t post_box_size;
    uint32_t out_size;
    int n_point;
    int pad_before;
    double residual;
    double offset;
    double matrixf[TRANSFORM_SCALE + 1][MAX_KERNEL_POINTS];
};

static int reduce_axis_init(struct reduce_axis *ax, uint32_t in_size, double scale)
{
    *ax = (struct reduce_axis){
        .in_size = in_size, .box_shrink = 1, .post_box_size = in_size, .out_size = in_size};
    if (!(scale < 1.0))
        return 0;
    double shrink = 1.0 / scale;
    uint32_t out_sz = (uint32_t)round((double)in_size / shrink);
    if (out_sz < 1u)
        out_sz = 1u;
    double extra = (double)out_sz * shrink - (double)in_size;
    double residual = shrink;
    int int_shrink = (int)floor((double)in_size / (double)out_sz / 2.0);
    if (int_shrink < 1)
        int_shrink = 1;
    uint32_t post_box = in_size;
    if (int_shrink > 1) {
        ax->box_shrink = (uint32_t)int_shrink;
        post_box = (in_size + (uint32_t)int_shrink - 1u) / (uint32_t)int_shrink;
        residual /= (double)int_shrink;
        extra /= (double)int_shrink;
    }
    ax->post_box_size = post_box;
    ax->out_size = out_sz;
    if (residual == 1.0) {
        ax->out_size = post_box;
        return 0;
    }
    int n_point = 2 * (int)rint(3.0 * residual) + 1;
    if (n_point < 1 || n_point > MAX_KERNEL_POINTS)
        return -ERANGE;
    ax->active = true;
    ax->n_point = n_point;
    ax->pad_before = (int)ceil((double)n_point / 2.0) - 1;
    ax->residual = residual;
    ax->offset = (1.0 + extra) / 2.0 - 1.0;

    for (int t = 0; t <= TRANSFORM_SCALE; ++t) {
        double x = (double)((float)t / (float)TRANSFORM_SCALE);
        double half = x + (double)n_point / 2.0 - 1.0;
        double sum = 0.0;
        for (int i = 0; i < n_point; ++i) {
            double xp = ((double)i - half) / residual;
            double v = lanczos3_val(xp);
            ax->matrixf[t][i] = v;
            sum += v;
        }
        for (int i = 0; i < n_point; ++i)
            ax->matrixf[t][i] /= sum;
    }
    return 0;
}

struct upsample_axis {
    bool active;
    uint32_t in_size;
    uint32_t out_size;
    double step;
};

static void upsample_axis_init(struct upsample_axis *up, uint32_t in_size, double scale)
{
    *up = (struct upsample_axis){.in_size = in_size, .out_size = in_size, .step = 1.0};
    if (scale > 1.0) {
        uint32_t out_sz = (uint32_t)round((double)in_size * scale);
        if (out_sz < 1u)
            out_sz = 1u;
        up->active = !(scale == 1.0 && out_sz == in_size);
        up->out_size = out_sz;
        up->step = 1.0 / scale;
    }
}

/* =========================================================================
 * 4. Smartcrop: Exact Shannon Entropy & 32x32 XYZ/Lab Attention
 * ========================================================================= */

static double entropy_slice_score(const uint8_t *rgb, uint32_t stride, uint32_t left, uint32_t top,
                                  uint32_t width, uint32_t height)
{
    uint32_t bhist[3][256] = {};
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *p = rgb + (size_t)(top + y) * stride + (size_t)left * 3u;
        for (uint32_t x = 0; x < width; ++x) {
            bhist[0][p[3 * x + 0]]++;
            bhist[1][p[3 * x + 1]]++;
            bhist[2][p[3 * x + 2]]++;
        }
    }
    double total = 3.0 * (double)width * (double)height;
    if (total <= 0.0)
        return 0.0;
    double inv_ln2 = 1.0 / log(2.0);
    double sum = 0.0;
    for (int c = 0; c < 3; ++c) {
        for (int i = 0; i < 256; ++i) {
            if (bhist[c][i]) {
                double p = (double)bhist[c][i] / total;
                sum += p * log(p) * inv_ln2;
            }
        }
    }
    return -sum;
}

static void smartcrop_entropy(const uint8_t *rgb, uint32_t in_w, uint32_t in_h, uint32_t target_w,
                              uint32_t target_h, uint32_t *out_left, uint32_t *out_top)
{
    uint32_t left = 0, top = 0, width = in_w, height = in_h;
    uint32_t stride = in_w * 3u;
    uint32_t sw_step = (uint32_t)ceil((double)(width - target_w) / 8.0);
    uint32_t sh_step = (uint32_t)ceil((double)(height - target_h) / 8.0);
    uint32_t max_slice = sw_step > sh_step ? sw_step : sh_step;
    if (max_slice < 1u)
        max_slice = 1u;

    while (width > target_w || height > target_h) {
        uint32_t slice_w = width - target_w < max_slice ? width - target_w : max_slice;
        uint32_t slice_h = height - target_h < max_slice ? height - target_h : max_slice;
        if (slice_w > 0) {
            double ls = entropy_slice_score(rgb, stride, left, top, slice_w, height);
            double rs =
                entropy_slice_score(rgb, stride, left + width - slice_w, top, slice_w, height);
            width -= slice_w;
            if (ls < rs)
                left += slice_w;
        }
        if (slice_h > 0) {
            double ts = entropy_slice_score(rgb, stride, left, top, width, slice_h);
            double bs =
                entropy_slice_score(rgb, stride, left, top + height - slice_h, width, slice_h);
            height -= slice_h;
            if (ts < bs)
                top += slice_h;
        }
    }
    *out_left = left;
    *out_top = top;
}

static inline int clamp_i32(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Resize 8-bit 3-band sRGB `in_w x in_h` to `32 x 32` matching vips_resize(UCHAR) in
 * smartcrop_attention. */
static void resize_uchar_to_32x32(const uint8_t *rgb, uint32_t in_w, uint32_t in_h,
                                  uint8_t out32[static 32 * 32 * 3])
{
    double hscale = 32.0 / (double)in_w;
    double vscale = 32.0 / (double)in_h;
    if (hscale < 1.0 / (double)in_w)
        hscale = 1.0 / (double)in_w;
    if (vscale < 1.0 / (double)in_h)
        vscale = 1.0 / (double)in_h;

    struct reduce_axis rv = {}, rh = {};
    struct upsample_axis uv = {}, uh = {};
    (void)reduce_axis_init(&rv, in_h, vscale);
    (void)reduce_axis_init(&rh, in_w, hscale);

    uint32_t cur_w = in_w, cur_h = in_h;
    uint32_t max_w = in_w > 64u ? in_w : 64u;
    uint32_t max_h = 64u;
    if (vscale < 1.0) {
        if (rv.box_shrink > 1u && rv.post_box_size > max_h)
            max_h = rv.post_box_size;
        if (rv.out_size > max_h)
            max_h = rv.out_size;
    } else if (in_h > max_h) {
        max_h = in_h;
    }
    size_t half_bytes = (size_t)max_w * (size_t)max_h * 3u;
    size_t map_bytes = half_bytes * 2u;
    uint8_t *slab =
        mmap(nullptr, map_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slab == MAP_FAILED) {
        memset(out32, 0, 32 * 32 * 3);
        return;
    }
    uint8_t *buf_a = slab;
    uint8_t *buf_b = slab + half_bytes;
    const uint8_t *src = rgb;

    /* 1. Optional vertical box shrink + Lanczos3 (fixed-point 4.12 / UCHAR) */
    if (vscale < 1.0) {
        if (rv.box_shrink > 1) {
            uint32_t out_h = rv.post_box_size;
            uint32_t bs = rv.box_shrink;
            uint32_t amend = bs / 2u;
            for (uint32_t y = 0; y < out_h; ++y) {
                uint8_t *q = buf_a + (size_t)y * cur_w * 3u;
                for (uint32_t x = 0; x < cur_w * 3u; ++x) {
                    uint32_t sum = amend;
                    for (uint32_t k = 0; k < bs; ++k) {
                        uint32_t sy = y * bs + k;
                        if (sy >= cur_h)
                            sy = cur_h - 1u;
                        sum += src[(size_t)sy * cur_w * 3u + x];
                    }
                    q[x] = (uint8_t)(sum / bs);
                }
            }
            src = buf_a;
            cur_h = out_h;
        }
        if (rv.active) {
            uint8_t *dst = (src == buf_a) ? buf_b : buf_a;
            double Y = 0.5 * rv.residual - 0.5 - rv.offset;
            for (uint32_t y = 0; y < rv.out_size; ++y, Y += rv.residual) {
                int iy = (int)Y;
                int sy_idx = (int)(Y * TRANSFORM_SCALE * 2);
                int ty = ((sy_idx & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
                short cys[MAX_KERNEL_POINTS];
                for (int k = 0; k < rv.n_point; ++k)
                    cys[k] = (short)(rv.matrixf[ty][k] * 4096.0);
                uint8_t *q = dst + (size_t)y * cur_w * 3u;
                for (uint32_t x = 0; x < cur_w * 3u; ++x) {
                    int sum = 0;
                    for (int k = 0; k < rv.n_point; ++k) {
                        int r_y = clamp_i32(iy + k - rv.pad_before, 0, (int)cur_h - 1);
                        sum += (int)src[(size_t)r_y * cur_w * 3u + x] * (int)cys[k];
                    }
                    sum = (sum + 2048) >> 12;
                    q[x] = (uint8_t)clamp_i32(sum, 0, 255);
                }
            }
            src = dst;
            cur_h = rv.out_size;
        }
    }

    /* 2. Optional horizontal box shrink + Lanczos3 */
    if (hscale < 1.0) {
        if (rh.box_shrink > 1) {
            uint8_t *dst = (src == buf_a) ? buf_b : buf_a;
            uint32_t out_w = rh.post_box_size;
            uint32_t bs = rh.box_shrink;
            uint32_t amend = bs / 2u;
            for (uint32_t y = 0; y < cur_h; ++y) {
                const uint8_t *p = src + (size_t)y * cur_w * 3u;
                uint8_t *q = dst + (size_t)y * out_w * 3u;
                for (uint32_t x = 0; x < out_w; ++x) {
                    for (uint32_t b = 0; b < 3; ++b) {
                        uint32_t sum = amend;
                        for (uint32_t k = 0; k < bs; ++k) {
                            uint32_t sx = x * bs + k;
                            if (sx >= cur_w)
                                sx = cur_w - 1u;
                            sum += p[sx * 3u + b];
                        }
                        q[x * 3u + b] = (uint8_t)(sum / bs);
                    }
                }
            }
            src = dst;
            cur_w = out_w;
        }
        if (rh.active) {
            uint8_t *dst = (src == buf_a) ? buf_b : buf_a;
            for (uint32_t y = 0; y < cur_h; ++y) {
                const uint8_t *p = src + (size_t)y * cur_w * 3u;
                uint8_t *q = dst + (size_t)y * rh.out_size * 3u;
                double X = 0.5 * rh.residual - 0.5 - rh.offset;
                for (uint32_t x = 0; x < rh.out_size; ++x, X += rh.residual) {
                    int ix = (int)X;
                    int sx_idx = (int)(X * TRANSFORM_SCALE * 2);
                    int tx = ((sx_idx & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
                    for (int b = 0; b < 3; ++b) {
                        int sum = 0;
                        for (int k = 0; k < rh.n_point; ++k) {
                            int r_x = clamp_i32(ix + k - rh.pad_before, 0, (int)cur_w - 1);
                            short c = (short)(rh.matrixf[tx][k] * 4096.0);
                            sum += (int)p[r_x * 3 + b] * (int)c;
                        }
                        sum = (sum + 2048) >> 12;
                        q[x * 3u + (uint32_t)b] = (uint8_t)clamp_i32(sum, 0, 255);
                    }
                }
            }
            src = dst;
            cur_w = rh.out_size;
        }
    }

    /* 3. Optional upsampling via Catmull-Rom bicubic (4.12 fixed-point) */
    upsample_axis_init(&uh, cur_w, hscale > 1.0 ? hscale : 1.0);
    upsample_axis_init(&uv, cur_h, vscale > 1.0 ? vscale : 1.0);
    if (uh.active || uv.active) {
        uint8_t *dst = (src == buf_a) ? buf_b : buf_a;
        uint32_t ow = uh.active ? uh.out_size : cur_w;
        uint32_t oh = uv.active ? uv.out_size : cur_h;
        double ddx = uh.active ? uh.step : 1.0;
        double ddy = uv.active ? uv.step : 1.0;
        double iy0 = uv.active ? 1.5 : 2.0;
        double ix0 = uh.active ? 1.5 : 2.0;
        for (uint32_t y = 0; y < oh; ++y) {
            double iy = iy0 + (double)y * ddy;
            int iyi = (int)iy;
            int ty = (((int)(iy * TRANSFORM_SCALE * 2) & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
            const int *cy = g_bicubic_tabi[ty];
            for (uint32_t x = 0; x < ow; ++x) {
                double ix = ix0 + (double)x * ddx;
                int ixi = (int)ix;
                int tx = (((int)(ix * TRANSFORM_SCALE * 2) & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
                const int *cx = g_bicubic_tabi[tx];
                for (int b = 0; b < 3; ++b) {
                    int rows[4];
                    for (int ky = 0; ky < 4; ++ky) {
                        int sy = clamp_i32(iyi - 1 + ky - 2, 0, (int)cur_h - 1);
                        int rsum = 0;
                        for (int kx = 0; kx < 4; ++kx) {
                            int sx = clamp_i32(ixi - 1 + kx - 2, 0, (int)cur_w - 1);
                            rsum += cx[kx] *
                                    (int)src[((size_t)sy * cur_w + (size_t)sx) * 3u + (size_t)b];
                        }
                        rows[ky] = (rsum + 2048) >> 12;
                    }
                    int iv = (cy[0] * rows[0] + cy[1] * rows[1] + cy[2] * rows[2] +
                              cy[3] * rows[3] + 2048) >>
                             12;
                    dst[(y * ow + x) * 3u + (uint32_t)b] = (uint8_t)clamp_i32(iv, 0, 255);
                }
            }
        }
        src = dst;
        cur_w = ow;
        cur_h = oh;
    }

    for (uint32_t y = 0; y < 32; ++y) {
        uint32_t sy = y < cur_h ? y : cur_h - 1u;
        for (uint32_t x = 0; x < 32; ++x) {
            uint32_t sx = x < cur_w ? x : cur_w - 1u;
            memcpy(out32 + (y * 32u + x) * 3u, src + ((size_t)sy * cur_w + sx) * 3u, 3u);
        }
    }
    munmap(slab, map_bytes);
}

static void smartcrop_attention(const uint8_t *rgb, uint32_t in_w, uint32_t in_h, uint32_t target_w,
                                uint32_t target_h, uint32_t *out_left, uint32_t *out_top)
{
    double hscale = 32.0 / (double)in_w;
    double vscale = 32.0 / (double)in_h;
    double sigma = hypot((double)target_w * hscale, (double)target_h * vscale) / 10.0;
    if (sigma < 1.0)
        sigma = 1.0;

    uint8_t srgb32[32 * 32 * 3];
    resize_uchar_to_32x32(rgb, in_w, in_h, srgb32);

    float xyz[32 * 32 * 3];
    for (int i = 0; i < 32 * 32; ++i) {
        float r = g_srgb_to_lin8[srgb32[3 * i + 0]];
        float g = g_srgb_to_lin8[srgb32[3 * i + 1]];
        float b = g_srgb_to_lin8[srgb32[3 * i + 2]];
        xyz[3 * i + 0] = 100.0f * (0.4124f * r + 0.3576f * g + 0.1805f * b);
        xyz[3 * i + 1] = 100.0f * (0.2126f * r + 0.7152f * g + 0.0722f * b);
        xyz[3 * i + 2] = 100.0f * (0.0193f * r + 0.1192f * g + 0.9505f * b);
    }

    float score[32 * 32];
    const float d65_x0 = 95.047f, d65_y0 = 100.0f;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            int idx = y * 32 + x;
            float X = xyz[3 * idx + 0], Y = xyz[3 * idx + 1], Z = xyz[3 * idx + 2];

            /* 1. Laplacian edge map on Y */
            float y_up = xyz[3 * (clamp_i32(y - 1, 0, 31) * 32 + x) + 1];
            float y_dn = xyz[3 * (clamp_i32(y + 1, 0, 31) * 32 + x) + 1];
            float y_lt = xyz[3 * (y * 32 + clamp_i32(x - 1, 0, 31)) + 1];
            float y_rt = xyz[3 * (y * 32 + clamp_i32(x + 1, 0, 31)) + 1];
            float edge = fabsf(5.0f * (4.0f * Y - y_up - y_dn - y_lt - y_rt));

            /* 2. Skin-tone & Lab a* maps gated by Y > 5.0 */
            float skin = 0.0f, sat = 0.0f;
            if (Y > 5.0f) {
                double mag = sqrt((double)X * X + (double)Y * Y + (double)Z * Z);
                double ux = mag > 0.0 ? (double)X / mag : 0.0;
                double uy = mag > 0.0 ? (double)Y / mag : 0.0;
                double uz = mag > 0.0 ? (double)Z / mag : 0.0;
                double dx = ux - 0.78, dy = uy - 0.57, dz = uz - 0.44;
                double dist = sqrt(dx * dx + dy * dy + dz * dz);
                skin = (float)(-100.0 * dist + 100.0);

                float nX = (float)LAB_QUANT_ELEMENTS * X / d65_x0;
                float nY = (float)LAB_QUANT_ELEMENTS * Y / d65_y0;
                int ix = clamp_i32((int)nX, 0, LAB_QUANT_ELEMENTS - 2);
                int iy = clamp_i32((int)nY, 0, LAB_QUANT_ELEMENTS - 2);
                float cbx0 = lab_cbrt_entry(ix), cbx1 = lab_cbrt_entry(ix + 1);
                float cby0 = lab_cbrt_entry(iy), cby1 = lab_cbrt_entry(iy + 1);
                float cbx = cbx0 + (nX - (float)ix) * (cbx1 - cbx0);
                float cby = cby0 + (nY - (float)iy) * (cby1 - cby0);
                sat = 500.0f * (cbx - cby);
            }
            score[idx] = edge + skin + sat;
        }
    }

    /* Separable integer Gaussian blur matching vips_gaussmat(sigma, 0.2, INTEGER) + vips_convsep */
    double sig2 = 2.0 * sigma * sigma;
    int max_r = clamp_i32((int)(8.0 * sigma), 0, 64);
    int r = 0;
    for (r = 0; r < max_r; ++r) {
        if (exp(-((double)(r * r)) / sig2) < 0.2)
            break;
    }
    int half_w = r > 1 ? r - 1 : 0;
    int kw = 2 * half_w + 1;
    double mask[129];
    double msum = 0.0;
    for (int i = 0; i < kw; ++i) {
        int xo = i - half_w;
        double v = rint(20.0 * exp(-((double)(xo * xo)) / sig2));
        mask[i] = v;
        msum += v;
    }
    if (msum == 0.0)
        msum = 1.0;

    float tmp[32 * 32];
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            double s = 0.0;
            for (int k = 0; k < kw; ++k) {
                int sx = clamp_i32(x + k - half_w, 0, 31);
                s += (double)score[y * 32 + sx] * mask[k];
            }
            tmp[y * 32 + x] = (float)(s / msum);
        }
    }

    double best = -DBL_MAX;
    int max_x = 0, max_y = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            double s = 0.0;
            for (int k = 0; k < kw; ++k) {
                int sy = clamp_i32(y + k - half_w, 0, 31);
                s += (double)tmp[sy * 32 + x] * mask[k];
            }
            double val = s / msum;
            if (val > best) {
                best = val;
                max_x = x;
                max_y = y;
            }
        }
    }

    int att_x = (int)((double)max_x / hscale);
    int att_y = (int)((double)max_y / vscale);
    *out_left = (uint32_t)clamp_i32(att_x - (int)(target_w / 2u), 0, (int)(in_w - target_w));
    *out_top = (uint32_t)clamp_i32(att_y - (int)(target_h / 2u), 0, (int)(in_h - target_h));
}

/* =========================================================================
 * 5. Streaming Scanline Pipeline State
 * ========================================================================= */

enum color_space_mode : uint8_t {
    SPACE_SCRGB3 = 0,   /* Linear sRGB [0,1], 3 bands -> scRGB2XYZ -> Bradford -> sRGB.icm */
    SPACE_PCS_XYZ3 = 1, /* D65 XYZ [0,100], 3 bands -> Bradford -> sRGB.icm */
    SPACE_PREMUL4 = 2,  /* Premultiplied linear sRGB [0,1], 4 bands -> unpremul sRGB -> BGRA8 */
};

struct stream_pipeline {
    uint32_t src_w, src_h;
    uint32_t bands;
    enum color_space_mode space;
    enum gb_image_output_format out_format;
    int orientation;

    /* Vertical & horizontal resampling parameters */
    struct reduce_axis rv, rh;
    struct upsample_axis uv, uh;
    uint32_t resized_w, resized_h;

    /* Ring buffers in `arena` */
    double *vbox_acc; /* src_w * bands, if rv.box_shrink > 1 */
    uint32_t vbox_fill;
    uint32_t post_vbox_emitted;

    float *vring; /* vring_slots * src_w * bands */
    uint32_t vring_slots;
    uint32_t next_v_out;

    float *h_box_row; /* rh.post_box_size * bands, if rh.box_shrink > 1 */
    float *h_out_row; /* rh.out_size * bands */

    /* Vertical upsampling 4-row ring buffer (if uv.active) */
    float *uring[4];
    uint32_t uring_loaded;
    uint32_t next_u_out;
    float *u_out_row; /* resized_w * bands */

    /* ICC transforms */
    cmsHPROFILE in_prof;
    cmsHPROFILE xyz_prof;
    cmsHPROFILE srgb_prof;
    cmsHTRANSFORM icc_in_xform;
    cmsHTRANSFORM icc_out_xform;
    uint16_t *icc_xyz16_row;
    float *xyz50_row;
    uint8_t *rgb8_row;
    float *lin_rows[2];

    /* Output sink: either direct into final `dst` or into `stage_buf` (for transpose / smartcrop)
     */
    bool use_stage;
    uint8_t *stage_buf; /* resized_w * resized_h * stage_bpp */
    uint32_t stage_bpp;
    uint8_t *final_dst;
    uint32_t final_w, final_h;
    uint32_t crop_left, crop_top;
    uint32_t embed_x, embed_y;
    enum gb_image_fit fit;
    enum gb_image_crop crop;
};

static inline float srgb_encode_scalar(float linear)
{
    if (!(linear > 0.0f))
        return 0.0f;
    if (linear >= 1.0f)
        return 1.0f;
    return linear <= 0.0031308f ? linear * 12.92f : 1.055f * powf(linear, 1.0f / 2.4f) - 0.055f;
}

static inline uint8_t srgb_encode_u8_exact(float linear)
{
    if (!(linear > 0.0f))
        return 0u;
    if (linear >= 1.0f)
        return 255u;
    uint32_t bin = (uint32_t)(linear * 4096.0f);
    uint8_t k = g_srgb8_base[bin];
    return (uint8_t)(k + (linear > g_srgb8_upper[k] ? 1u : 0u));
}

static inline bool output_row_cropped_out(const struct stream_pipeline *p, uint32_t y_resized)
{
    if (p->use_stage)
        return false;
    uint32_t oy =
        (p->orientation == 3 || p->orientation == 4) ? (p->resized_h - 1u - y_resized) : y_resized;
    if (p->fit == GB_IMAGE_FIT)
        return oy + p->embed_y >= p->final_h;
    return oy < p->crop_top || oy >= p->crop_top + p->final_h;
}

static void emit_final_row(struct stream_pipeline *p, uint32_t y_resized, const float *row)
{
    if (output_row_cropped_out(p, y_resized))
        return;
    const uint32_t w = p->resized_w;
    if (p->out_format == GB_IMAGE_OUT_OPAQUE_RGBA8) {
        /* Convert SPACE_SCRGB3 or SPACE_PCS_XYZ3 -> D50 XYZ -> sRGB.icm RGB8 */
        float *restrict xyz50 = p->xyz50_row;
        if (p->space == SPACE_SCRGB3) {
            for (uint32_t x = 0; x < w; ++x) {
                double r = row[3 * x + 0], g = row[3 * x + 1], b = row[3 * x + 2];
                double x65 = 0.4124 * r + 0.3576 * g + 0.1805 * b;
                double y65 = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                double z65 = 0.0193 * r + 0.1192 * g + 0.9505 * b;
                xyz50[3 * x + 0] = (float)(1.047886 * x65 + 0.022919 * y65 - 0.050216 * z65);
                xyz50[3 * x + 1] = (float)(0.029582 * x65 + 0.990484 * y65 - 0.017079 * z65);
                xyz50[3 * x + 2] = (float)(-0.009252 * x65 + 0.015073 * y65 + 0.751678 * z65);
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                double x65 = (double)row[3 * x + 0] * 0.01;
                double y65 = (double)row[3 * x + 1] * 0.01;
                double z65 = (double)row[3 * x + 2] * 0.01;
                xyz50[3 * x + 0] = (float)(1.047886 * x65 + 0.022919 * y65 - 0.050216 * z65);
                xyz50[3 * x + 1] = (float)(0.029582 * x65 + 0.990484 * y65 - 0.017079 * z65);
                xyz50[3 * x + 2] = (float)(-0.009252 * x65 + 0.015073 * y65 + 0.751678 * z65);
            }
        }
        cmsDoTransform(p->icc_out_xform, xyz50, p->rgb8_row, w);

        if (p->use_stage) {
            memcpy(p->stage_buf + (size_t)y_resized * w * 3u, p->rgb8_row, (size_t)w * 3u);
            return;
        }
        /* Orientation 1..4 (no axis swap) and fixed crop/fit/stretch: write directly to final_dst!
         */
        uint32_t oy = (p->orientation == 3 || p->orientation == 4) ? (p->resized_h - 1u - y_resized)
                                                                   : y_resized;
        bool flip_x = (p->orientation == 2 || p->orientation == 3);
        if (p->fit == GB_IMAGE_FIT) {
            uint32_t dy = oy + p->embed_y;
            if (dy >= p->final_h)
                return;
            uint8_t *restrict dst = p->final_dst + ((size_t)dy * p->final_w + p->embed_x) * 4u;
            const uint8_t *restrict src = p->rgb8_row;
            for (uint32_t x = 0; x < w && p->embed_x + x < p->final_w; ++x) {
                uint32_t sx = flip_x ? (w - 1u - x) : x;
                dst[4 * x + 0] = src[3 * sx + 0];
                dst[4 * x + 1] = src[3 * sx + 1];
                dst[4 * x + 2] = src[3 * sx + 2];
                dst[4 * x + 3] = 255u;
            }
        } else {
            if (oy < p->crop_top || oy >= p->crop_top + p->final_h)
                return;
            uint32_t dy = oy - p->crop_top;
            uint8_t *restrict dst = p->final_dst + (size_t)dy * p->final_w * 4u;
            const uint8_t *restrict src = p->rgb8_row;
            for (uint32_t x = 0; x < p->final_w; ++x) {
                uint32_t cx = p->crop_left + x;
                if (cx >= w)
                    cx = w - 1u;
                uint32_t sx = flip_x ? (w - 1u - cx) : cx;
                dst[4 * x + 0] = src[3 * sx + 0];
                dst[4 * x + 1] = src[3 * sx + 1];
                dst[4 * x + 2] = src[3 * sx + 2];
                dst[4 * x + 3] = 255u;
            }
        }
    } else {
        /* GB_IMAGE_OUT_PREMUL_BGRA8 */
        uint8_t *restrict bgra = p->rgb8_row;
        for (uint32_t x = 0; x < w; ++x) {
            float a = row[4 * x + 3];
            if (a >= 1.0f) {
                bgra[4 * x + 0] = srgb_encode_u8_exact(row[4 * x + 2]);
                bgra[4 * x + 1] = srgb_encode_u8_exact(row[4 * x + 1]);
                bgra[4 * x + 2] = srgb_encode_u8_exact(row[4 * x + 0]);
                bgra[4 * x + 3] = 255u;
                continue;
            }
            if (!(a > 0.0f)) {
                bgra[4 * x + 0] = bgra[4 * x + 1] = bgra[4 * x + 2] = bgra[4 * x + 3] = 0;
                continue;
            }
            float r = srgb_encode_scalar(row[4 * x + 0] / a);
            float g = srgb_encode_scalar(row[4 * x + 1] / a);
            float b = srgb_encode_scalar(row[4 * x + 2] / a);
            bgra[4 * x + 0] = (uint8_t)clamp_i32((int)rint((double)(b * a * 255.0f)), 0, 255);
            bgra[4 * x + 1] = (uint8_t)clamp_i32((int)rint((double)(g * a * 255.0f)), 0, 255);
            bgra[4 * x + 2] = (uint8_t)clamp_i32((int)rint((double)(r * a * 255.0f)), 0, 255);
            bgra[4 * x + 3] = (uint8_t)clamp_i32((int)rint((double)(a * 255.0f)), 0, 255);
        }
        if (p->use_stage) {
            memcpy(p->stage_buf + (size_t)y_resized * w * 4u, bgra, (size_t)w * 4u);
            return;
        }
        uint32_t oy = (p->orientation == 3 || p->orientation == 4) ? (p->resized_h - 1u - y_resized)
                                                                   : y_resized;
        bool flip_x = (p->orientation == 2 || p->orientation == 3);
        if (oy < p->crop_top || oy >= p->crop_top + p->final_h)
            return;
        uint32_t dy = oy - p->crop_top;
        uint8_t *dst = p->final_dst + (size_t)dy * p->final_w * 4u;
        for (uint32_t x = 0; x < p->final_w; ++x) {
            uint32_t cx = p->crop_left + x;
            if (cx >= w)
                cx = w - 1u;
            uint32_t sx = flip_x ? (w - 1u - cx) : cx;
            memcpy(dst + 4 * x, bgra + 4 * sx, 4u);
        }
    }
}

/* Process one horizontally-reduced row through optional horizontal/vertical Catmull-Rom upsampling.
 */
static void push_post_reduceh_row(struct stream_pipeline *p, const float *row_in, bool flush_end)
{
    const uint32_t bands = p->bands;
    const uint32_t w_in = p->rh.out_size;
    const uint32_t w_out = p->resized_w;

    /* Horizontal upsampling if uh.active, else borrow row_in */
    const float *h_ready = row_in;
    if (p->uh.active && row_in) {
        double ix = 1.5;
        for (uint32_t x = 0; x < w_out; ++x, ix += p->uh.step) {
            int ixi = (int)ix;
            int tx = (((int)(ix * TRANSFORM_SCALE * 2) & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
            const double *cx = g_bicubic_tab[tx];
            int x0 = clamp_i32(ixi - 3, 0, (int)w_in - 1);
            int x1 = clamp_i32(ixi - 2, 0, (int)w_in - 1);
            int x2 = clamp_i32(ixi - 1, 0, (int)w_in - 1);
            int x3 = clamp_i32(ixi - 0, 0, (int)w_in - 1);
            for (uint32_t b = 0; b < bands; ++b) {
                p->u_out_row[x * bands + b] = (float)(cx[0] * row_in[(size_t)x0 * bands + b] +
                                                      cx[1] * row_in[(size_t)x1 * bands + b] +
                                                      cx[2] * row_in[(size_t)x2 * bands + b] +
                                                      cx[3] * row_in[(size_t)x3 * bands + b]);
            }
        }
        h_ready = p->u_out_row;
    }

    if (!p->uv.active) {
        if (h_ready && p->next_u_out < p->resized_h) {
            emit_final_row(p, p->next_u_out, h_ready);
            ++p->next_u_out;
        }
        return;
    }

    if (h_ready) {
        memcpy(p->uring[p->uring_loaded & 3u], h_ready, (size_t)w_out * bands * sizeof(float));
        ++p->uring_loaded;
    }

    const uint32_t in_h = p->rv.out_size;
    while (p->next_u_out < p->resized_h) {
        double iy = 1.5 + (double)p->next_u_out * p->uv.step;
        int iyi = (int)iy;
        int max_req = clamp_i32(iyi, 0, (int)in_h - 1);
        if (!flush_end && (uint32_t)max_req >= p->uring_loaded)
            break;
        int ty = (((int)(iy * TRANSFORM_SCALE * 2) & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
        const double *cy = g_bicubic_tab[ty];
        const float *r_ptrs[4];
        for (int k = 0; k < 4; ++k) {
            int sy = clamp_i32(iyi - 3 + k, 0, (int)in_h - 1);
            r_ptrs[k] = p->uring[(uint32_t)sy & 3u];
        }
        float *out = p->h_out_row; /* reuse scratch buffer of >= resized_w * bands? Check size! */
        for (uint32_t i = 0; i < w_out * bands; ++i) {
            out[i] = (float)(cy[0] * r_ptrs[0][i] + cy[1] * r_ptrs[1][i] + cy[2] * r_ptrs[2][i] +
                             cy[3] * r_ptrs[3][i]);
        }
        emit_final_row(p, p->next_u_out, out);
        ++p->next_u_out;
    }
}

/* Reduce one full-width row horizontally (box + Lanczos3) and forward to upsampler/sink. */
static void reduce_horizontal_and_emit(struct stream_pipeline *p, const float *v_row)
{
    const uint32_t bands = p->bands;
    const float *cur = v_row;
    uint32_t cur_w = p->src_w;

    if (p->rh.box_shrink > 1) {
        uint32_t bs = p->rh.box_shrink;
        double inv = 1.0 / (double)bs;
        uint32_t out_w = p->rh.post_box_size;
        for (uint32_t x = 0; x < out_w; ++x) {
            for (uint32_t b = 0; b < bands; ++b) {
                double sum = 0.0;
                for (uint32_t k = 0; k < bs; ++k) {
                    uint32_t sx = x * bs + k;
                    if (sx >= cur_w)
                        sx = cur_w - 1u;
                    sum += cur[(size_t)sx * bands + b];
                }
                p->h_box_row[(size_t)x * bands + b] = (float)(sum * inv);
            }
        }
        cur = p->h_box_row;
        cur_w = out_w;
    }

    if (p->rh.active) {
        uint32_t out_w = p->rh.out_size;
        double X = 0.5 * p->rh.residual - 0.5 - p->rh.offset;
        int n = p->rh.n_point;
        int pad = p->rh.pad_before;
        float *restrict h_out = p->h_out_row;
        if (bands == 3u) {
            for (uint32_t x = 0; x < out_w; ++x, X += p->rh.residual) {
                int ix = (int)X;
                int sx_idx = (int)(X * TRANSFORM_SCALE * 2);
                int tx = ((sx_idx & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
                const double *restrict cxf = p->rh.matrixf[tx];
                int base = ix - pad;
                double s0 = 0.0, s1 = 0.0, s2 = 0.0;
                if (base >= 0 && base + n <= (int)cur_w) {
                    const float *restrict src = cur + (size_t)base * 3u;
                    for (int k = 0; k < n; ++k) {
                        double ck = cxf[k];
                        s0 += (double)src[3 * k + 0] * ck;
                        s1 += (double)src[3 * k + 1] * ck;
                        s2 += (double)src[3 * k + 2] * ck;
                    }
                } else {
                    for (int k = 0; k < n; ++k) {
                        int rx = clamp_i32(base + k, 0, (int)cur_w - 1);
                        const float *restrict src = cur + (size_t)rx * 3u;
                        double ck = cxf[k];
                        s0 += (double)src[0] * ck;
                        s1 += (double)src[1] * ck;
                        s2 += (double)src[2] * ck;
                    }
                }
                h_out[(size_t)x * 3u + 0] = (float)s0;
                h_out[(size_t)x * 3u + 1] = (float)s1;
                h_out[(size_t)x * 3u + 2] = (float)s2;
            }
        } else if (bands == 4u) {
            for (uint32_t x = 0; x < out_w; ++x, X += p->rh.residual) {
                int ix = (int)X;
                int sx_idx = (int)(X * TRANSFORM_SCALE * 2);
                int tx = ((sx_idx & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
                const double *restrict cxf = p->rh.matrixf[tx];
                int base = ix - pad;
                double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
                if (base >= 0 && base + n <= (int)cur_w) {
                    const float *restrict src = cur + (size_t)base * 4u;
                    for (int k = 0; k < n; ++k) {
                        double ck = cxf[k];
                        s0 += (double)src[4 * k + 0] * ck;
                        s1 += (double)src[4 * k + 1] * ck;
                        s2 += (double)src[4 * k + 2] * ck;
                        s3 += (double)src[4 * k + 3] * ck;
                    }
                } else {
                    for (int k = 0; k < n; ++k) {
                        int rx = clamp_i32(base + k, 0, (int)cur_w - 1);
                        const float *restrict src = cur + (size_t)rx * 4u;
                        double ck = cxf[k];
                        s0 += (double)src[0] * ck;
                        s1 += (double)src[1] * ck;
                        s2 += (double)src[2] * ck;
                        s3 += (double)src[3] * ck;
                    }
                }
                h_out[(size_t)x * 4u + 0] = (float)s0;
                h_out[(size_t)x * 4u + 1] = (float)s1;
                h_out[(size_t)x * 4u + 2] = (float)s2;
                h_out[(size_t)x * 4u + 3] = (float)s3;
            }
        } else {
            for (uint32_t x = 0; x < out_w; ++x, X += p->rh.residual) {
                int ix = (int)X;
                int sx_idx = (int)(X * TRANSFORM_SCALE * 2);
                int tx = ((sx_idx & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
                const double *restrict cxf = p->rh.matrixf[tx];
                for (uint32_t b = 0; b < bands; ++b) {
                    double sum = 0.0;
                    for (int k = 0; k < n; ++k) {
                        int rx = clamp_i32(ix + k - pad, 0, (int)cur_w - 1);
                        sum += (double)cur[(size_t)rx * bands + b] * cxf[k];
                    }
                    h_out[(size_t)x * bands + b] = (float)sum;
                }
            }
        }
        cur = h_out;
    }

    push_post_reduceh_row(p, cur, false);
}

static void push_post_vbox_row(struct stream_pipeline *p, const float *row, bool flush_end)
{
    const size_t row_elems = (size_t)p->src_w * p->bands;
    if (!p->rv.active) {
        if (row && p->next_v_out < p->rv.out_size) {
            if (!p->uv.active && output_row_cropped_out(p, p->next_u_out)) {
                ++p->next_u_out;
            } else {
                reduce_horizontal_and_emit(p, row);
            }
            ++p->next_v_out;
        }
        if (flush_end && p->uv.active)
            push_post_reduceh_row(p, nullptr, true);
        return;
    }

    if (row) {
        uint32_t slot = p->post_vbox_emitted % p->vring_slots;
        memcpy(p->vring + (size_t)slot * row_elems, row, row_elems * sizeof(float));
        ++p->post_vbox_emitted;
    }

    const uint32_t in_h = p->rv.post_box_size;
    while (p->next_v_out < p->rv.out_size) {
        double Y = ((double)p->next_v_out + 0.5) * p->rv.residual - 0.5 - p->rv.offset;
        int iy = (int)Y;
        int max_req = clamp_i32(iy + p->rv.n_point - 1 - p->rv.pad_before, 0, (int)in_h - 1);
        if (!flush_end && (uint32_t)max_req >= p->post_vbox_emitted)
            break;

        if (!p->uv.active && output_row_cropped_out(p, p->next_u_out)) {
            ++p->next_u_out;
            ++p->next_v_out;
            continue;
        }

        int sy_idx = (int)(Y * TRANSFORM_SCALE * 2);
        int ty = ((sy_idx & (TRANSFORM_SCALE * 2 - 1)) + 1) >> 1;
        const double *restrict cyf = p->rv.matrixf[ty];
        int n = p->rv.n_point;
        const float *rows[MAX_KERNEL_POINTS];
        for (int k = 0; k < n; ++k) {
            int ry = clamp_i32(iy + k - p->rv.pad_before, 0, (int)in_h - 1);
            rows[k] = p->vring + (size_t)((uint32_t)ry % p->vring_slots) * row_elems;
        }

        /* Reuse vring's scratch tail row (at index vring_slots) for vertical reduction output */
        float *restrict v_out = p->vring + (size_t)p->vring_slots * row_elems;
        size_t i = 0;
        for (; i + 8u <= row_elems; i += 8u) {
            double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
            double s4 = 0.0, s5 = 0.0, s6 = 0.0, s7 = 0.0;
            for (int k = 0; k < n; ++k) {
                const float *restrict rk = rows[k] + i;
                double ck = cyf[k];
                s0 += (double)rk[0] * ck;
                s1 += (double)rk[1] * ck;
                s2 += (double)rk[2] * ck;
                s3 += (double)rk[3] * ck;
                s4 += (double)rk[4] * ck;
                s5 += (double)rk[5] * ck;
                s6 += (double)rk[6] * ck;
                s7 += (double)rk[7] * ck;
            }
            v_out[i + 0] = (float)s0;
            v_out[i + 1] = (float)s1;
            v_out[i + 2] = (float)s2;
            v_out[i + 3] = (float)s3;
            v_out[i + 4] = (float)s4;
            v_out[i + 5] = (float)s5;
            v_out[i + 6] = (float)s6;
            v_out[i + 7] = (float)s7;
        }
        for (; i < row_elems; ++i) {
            double sum = 0.0;
            for (int k = 0; k < n; ++k)
                sum += (double)rows[k][i] * cyf[k];
            v_out[i] = (float)sum;
        }
        reduce_horizontal_and_emit(p, v_out);
        ++p->next_v_out;
    }

    if (flush_end && p->uv.active)
        push_post_reduceh_row(p, nullptr, true);
}

static void stream_push_linear_row(struct stream_pipeline *p, const float *linear_row)
{
    const size_t row_elems = (size_t)p->src_w * p->bands;
    if (p->rv.box_shrink <= 1u) {
        push_post_vbox_row(p, linear_row, false);
        return;
    }
    for (size_t i = 0; i < row_elems; ++i)
        p->vbox_acc[i] += (double)linear_row[i];
    ++p->vbox_fill;
    if (p->vbox_fill == p->rv.box_shrink) {
        double inv = 1.0 / (double)p->rv.box_shrink;
        float *tmp = p->vring + (size_t)p->vring_slots * row_elems;
        for (size_t i = 0; i < row_elems; ++i) {
            tmp[i] = (float)(p->vbox_acc[i] * inv);
            p->vbox_acc[i] = 0.0;
        }
        p->vbox_fill = 0;
        push_post_vbox_row(p, tmp, false);
    }
}

static void stream_finish_rows(struct stream_pipeline *p, const float *last_linear_row)
{
    const size_t row_elems = (size_t)p->src_w * p->bands;
    if (p->rv.box_shrink > 1u && p->vbox_fill > 0 && last_linear_row) {
        while (p->vbox_fill < p->rv.box_shrink) {
            for (size_t i = 0; i < row_elems; ++i)
                p->vbox_acc[i] += (double)last_linear_row[i];
            ++p->vbox_fill;
        }
        double inv = 1.0 / (double)p->rv.box_shrink;
        float *tmp = p->vring + (size_t)p->vring_slots * row_elems;
        for (size_t i = 0; i < row_elems; ++i) {
            tmp[i] = (float)(p->vbox_acc[i] * inv);
            p->vbox_acc[i] = 0.0;
        }
        p->vbox_fill = 0;
        push_post_vbox_row(p, tmp, false);
    }
    push_post_vbox_row(p, nullptr, true);
}

/* =========================================================================
 * 6. Input Row Color Conversion (sRGB / Grey / CMYK / ICC -> Linear Float)
 * ========================================================================= */

enum sample_depth : uint8_t {
    DEPTH_U8 = 0,
    DEPTH_U16 = 1,
    DEPTH_F32 = 2,
};

struct input_converter {
    uint32_t width;
    uint32_t raw_channels; /* 1, 2, 3, 4 */
    bool has_alpha;
    bool is_cmyk;
    bool adobe_inverted_cmyk;
    enum sample_depth depth;
    enum color_space_mode out_space;
    cmsHTRANSFORM icc_xform;
    uint16_t *xyz16_scratch;
    uint8_t *compact_scratch;
    const float *srgb_to_lin16;
};

static void convert_scanline_to_linear(const struct input_converter *cv, const void *raw_row,
                                       float *out_row)
{
    const uint32_t w = cv->width;
    const uint32_t ch = cv->raw_channels;

    if (cv->icc_xform) {
        /* Detach alpha if present, run lcms2 -> D50 XYZ_16, Bradford -> D65 XYZ */
        const void *color_in = raw_row;
        if (cv->has_alpha) {
            uint32_t color_ch = ch - 1u;
            if (cv->depth == DEPTH_U8) {
                const uint8_t *s = raw_row;
                uint8_t *d = cv->compact_scratch;
                for (uint32_t x = 0; x < w; ++x)
                    for (uint32_t c = 0; c < color_ch; ++c)
                        d[x * color_ch + c] = s[x * ch + c];
            } else {
                const uint16_t *s = raw_row;
                uint16_t *d = (uint16_t *)(void *)cv->compact_scratch;
                for (uint32_t x = 0; x < w; ++x)
                    for (uint32_t c = 0; c < color_ch; ++c)
                        d[x * color_ch + c] = s[x * ch + c];
            }
            color_in = cv->compact_scratch;
        } else if (cv->is_cmyk && cv->adobe_inverted_cmyk && cv->depth == DEPTH_U8) {
            const uint8_t *s = raw_row;
            uint8_t *d = cv->compact_scratch;
            for (uint32_t i = 0; i < w * 4u; ++i)
                d[i] = (uint8_t)(255u - s[i]);
            color_in = d;
        }

        cmsDoTransform(cv->icc_xform, color_in, cv->xyz16_scratch, w);

        for (uint32_t x = 0; x < w; ++x) {
            double x50 = (double)cv->xyz16_scratch[3 * x + 0] * (100.0 / 32768.0);
            double y50 = (double)cv->xyz16_scratch[3 * x + 1] * (100.0 / 32768.0);
            double z50 = (double)cv->xyz16_scratch[3 * x + 2] * (100.0 / 32768.0);
            double x65 = 0.955513 * x50 - 0.023073 * y50 + 0.063309 * z50;
            double y65 = -0.028325 * x50 + 1.009942 * y50 + 0.021055 * z50;
            double z65 = 0.012329 * x50 - 0.020536 * y50 + 1.330714 * z50;

            if (cv->out_space == SPACE_PCS_XYZ3) {
                out_row[3 * x + 0] = (float)x65;
                out_row[3 * x + 1] = (float)y65;
                out_row[3 * x + 2] = (float)z65;
            } else {
                double xn = x65 * 0.01, yn = y65 * 0.01, zn = z65 * 0.01;
                float r = (float)(3.240625 * xn - 1.537208 * yn - 0.498629 * zn);
                float g = (float)(-0.968931 * xn + 1.875756 * yn + 0.041518 * zn);
                float b = (float)(0.055710 * xn - 0.204021 * yn + 1.056996 * zn);
                float a = 1.0f;
                if (cv->has_alpha) {
                    if (cv->depth == DEPTH_U8)
                        a = (float)((const uint8_t *)raw_row)[x * ch + (ch - 1u)] / 255.0f;
                    else
                        a = (float)((const uint16_t *)raw_row)[x * ch + (ch - 1u)] / 65535.0f;
                }
                if (cv->out_space == SPACE_PREMUL4) {
                    out_row[4 * x + 0] = r * a;
                    out_row[4 * x + 1] = g * a;
                    out_row[4 * x + 2] = b * a;
                    out_row[4 * x + 3] = a;
                } else {
                    out_row[3 * x + 0] = (float)((double)r * (double)a);
                    out_row[3 * x + 1] = (float)((double)g * (double)a);
                    out_row[3 * x + 2] = (float)((double)b * (double)a);
                }
            }
        }
        return;
    }

    /* Untagged sRGB / sGrey / CMYK */
    if (!cv->is_cmyk && cv->depth == DEPTH_U8 && ch == 3u) {
        const uint8_t *restrict s = raw_row;
        float *restrict d = out_row;
        if (cv->out_space == SPACE_SCRGB3) {
            for (uint32_t x = 0; x < w; ++x) {
                d[3 * x + 0] = g_srgb_to_lin8[s[3 * x + 0]];
                d[3 * x + 1] = g_srgb_to_lin8[s[3 * x + 1]];
                d[3 * x + 2] = g_srgb_to_lin8[s[3 * x + 2]];
            }
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                d[4 * x + 0] = g_srgb_to_lin8[s[3 * x + 0]];
                d[4 * x + 1] = g_srgb_to_lin8[s[3 * x + 1]];
                d[4 * x + 2] = g_srgb_to_lin8[s[3 * x + 2]];
                d[4 * x + 3] = 1.0f;
            }
        }
        return;
    }
    for (uint32_t x = 0; x < w; ++x) {
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
        if (cv->is_cmyk) {
            const uint8_t *s = (const uint8_t *)raw_row + x * 4u;
            uint8_t c = cv->adobe_inverted_cmyk ? s[0] : (uint8_t)(255u - s[0]);
            uint8_t m = cv->adobe_inverted_cmyk ? s[1] : (uint8_t)(255u - s[1]);
            uint8_t y = cv->adobe_inverted_cmyk ? s[2] : (uint8_t)(255u - s[2]);
            uint8_t k = cv->adobe_inverted_cmyk ? s[3] : (uint8_t)(255u - s[3]);
            r = g_srgb_to_lin8[(c * k + 127u) / 255u];
            g = g_srgb_to_lin8[(m * k + 127u) / 255u];
            b = g_srgb_to_lin8[(y * k + 127u) / 255u];
        } else if (cv->depth == DEPTH_U8) {
            const uint8_t *s = (const uint8_t *)raw_row + x * ch;
            if (ch == 1 || ch == 2) {
                r = g = b = g_srgb_to_lin8[s[0]];
                if (ch == 2)
                    a = (float)s[1] / 255.0f;
            } else {
                r = g_srgb_to_lin8[s[0]];
                g = g_srgb_to_lin8[s[1]];
                b = g_srgb_to_lin8[s[2]];
                if (ch == 4)
                    a = (float)s[3] / 255.0f;
            }
        } else if (cv->depth == DEPTH_U16) {
            const uint16_t *s = (const uint16_t *)raw_row + x * ch;
            const float *lut16 = cv->srgb_to_lin16;
            if (ch == 1 || ch == 2) {
                r = g = b = lut16 ? lut16[s[0]] : srgb_u16_to_linear_scalar(s[0]);
                if (ch == 2)
                    a = (float)s[1] / 65535.0f;
            } else {
                if (lut16) {
                    r = lut16[s[0]];
                    g = lut16[s[1]];
                    b = lut16[s[2]];
                } else {
                    r = srgb_u16_to_linear_scalar(s[0]);
                    g = srgb_u16_to_linear_scalar(s[1]);
                    b = srgb_u16_to_linear_scalar(s[2]);
                }
                if (ch == 4)
                    a = (float)s[3] / 65535.0f;
            }
        } else {
            const float *s = (const float *)raw_row + x * ch;
            if (ch == 1 || ch == 2) {
                r = g = b = s[0];
                if (ch == 2)
                    a = s[1];
            } else {
                r = s[0];
                g = s[1];
                b = s[2];
                if (ch == 4)
                    a = s[3];
            }
        }

        if (cv->out_space == SPACE_PREMUL4) {
            out_row[4 * x + 0] = r * a;
            out_row[4 * x + 1] = g * a;
            out_row[4 * x + 2] = b * a;
            out_row[4 * x + 3] = a;
        } else {
            out_row[3 * x + 0] = (float)((double)r * (double)a);
            out_row[3 * x + 1] = (float)((double)g * (double)a);
            out_row[3 * x + 2] = (float)((double)b * (double)a);
        }
    }
}

/* =========================================================================
 * 7. Pipeline Setup & Post-Orientation / Smartcrop Commit
 * ========================================================================= */

static void orient_stage_to_oriented(const uint8_t *src, uint8_t *dst, uint32_t enc_w,
                                     uint32_t enc_h, uint32_t bpp, int orient)
{
    if (orient == 1) {
        memcpy(dst, src, (size_t)enc_w * enc_h * bpp);
        return;
    }
    uint32_t out_w = orient >= 5 ? enc_h : enc_w;
    for (uint32_t sy = 0; sy < enc_h; ++sy) {
        for (uint32_t sx = 0; sx < enc_w; ++sx) {
            uint32_t dx = sx, dy = sy;
            switch (orient) {
            case 2:
                dx = enc_w - 1u - sx;
                dy = sy;
                break;
            case 3:
                dx = enc_w - 1u - sx;
                dy = enc_h - 1u - sy;
                break;
            case 4:
                dx = sx;
                dy = enc_h - 1u - sy;
                break;
            case 5:
                dx = sy;
                dy = sx;
                break;
            case 6:
                dx = enc_h - 1u - sy;
                dy = sx;
                break;
            case 7:
                dx = enc_h - 1u - sy;
                dy = enc_w - 1u - sx;
                break;
            case 8:
                dx = sy;
                dy = enc_w - 1u - sx;
                break;
            default:
                break;
            }
            memcpy(dst + ((size_t)dy * out_w + dx) * bpp, src + ((size_t)sy * enc_w + sx) * bpp,
                   bpp);
        }
    }
}

static int pipeline_setup(struct stream_pipeline *p, struct input_converter *cv,
                          struct arena *scratch, const struct gb_image_request *req, uint32_t enc_w,
                          uint32_t enc_h, uint32_t raw_ch, bool has_alpha, bool is_cmyk,
                          bool adobe_inv, enum sample_depth depth, int orientation,
                          const uint8_t *icc_data, size_t icc_len, uint8_t *final_dst)
{
    *p = (struct stream_pipeline){
        .src_w = enc_w,
        .src_h = enc_h,
        .out_format = req->format,
        .orientation = (orientation >= 1 && orientation <= 8) ? orientation : 1,
        .final_dst = final_dst,
        .final_w = req->width,
        .final_h = req->height,
        .fit = req->fit,
        .crop = req->fit == GB_IMAGE_FILL ? req->crop : GB_IMAGE_CROP_CENTRE,
    };
    *cv = (struct input_converter){
        .width = enc_w,
        .raw_channels = raw_ch,
        .has_alpha = has_alpha,
        .is_cmyk = is_cmyk,
        .adobe_inverted_cmyk = adobe_inv,
        .depth = depth,
    };

    /* Open ICC profiles if present */
    p->xyz_prof = cmsCreateXYZProfile();
    p->srgb_prof = cmsOpenProfileFromMem(srgb_icm_bytes, sizeof(srgb_icm_bytes));
    if (!p->xyz_prof || !p->srgb_prof)
        return -ENOMEM;

    bool valid_icc = false;
    if (icc_data && icc_len > 0 && depth != DEPTH_F32) {
        p->in_prof = cmsOpenProfileFromMem(icc_data, (cmsUInt32Number)icc_len);
        if (p->in_prof) {
            uint32_t color_ch = has_alpha ? (raw_ch - 1u) : raw_ch;
            cmsColorSpaceSignature sig = cmsGetColorSpace(p->in_prof);
            cmsUInt32Number prof_ch = cmsChannelsOf(sig);
            cmsUInt32Number in_fmt = 0;
            if (prof_ch == color_ch) {
                if (sig == cmsSigRgbData)
                    in_fmt = depth == DEPTH_U16 ? TYPE_RGB_16 : TYPE_RGB_8;
                else if (sig == cmsSigGrayData)
                    in_fmt = depth == DEPTH_U16 ? TYPE_GRAY_16 : TYPE_GRAY_8;
                else if (sig == cmsSigCmykData && depth == DEPTH_U8)
                    in_fmt = TYPE_CMYK_8;
            }
            if (in_fmt) {
                p->icc_in_xform =
                    cmsCreateTransform(p->in_prof, in_fmt, p->xyz_prof, TYPE_XYZ_16,
                                       INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
                valid_icc = p->icc_in_xform != nullptr;
            }
        }
    }

    if (req->format == GB_IMAGE_OUT_PREMUL_BGRA8) {
        p->bands = 4u;
        p->space = SPACE_PREMUL4;
    } else {
        p->bands = 3u;
        p->space = (valid_icc && !has_alpha && raw_ch >= 3u) ? SPACE_PCS_XYZ3 : SPACE_SCRGB3;
        p->icc_out_xform = cmsCreateTransform(p->xyz_prof, TYPE_XYZ_FLT, p->srgb_prof, TYPE_RGB_8,
                                              INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOCACHE);
        if (!p->icc_out_xform)
            return -ENOMEM;
    }
    cv->out_space = p->space;
    cv->icc_xform = p->icc_in_xform;

    /* Compute orientation-aware shrink factors matching session.c + vips_thumbnail_image */
    bool swap = p->orientation >= 5;
    uint64_t iw = swap ? enc_h : enc_w;
    uint64_t ih = swap ? enc_w : enc_h;
    uint64_t target_w = req->width;
    uint64_t target_h = req->height;

    bool smartcrop = req->fit == GB_IMAGE_FILL &&
                     (req->crop == GB_IMAGE_CROP_ATTENTION || req->crop == GB_IMAGE_CROP_ENTROPY);
    bool fixed_cover = false;
    if (req->fit == GB_IMAGE_FILL && !smartcrop) {
        uint64_t cw = target_w, ch = target_h;
        if (cw * ih > ch * iw)
            ch = (cw * ih + iw - 1u) / iw;
        else
            cw = (ch * iw + ih - 1u) / ih;
        if (cw <= MAX_IMAGE_COORD && ch <= MAX_IMAGE_COORD && (cw != target_w || ch != target_h)) {
            target_w = cw;
            target_h = ch;
            fixed_cover = true;
        }
    }

    double hshrink = (double)iw / (double)target_w;
    double vshrink = (double)ih / (double)target_h;
    if (smartcrop) {
        double common = hshrink < vshrink ? hshrink : vshrink;
        hshrink = vshrink = common;
    } else if (req->fit != GB_IMAGE_STRETCH) {
        /* Both MODE_FIT and bounded fixed_cover pass crop=NONE, size=BOTH -> MAX(hshrink, vshrink)
         */
        double common = hshrink > vshrink ? hshrink : vshrink;
        hshrink = vshrink = common;
    }
    if (hshrink > (double)iw)
        hshrink = (double)iw;
    if (vshrink > (double)ih)
        vshrink = (double)ih;

    if (swap) {
        double tmp = hshrink;
        hshrink = vshrink;
        vshrink = tmp;
    }

    double hscale = 1.0 / hshrink;
    double vscale = 1.0 / vshrink;
    if (hscale < 1.0 / (double)enc_w)
        hscale = 1.0 / (double)enc_w;
    if (vscale < 1.0 / (double)enc_h)
        vscale = 1.0 / (double)enc_h;

    int rc = reduce_axis_init(&p->rv, enc_h, vscale);
    if (rc)
        return rc;
    rc = reduce_axis_init(&p->rh, enc_w, hscale);
    if (rc)
        return rc;
    upsample_axis_init(&p->uv, p->rv.out_size, vscale > 1.0 ? vscale : 1.0);
    upsample_axis_init(&p->uh, p->rh.out_size, hscale > 1.0 ? hscale : 1.0);

    p->resized_w = p->uh.active ? p->uh.out_size : p->rh.out_size;
    p->resized_h = p->uv.active ? p->uv.out_size : p->rv.out_size;
    uint32_t oriented_w = swap ? p->resized_h : p->resized_w;
    uint32_t oriented_h = swap ? p->resized_w : p->resized_h;

    if (req->fit == GB_IMAGE_FIT) {
        memset(final_dst, 0, (size_t)req->width * req->height * 4u);
        p->embed_x = oriented_w < req->width ? (req->width - oriented_w) / 2u : 0u;
        p->embed_y = oriented_h < req->height ? (req->height - oriented_h) / 2u : 0u;
    } else if (!smartcrop) {
        if (oriented_w < req->width || oriented_h < req->height)
            return -EBADMSG;
        uint32_t dx = oriented_w - req->width;
        uint32_t dy = oriented_h - req->height;
        if (fixed_cover || dx > 0 || dy > 0) {
            if (p->crop == GB_IMAGE_CROP_CENTRE) {
                p->crop_left = dx / 2u;
                p->crop_top = dy / 2u;
            } else if (p->crop == GB_IMAGE_CROP_HIGH) {
                p->crop_left = dx;
                p->crop_top = dy;
            }
        }
    } else if (oriented_w < req->width || oriented_h < req->height) {
        return -EBADMSG;
    }

    p->use_stage = swap || smartcrop;
    p->stage_bpp = req->format == GB_IMAGE_OUT_PREMUL_BGRA8 ? 4u : 3u;

    /* Compute exact scratch arena requirement */
    size_t row_elems = (size_t)enc_w * p->bands;
    p->vring_slots = p->rv.active ? (uint32_t)(p->rv.n_point + 2) : 1u;
    size_t max_h_w = p->resized_w > p->rh.out_size ? p->resized_w : p->rh.out_size;

    size_t total_bytes = 0;
    size_t vbox_bytes = p->rv.box_shrink > 1u ? row_elems * sizeof(double) : 0u;
    size_t vring_bytes = (size_t)(p->vring_slots + 1u) * row_elems * sizeof(float);
    size_t hbox_bytes =
        p->rh.box_shrink > 1u ? (size_t)p->rh.post_box_size * p->bands * sizeof(float) : 0u;
    size_t hout_bytes = (size_t)max_h_w * p->bands * sizeof(float);
    size_t uout_bytes = p->uh.active ? (size_t)p->resized_w * p->bands * sizeof(float) : 0u;
    size_t uring_bytes = p->uv.active ? 4u * (size_t)p->resized_w * p->bands * sizeof(float) : 0u;
    size_t icc_in_bytes = valid_icc ? ((size_t)enc_w * 3u * sizeof(uint16_t) + (size_t)enc_w * 8u)
                                    : (is_cmyk ? (size_t)enc_w * 4u : 0u);
    size_t icc_out_bytes = (size_t)p->resized_w * 3u * sizeof(float) + (size_t)p->resized_w * 4u;
    size_t stage_bytes = 0;
    if (p->use_stage) {
        size_t one = (size_t)p->resized_w * p->resized_h * p->stage_bpp;
        stage_bytes = swap ? one * 2u : one;
    }

    size_t parts[] = {vbox_bytes,
                      vring_bytes,
                      hbox_bytes,
                      hout_bytes,
                      uout_bytes,
                      uring_bytes,
                      icc_in_bytes,
                      icc_out_bytes,
                      stage_bytes,
                      row_elems * sizeof(float),
                      row_elems * sizeof(float),
                      8192u};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        size_t padded = (parts[i] + 63u) & ~(size_t)63u;
        if (ckd_add(&total_bytes, total_bytes, padded))
            return -ENOMEM;
    }

    size_t lut16_bytes = 0;
    if (!valid_icc && depth == DEPTH_U16 && (uint64_t)enc_w * enc_h >= 16384u) {
        size_t cand = 65536u * sizeof(float);
        size_t next_total = 0;
        if (!ckd_add(&next_total, total_bytes, cand) &&
            (!req->memory_budget || next_total <= req->memory_budget)) {
            lut16_bytes = cand;
            total_bytes = next_total;
        }
    }

    rc = arena_init(scratch, total_bytes, req->memory_budget);
    if (rc)
        return rc;

    if (vbox_bytes)
        p->vbox_acc = arena_alloc(scratch, vbox_bytes);
    p->vring = arena_alloc(scratch, vring_bytes);
    if (hbox_bytes)
        p->h_box_row = arena_alloc(scratch, hbox_bytes);
    p->h_out_row = arena_alloc(scratch, hout_bytes);
    if (uout_bytes)
        p->u_out_row = arena_alloc(scratch, uout_bytes);
    if (p->uv.active) {
        for (int k = 0; k < 4; ++k)
            p->uring[k] = arena_alloc(scratch, (size_t)p->resized_w * p->bands * sizeof(float));
    }
    if (valid_icc) {
        cv->xyz16_scratch = arena_alloc(scratch, (size_t)enc_w * 3u * sizeof(uint16_t));
        cv->compact_scratch = arena_alloc(scratch, (size_t)enc_w * 8u);
    } else if (is_cmyk) {
        cv->compact_scratch = arena_alloc(scratch, (size_t)enc_w * 4u);
    } else if (lut16_bytes) {
        float *lut = arena_alloc(scratch, lut16_bytes);
        if (lut) {
            for (int i = 0; i < 65536; ++i)
                lut[i] = srgb_u16_to_linear_scalar((uint16_t)i);
            cv->srgb_to_lin16 = lut;
        }
    }
    p->xyz50_row = arena_alloc(scratch, (size_t)p->resized_w * 3u * sizeof(float));
    p->rgb8_row = arena_alloc(scratch, (size_t)p->resized_w * 4u);
    p->lin_rows[0] = arena_alloc(scratch, row_elems * sizeof(float));
    p->lin_rows[1] = arena_alloc(scratch, row_elems * sizeof(float));
    if (p->use_stage)
        p->stage_buf = arena_alloc(scratch, stage_bytes);
    return 0;
}

static void pipeline_cleanup(struct stream_pipeline *p)
{
    if (p->icc_in_xform)
        cmsDeleteTransform(p->icc_in_xform);
    if (p->icc_out_xform)
        cmsDeleteTransform(p->icc_out_xform);
    if (p->in_prof)
        cmsCloseProfile(p->in_prof);
    if (p->xyz_prof)
        cmsCloseProfile(p->xyz_prof);
    if (p->srgb_prof)
        cmsCloseProfile(p->srgb_prof);
}

static void pipeline_commit_stage(struct stream_pipeline *p)
{
    if (!p->use_stage)
        return;
    bool swap = p->orientation >= 5;
    uint32_t ow = swap ? p->resized_h : p->resized_w;
    uint32_t oh = swap ? p->resized_w : p->resized_h;
    const uint8_t *oriented = p->stage_buf;
    if (p->orientation != 1) {
        uint8_t *rot = p->stage_buf + (size_t)p->resized_w * p->resized_h * p->stage_bpp;
        orient_stage_to_oriented(p->stage_buf, rot, p->resized_w, p->resized_h, p->stage_bpp,
                                 p->orientation);
        oriented = rot;
    }

    if (p->fit == GB_IMAGE_FILL && p->crop == GB_IMAGE_CROP_ENTROPY && p->stage_bpp == 3u)
        smartcrop_entropy(oriented, ow, oh, p->final_w, p->final_h, &p->crop_left, &p->crop_top);
    else if (p->fit == GB_IMAGE_FILL && p->crop == GB_IMAGE_CROP_ATTENTION && p->stage_bpp == 3u)
        smartcrop_attention(oriented, ow, oh, p->final_w, p->final_h, &p->crop_left, &p->crop_top);

    if (p->fit == GB_IMAGE_FIT) {
        for (uint32_t y = 0; y < oh && p->embed_y + y < p->final_h; ++y) {
            const uint8_t *src = oriented + (size_t)y * ow * p->stage_bpp;
            uint8_t *dst = p->final_dst + ((size_t)(p->embed_y + y) * p->final_w + p->embed_x) * 4u;
            for (uint32_t x = 0; x < ow && p->embed_x + x < p->final_w; ++x) {
                if (p->stage_bpp == 3u) {
                    dst[4 * x + 0] = src[3 * x + 0];
                    dst[4 * x + 1] = src[3 * x + 1];
                    dst[4 * x + 2] = src[3 * x + 2];
                    dst[4 * x + 3] = 255u;
                } else {
                    memcpy(dst + 4 * x, src + 4 * x, 4u);
                }
            }
        }
    } else {
        for (uint32_t y = 0; y < p->final_h; ++y) {
            uint32_t sy = p->crop_top + y;
            if (sy >= oh)
                sy = oh - 1u;
            const uint8_t *src = oriented + ((size_t)sy * ow + p->crop_left) * p->stage_bpp;
            uint8_t *dst = p->final_dst + (size_t)y * p->final_w * 4u;
            if (p->stage_bpp == 4u) {
                memcpy(dst, src, (size_t)p->final_w * 4u);
            } else {
                for (uint32_t x = 0; x < p->final_w; ++x) {
                    dst[4 * x + 0] = src[3 * x + 0];
                    dst[4 * x + 1] = src[3 * x + 1];
                    dst[4 * x + 2] = src[3 * x + 2];
                    dst[4 * x + 3] = 255u;
                }
            }
        }
    }
}

/* Fast exact-size bypass for GB_IMAGE_OUT_PREMUL_BGRA8 when oriented dimensions == (width, height),
 * matching asset.py:54-55 bit-for-bit on unscaled fixtures. */
static bool try_exact_premul_bgra_row(const struct gb_image_request *req, uint32_t enc_w,
                                      uint32_t enc_h, int orientation, bool has_icc)
{
    return req->format == GB_IMAGE_OUT_PREMUL_BGRA8 && orientation == 1 && !has_icc &&
           enc_w == req->width && enc_h == req->height;
}

static void write_exact_premul_bgra_row(const uint8_t *src, uint32_t width, uint32_t ch,
                                        uint8_t *dst)
{
    for (uint32_t x = 0; x < width; ++x) {
        uint8_t r = 0, g = 0, b = 0, a = 255u;
        if (ch == 1) {
            r = g = b = src[x];
        } else if (ch == 2) {
            r = g = b = src[2 * x + 0];
            a = src[2 * x + 1];
        } else if (ch == 3) {
            r = src[3 * x + 0];
            g = src[3 * x + 1];
            b = src[3 * x + 2];
        } else {
            r = src[4 * x + 0];
            g = src[4 * x + 1];
            b = src[4 * x + 2];
            a = src[4 * x + 3];
        }
        dst[4 * x + 0] = (uint8_t)(((uint32_t)b * a + 127u) / 255u);
        dst[4 * x + 1] = (uint8_t)(((uint32_t)g * a + 127u) / 255u);
        dst[4 * x + 2] = (uint8_t)(((uint32_t)r * a + 127u) / 255u);
        dst[4 * x + 3] = a;
    }
}

/* =========================================================================
 * 8. Format Decoders: JPEG, PNG, WebP, TIFF, SVG/SVGZ, PNM
 * ========================================================================= */

/* ---- 8a. JPEG (libjpeg-turbo) ---- */
struct jpeg_err {
    struct jpeg_error_mgr pub;
    jmp_buf env;
};

static void jpeg_silent_exit(j_common_ptr cinfo)
{
    struct jpeg_err *err = (struct jpeg_err *)cinfo->err;
    longjmp(err->env, 1);
}

static void jpeg_silent_msg([[maybe_unused]] j_common_ptr cinfo)
{
}

struct jpeg_fd_src {
    struct jpeg_source_mgr pub;
    int fd;
    uint64_t file_size;
    uint64_t offset;
    uint8_t buf[IO_CHUNK];
};

static void jpeg_fd_init([[maybe_unused]] j_decompress_ptr cinfo)
{
}

static boolean jpeg_fd_fill(j_decompress_ptr cinfo)
{
    struct jpeg_fd_src *src = (struct jpeg_fd_src *)cinfo->src;
    if (src->offset >= src->file_size)
        ERREXIT(cinfo, JERR_INPUT_EOF);
    uint64_t rem = src->file_size - src->offset;
    size_t want = rem < sizeof(src->buf) ? (size_t)rem : sizeof(src->buf);
    ssize_t n;
    do
        n = pread(src->fd, src->buf, want, (off_t)src->offset);
    while (n < 0 && errno == EINTR);
    if (n <= 0)
        ERREXIT(cinfo, JERR_INPUT_EOF);
    src->offset += (uint64_t)n;
    src->pub.next_input_byte = src->buf;
    src->pub.bytes_in_buffer = (size_t)n;
    return TRUE;
}

static void jpeg_fd_skip(j_decompress_ptr cinfo, long num_bytes)
{
    if (num_bytes <= 0)
        return;
    struct jpeg_fd_src *src = (struct jpeg_fd_src *)cinfo->src;
    size_t skip = (size_t)num_bytes;
    if (skip <= src->pub.bytes_in_buffer) {
        src->pub.next_input_byte += skip;
        src->pub.bytes_in_buffer -= skip;
        return;
    }
    skip -= src->pub.bytes_in_buffer;
    src->pub.bytes_in_buffer = 0;
    if (skip > src->file_size - src->offset)
        ERREXIT(cinfo, JERR_INPUT_EOF);
    src->offset += skip;
}

static void jpeg_fd_term([[maybe_unused]] j_decompress_ptr cinfo)
{
}

static uint8_t *extract_jpeg_icc(j_decompress_ptr cinfo, size_t *out_len)
{
    *out_len = 0;
    int total_seq = 0;
    size_t parts_len[256] = {};
    const uint8_t *parts_ptr[256] = {};
    for (jpeg_saved_marker_ptr m = cinfo->marker_list; m; m = m->next) {
        if (m->marker == JPEG_APP0 + 2 && m->data_length > 14 &&
            memcmp(m->data, "ICC_PROFILE\0", 12) == 0) {
            uint8_t seq = m->data[12], cnt = m->data[13];
            if (seq >= 1 && seq <= cnt && (total_seq == 0 || total_seq == cnt)) {
                total_seq = cnt;
                parts_ptr[seq] = m->data + 14;
                parts_len[seq] = m->data_length - 14u;
            }
        }
    }
    if (total_seq <= 0)
        return nullptr;
    size_t sum = 0;
    for (int i = 1; i <= total_seq; ++i) {
        if (!parts_ptr[i])
            return nullptr;
        sum += parts_len[i];
    }
    uint8_t *icc = malloc(sum);
    if (!icc)
        return nullptr;
    size_t pos = 0;
    for (int i = 1; i <= total_seq; ++i) {
        memcpy(icc + pos, parts_ptr[i], parts_len[i]);
        pos += parts_len[i];
    }
    *out_len = sum;
    return icc;
}

struct decode_guard {
    struct arena scratch;
    struct stream_pipeline pipe;
    uint8_t *icc;
    uint8_t *row_buf;
};

static void decode_guard_free(struct decode_guard *g)
{
    free(g->row_buf);
    free(g->icc);
    pipeline_cleanup(&g->pipe);
    arena_destroy(&g->scratch);
}

struct jpeg_ctx {
    const struct gb_image_request *req;
    uint8_t *dst;
    struct decode_guard g;
    struct jpeg_decompress_struct cinfo;
    struct jpeg_err jerr;
    struct jpeg_fd_src src;
    int status;
};

static int decode_jpeg_setjmp(struct jpeg_ctx *ctx)
{
    if (setjmp(ctx->jerr.env))
        return ctx->status < 0 ? ctx->status : -EBADMSG;

    jpeg_create_decompress(&ctx->cinfo);
    ctx->src.pub.init_source = jpeg_fd_init;
    ctx->src.pub.fill_input_buffer = jpeg_fd_fill;
    ctx->src.pub.skip_input_data = jpeg_fd_skip;
    ctx->src.pub.resync_to_restart = jpeg_resync_to_restart;
    ctx->src.pub.term_source = jpeg_fd_term;
    ctx->cinfo.src = &ctx->src.pub;

    jpeg_save_markers(&ctx->cinfo, JPEG_APP0 + 1, 0xFFFF);
    jpeg_save_markers(&ctx->cinfo, JPEG_APP0 + 2, 0xFFFF);

    if (jpeg_read_header(&ctx->cinfo, TRUE) != JPEG_HEADER_OK) {
        ctx->status = -EBADMSG;
        longjmp(ctx->jerr.env, 1);
    }

    int orient = 1;
    for (jpeg_saved_marker_ptr m = ctx->cinfo.marker_list; m; m = m->next) {
        if (m->marker == JPEG_APP0 + 1 && m->data_length > 14 &&
            memcmp(m->data, "Exif\0\0", 6) == 0) {
            orient = parse_exif_orientation(m->data + 6, m->data_length - 6u);
            break;
        }
    }
    size_t icc_len = 0;
    ctx->g.icc = extract_jpeg_icc(&ctx->cinfo, &icc_len);

    bool is_cmyk = false;
    if (ctx->cinfo.jpeg_color_space == JCS_GRAYSCALE) {
        ctx->cinfo.out_color_space = JCS_GRAYSCALE;
    } else if (ctx->cinfo.jpeg_color_space == JCS_CMYK || ctx->cinfo.jpeg_color_space == JCS_YCCK) {
        ctx->cinfo.out_color_space = JCS_CMYK;
        is_cmyk = true;
    } else {
        ctx->cinfo.out_color_space = JCS_RGB;
    }

    jpeg_start_decompress(&ctx->cinfo);
    uint32_t w = ctx->cinfo.output_width, h = ctx->cinfo.output_height;
    uint32_t ch = (uint32_t)ctx->cinfo.output_components;
    if (!w || !h || (ch != 1u && ch != 3u && ch != 4u)) {
        ctx->status = -EBADMSG;
        longjmp(ctx->jerr.env, 1);
    }
    if (ctx->req->memory_budget && (uint64_t)w * h * 4u > ctx->req->memory_budget) {
        ctx->status = -ENOMEM;
        longjmp(ctx->jerr.env, 1);
    }

    ctx->g.row_buf = malloc((size_t)w * ch);
    if (!ctx->g.row_buf) {
        ctx->status = -ENOMEM;
        longjmp(ctx->jerr.env, 1);
    }

    if (!is_cmyk && try_exact_premul_bgra_row(ctx->req, w, h, orient, ctx->g.icc != nullptr)) {
        for (uint32_t y = 0; y < h; ++y) {
            JSAMPROW rptr = ctx->g.row_buf;
            if (jpeg_read_scanlines(&ctx->cinfo, &rptr, 1) != 1) {
                ctx->status = -EBADMSG;
                longjmp(ctx->jerr.env, 1);
            }
            write_exact_premul_bgra_row(ctx->g.row_buf, w, ch, ctx->dst + (size_t)y * w * 4u);
        }
        jpeg_finish_decompress(&ctx->cinfo);
        return 0;
    }

    struct input_converter cv = {};
    ctx->status = pipeline_setup(&ctx->g.pipe, &cv, &ctx->g.scratch, ctx->req, w, h, ch, false,
                                 is_cmyk, ctx->cinfo.saw_Adobe_marker != 0, DEPTH_U8, orient,
                                 ctx->g.icc, icc_len, ctx->dst);
    if (ctx->status < 0)
        longjmp(ctx->jerr.env, 1);

    for (uint32_t y = 0; y < h; ++y) {
        JSAMPROW rptr = ctx->g.row_buf;
        if (jpeg_read_scanlines(&ctx->cinfo, &rptr, 1) != 1) {
            ctx->status = -EBADMSG;
            longjmp(ctx->jerr.env, 1);
        }
        float *cur = ctx->g.pipe.lin_rows[y & 1u];
        convert_scanline_to_linear(&cv, ctx->g.row_buf, cur);
        stream_push_linear_row(&ctx->g.pipe, cur);
    }
    stream_finish_rows(&ctx->g.pipe, ctx->g.pipe.lin_rows[(h - 1u) & 1u]);
    jpeg_finish_decompress(&ctx->cinfo);
    pipeline_commit_stage(&ctx->g.pipe);
    return 0;
}

static int decode_jpeg(const struct gb_image_request *req, uint8_t *dst)
{
    struct jpeg_ctx ctx = {
        .req = req,
        .dst = dst,
        .src = {.fd = req->fd, .file_size = req->file_size},
    };
    ctx.cinfo.err = jpeg_std_error(&ctx.jerr.pub);
    ctx.jerr.pub.error_exit = jpeg_silent_exit;
    ctx.jerr.pub.output_message = jpeg_silent_msg;

    int rc = decode_jpeg_setjmp(&ctx);
    jpeg_destroy_decompress(&ctx.cinfo);
    decode_guard_free(&ctx.g);
    return rc;
}

/* ---- 8b. PNG (libpng) ---- */
struct png_fd_reader {
    int fd;
    uint64_t file_size;
    uint64_t offset;
    jmp_buf env;
};

static void png_silent_err(png_structp png, [[maybe_unused]] png_const_charp msg)
{
    struct png_fd_reader *r = png_get_error_ptr(png);
    longjmp(r->env, 1);
}

static void png_silent_warn([[maybe_unused]] png_structp png, [[maybe_unused]] png_const_charp msg)
{
}

static void png_pread_cb(png_structp png, png_bytep data, png_size_t length)
{
    struct png_fd_reader *r = png_get_io_ptr(png);
    if (length > r->file_size - r->offset || !pread_exact(r->fd, data, length, r->offset))
        png_error(png, "eof");
    r->offset += length;
}

struct png_ctx {
    const struct gb_image_request *req;
    uint8_t *dst;
    struct decode_guard g;
    struct png_fd_reader reader;
    png_structp png;
    png_infop info;
    png_infop end_info;
    uint8_t *interlace_img;
    size_t interlace_bytes;
    png_bytep *interlace_rows;
    int status;
};

static int decode_png_setjmp(struct png_ctx *ctx)
{
    if (setjmp(ctx->reader.env))
        return ctx->status < 0 ? ctx->status : -EBADMSG;

    png_set_read_fn(ctx->png, &ctx->reader, png_pread_cb);
    png_read_info(ctx->png, ctx->info);

    png_uint_32 w = 0, h = 0;
    int bit_depth = 0, color_type = 0, interlace = 0;
    png_get_IHDR(ctx->png, ctx->info, &w, &h, &bit_depth, &color_type, &interlace, nullptr,
                 nullptr);
    if (!w || !h || w > MAX_IMAGE_COORD || h > MAX_IMAGE_COORD) {
        ctx->status = -EBADMSG;
        longjmp(ctx->reader.env, 1);
    }
    if (ctx->req->memory_budget && (uint64_t)w * h * 4u > ctx->req->memory_budget) {
        ctx->status = -ENOMEM;
        longjmp(ctx->reader.env, 1);
    }

    if (color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(ctx->png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(ctx->png);
    if (png_get_valid(ctx->png, ctx->info, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(ctx->png);
    if (bit_depth == 16)
        png_set_swap(ctx->png);

    int passes = png_set_interlace_handling(ctx->png);
    png_read_update_info(ctx->png, ctx->info);

    uint32_t ch = png_get_channels(ctx->png, ctx->info);
    int out_depth = png_get_bit_depth(ctx->png, ctx->info);
    size_t rowbytes = png_get_rowbytes(ctx->png, ctx->info);
    bool has_alpha = (ch == 2u || ch == 4u);

    int orient = 1;
#ifdef PNG_eXIf_SUPPORTED
    png_uint_32 exif_len = 0;
    png_bytep exif_ptr = nullptr;
    if (png_get_eXIf_1(ctx->png, ctx->info, &exif_len, &exif_ptr) && exif_ptr && exif_len >= 8)
        orient = parse_exif_orientation(exif_ptr, exif_len);
#endif

    const uint8_t *icc_ptr = nullptr;
    size_t icc_len = 0;
    png_charp icc_name = nullptr;
    int icc_comp = 0;
    png_bytep icc_buf = nullptr;
    png_uint_32 icc_u32 = 0;
    if (png_get_iCCP(ctx->png, ctx->info, &icc_name, &icc_comp, &icc_buf, &icc_u32) && icc_buf &&
        icc_u32) {
        icc_ptr = icc_buf;
        icc_len = icc_u32;
    }

    if (out_depth == 8 && passes == 1 &&
        try_exact_premul_bgra_row(ctx->req, w, h, orient, icc_ptr != nullptr)) {
        ctx->g.row_buf = malloc(rowbytes);
        if (!ctx->g.row_buf) {
            ctx->status = -ENOMEM;
            longjmp(ctx->reader.env, 1);
        }
        for (uint32_t y = 0; y < h; ++y) {
            png_read_row(ctx->png, ctx->g.row_buf, nullptr);
            write_exact_premul_bgra_row(ctx->g.row_buf, w, ch, ctx->dst + (size_t)y * w * 4u);
        }
        png_read_end(ctx->png, ctx->end_info);
        return 0;
    }

    struct input_converter cv = {};
    ctx->status = pipeline_setup(&ctx->g.pipe, &cv, &ctx->g.scratch, ctx->req, w, h, ch, has_alpha,
                                 false, false, out_depth == 16 ? DEPTH_U16 : DEPTH_U8, orient,
                                 icc_ptr, icc_len, ctx->dst);
    if (ctx->status < 0)
        longjmp(ctx->reader.env, 1);

    if (passes > 1) {
        size_t img_bytes;
        if (ckd_mul(&img_bytes, rowbytes, (size_t)h) ||
            (ctx->req->memory_budget && img_bytes > ctx->req->memory_budget)) {
            ctx->status = -ENOMEM;
            longjmp(ctx->reader.env, 1);
        }
        void *mapped =
            mmap(nullptr, img_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        ctx->interlace_rows = malloc((size_t)h * sizeof(png_bytep));
        if (mapped == MAP_FAILED || !ctx->interlace_rows) {
            if (mapped != MAP_FAILED)
                munmap(mapped, img_bytes);
            ctx->status = -ENOMEM;
            longjmp(ctx->reader.env, 1);
        }
        ctx->interlace_img = mapped;
        ctx->interlace_bytes = img_bytes;
        for (uint32_t y = 0; y < h; ++y)
            ctx->interlace_rows[y] = ctx->interlace_img + (size_t)y * rowbytes;
        png_read_image(ctx->png, ctx->interlace_rows);
        png_read_end(ctx->png, ctx->end_info);
        for (uint32_t y = 0; y < h; ++y) {
            float *cur = ctx->g.pipe.lin_rows[y & 1u];
            convert_scanline_to_linear(&cv, ctx->interlace_rows[y], cur);
            stream_push_linear_row(&ctx->g.pipe, cur);
        }
    } else {
        ctx->g.row_buf = malloc(rowbytes);
        if (!ctx->g.row_buf) {
            ctx->status = -ENOMEM;
            longjmp(ctx->reader.env, 1);
        }
        for (uint32_t y = 0; y < h; ++y) {
            png_read_row(ctx->png, ctx->g.row_buf, nullptr);
            float *cur = ctx->g.pipe.lin_rows[y & 1u];
            convert_scanline_to_linear(&cv, ctx->g.row_buf, cur);
            stream_push_linear_row(&ctx->g.pipe, cur);
        }
        png_read_end(ctx->png, ctx->end_info);
    }

    stream_finish_rows(&ctx->g.pipe, ctx->g.pipe.lin_rows[(h - 1u) & 1u]);
    pipeline_commit_stage(&ctx->g.pipe);
    return 0;
}

static int decode_png(const struct gb_image_request *req, uint8_t *dst)
{
    struct png_ctx ctx = {
        .req = req,
        .dst = dst,
        .reader = {.fd = req->fd, .file_size = req->file_size},
    };
    ctx.png =
        png_create_read_struct(PNG_LIBPNG_VER_STRING, &ctx.reader, png_silent_err, png_silent_warn);
    if (!ctx.png)
        return -ENOMEM;
    ctx.info = png_create_info_struct(ctx.png);
    ctx.end_info = png_create_info_struct(ctx.png);
    if (!ctx.info || !ctx.end_info) {
        png_destroy_read_struct(&ctx.png, ctx.info ? &ctx.info : nullptr,
                                ctx.end_info ? &ctx.end_info : nullptr);
        return -ENOMEM;
    }

    int rc = decode_png_setjmp(&ctx);
    free(ctx.interlace_rows);
    if (ctx.interlace_img)
        munmap(ctx.interlace_img, ctx.interlace_bytes);
    png_destroy_read_struct(&ctx.png, &ctx.info, &ctx.end_info);
    decode_guard_free(&ctx.g);
    return rc;
}

/* ---- 8c. WebP (libwebp + libwebpdemux) ---- */
static int decode_webp(const struct gb_image_request *req, uint8_t *dst)
{
    if (req->file_size > SIZE_MAX || (req->memory_budget && req->file_size > req->memory_budget))
        return -ENOMEM;
    void *encoded = mmap(nullptr, (size_t)req->file_size, PROT_READ, MAP_PRIVATE, req->fd, 0);
    if (encoded == MAP_FAILED)
        return -errno;

    WebPData wd = {.bytes = encoded, .size = (size_t)req->file_size};
    WebPBitstreamFeatures feat = {};
    if (WebPGetFeatures(wd.bytes, wd.size, &feat) != VP8_STATUS_OK || feat.width <= 0 ||
        feat.height <= 0) {
        munmap(encoded, wd.size);
        return -EBADMSG;
    }
    uint32_t w = (uint32_t)feat.width, h = (uint32_t)feat.height;
    uint32_t ch = feat.has_alpha ? 4u : 3u;
    size_t raw_bytes;
    if (ckd_mul(&raw_bytes, (size_t)w * h, (size_t)ch) ||
        (req->memory_budget && (uint64_t)w * h * 4u > req->memory_budget)) {
        munmap(encoded, wd.size);
        return -ENOMEM;
    }

    int orient = 1;
    const uint8_t *icc_ptr = nullptr;
    size_t icc_len = 0;
    WebPDemuxer *dmux = WebPDemux(&wd);
    if (dmux) {
        uint32_t flags = WebPDemuxGetI(dmux, WEBP_FF_FORMAT_FLAGS);
        WebPChunkIterator chunk = {};
        if ((flags & ICCP_FLAG) && WebPDemuxGetChunk(dmux, "ICCP", 1, &chunk)) {
            icc_ptr = chunk.chunk.bytes;
            icc_len = chunk.chunk.size;
            WebPDemuxReleaseChunkIterator(&chunk);
        }
        if ((flags & EXIF_FLAG) && WebPDemuxGetChunk(dmux, "EXIF", 1, &chunk)) {
            const uint8_t *eb = chunk.chunk.bytes;
            size_t el = chunk.chunk.size;
            if (el > 6 && memcmp(eb, "Exif\0\0", 6) == 0)
                orient = parse_exif_orientation(eb + 6, el - 6u);
            else
                orient = parse_exif_orientation(eb, el);
            WebPDemuxReleaseChunkIterator(&chunk);
        }
    }

    void *pixels =
        mmap(nullptr, raw_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pixels == MAP_FAILED) {
        if (dmux)
            WebPDemuxDelete(dmux);
        munmap(encoded, wd.size);
        return -ENOMEM;
    }

    uint8_t *ok = ch == 4u ? WebPDecodeRGBAInto(wd.bytes, wd.size, pixels, raw_bytes, (int)(w * 4u))
                           : WebPDecodeRGBInto(wd.bytes, wd.size, pixels, raw_bytes, (int)(w * 3u));
    if (!ok) {
        munmap(pixels, raw_bytes);
        if (dmux)
            WebPDemuxDelete(dmux);
        munmap(encoded, wd.size);
        return -EBADMSG;
    }

    if (try_exact_premul_bgra_row(req, w, h, orient, icc_ptr != nullptr)) {
        for (uint32_t y = 0; y < h; ++y)
            write_exact_premul_bgra_row((const uint8_t *)pixels + (size_t)y * w * ch, w, ch,
                                        dst + (size_t)y * w * 4u);
        munmap(pixels, raw_bytes);
        if (dmux)
            WebPDemuxDelete(dmux);
        munmap(encoded, wd.size);
        return 0;
    }

    struct decode_guard g = {};
    struct input_converter cv = {};
    int rc = pipeline_setup(&g.pipe, &cv, &g.scratch, req, w, h, ch, ch == 4u, false, false,
                            DEPTH_U8, orient, icc_ptr, icc_len, dst);
    if (dmux)
        WebPDemuxDelete(dmux);
    munmap(encoded, wd.size);
    if (rc < 0) {
        munmap(pixels, raw_bytes);
        decode_guard_free(&g);
        return rc;
    }

    for (uint32_t y = 0; y < h; ++y) {
        float *cur = g.pipe.lin_rows[y & 1u];
        convert_scanline_to_linear(&cv, (const uint8_t *)pixels + (size_t)y * w * ch, cur);
        stream_push_linear_row(&g.pipe, cur);
    }
    munmap(pixels, raw_bytes);
    stream_finish_rows(&g.pipe, g.pipe.lin_rows[(h - 1u) & 1u]);
    pipeline_commit_stage(&g.pipe);
    decode_guard_free(&g);
    return 0;
}

/* ---- 8d. TIFF (libtiff via pread client callbacks, zero file mmap) ---- */
struct tiff_io {
    int fd;
    uint64_t size;
    uint64_t pos;
};

static tmsize_t tiff_read_cb(thandle_t h, void *buf, tmsize_t size)
{
    struct tiff_io *io = h;
    if (size < 0)
        return -1;
    uint64_t rem = io->pos < io->size ? io->size - io->pos : 0;
    size_t want = (uint64_t)size > rem ? (size_t)rem : (size_t)size;
    if (!want)
        return 0;
    ssize_t n;
    do
        n = pread(io->fd, buf, want, (off_t)io->pos);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1;
    io->pos += (uint64_t)n;
    return (tmsize_t)n;
}

static tmsize_t tiff_write_cb([[maybe_unused]] thandle_t h, [[maybe_unused]] void *buf,
                              [[maybe_unused]] tmsize_t size)
{
    return -1;
}

static toff_t tiff_seek_cb(thandle_t h, toff_t off, int whence)
{
    struct tiff_io *io = h;
    uint64_t base = whence == SEEK_SET ? 0 : (whence == SEEK_CUR ? io->pos : io->size);
    io->pos = base + (uint64_t)off;
    return (toff_t)io->pos;
}

static int tiff_close_cb([[maybe_unused]] thandle_t h)
{
    return 0;
}

static toff_t tiff_size_cb(thandle_t h)
{
    struct tiff_io *io = h;
    return (toff_t)io->size;
}

static int tiff_map_cb([[maybe_unused]] thandle_t h, [[maybe_unused]] void **base,
                       [[maybe_unused]] toff_t *size)
{
    return 0;
}

static void tiff_unmap_cb([[maybe_unused]] thandle_t h, [[maybe_unused]] void *base,
                          [[maybe_unused]] toff_t size)
{
}

static int decode_tiff(const struct gb_image_request *req, uint8_t *dst)
{
    struct tiff_io io = {.fd = req->fd, .size = req->file_size};
    TIFF *tif = TIFFClientOpen("wallpaper", "rm", &io, tiff_read_cb, tiff_write_cb, tiff_seek_cb,
                               tiff_close_cb, tiff_size_cb, tiff_map_cb, tiff_unmap_cb);
    if (!tif)
        return -EBADMSG;

    uint32_t w = 0, h = 0;
    uint16_t bps = 8, spp = 1, photo = PHOTOMETRIC_RGB, planar = PLANARCONFIG_CONTIG;
    uint16_t sample_fmt = SAMPLEFORMAT_UINT, orient_tag = ORIENTATION_TOPLEFT;
    if (!TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w) || !TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h) ||
        !w || !h || w > MAX_IMAGE_COORD || h > MAX_IMAGE_COORD) {
        TIFFClose(tif);
        return -EBADMSG;
    }
    if (req->memory_budget && (uint64_t)w * h * 4u > req->memory_budget) {
        TIFFClose(tif);
        return -ENOMEM;
    }
    (void)TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bps);
    (void)TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &spp);
    (void)TIFFGetFieldDefaulted(tif, TIFFTAG_PHOTOMETRIC, &photo);
    (void)TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar);
    (void)TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLEFORMAT, &sample_fmt);
    (void)TIFFGetFieldDefaulted(tif, TIFFTAG_ORIENTATION, &orient_tag);

    uint32_t icc_len = 0;
    void *icc_ptr = nullptr;
    (void)TIFFGetField(tif, TIFFTAG_ICCPROFILE, &icc_len, &icc_ptr);

    bool direct_strips = !TIFFIsTiled(tif) && planar == PLANARCONFIG_CONTIG &&
                         ((bps == 8 && sample_fmt == SAMPLEFORMAT_UINT) ||
                          (bps == 16 && sample_fmt == SAMPLEFORMAT_UINT) ||
                          (bps == 32 && sample_fmt == SAMPLEFORMAT_IEEEFP)) &&
                         ((photo == PHOTOMETRIC_RGB && (spp == 3 || spp == 4)) ||
                          (photo == PHOTOMETRIC_MINISBLACK && (spp == 1 || spp == 2)) ||
                          (photo == PHOTOMETRIC_SEPARATED && spp == 4 && bps == 8));

    struct decode_guard g = {};
    struct input_converter cv = {};

    if (direct_strips) {
        enum sample_depth depth = bps == 32 ? DEPTH_F32 : (bps == 16 ? DEPTH_U16 : DEPTH_U8);
        bool has_alpha = (photo != PHOTOMETRIC_SEPARATED) && (spp == 2 || spp == 4);
        bool is_cmyk = (photo == PHOTOMETRIC_SEPARATED);
        int rc = pipeline_setup(&g.pipe, &cv, &g.scratch, req, w, h, spp, has_alpha, is_cmyk, true,
                                depth, (int)orient_tag, icc_ptr, icc_len, dst);
        if (rc < 0) {
            TIFFClose(tif);
            decode_guard_free(&g);
            return rc;
        }

        tmsize_t strip_sz = TIFFStripSize(tif);
        uint32_t rows_per_strip = 0;
        (void)TIFFGetFieldDefaulted(tif, TIFFTAG_ROWSPERSTRIP, &rows_per_strip);
        if (strip_sz <= 0 || !rows_per_strip) {
            TIFFClose(tif);
            decode_guard_free(&g);
            return -EBADMSG;
        }
        size_t row_bytes = (size_t)w * spp * (bps / 8u);
        g.row_buf = malloc((size_t)strip_sz);
        if (!g.row_buf) {
            TIFFClose(tif);
            decode_guard_free(&g);
            return -ENOMEM;
        }

        uint32_t n_strips = TIFFNumberOfStrips(tif);
        uint32_t y = 0;
        for (uint32_t s = 0; s < n_strips && y < h; ++s) {
            uint32_t rows_here = h - y < rows_per_strip ? h - y : rows_per_strip;
            tmsize_t expected = (tmsize_t)((size_t)rows_here * row_bytes);
            tmsize_t got = TIFFReadEncodedStrip(tif, s, g.row_buf, strip_sz);
            if (got < expected) {
                TIFFClose(tif);
                decode_guard_free(&g);
                return -EBADMSG;
            }
            for (uint32_t r = 0; r < rows_here; ++r, ++y) {
                float *cur = g.pipe.lin_rows[y & 1u];
                convert_scanline_to_linear(&cv, g.row_buf + (size_t)r * row_bytes, cur);
                stream_push_linear_row(&g.pipe, cur);
            }
        }
        TIFFClose(tif);
        stream_finish_rows(&g.pipe, g.pipe.lin_rows[(h - 1u) & 1u]);
        pipeline_commit_stage(&g.pipe);
        decode_guard_free(&g);
        return 0;
    }

    /* Fallback for tiled / YCbCr / palette / separated exotic TIFFs */
    size_t rgba_bytes;
    if (ckd_mul(&rgba_bytes, (size_t)w * h, 4u)) {
        TIFFClose(tif);
        return -ENOMEM;
    }
    uint32_t *rgba =
        mmap(nullptr, rgba_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (rgba == MAP_FAILED) {
        TIFFClose(tif);
        return -ENOMEM;
    }
    if (!TIFFReadRGBAImageOriented(tif, w, h, rgba, ORIENTATION_TOPLEFT, 1)) {
        munmap(rgba, rgba_bytes);
        TIFFClose(tif);
        return -EBADMSG;
    }
    TIFFClose(tif);

    int rc = pipeline_setup(&g.pipe, &cv, &g.scratch, req, w, h, 4u, true, false, false, DEPTH_U8,
                            1, nullptr, 0, dst);
    if (rc < 0) {
        munmap(rgba, rgba_bytes);
        decode_guard_free(&g);
        return rc;
    }
    for (uint32_t y = 0; y < h; ++y) {
        float *cur = g.pipe.lin_rows[y & 1u];
        convert_scanline_to_linear(&cv, (const uint8_t *)rgba + (size_t)y * w * 4u, cur);
        stream_push_linear_row(&g.pipe, cur);
    }
    munmap(rgba, rgba_bytes);
    stream_finish_rows(&g.pipe, g.pipe.lin_rows[(h - 1u) & 1u]);
    pipeline_commit_stage(&g.pipe);
    decode_guard_free(&g);
    return 0;
}

/* ---- 8e. SVG / SVGZ (SkSVGDOM via libgaybar-media) ---- */
static int decode_svg(const struct gb_image_request *req, uint8_t *dst)
{
    if (req->file_size > 32u * 1024u * 1024u)
        return -EFBIG;
    void *encoded = mmap(nullptr, (size_t)req->file_size, PROT_READ, MAP_PRIVATE, req->fd, 0);
    if (encoded == MAP_FAILED)
        return -errno;

    double iw = 0.0, ih = 0.0;
    int rc = gb_media_svg_probe(encoded, (size_t)req->file_size, &iw, &ih);
    if (rc < 0 || iw <= 0.0 || ih <= 0.0) {
        munmap(encoded, (size_t)req->file_size);
        return rc < 0 ? rc : -EBADMSG;
    }

    double sx = (double)req->width / iw;
    double sy = (double)req->height / ih;
    double scale = req->fit == GB_IMAGE_FIT ? fmin(sx, sy) : fmax(sx, sy);
    double min_dim = fmin(iw, ih);
    if (min_dim > 0.0 && scale < 1.0 / min_dim)
        scale = 1.0 / min_dim;
    uint32_t rw = (uint32_t)fmax(1.0, round(iw * scale));
    uint32_t rh = (uint32_t)fmax(1.0, round(ih * scale));
    if (rw > 16384u || rh > 16384u) {
        double clamp_s = 16384.0 / (rw > rh ? iw * scale : ih * scale);
        rw = (uint32_t)fmax(1.0, floor((double)rw * clamp_s));
        rh = (uint32_t)fmax(1.0, floor((double)rh * clamp_s));
    }
    size_t raster_bytes;
    if (ckd_mul(&raster_bytes, (size_t)rw * rh, 4u) ||
        (req->memory_budget && raster_bytes > req->memory_budget)) {
        munmap(encoded, (size_t)req->file_size);
        return -ENOMEM;
    }
    uint8_t *raster =
        mmap(nullptr, raster_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raster == MAP_FAILED) {
        munmap(encoded, (size_t)req->file_size);
        return -ENOMEM;
    }

    rc = gb_media_svg_rasterize(encoded, (size_t)req->file_size, rw, rh, raster, (size_t)rw * 4u);
    munmap(encoded, (size_t)req->file_size);
    if (rc < 0) {
        munmap(raster, raster_bytes);
        return rc;
    }

    struct decode_guard g = {};
    struct input_converter cv = {};
    rc = pipeline_setup(&g.pipe, &cv, &g.scratch, req, rw, rh, 4u, true, false, false, DEPTH_U8, 1,
                        nullptr, 0, dst);
    if (rc < 0) {
        munmap(raster, raster_bytes);
        decode_guard_free(&g);
        return rc;
    }
    for (uint32_t y = 0; y < rh; ++y) {
        float *cur = g.pipe.lin_rows[y & 1u];
        convert_scanline_to_linear(&cv, raster + (size_t)y * rw * 4u, cur);
        stream_push_linear_row(&g.pipe, cur);
    }
    munmap(raster, raster_bytes);
    stream_finish_rows(&g.pipe, g.pipe.lin_rows[(rh - 1u) & 1u]);
    pipeline_commit_stage(&g.pipe);
    decode_guard_free(&g);
    return 0;
}

/* ---- 8f. Binary PNM (P5 PGM / P6 PPM) ---- */
static int decode_pnm(const struct gb_image_request *req, const uint8_t *prefix, size_t prefix_len,
                      uint8_t *dst)
{
    uint32_t w = 0, h = 0, maxval = 0, bands = 0;
    size_t data_off = 0;
    if (!parse_pnm_header(prefix, prefix_len, &w, &h, &maxval, &bands, &data_off))
        return -EBADMSG;
    size_t bps = maxval > 255u ? 2u : 1u;
    uint64_t total_data;
    if (ckd_mul(&total_data, (uint64_t)w * h, (uint64_t)bands * bps) ||
        req->file_size < (uint64_t)data_off + total_data)
        return -EBADMSG;
    if (req->memory_budget && (uint64_t)w * h * 4u > req->memory_budget)
        return -ENOMEM;

    size_t row_bytes = (size_t)w * bands * bps;
    struct decode_guard g = {};
    g.row_buf = malloc(row_bytes);
    if (!g.row_buf)
        return -ENOMEM;

    if (maxval == 255u && try_exact_premul_bgra_row(req, w, h, 1, false)) {
        for (uint32_t y = 0; y < h; ++y) {
            if (!pread_exact(req->fd, g.row_buf, row_bytes,
                             (uint64_t)data_off + (uint64_t)y * row_bytes)) {
                decode_guard_free(&g);
                return -EBADMSG;
            }
            write_exact_premul_bgra_row(g.row_buf, w, bands, dst + (size_t)y * w * 4u);
        }
        decode_guard_free(&g);
        return 0;
    }

    struct input_converter cv = {};
    int rc = pipeline_setup(&g.pipe, &cv, &g.scratch, req, w, h, bands, false, false, false,
                            bps == 2u ? DEPTH_U16 : DEPTH_U8, 1, nullptr, 0, dst);
    if (rc < 0) {
        decode_guard_free(&g);
        return rc;
    }
    for (uint32_t y = 0; y < h; ++y) {
        if (!pread_exact(req->fd, g.row_buf, row_bytes,
                         (uint64_t)data_off + (uint64_t)y * row_bytes)) {
            decode_guard_free(&g);
            return -EBADMSG;
        }
        if (bps == 2u) {
            uint16_t *u16 = (uint16_t *)(void *)g.row_buf;
            for (size_t i = 0; i < (size_t)w * bands; ++i) {
                uint16_t v = get_be16(g.row_buf + 2 * i);
                u16[i] = maxval == 65535u
                             ? v
                             : (uint16_t)(((uint32_t)v * 65535u + maxval / 2u) / maxval);
            }
        } else if (maxval != 255u) {
            for (size_t i = 0; i < (size_t)w * bands; ++i)
                g.row_buf[i] = (uint8_t)(((uint32_t)g.row_buf[i] * 255u + maxval / 2u) / maxval);
        }
        float *cur = g.pipe.lin_rows[y & 1u];
        convert_scanline_to_linear(&cv, g.row_buf, cur);
        stream_push_linear_row(&g.pipe, cur);
    }
    stream_finish_rows(&g.pipe, g.pipe.lin_rows[(h - 1u) & 1u]);
    pipeline_commit_stage(&g.pipe);
    decode_guard_free(&g);
    return 0;
}

/* =========================================================================
 * 9. Public Entry Point
 * ========================================================================= */

int gb_image_prepare(const struct gb_image_request *req, uint8_t *dst, char err_buf[static 128])
{
    err_buf[0] = '\0';
    if (!req || !dst || req->fd < 0 || !req->file_size || !req->width || !req->height ||
        req->width > MAX_IMAGE_COORD || req->height > MAX_IMAGE_COORD ||
        req->fit > GB_IMAGE_STRETCH || req->crop > GB_IMAGE_CROP_HIGH) {
        snprintf(err_buf, 128, "invalid image preparation parameters");
        return -EINVAL;
    }

    ensure_tables_initialized();

    uint8_t prefix[4096] = {};
    size_t n = req->file_size < sizeof(prefix) ? (size_t)req->file_size : sizeof(prefix);
    if (!pread_exact(req->fd, prefix, n, 0)) {
        snprintf(err_buf, 128, "failed to read image header");
        return -EIO;
    }

    int rc = -EBADMSG;
    if (prefix[0] == 0xFF && n >= 2 && prefix[1] == 0xD8)
        rc = decode_jpeg(req, dst);
    else if (prefix[0] == 137 && n >= 8 && memcmp(prefix, "\x89PNG\r\n\x1a\n", 8) == 0)
        rc = decode_png(req, dst);
    else if (n >= 12 && memcmp(prefix, "RIFF", 4) == 0 && memcmp(prefix + 8, "WEBP", 4) == 0)
        rc = decode_webp(req, dst);
    else if (n >= 4 &&
             ((prefix[0] == 'I' && prefix[1] == 'I') || (prefix[0] == 'M' && prefix[1] == 'M')))
        rc = decode_tiff(req, dst);
    else if (n >= 7 && prefix[0] == 'P' && (prefix[1] == '5' || prefix[1] == '6'))
        rc = decode_pnm(req, prefix, n, dst);
    else if (looks_like_svg_prefix(prefix, n))
        rc = decode_svg(req, dst);

    if (rc < 0)
        snprintf(err_buf, 128, "%s",
                 rc == -EBADMSG ? "corrupt, unsupported, or truncated image stream"
                                : strerror(-rc));
    return rc;
}
