/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */

/* One vertex attribute of each size the 3D engine fetches, with the types a float input reads (unorm, snorm, the
   scaled ones and float), drawn as a triangle's color and read back from an RGBA8 target: where the vertex program
   fetches its own attributes (vertex_fetch.c), its decode of each format, else the device's vertex input. Each format's
   bytes and the color they give are written out by hand from the formats' definitions, so neither path is the other's
   reference. The bytes around the attribute are 0xA5, which a read of the wrong bytes takes; three formats sit at an
   offset that is not a word's, BGRA8 swaps its first and third components, and a format with fewer than four
   components reads 0 and 1 for the ones it lacks. A component that is not a whole step of the target (a half, a 10-bit
   or a signed value) may land one step off, as the target's rounding goes. No case's color is the clear color (red),
   so a draw that leaves nothing fails every case */
typedef struct {
    u32 size, type, bgra, offset, n;
    u8 bytes[16];
    u8 color[4];
    u8 slack; /* steps of the target a component may be off */
} VfCase;

static u32 vf_f32(float f) {
    u32 u;
    memcpy(&u, &f, 4);
    return u;
}

/* the 16 bytes of up to four little-endian words */
static void vf_words_le(u8* out, const u32* w, u32 n) {
    for (u32 i = 0; i < n; i++) snx_st_le32(out + 4 * i, w[i]);
}

static int check_vertex_formats(void) {
    const u64 address = 0x48a000000ull, cpu = HEAP_BASE + 0x760000;
    const u64 stream = address + 0x12000, target = address + 0x18000;
    /* A program that fetches is drawn with each format four times: named by its pipeline, which the driver compiles
       the decode of alone, and taken from the draw's record, each with every vertex on a word (strides 32 and 36) and
       with vertices off it (35 and 33). A stride of its own gives each of the four its own draw state, which no
       earlier one's kept pipeline serves */
    static const struct {
        u32 stride;
        int unnamed;
    } rounds[4] = {{32, 0}, {36, 1}, {35, 0}, {33, 1}};
    const u32 nrounds = g_spirv_translate.vertex_fetch ? 4 : 1;
    static const float position[12] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    const u64 vertex[] = {0xefd9ff800807ff00ull, /* ALD R0..3, a[0x80] */
                          0xeff1ff800707ff00ull, /* position */
                          0xefd9ff800907ff00ull, /* ALD R0..3, a[0x90] */
                          0xeff1ff800807ff00ull, /* color varying */
                          0xe30000000007000full};
    u64 fragment[5];
    const float transform[6] = {2, 2, 0.5f, 2, 2, 0.5f};
    VfCase cases[24] = {
        /* 8-bit unorm: each byte k is k/255, the target's own step */
        {0x0A, 2, 0, 16, 4, {0x10, 0x40, 0x80, 0xFF}, {16, 64, 128, 255}, 0},
        {0x0A, 2, 1, 16, 4, {0x10, 0x40, 0x80, 0xFF}, {128, 64, 16, 255}, 0},
        {0x0A, 2, 0, 17, 4, {0x10, 0x40, 0x80, 0xFF}, {16, 64, 128, 255}, 0},
        {0x13, 2, 0, 16, 3, {0x10, 0x40, 0x80}, {16, 64, 128, 255}, 0},
        {0x18, 2, 0, 16, 2, {0x10, 0x40}, {16, 64, 0, 255}, 0},
        {0x1D, 2, 0, 16, 1, {0x10}, {16, 0, 0, 255}, 0},
        {0x1D, 2, 0, 19, 1, {0x40}, {64, 0, 0, 255}, 0},
        /* 16-bit unorm: k * 257 is k/255 too */
        {0x03, 2, 0, 16, 8, {0x10, 0x10, 0x40, 0x40, 0x80, 0x80, 0xFF, 0xFF}, {16, 64, 128, 255}, 0},
        {0x05, 2, 0, 16, 6, {0x10, 0x10, 0x40, 0x40, 0x80, 0x80}, {16, 64, 128, 255}, 0},
        {0x0F, 2, 0, 16, 4, {0x10, 0x10, 0x40, 0x40}, {16, 64, 0, 255}, 0},
        {0x1B, 2, 0, 18, 2, {0x80, 0x80}, {128, 0, 0, 255}, 0},
        /* 32-bit floats k/255, written below */
        {0x01, 7, 0, 16, 16, {0}, {16, 64, 128, 255}, 0},
        {0x02, 7, 0, 16, 12, {0}, {16, 64, 128, 255}, 0},
        {0x04, 7, 0, 16, 8, {0}, {16, 64, 0, 255}, 0},
        {0x12, 7, 0, 16, 4, {0}, {16, 0, 0, 255}, 0},
        /* halves 0.0625, 0.25, 0.5 and 1 */
        {0x03, 7, 0, 16, 8, {0x00, 0x2C, 0x00, 0x34, 0x00, 0x38, 0x00, 0x3C}, {16, 64, 128, 255}, 1},
        /* A2B10G10R10 unorm: 256/1023, 512/1023, 1 and alpha 3/3, written below */
        {0x30, 2, 0, 16, 4, {0}, {64, 128, 255, 255}, 1},
        /* B10G11R11 float: 0.5, 0.25 and 1, no alpha (1), written below */
        {0x31, 7, 0, 16, 4, {0}, {128, 64, 255, 255}, 1},
        /* snorm: 127 is 1, 64 is 64/127, -127 is -1, which the target holds as 0 */
        {0x0A, 1, 0, 16, 4, {0x7F, 0x40, 0x00, 0x81}, {255, 129, 0, 0}, 1},
        {0x03, 1, 0, 16, 8, {0xFF, 0x7F, 0x00, 0x40, 0x00, 0x00, 0x01, 0x80}, {255, 128, 0, 0}, 1},
        /* scaled: the integers as floats, 1 the target's top and -1 its bottom */
        {0x0A, 5, 0, 16, 4, {0, 1, 0, 1}, {0, 255, 0, 255}, 0},
        {0x0A, 6, 0, 16, 4, {0xFF, 1, 0, 1}, {0, 255, 0, 255}, 0},
        {0x0F, 5, 0, 16, 4, {0, 0, 1, 0}, {0, 255, 0, 255}, 0},
        {0x1B, 6, 0, 16, 2, {0xFF, 0xFF}, {0, 0, 0, 255}, 0},
    };
    const u32 count = sizeof cases / sizeof cases[0];
    for (u32 i = 0; i < count; i++) {
        VfCase* k = &cases[i];
        const u32 words = k->n / 4;
        if (k->type == 7 && k->size != 0x03 && k->size != 0x31) { /* the 32-bit floats */
            const u32 f[4] = {vf_f32(16 / 255.0f), vf_f32(64 / 255.0f), vf_f32(128 / 255.0f), vf_f32(1.0f)};
            vf_words_le(k->bytes, f, words);
        } else if (k->size == 0x30) {
            const u32 w = 0x100u | 0x200u << 10 | 0x3FFu << 20 | 3u << 30;
            vf_words_le(k->bytes, &w, 1);
        } else if (k->size == 0x31) {
            const u32 w = 0x380u | 0x340u << 11 | 0x1E0u << 22; /* 14 << 6, 13 << 6, 15 << 5: 2^-1, 2^-2, 2^0 */
            vf_words_le(k->bytes, &w, 1);
        }
    }
    GpuChannel* channel = calloc(1, sizeof *channel);
    CHECK(channel);
    channel->id = 125;
    gmmu_map(address, cpu, 0x20000);
    for (u32 i = 0; i < 4; i++) fragment[i] = 0xe000000000070000ull | (0x20ull + i) << 30 | i;
    fragment[4] = 0xe30000000007000full;
    CHECK(mesh_program(address, vertex, 5, 0));
    CHECK(mesh_program(address + 0x10000, fragment, 5, 1));
    u32* r = channel->r3d;
    r[0x582] = (u32)(address >> 32);
    r[0x583] = (u32)address;
    r[0x850] = 1;
    r[0x851] = 0x10000;
    r[0x64b] = 1;
    r[0x286] = 0x6420;
    r[0x3fd] = r[0x3fe] = 4u << 16;
    r[0x680] = 0x1111;
    r[MAXWELL3D_RASTERIZE_ENABLE] = 1;
    all_samples(r);
    memcpy(r + 0x280, transform, sizeof transform);
    r[0x458] = 0 | 0u << 7 | 1u << 21 | 7u << 27; /* stream 0 at 0: RGBA32F */
    r[0x701] = (u32)(stream >> 32);
    r[0x702] = (u32)stream;
    u32 wrong = 0;
    for (u32 round = 0; round < nrounds; round++) {
        const u32 stride = rounds[round].stride;
        g_vk.fetch_unnamed = rounds[round].unnamed;
        r[0x700] = 0x1000 | stride;
        r[0x7c0] = (u32)((stream + 3 * stride - 1) >> 32);
        r[0x7c1] = (u32)(stream + 3 * stride - 1);
        for (u32 i = 0; i < count; i++) {
            const VfCase* k = &cases[i];
            u8 bytes[3 * 36];
            memset(bytes, 0xA5, sizeof bytes);
            for (u32 v = 0; v < 3; v++) {
                for (u32 j = 0; j < 4; j++) snx_st_le32(bytes + v * stride + 4 * j, vf_f32(position[4 * v + j]));
                memcpy(bytes + v * stride + k->offset, k->bytes, k->n);
            }
            CHECK(!gmem_write(stream, bytes, sizeof bytes));
            g_renderer->mem_may_have_changed();
            r[0x459] = 0 | k->offset << 7 | k->size << 21 | k->type << 27 | k->bgra << 31;
            u8 got[4];
            CHECK(!mesh_pixel_read(channel, target, 0, got));
            int ok = 1;
            for (u32 c = 0; c < 4; c++)
                if (abs((int)got[c] - (int)k->color[c]) > k->slack) ok = 0;
            if (!ok) {
                fprintf(stderr,
                        "vertex formats: size 0x%02x, type %u%s at offset %u of stride %u%s: got %u,%u,%u,%u, expected "
                        "%u,%u,%u,%u (%u step(s) of slack)\n",
                        k->size, k->type, k->bgra ? ", BGRA" : "", k->offset, stride,
                        rounds[round].unnamed ? ", its format from the record" : "", got[0], got[1], got[2], got[3],
                        k->color[0], k->color[1], k->color[2], k->color[3], k->slack);
                wrong++;
            }
        }
    }
    g_vk.fetch_unnamed = 0;
    printf("vertex formats: %u of %u draws drew their format's color, %s\n", nrounds * count - wrong, nrounds * count,
           g_spirv_translate.vertex_fetch
               ? "fetched by the vertex program: the format named and from the record, on a word and off it"
               : "through the device's vertex input");
    free(channel);
    CHECK(!wrong);
    return 0;
}
