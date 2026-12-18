#language slang 2026
module wall_source_decode;
import liquidglass;

// O(1) lossless 8x8 tile decoder for compressed device-local wallpaper SSBOs.
// Modes: 0=CONSTANT, 1=PALETTE_1BIT, 2=PALETTE_2BIT, 3=DELTA_8X8 (G, R-G, B-G),
// 4=DELTA_4X4 (half-word aligned 4x4 sub-tiles), 5=PLANAR_8X8 (delta + linear
// plane prediction), 6=SPLIT_2 (8x4 or 4x8 halves), 7=RAW (RGB8 or RGBA8).
// When srcMeta.x == 0, falls back to direct UNORM8 texture fetch.
public half4 loadSourcePixel(int2 p, Texture2D<half4> tex, StructuredBuffer<uint> buf0,
                             StructuredBuffer<uint> buf1, uint4 srcMeta)
{
    if (srcMeta.x == 0u)
        return unorm8TexelHalf(tex.Load(int3(p, 0)));

    uint ux = uint(p.x);
    uint uy = uint(p.y);
    uint tx = ux >> 3u;
    uint ty = uy >> 3u;
    uint lx = ux & 7u;
    uint ly = uy & 7u;
    uint tile_idx = ty * srcMeta.w + tx;
    uint2 hdr = uint2(buf0[tile_idx * 2u], buf0[tile_idx * 2u + 1u]);
    uint mode = hdr.x & 7u;
    uint word_off = hdr.x >> 6u;
    uint local_idx = (ly << 3u) | lx;
    uint rgba = 0u;

    if (mode == 0u) {
        rgba = hdr.y;
    } else if (mode == 1u) {
        uint bit = (local_idx < 32u) ? ((buf1[word_off + 1u] >> local_idx) & 1u)
                                     : ((buf1[word_off + 2u] >> (local_idx - 32u)) & 1u);
        rgba = (bit == 0u) ? hdr.y : buf1[word_off];
    } else if (mode == 2u) {
        uint w = buf1[word_off + 3u + (local_idx >> 4u)];
        uint ci = (w >> ((local_idx & 15u) * 2u)) & 3u;
        rgba = (ci == 0u) ? hdr.y : buf1[word_off + ci - 1u];
    } else if (mode == 3u || mode == 5u) {
        uint b_g = (hdr.y >> 24u) & 15u;
        uint b_dr = (hdr.y >> 28u) & 15u;
        uint b_db = (hdr.x >> 3u) & 7u;
        uint bpp = b_g + b_dr + b_db;
        uint data_off = word_off + ((mode == 5u) ? 1u : 0u);
        uint packed = 0u;
        if (bpp > 0u) {
            uint bit_pos = local_idx * bpp;
            uint w_idx = data_off + (bit_pos >> 5u);
            uint sh = bit_pos & 31u;
            packed = buf1[w_idx] >> sh;
            if (sh + bpp > 32u)
                packed |= buf1[w_idx + 1u] << (32u - sh);
        }
        uint dg = packed & ((1u << b_g) - 1u);
        uint ddr = (packed >> b_g) & ((1u << b_dr) - 1u);
        uint ddb = (packed >> (b_g + b_dr)) & ((1u << b_db) - 1u);
        int pred_g = 0;
        int pred_dr = 0;
        int pred_db = 0;
        if (mode == 5u) {
            uint sw = buf1[word_off];
            int dx_g  = int(sw << 26u) >> 26;
            int dy_g  = int(sw << 20u) >> 26;
            int dx_dr = int(sw << 15u) >> 27;
            int dy_dr = int(sw << 10u) >> 27;
            int dx_db = int(sw << 5u)  >> 27;
            int dy_db = int(sw)        >> 27;
            int ilx = int(lx);
            int ily = int(ly);
            pred_g  = (dx_g  * ilx + dy_g  * ily + 2) >> 2;
            pred_dr = (dx_dr * ilx + dy_dr * ily + 2) >> 2;
            pred_db = (dx_db * ilx + dy_db * ily + 2) >> 2;
        }
        uint g = uint(int((hdr.y & 255u) + dg) + pred_g) & 255u;
        uint r = uint(int(g + ((hdr.y >> 8u) & 255u) + ddr) + pred_dr) & 255u;
        uint b = uint(int(g + ((hdr.y >> 16u) & 255u) + ddb) + pred_db) & 255u;
        rgba = r | (g << 8u) | (b << 16u) | 0xff000000u;
    } else if (mode == 6u) {
        uint h1 = buf1[word_off];
        uint dir = h1 >> 31u;
        uint sb = (dir == 0u) ? (ly >> 2u) : (lx >> 2u);
        uint sub_px = (dir == 0u) ? (((ly & 3u) << 3u) | lx) : ((ly << 2u) | (lx & 3u));
        uint bg0 = (hdr.y >> 24u) & 7u;
        uint bdr0 = (hdr.y >> 27u) & 7u;
        uint bdb0 = (hdr.x >> 3u) & 7u;
        uint shdr, b_g, b_dr, b_db, data_off;
        if (sb == 0u) {
            shdr = hdr.y;
            b_g = bg0;
            b_dr = bdr0;
            b_db = bdb0;
            data_off = word_off + 1u;
        } else {
            shdr = h1;
            b_g = (h1 >> 24u) & 7u;
            b_dr = (h1 >> 27u) & 7u;
            b_db = (hdr.y >> 30u) | (((h1 >> 30u) & 1u) << 2u);
            data_off = word_off + 1u + bg0 + bdr0 + bdb0;
        }
        uint bpp = b_g + b_dr + b_db;
        uint packed = 0u;
        if (bpp > 0u) {
            uint bit_pos = sub_px * bpp;
            uint w_idx = data_off + (bit_pos >> 5u);
            uint sh = bit_pos & 31u;
            packed = buf1[w_idx] >> sh;
            if (sh + bpp > 32u)
                packed |= buf1[w_idx + 1u] << (32u - sh);
        }
        uint dg = packed & ((1u << b_g) - 1u);
        uint ddr = (packed >> b_g) & ((1u << b_dr) - 1u);
        uint ddb = (packed >> (b_g + b_dr)) & ((1u << b_db) - 1u);
        uint g = ((shdr & 255u) + dg) & 255u;
        uint r = (g + ((shdr >> 8u) & 255u) + ddr) & 255u;
        uint b = (g + ((shdr >> 16u) & 255u) + ddb) & 255u;
        rgba = r | (g << 8u) | (b << 16u) | 0xff000000u;
    } else if (mode == 4u) {
        uint sb = ((ly >> 2u) << 1u) | (lx >> 2u);
        uint sub_px = ((ly & 3u) << 2u) | (lx & 3u);
        uint off1 = (((hdr.x >> 3u) & 7u) << 2u) | (hdr.y & 3u);
        uint hw = (sb == 0u) ? 0u
                : ((sb == 1u) ? off1
                : ((sb == 2u) ? ((hdr.y >> 2u) & 63u) : ((hdr.y >> 8u) & 127u)));
        uint hw_w = word_off + (hw >> 1u);
        uint sub_hdr = ((hw & 1u) == 0u)
            ? buf1[hw_w]
            : ((buf1[hw_w] >> 16u) | (buf1[hw_w + 1u] << 16u));
        uint b_g = (sub_hdr >> 24u) & 15u;
        uint b_dr = (sub_hdr >> 28u) & 15u;
        uint b_db = (hdr.y >> (15u + sb * 4u)) & 15u;
        uint bpp = b_g + b_dr + b_db;
        uint packed = 0u;
        if (bpp > 0u) {
            uint bit_pos = (hw + 2u) * 16u + sub_px * bpp;
            uint w_idx = word_off + (bit_pos >> 5u);
            uint sh = bit_pos & 31u;
            packed = buf1[w_idx] >> sh;
            if (sh + bpp > 32u)
                packed |= buf1[w_idx + 1u] << (32u - sh);
        }
        uint dg = packed & ((1u << b_g) - 1u);
        uint ddr = (packed >> b_g) & ((1u << b_dr) - 1u);
        uint ddb = (packed >> (b_g + b_dr)) & ((1u << b_db) - 1u);
        uint g = ((sub_hdr & 255u) + dg) & 255u;
        uint r = (g + ((sub_hdr >> 8u) & 255u) + ddr) & 255u;
        uint b = (g + ((sub_hdr >> 16u) & 255u) + ddb) & 255u;
        rgba = r | (g << 8u) | (b << 16u) | 0xff000000u;
    } else {
        if (((hdr.x >> 3u) & 1u) == 0u) {
            uint byte_off = local_idx * 3u;
            uint w_idx = word_off + (byte_off >> 2u);
            uint sh = (byte_off & 3u) * 8u;
            uint rgb = buf1[w_idx] >> sh;
            if (sh > 8u)
                rgb |= buf1[w_idx + 1u] << (32u - sh);
            rgba = (rgb & 0x00ffffffu) | 0xff000000u;
        } else {
            rgba = buf1[word_off + local_idx];
        }
    }

    // Division-free exact RNE-half conversion for UNORM8 bytes (matches unormByteHalfBits for all 256 values).
    uint br = rgba & 255u;
    uint bg = (rgba >> 8u) & 255u;
    uint bb = (rgba >> 16u) & 255u;
    uint ba = rgba >> 24u;
    uint hr = 0u;
    if (br != 0u) {
        uint top = uint(firstbithigh(br));
        uint x = (br << (18u - top)) + 127u;
        hr = ((top + 7u) << 10u) + (((x + 1u + (x >> 8u) + (x >> 16u)) >> 8u) - 1024u);
    }
    uint hg = 0u;
    if (bg != 0u) {
        uint top = uint(firstbithigh(bg));
        uint x = (bg << (18u - top)) + 127u;
        hg = ((top + 7u) << 10u) + (((x + 1u + (x >> 8u) + (x >> 16u)) >> 8u) - 1024u);
    }
    uint hb = 0u;
    if (bb != 0u) {
        uint top = uint(firstbithigh(bb));
        uint x = (bb << (18u - top)) + 127u;
        hb = ((top + 7u) << 10u) + (((x + 1u + (x >> 8u) + (x >> 16u)) >> 8u) - 1024u);
    }
    uint ha = 0x3c00u;
    if (ba != 255u) {
        ha = 0u;
        if (ba != 0u) {
            uint top = uint(firstbithigh(ba));
            uint x = (ba << (18u - top)) + 127u;
            ha = ((top + 7u) << 10u) + (((x + 1u + (x >> 8u) + (x >> 16u)) >> 8u) - 1024u);
        }
    }
    float2 rg = unpackHalf2x16ToFloat(hr | (hg << 16u));
    float2 ba_f = unpackHalf2x16ToFloat(hb | (ha << 16u));
    return half4(half(rg.x), half(rg.y), half(ba_f.x), half(ba_f.y));
}
