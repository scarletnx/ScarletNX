// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 the ScarletNX contributors
// astc_bc7.comp's body run on the CPU through tests/glsl/glsl.hpp, dispatched as vk/astc.c dispatches it: ASTC blocks
// straight into BC7 blocks, in each of the encoder's builds as src/nx/CMakeLists.txt builds them (the fast build's
// second pass with the ASTC blocks' hints), in one pass and in the two the full and the fast build take.
#include <cstdint>
#include <cstring>
#include <vector>
#include "glsl.hpp"
#include "astc_bc7_cpu.h"

namespace astc_bc7_shader {
using namespace glsl;
// what astc_bc7.comp declares, under its names
#define SNX_ASTC_NO_MAIN
#define TILE(field, slot) astc_block[(field) + (slot)]
#define ASTC_SLOT 0u
#define work_groups work[0]
#define work_count work[3]
#define work_list (work + 4)
#define SNX_ASTC_BC7_DECLARATIONS                                                                                      \
    uint width, height, blocks_x, blocks_y, srgb, block_w, block_h, recip_w, recip_h, infill_ds, infill_dt, in_base,   \
        depth, levels, deep;                                                                                           \
    uvec2 block_dims;                                                                                                  \
    const leuvec4* astc_data;                                                                                          \
    leuvec4* bc7_blocks;                                                                                               \
    leuint* work;                                                                                                      \
    leuint* choices;                                                                                                   \
    uint astc_block[39];
// the builds in one pass: the fast one takes the hints, as its second pass does (the first never gets to them)
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 0
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct Full : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 1
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 1
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct Fast : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 2
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct Mode6 : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 3
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct Quick : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
// the two passes of the full and the fast build
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 0
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 1
struct FullA : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 0
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 2
struct FullB : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 1
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 1
struct FastA : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 1
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 1
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 2
struct FastB : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
// for --measure: the fast build without the hints, and with mode 6's quick line kept under an error
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 1
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 0
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct FastPlain : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 1
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 1
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 64
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct FastQ64 : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef SNX_BC7_LINES
#undef SNX_BC7_FAST
#define SNX_BC7_FAST 1
#undef SNX_BC7_HINTS
#define SNX_BC7_HINTS 0
#undef SNX_BC7_QUICK
#define SNX_BC7_QUICK 64
#undef SNX_BC7_PASS
#define SNX_BC7_PASS 0
struct FastPlainQ64 : Invocation {
    SNX_ASTC_BC7_DECLARATIONS
#include "nx/gpu/texture/astc_decode.glsl"
#include "nx/gpu/texture/bc7_encode.glsl"
#include "nx/gpu/texture/astc_bc7.glsl"
};
#undef TILE
} // namespace astc_bc7_shader

// a strip as vk/astc.c pushes it: levels whole levels from w x h texels and depth slices on, each half the one before
// (and as deep where deep), or one strip of one level
struct Strip {
    uint32_t w, h, depth, levels, bw, bh;
    int deep, srgb;
    // the ASTC blocks of every level, one after another, and the BC7 blocks
    size_t in_blocks() const {
        size_t n = 0;
        for (uint32_t k = 0, lw = w, lh = h, lz = depth; k < levels;
             k++, lw = lw > 1 ? lw >> 1 : 1, lh = lh > 1 ? lh >> 1 : 1, lz = deep && lz > 1 ? lz >> 1 : lz)
            n += size_t((lw + bw - 1) / bw) * ((lh + bh - 1) / bh) * lz;
        return n;
    }
    size_t out_blocks() const {
        size_t n = 0;
        for (uint32_t k = 0, lw = w, lh = h, lz = depth; k < levels;
             k++, lw = lw > 1 ? lw >> 1 : 1, lh = lh > 1 ? lh >> 1 : 1, lz = deep && lz > 1 ? lz >> 1 : lz)
            n += size_t((lw + 3) / 4) * ((lh + 3) / 4) * lz;
        return n;
    }
};

template <typename T> static void setup(T& d, const Strip& s) {
    d.width = s.w;
    d.height = s.h;
    d.blocks_x = (s.w + s.bw - 1) / s.bw;
    d.blocks_y = (s.h + s.bh - 1) / s.bh;
    d.srgb = uint32_t(s.srgb);
    d.block_w = s.bw;
    d.block_h = s.bh;
    d.block_dims = glsl::uvec2(s.bw, s.bh);
    d.recip_w = (262144u + s.bw - 1u) / s.bw;
    d.recip_h = (262144u + s.bh - 1u) / s.bh;
    d.infill_ds = (1024u + s.bw / 2u) / (s.bw - 1u);
    d.infill_dt = (1024u + s.bh / 2u) / (s.bh - 1u);
    d.in_base = 0u;
    d.depth = s.depth;
    d.levels = s.levels;
    d.deep = uint32_t(s.deep != 0);
}

// one pass, an invocation a block of the strip as vk/astc.c dispatches it
template <typename T> static void transcode(const uint8_t* src, const Strip& s, uint8_t* out) {
    std::vector<glsl::leuvec4> in(s.in_blocks());
    std::memcpy(in.data(), src, in.size() * 16);
    std::vector<glsl::leuvec4> blocks(s.out_blocks(), glsl::uvec4(0xdeadbeefu));
    std::vector<glsl::leuint> choices(blocks.size(), 0u); // none kept: the whole search
    glsl::dispatch<T>(glsl::uvec3(uint32_t((blocks.size() + 63) / 64), 1u, 1u), glsl::uvec3(64u, 1u, 1u), [&](T& d) {
        setup(d, s);
        d.astc_data = in.data();
        d.bc7_blocks = blocks.data();
        d.choices = choices.data();
        d.work = nullptr;
    });
    std::memcpy(out, blocks.data(), blocks.size() * 16);
}

// the two passes: the first over the strip's blocks, the second over the blocks it listed
template <typename A, typename B>
static void transcode2(const uint8_t* src, const Strip& s, uint8_t* out, uint32_t* listed) {
    std::vector<glsl::leuvec4> in(s.in_blocks());
    std::memcpy(in.data(), src, in.size() * 16);
    std::vector<glsl::leuvec4> blocks(s.out_blocks(), glsl::uvec4(0xdeadbeefu));
    std::vector<glsl::leuint> choices(blocks.size(), 0u); // none kept: the whole search
    std::vector<glsl::leuint> work(4 + blocks.size(), 0u);
    work[1] = work[2] = 1u;
    const auto each = [&](auto& d) {
        setup(d, s);
        d.astc_data = in.data();
        d.bc7_blocks = blocks.data();
        d.choices = choices.data();
        d.work = work.data();
    };
    glsl::dispatch<A>(glsl::uvec3(uint32_t((blocks.size() + 63) / 64), 1u, 1u), glsl::uvec3(64u, 1u, 1u), each);
    glsl::dispatch<B>(glsl::uvec3(uint32_t(work[0]), uint32_t(work[1]), uint32_t(work[2])), glsl::uvec3(64u, 1u, 1u),
                      each);
    if (listed) *listed = uint32_t(work[3]);
    std::memcpy(out, blocks.data(), blocks.size() * 16);
}

static void passes(uint32_t build, const uint8_t* blocks, const Strip& s, uint8_t* out, uint32_t* listed) {
    if (build == 2) {
        transcode<astc_bc7_shader::Mode6>(blocks, s, out);
        if (listed) *listed = 0;
    } else if (build == 1)
        transcode2<astc_bc7_shader::FastA, astc_bc7_shader::FastB>(blocks, s, out, listed);
    else
        transcode2<astc_bc7_shader::FullA, astc_bc7_shader::FullB>(blocks, s, out, listed);
}

extern "C" void astc_bc7_cpu_levels(uint32_t build, const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t depth,
                                    int deep, uint32_t levels, uint32_t bw, uint32_t bh, int srgb, uint8_t* out,
                                    uint32_t* listed) {
    passes(build, blocks, Strip{w, h, depth, levels, bw, bh, deep, srgb}, out, listed);
}

extern "C" void astc_bc7_cpu_passes(uint32_t build, const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t depth,
                                    uint32_t bw, uint32_t bh, int srgb, uint8_t* out, uint32_t* listed) {
    passes(build == 1 ? 1u : 0u, blocks, Strip{w, h, depth, 1, bw, bh, 0, srgb}, out, listed);
}

extern "C" void astc_bc7_cpu(uint32_t build, const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t depth,
                             uint32_t bw, uint32_t bh, int srgb, uint8_t* out) {
    const Strip s{w, h, depth, 1, bw, bh, 0, srgb};
    if (build == (1u | ASTC_BC7_PLAIN))
        transcode<astc_bc7_shader::FastPlain>(blocks, s, out);
    else if (build == (1u | ASTC_BC7_QUICK))
        transcode<astc_bc7_shader::FastQ64>(blocks, s, out);
    else if (build == (1u | ASTC_BC7_PLAIN | ASTC_BC7_QUICK))
        transcode<astc_bc7_shader::FastPlainQ64>(blocks, s, out);
    else if (build == 3)
        transcode<astc_bc7_shader::Quick>(blocks, s, out);
    else if (build == 2)
        transcode<astc_bc7_shader::Mode6>(blocks, s, out);
    else if (build == 1)
        transcode<astc_bc7_shader::Fast>(blocks, s, out);
    else
        transcode<astc_bc7_shader::Full>(blocks, s, out);
}
