/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Compact CPU BC1..BC5 (+ BC7) block decoders for iOS Metal devices without hardware BCn sampling. */
#ifndef SNX_MTL_BCN_H
#define SNX_MTL_BCN_H
#include <stdint.h>
#include <string.h>

static inline uint8_t bcn_clamp_u8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

static inline void bcn_unpack_565(uint16_t c, uint8_t* r, uint8_t* g, uint8_t* b) {
    uint32_t r5 = (c >> 11) & 31u;
    uint32_t g6 = (c >> 5) & 63u;
    uint32_t b5 = c & 31u;
    *r = (uint8_t)((r5 << 3) | (r5 >> 2));
    *g = (uint8_t)((g6 << 2) | (g6 >> 4));
    *b = (uint8_t)((b5 << 3) | (b5 >> 2));
}

static inline void bcn_decode_color_block(const uint8_t* blk, uint8_t out_rgba[16 * 4], int bc1_alpha) {
    uint16_t c0 = (uint16_t)(blk[0] | (blk[1] << 8));
    uint16_t c1 = (uint16_t)(blk[2] | (blk[3] << 8));
    uint8_t pal[4][4];
    bcn_unpack_565(c0, &pal[0][0], &pal[0][1], &pal[0][2]); pal[0][3] = 255;
    bcn_unpack_565(c1, &pal[1][0], &pal[1][1], &pal[1][2]); pal[1][3] = 255;
    if (c0 > c1 || !bc1_alpha) {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)((2 * pal[0][i] + pal[1][i] + 1) / 3);
            pal[3][i] = (uint8_t)((pal[0][i] + 2 * pal[1][i] + 1) / 3);
        }
        pal[2][3] = 255;
        pal[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = (uint8_t)((pal[0][i] + pal[1][i]) >> 1);
            pal[3][i] = 0;
        }
        pal[2][3] = 255;
        pal[3][3] = 0;
    }
    uint32_t bits = (uint32_t)blk[4] | ((uint32_t)blk[5] << 8) | ((uint32_t)blk[6] << 16) | ((uint32_t)blk[7] << 24);
    for (int i = 0; i < 16; i++) {
        uint32_t idx = (bits >> (i * 2)) & 3u;
        out_rgba[i * 4 + 0] = pal[idx][0];
        out_rgba[i * 4 + 1] = pal[idx][1];
        out_rgba[i * 4 + 2] = pal[idx][2];
        out_rgba[i * 4 + 3] = pal[idx][3];
    }
}

static inline void bcn_decode_alpha_unorm(const uint8_t* blk, uint8_t out_a[16]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint8_t pal[8];
    pal[0] = a0;
    pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1 + 3) / 7);
    } else {
        for (int i = 1; i <= 4; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1 + 2) / 5);
        pal[6] = 0;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)blk[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out_a[i] = pal[(bits >> (i * 3)) & 7u];
}

static inline void bcn_decode_bc1_to_rgba8(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h) {
    uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint8_t rgba[64];
            bcn_decode_color_block(src + ((size_t)by * bw + bx) * 8u, rgba, 1);
            for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                uint32_t copy_w = (w - bx * 4 < 4) ? (w - bx * 4) : 4;
                memcpy(dst + ((size_t)(by * 4 + y) * w + bx * 4) * 4u, rgba + y * 16u, copy_w * 4u);
            }
        }
    }
}

static inline void bcn_decode_bc2_to_rgba8(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h) {
    uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* blk = src + ((size_t)by * bw + bx) * 16u;
            uint8_t rgba[64];
            bcn_decode_color_block(blk + 8, rgba, 0);
            for (int i = 0; i < 16; i++) {
                uint8_t a4 = (blk[i >> 1] >> ((i & 1) * 4)) & 0xFu;
                rgba[i * 4 + 3] = (uint8_t)((a4 << 4) | a4);
            }
            for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                uint32_t copy_w = (w - bx * 4 < 4) ? (w - bx * 4) : 4;
                memcpy(dst + ((size_t)(by * 4 + y) * w + bx * 4) * 4u, rgba + y * 16u, copy_w * 4u);
            }
        }
    }
}

static inline void bcn_decode_bc3_to_rgba8(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h) {
    uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* blk = src + ((size_t)by * bw + bx) * 16u;
            uint8_t a[16], rgba[64];
            bcn_decode_alpha_unorm(blk, a);
            bcn_decode_color_block(blk + 8, rgba, 0);
            for (int i = 0; i < 16; i++) rgba[i * 4 + 3] = a[i];
            for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                uint32_t copy_w = (w - bx * 4 < 4) ? (w - bx * 4) : 4;
                memcpy(dst + ((size_t)(by * 4 + y) * w + bx * 4) * 4u, rgba + y * 16u, copy_w * 4u);
            }
        }
    }
}

static inline void bcn_decode_bc4_to_r8(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h) {
    uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint8_t r[16];
            bcn_decode_alpha_unorm(src + ((size_t)by * bw + bx) * 8u, r);
            for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                uint32_t copy_w = (w - bx * 4 < 4) ? (w - bx * 4) : 4;
                memcpy(dst + (size_t)(by * 4 + y) * w + bx * 4, r + y * 4u, copy_w);
            }
        }
    }
}

static inline void bcn_decode_bc5_to_rg8(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h) {
    uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* blk = src + ((size_t)by * bw + bx) * 16u;
            uint8_t r[16], g[16];
            bcn_decode_alpha_unorm(blk, r);
            bcn_decode_alpha_unorm(blk + 8, g);
            for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                for (uint32_t x = 0; x < 4 && bx * 4 + x < w; x++) {
                    size_t o = ((size_t)(by * 4 + y) * w + bx * 4 + x) * 2u;
                    dst[o + 0] = r[y * 4 + x];
                    dst[o + 1] = g[y * 4 + x];
                }
            }
        }
    }
}

/* BC7 decoder (modes 0..7) -> RGBA8 */
static inline uint32_t bc7_bits(const uint8_t* b, int* pos, int n) {
    if (n <= 0) return 0;
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        int bit = (*pos)++;
        v |= (uint32_t)((b[bit >> 3] >> (bit & 7)) & 1u) << i;
    }
    return v;
}

static inline uint8_t bc7_unq(uint32_t v, int bits) {
    uint32_t shifted = v << (8 - bits);
    return (uint8_t)(shifted | (shifted >> bits));
}

static inline uint8_t bc7_lerp(uint8_t a, uint8_t b, uint32_t idx, int ibits) {
    static const uint32_t w2[4]  = {0, 21, 43, 64};
    static const uint32_t w3[8]  = {0, 9, 18, 27, 37, 46, 55, 64};
    static const uint32_t w4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    uint32_t w = (ibits == 2) ? w2[idx & 3u] : (ibits == 3) ? w3[idx & 7u] : w4[idx & 15u];
    return (uint8_t)(((64u - w) * a + w * b + 32u) >> 6);
}

static inline void bcn_decode_bc7_block(const uint8_t* blk, uint8_t out_rgba[64]) {
    static const uint8_t nsub[8]  = {3, 2, 3, 2, 1, 1, 1, 2};
    static const uint8_t pbits[8] = {4, 6, 6, 6, 0, 0, 0, 6};
    static const uint8_t cbits[8] = {4, 6, 5, 7, 5, 7, 7, 5};
    static const uint8_t abits[8] = {0, 0, 0, 0, 6, 8, 7, 5};
    static const uint8_t ibits_c[8] = {3, 3, 2, 2, 2, 2, 4, 2};
    static const uint8_t ibits_a[8] = {0, 0, 0, 0, 3, 2, 4, 2};
    static const uint8_t pb_mode[8] = {1, 2, 0, 1, 0, 0, 1, 1}; /* 1=per-ep, 2=shared, 0=none */
    static const uint16_t part2[64] = {
        0xCCCC,0x8888,0xEEEE,0xECC8,0xC880,0xFEEC,0xFEC8,0xEC80,
        0xC800,0xFFEC,0xFE80,0xE800,0xFFE8,0xFF00,0xFFF0,0xF000,
        0xF710,0x008E,0x7100,0x08CE,0x008C,0x7310,0x3100,0x8CCE,
        0x088C,0x3110,0x6666,0x366C,0x17E8,0x0FF0,0x718E,0x399C,
        0xAAAA,0xF0F0,0x5A5A,0x33CC,0x3C3C,0x55AA,0x9696,0xA55A,
        0x73CE,0x13C8,0x324C,0x3BDC,0x6996,0xC33C,0x9966,0x0660,
        0x0272,0x04E4,0x4E40,0x2720,0xC936,0x936C,0x39C6,0x639C,
        0x9336,0x9CC6,0x817E,0xE718,0xCCF0,0x0FCC,0x7744,0xEE22
    };
    static const uint8_t anc2[64] = {
        15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,15,
        15, 2, 8, 2, 2, 8, 8,15, 2, 8, 2, 2, 8, 8, 2, 2,
        15,15, 6, 8, 2, 8,15,15, 2, 8, 2, 2, 2,15,15, 6,
         6, 2, 6, 8,15,15, 2, 2,15,15,15,15,15, 2, 2,15
    };
    static const uint32_t part3[64] = {
        0xAA685050,0x6A5A5040,0x5A5A4200,0x5450A0A8,0xA5A50000,0xA0A05050,0x5555A0A0,0x5A5A5050,
        0xAA550000,0xAA555500,0xAAAA5500,0x90909090,0x94949494,0xA4A4A4A4,0xA9A59450,0x2A0A4250,
        0xA5945040,0x0A425054,0xA5A5A500,0x55A0A0A0,0xA8A85454,0x6A6A4040,0xA4A45000,0x1A1A0500,
        0x0050A4A4,0xAAA59090,0x14696914,0x69691400,0xA08585A0,0xAA821414,0x50A4A450,0x6A5A0200,
        0xA9A58000,0x5090A0A8,0xA8A09050,0x24242424,0x00AA5500,0x24924924,0x24499224,0x50A50A50,
        0x500AA550,0xAAAA4444,0x66660000,0xA5A0A5A0,0x50A050A0,0x69286928,0x44AAAA44,0x66666600,
        0xAA444444,0x54A854A8,0x95809580,0x96969600,0xA85454A8,0x80959580,0xAA141414,0x96960000,
        0xAAAA1414,0xA05050A0,0xA0A5A5A0,0x50A5A550,0x00AA00AA,0x5050AAAA,0x4444AAAA,0x555500AA
    };
    static const uint8_t anc3a[64] = {
         3, 3,15,15, 8, 3,15,15, 8, 8, 6, 6, 6, 5, 3, 3,
         3, 3, 8,15, 3, 3, 6,10, 5, 8, 8, 6, 8, 5,15,15,
         8,15, 3, 5, 6,10, 8,15,15, 3,15, 5,15,15,15,15,
         3,15, 5, 5, 5, 8, 5,10, 5,10, 8,13,15,12, 3, 3
    };
    static const uint8_t anc3b[64] = {
        15, 8, 8, 3,15,15, 3, 8,15,15,15,15,15,15,15, 8,
        15, 8,15, 5,15, 8,15, 5,15,15,15,15,15,15, 8, 8,
        15, 3,15,15,15,15,15, 5, 8,15, 8,15, 5,15, 8, 8,
        15, 8,15,15,15,15,15,15,15,15,15,15, 8,15,15, 8
    };

    int pos = 0;
    int mode = -1;
    for (int m = 0; m < 8; m++) {
        if (bc7_bits(blk, &pos, 1)) { mode = m; break; }
    }
    if (mode < 0) {
        memset(out_rgba, 0, 64);
        return;
    }

    uint32_t part = pbits[mode] ? bc7_bits(blk, &pos, pbits[mode]) : 0;
    uint32_t rot = (mode == 4 || mode == 5) ? bc7_bits(blk, &pos, 2) : 0;
    uint32_t isel = (mode == 4) ? bc7_bits(blk, &pos, 1) : 0;
    int ns = nsub[mode];
    int ne = ns * 2;
    uint8_t ep[6][4];
    memset(ep, 255, sizeof ep);

    for (int ch = 0; ch < 3; ch++)
        for (int e = 0; e < ne; e++)
            ep[e][ch] = (uint8_t)bc7_bits(blk, &pos, cbits[mode]);
    if (abits[mode]) {
        for (int e = 0; e < ne; e++)
            ep[e][3] = (uint8_t)bc7_bits(blk, &pos, abits[mode]);
    }
    int pb_type = pb_mode[mode];
    int cb = cbits[mode], ab = abits[mode];
    if (pb_type == 1) {
        for (int e = 0; e < ne; e++) {
            uint32_t p = bc7_bits(blk, &pos, 1);
            for (int ch = 0; ch < 3; ch++) ep[e][ch] = bc7_unq((ep[e][ch] << 1) | p, cb + 1);
            if (ab) ep[e][3] = bc7_unq((ep[e][3] << 1) | p, ab + 1);
        }
    } else if (pb_type == 2) {
        for (int s = 0; s < ns; s++) {
            uint32_t p = bc7_bits(blk, &pos, 1);
            for (int k = 0; k < 2; k++) {
                int e = s * 2 + k;
                for (int ch = 0; ch < 3; ch++) ep[e][ch] = bc7_unq((ep[e][ch] << 1) | p, cb + 1);
            }
        }
    } else {
        for (int e = 0; e < ne; e++) {
            for (int ch = 0; ch < 3; ch++) ep[e][ch] = bc7_unq(ep[e][ch], cb);
            if (ab) ep[e][3] = bc7_unq(ep[e][3], ab);
        }
    }

    int ic = ibits_c[mode], ia = ibits_a[mode];
    uint8_t idx_c[16], idx_a[16];
    for (int i = 0; i < 16; i++) {
        int sub = 0;
        int is_anc = (i == 0);
        if (ns == 2) {
            sub = (part2[part & 63u] >> i) & 1u;
            if (i == anc2[part & 63u]) is_anc = 1;
        } else if (ns == 3) {
            sub = (part3[part & 63u] >> (i * 2)) & 3u;
            if (i == anc3a[part & 63u] || i == anc3b[part & 63u]) is_anc = 1;
        }
        (void)sub;
        idx_c[i] = (uint8_t)bc7_bits(blk, &pos, ic - (is_anc ? 1 : 0));
    }
    if (ia) {
        for (int i = 0; i < 16; i++) {
            idx_a[i] = (uint8_t)bc7_bits(blk, &pos, ia - (i == 0 ? 1 : 0));
        }
    }

    for (int i = 0; i < 16; i++) {
        int sub = 0;
        if (ns == 2) sub = (part2[part & 63u] >> i) & 1u;
        else if (ns == 3) sub = (part3[part & 63u] >> (i * 2)) & 3u;
        if (sub >= ns) sub = 0;
        uint8_t* e0 = ep[sub * 2];
        uint8_t* e1 = ep[sub * 2 + 1];
        uint32_t ci = isel ? idx_a[i] : idx_c[i];
        uint32_t ai = isel ? idx_c[i] : (ia ? idx_a[i] : idx_c[i]);
        int cib = isel ? ia : ic;
        int aib = isel ? ic : (ia ? ia : ic);
        uint8_t px[4];
        px[0] = bc7_lerp(e0[0], e1[0], ci, cib);
        px[1] = bc7_lerp(e0[1], e1[1], ci, cib);
        px[2] = bc7_lerp(e0[2], e1[2], ci, cib);
        px[3] = ab ? bc7_lerp(e0[3], e1[3], ai, aib) : 255;
        if (rot == 1) { uint8_t t = px[0]; px[0] = px[3]; px[3] = t; }
        else if (rot == 2) { uint8_t t = px[1]; px[1] = px[3]; px[3] = t; }
        else if (rot == 3) { uint8_t t = px[2]; px[2] = px[3]; px[3] = t; }
        memcpy(out_rgba + i * 4, px, 4);
    }
}

static inline void bcn_decode_bc7_to_rgba8(uint8_t* dst, const uint8_t* src, uint32_t w, uint32_t h) {
    uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
    for (uint32_t by = 0; by < bh; by++) {
        for (uint32_t bx = 0; bx < bw; bx++) {
            uint8_t rgba[64];
            bcn_decode_bc7_block(src + ((size_t)by * bw + bx) * 16u, rgba);
            for (uint32_t y = 0; y < 4 && by * 4 + y < h; y++) {
                uint32_t copy_w = (w - bx * 4 < 4) ? (w - bx * 4) : 4;
                memcpy(dst + ((size_t)(by * 4 + y) * w + bx * 4) * 4u, rgba + y * 16u, copy_w * 4u);
            }
        }
    }
}

#endif
