/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Graphics pipeline libraries (gpu/vk/pipeline_parts.c), with no GPU: the choice of the library path from the setting
   and what a stand-in device has, each condition that turns it off named in the log line, and the dynamic
   pre-rasterization state taken only where the device has its member, no extension ban holds for it, and the renderer
   uses its feature */
#include "nx/gpu/vk/pipeline_parts.h"
#include <stdio.h>
#include <string.h>

static struct {
    unsigned checks, failures;
    unsigned said;   /* the ban lines of the last vk_gpl_bans */
    char line[2048]; /* the last of them */
} g_test;
#define CHECK(c, what)                                                                                                 \
    do {                                                                                                               \
        g_test.checks++;                                                                                               \
        if (!(c)) {                                                                                                    \
            g_test.failures++;                                                                                         \
            printf("FAIL line %d: %s\n", __LINE__, what);                                                              \
        }                                                                                                              \
    } while (0)

/* the RTX 2080 of this machine: everything */
static VkGplDevice full(void) {
    VkGplDevice d = {.setting = 1,
                     .has_ext = 1,
                     .library = 1,
                     .fast_link = 1,
                     .independent_interpolation = 1,
                     .polygon = 1,
                     .depth_clamp = 1,
                     .provoking = 1,
                     .conservative_mode = 1,
                     .conservative_size = 1,
                     .patch = 1,
                     .depth_range = 1,
                     .depth_clip_control = 1,
                     .has_provoking_last = 1,
                     .has_conservative = 1};
    return d;
}

static void check_off(void) {
    static const struct {
        size_t offset;
        const char* says;
    } cases[] = {
        {offsetof(VkGplDevice, setting), "pipeline_libraries=0"},
        {offsetof(VkGplDevice, has_ext), "no VK_EXT_graphics_pipeline_library"},
        {offsetof(VkGplDevice, library), "without graphicsPipelineLibrary"},
        {offsetof(VkGplDevice, fast_link), "without fast linking"},
        {offsetof(VkGplDevice, independent_interpolation), "no independent interpolation"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        VkGplDevice d = full();
        int* field = (int*)((char*)&d + cases[i].offset);
        *field = 0;
        char line[512];
        u32 dyn = ~0u;
        int on = vk_gpl_choose(&d, &dyn, line, sizeof line);
        CHECK(!on, cases[i].says);
        CHECK(dyn == 0, "no dynamic state with the libraries off");
        CHECK(strstr(line, "libraries off") && strstr(line, cases[i].says), line);
    }
}

static void check_dynamic(void) {
    char line[512];
    u32 dyn = 0;
    VkGplDevice d = full();
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line), "on with everything");
    CHECK(dyn == (VK_DYN_PR_POLYGON | VK_DYN_PR_DEPTH_CLAMP | VK_DYN_PR_PROVOKING | VK_DYN_PR_CONSERVATIVE |
                  VK_DYN_PR_PATCH | VK_DYN_PR_DEPTH_RANGE),
          "every pre-rasterization state dynamic");
    CHECK(strstr(line, "libraries on") && strstr(line, "polygon mode, depth clamp, provoking vertex, conservative "
                                                       "rasterization, patch control points, depth range"),
          line);
    /* each member alone off leaves its state in the part's key, and the rest dynamic */
    static const struct {
        size_t offset;
        u32 bit;
    } members[] = {
        {offsetof(VkGplDevice, polygon), VK_DYN_PR_POLYGON},
        {offsetof(VkGplDevice, depth_clamp), VK_DYN_PR_DEPTH_CLAMP},
        {offsetof(VkGplDevice, provoking), VK_DYN_PR_PROVOKING},
        {offsetof(VkGplDevice, has_provoking_last), VK_DYN_PR_PROVOKING},
        {offsetof(VkGplDevice, conservative_mode), VK_DYN_PR_CONSERVATIVE},
        {offsetof(VkGplDevice, conservative_size), VK_DYN_PR_CONSERVATIVE},
        {offsetof(VkGplDevice, has_conservative), VK_DYN_PR_CONSERVATIVE},
        {offsetof(VkGplDevice, patch), VK_DYN_PR_PATCH},
        {offsetof(VkGplDevice, depth_range), VK_DYN_PR_DEPTH_RANGE},
        {offsetof(VkGplDevice, depth_clip_control), VK_DYN_PR_DEPTH_RANGE},
    };
    for (size_t i = 0; i < sizeof members / sizeof *members; i++) {
        d = full();
        *(int*)((char*)&d + members[i].offset) = 0;
        CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line), "on without one member");
        CHECK(!(dyn & members[i].bit), "the member's state static");
        CHECK((dyn | members[i].bit) == 63u, "the other states dynamic");
    }
    /* a device without EDS2 and EDS3: libraries with every pre-rasterization state static */
    d = full();
    d.polygon = d.depth_clamp = d.provoking = d.conservative_mode = d.conservative_size = d.patch = 0;
    d.depth_range = 0; /* the depth clip control alone gives no state */
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line) && dyn == 0, "on, nothing dynamic");
    CHECK(strstr(line, "dynamic pre-rasterization state: none") != NULL, line);
}

/* Depth clipping apart from the clamp (VK_EXT_depth_clip_enable) is dynamic with a dynamic clamp alone: a dynamic
   clamp without it would turn clipping the other way whatever the pipeline says */
static void check_depth_clip(void) {
    char line[512];
    u32 dyn = 0;
    VkGplDevice d = full();
    d.depth_clip = d.has_depth_clip_enable = 1;
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line), "on with everything");
    CHECK((dyn & (VK_DYN_PR_DEPTH_CLAMP | VK_DYN_PR_DEPTH_CLIP)) == (VK_DYN_PR_DEPTH_CLAMP | VK_DYN_PR_DEPTH_CLIP),
          "clamp and clip dynamic");
    CHECK(strstr(line, "depth range, depth clip") != NULL, line);
    d.has_depth_clip_enable = 0;
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line) && !(dyn & VK_DYN_PR_DEPTH_CLIP), "no clip without the extension");
    CHECK(strstr(line, "depth clip") == NULL, line);
    d = full();
    d.depth_clip = 1;
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line) && !(dyn & VK_DYN_PR_DEPTH_CLIP),
          "no clip the renderer doesn't use");
    d = full();
    d.depth_clip = d.has_depth_clip_enable = 1;
    d.depth_clamp = 0;
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line) && !(dyn & (VK_DYN_PR_DEPTH_CLAMP | VK_DYN_PR_DEPTH_CLIP)),
          "a static clamp keeps the clip static: the pipeline's depth clip state holds");
}

/* Who makes a depth range of -1 to 1, in the log: the device with the state, else the last stage, with the first
   thing the device lacks for it named */
static void check_depth_range(void) {
    char line[512];
    u32 dyn = 0;
    VkGplDevice d = full();
    CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line), "on with everything");
    vk_depth_range_line(&d, dyn, line, sizeof line);
    CHECK(strstr(line, "is the device's (VK_EXT_depth_clip_control, as dynamic state)") != NULL, line);
    static const struct {
        size_t offset;
        const char* says;
    } cases[] = {
        {offsetof(VkGplDevice, depth_clip_control), "(the device has no VK_EXT_depth_clip_control)"},
        {offsetof(VkGplDevice, depth_range), "(the device has no extendedDynamicState3DepthClipNegativeOneToOne)"},
        {offsetof(VkGplDevice, setting), "(graphics pipeline libraries are off, and their dynamic state with them)"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        d = full();
        *(int*)((char*)&d + cases[i].offset) = 0;
        vk_gpl_choose(&d, &dyn, line, sizeof line);
        CHECK(!(dyn & VK_DYN_PR_DEPTH_RANGE), cases[i].says);
        vk_depth_range_line(&d, dyn, line, sizeof line);
        CHECK(strstr(line, "is made by the last stage before rasterization, z = (z + w) / 2") &&
                  strstr(line, cases[i].says),
              line);
    }
}

/* the states a whole pipeline listed before pipeline libraries, in their order (pipe_create): a change of the order is a
   new pipeline cache entry for every pipeline */
static const VkDynamicState g_before[24] = {
    VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
    VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
    VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE,
    VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_DEPTH_BOUNDS, VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT,
    VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};

static int has(const VkDynamicState* s, u32 n, VkDynamicState want) {
    for (u32 i = 0; i < n; i++)
        if (s[i] == want) return 1;
    return 0;
}

static void check_states(void) {
    VkDynamicState s[VK_PIPE_DYN_MAX];
    /* without libraries: the 21 of every pipeline, then the three the device and the key add, as before */
    for (u32 m = 0; m < 8; m++) {
        PipeDynIn in = {.feedback_dynamic = (int)(m & 1), .stride = (int)(m >> 1 & 1), .vertex_input = (int)(m >> 2)};
        u32 n = vk_pipe_dynamic(VK_PART_ALL, &in, s), at = 0, ok = 1;
        for (u32 i = 0; i < 24; i++) {
            if ((i == 21 && !in.feedback_dynamic) || (i == 22 && !in.stride) || (i == 23 && !in.vertex_input)) continue;
            ok &= at < n && s[at++] == g_before[i];
        }
        CHECK(ok && at == n, "a whole pipeline's states as before");
    }
    /* each pre-rasterization bit adds its states after those; patch control points only with tessellation */
    static const struct {
        u32 bit;
        VkDynamicState state;
    } pr[] = {{VK_DYN_PR_POLYGON, VK_DYNAMIC_STATE_POLYGON_MODE_EXT},
              {VK_DYN_PR_DEPTH_CLAMP, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT},
              {VK_DYN_PR_PROVOKING, VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT},
              {VK_DYN_PR_CONSERVATIVE, VK_DYNAMIC_STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT},
              {VK_DYN_PR_CONSERVATIVE, VK_DYNAMIC_STATE_EXTRA_PRIMITIVE_OVERESTIMATION_SIZE_EXT},
              {VK_DYN_PR_PATCH, VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT},
              {VK_DYN_PR_DEPTH_RANGE, VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT},
              {VK_DYN_PR_DEPTH_CLIP, VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT}};
    for (u32 i = 0; i < sizeof pr / sizeof *pr; i++)
        for (int tess = 0; tess < 2; tess++) {
            PipeDynIn in = {.dyn_pr = pr[i].bit, .tess = tess};
            u32 n = vk_pipe_dynamic(VK_PART_ALL, &in, s);
            int want = pr[i].bit != VK_DYN_PR_PATCH || tess;
            CHECK(has(s, n, pr[i].state) == want, "a pre-rasterization state with its bit");
            CHECK(n == 21u + (want ? (pr[i].bit == VK_DYN_PR_CONSERVATIVE ? 2u : 1u) : 0u), "only that state added");
            CHECK(!want || s[n - 1] == pr[i].state || pr[i].bit == VK_DYN_PR_CONSERVATIVE, "after the others");
        }
    /* the four parts together list what the whole pipeline does, each state once, but the feedback loop's, which the
       fragment shader and fragment output parts both hold */
    PipeDynIn all = {.dyn_pr = 63, .feedback_dynamic = 1, .stride = 1, .vertex_input = 1, .tess = 1};
    VkDynamicState whole[VK_PIPE_DYN_MAX], part[4][VK_PIPE_DYN_MAX];
    u32 nwhole = vk_pipe_dynamic(VK_PART_ALL, &all, whole), np[4];
    for (u32 p = 0; p < 4; p++) np[p] = vk_pipe_dynamic(1u << p, &all, part[p]);
    for (u32 i = 0; i < nwhole; i++) {
        u32 in = 0;
        for (u32 p = 0; p < 4; p++) in += (u32)has(part[p], np[p], whole[i]);
        CHECK(in == (whole[i] == VK_DYNAMIC_STATE_ATTACHMENT_FEEDBACK_LOOP_ENABLE_EXT ? 2u : 1u), "in its part");
    }
    CHECK(np[0] + np[1] + np[2] + np[3] == nwhole + 1, "no state in a part that the whole pipeline lacks");
    /* the parts' states, by the specification's subsets */
    CHECK(has(part[0], np[0], VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) && has(part[0], np[0], VK_DYNAMIC_STATE_VERTEX_INPUT_EXT),
          "the vertex input part holds the topology and the layout");
    CHECK(has(part[1], np[1], VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) &&
              has(part[1], np[1], VK_DYNAMIC_STATE_POLYGON_MODE_EXT) &&
              has(part[1], np[1], VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT) &&
              has(part[1], np[1], VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT),
          "the pre-rasterization part holds the viewports and the rasterization state");
    CHECK(has(part[2], np[2], VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE) && has(part[2], np[2], VK_DYNAMIC_STATE_STENCIL_OP),
          "the fragment shader part holds the depth and stencil tests");
    CHECK(np[3] == 2 && has(part[3], np[3], VK_DYNAMIC_STATE_BLEND_CONSTANTS), "the output part holds the blend constants");
    /* the viewports' shading rate palettes (VK_NV_shading_rate_image, shading_rate.c): only with rate_palette, after
       the others, in the pre-rasterization part alone */
    PipeDynIn rate = {.rate_palette = 1};
    u32 nrate = vk_pipe_dynamic(VK_PART_ALL, &rate, s);
    CHECK(nrate == 22u && s[nrate - 1] == VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV,
          "the palettes' state with rate_palette, after the others");
    CHECK(!has(whole, nwhole, VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV), "no palettes' state without it");
    for (u32 p = 0; p < 4; p++) {
        u32 n = vk_pipe_dynamic(1u << p, &rate, part[p]);
        CHECK(has(part[p], n, VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV) == (p == 1),
              "the palettes' state in the pre-rasterization part alone");
    }
    rate = all;
    rate.rate_palette = 1;
    CHECK(vk_pipe_dynamic(VK_PART_ALL, &rate, s) <= VK_PIPE_DYN_MAX, "every state at once fits VK_PIPE_DYN_MAX");
}


/* ---- the key split (vk_pipe_split): a change of a whole pipeline's key changes the keys of the parts that hold that
   state and no other, so a new state of known shaders reuses the parts that compile shaders */
enum {
    F_VS,
    F_TCS,
    F_TES,
    F_GS,
    F_PATCH,
    F_POLYGON,
    F_CLAMP,
    F_CLIP,
    F_PROVOKING,
    F_CONSERVATIVE,
    F_TOPO,
    F_VI,
    F_NCOLOR,
    F_COLOR,
    F_DEPTH,
    F_STENCIL,
    F_BLEND,
    F_MASK,
    F_LOGIC,
    F_SAMPLES,
    F_SAMPLE_OFF,
    F_A2C,
    F_A2O,
    F_COVERAGE,
    F_ADVANCED,
    F_SHADING,
    F_FEEDBACK,
    F_ARRAYS_VS,
    F_ARRAYS_FS,
    F_ARRAYS_GS,
    F_FS_SPEC,
    F_FETCH,
    F_VS_FETCH,
    F_FS,
    F_COUNT
};
static const char* const g_fields[F_COUNT] = {"vs",
                                              "tcs",
                                              "tes",
                                              "gs",
                                              "patch",
                                              "polygon",
                                              "depth_clamp",
                                              "depth_clip",
                                              "provoking_last",
                                              "conservative",
                                              "topo_class",
                                              "vi",
                                              "ncolor",
                                              "color",
                                              "depth",
                                              "stencil",
                                              "blend",
                                              "blend mask",
                                              "logic_op",
                                              "samples",
                                              "sample_off",
                                              "alpha_to_coverage",
                                              "alpha_to_one",
                                              "coverage",
                                              "advanced blend",
                                              "sample_shading",
                                              "feedback",
                                              "arrays (vertex)",
                                              "arrays (fragment)",
                                              "arrays (geometry)",
                                              "fs_spec",
                                              "fetch",
                                              "vs_fetch",
                                              "fs"};
static void mutate(PipeKey* k, int f) {
    switch (f) {
    case F_VS: k->vs = (VkShaderModule)(uintptr_t)0x1010; break;
    case F_TCS: k->tcs = (VkShaderModule)(uintptr_t)0x1020; break;
    case F_TES: k->tes = (VkShaderModule)(uintptr_t)0x1030; break;
    case F_GS: k->gs = (VkShaderModule)(uintptr_t)0x1040; break;
    case F_PATCH: k->patch = 4; break;
    case F_POLYGON: k->polygon = VK_POLYGON_MODE_LINE; break;
    case F_CLAMP: k->depth_clamp = 1; break;
    case F_CLIP: k->depth_clip = 2; break;
    case F_PROVOKING: k->provoking_last = 1; break;
    case F_CONSERVATIVE: k->conservative = 3; break;
    case F_TOPO: k->topo_class = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case F_VI: k->vi.attr[0].format = VK_FORMAT_R8G8B8A8_UNORM; break;
    case F_NCOLOR: k->ncolor = 2; break;
    case F_COLOR: k->color[0] = VK_FORMAT_R16G16B16A16_SFLOAT; break;
    case F_DEPTH: k->depth = VK_FORMAT_D32_SFLOAT; break;
    case F_STENCIL: k->stencil = VK_FORMAT_D24_UNORM_S8_UINT; break;
    case F_BLEND: k->blend[0].en = 1; break;
    case F_MASK: k->blend[0].mask = 7; break;
    case F_LOGIC: k->logic_op = 1 + VK_LOGIC_OP_XOR; break;
    case F_SAMPLES: k->samples = 4; break;
    case F_SAMPLE_OFF: k->sample_off = 2; break;
    case F_A2C: k->alpha_to_coverage = 1; break;
    case F_A2O: k->alpha_to_one = 1; break;
    case F_COVERAGE: k->coverage.raster_samples = 8; break;
    case F_ADVANCED: k->advanced.operation = VK_BLEND_OP_ZERO_EXT; break;
    case F_SHADING: k->sample_shading = 1; break;
    case F_FEEDBACK: k->feedback = 1; break;
    case F_ARRAYS_VS: k->arrays |= 1u; break;
    case F_ARRAYS_FS: k->arrays |= 2u; break;
    case F_ARRAYS_GS: k->arrays |= 16u; break;
    case F_FS_SPEC: k->fs_spec = 3; break;
    case F_FETCH: k->fetch = 1; break;
    case F_VS_FETCH: k->vs_fetch[15] = 0x8000u << 16; break;
    default: k->fs = (VkShaderModule)(uintptr_t)0x2020; break;
    }
}
/* the parts (VK_PART_*) whose keys differ between a and b */
static u32 parts_differ(const PipeKey* a, const PipeKey* b, const PipeSplitDevice* d) {
    PipeViKey vi[2];
    PipePrKey pr[2];
    PipeFsKey fs[2];
    PipeFoKey fo[2];
    vk_pipe_split(a, a->fs ? a->fs : (VkShaderModule)(uintptr_t)0x9090, d, &vi[0], &pr[0], &fs[0], &fo[0]);
    vk_pipe_split(b, b->fs ? b->fs : (VkShaderModule)(uintptr_t)0x9090, d, &vi[1], &pr[1], &fs[1], &fo[1]);
    return (memcmp(&vi[0], &vi[1], sizeof *vi) ? VK_PART_VI : 0) | (memcmp(&pr[0], &pr[1], sizeof *pr) ? VK_PART_PR : 0) |
           (memcmp(&fs[0], &fs[1], sizeof *fs) ? VK_PART_FS : 0) | (memcmp(&fo[0], &fo[1], sizeof *fo) ? VK_PART_FO : 0);
}
static void check_split(void) {
    for (int dynamic = 0; dynamic < 2; dynamic++)
        for (int shading = 0; shading < 2; shading++) {
            const PipeSplitDevice d = {.dyn_pr = dynamic ? 127u : 0u, .feedback_dynamic = dynamic};
            PipeKey base;
            memset(&base, 0, sizeof base);
            base.vs = (VkShaderModule)(uintptr_t)0x1000;
            base.fs = (VkShaderModule)(uintptr_t)0x2000;
            base.topo_class = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            base.ncolor = 1;
            base.color[0] = VK_FORMAT_R8G8B8A8_UNORM;
            base.blend[0].mask = 15;
            base.samples = 1;
            base.sample_shading = (u32)shading;
            for (int f = 0; f < F_COUNT; f++) {
                if (shading && f == F_SHADING) continue; /* set already */
                PipeKey k = base;
                mutate(&k, f);
                u32 want;
                switch (f) {
                case F_VS: case F_TCS: case F_TES: case F_GS: case F_ARRAYS_VS: case F_ARRAYS_GS: case F_VS_FETCH:
                    want = VK_PART_PR;
                    break;
                case F_PATCH: case F_POLYGON: case F_CLAMP: case F_CLIP: case F_PROVOKING: case F_CONSERVATIVE:
                    want = dynamic ? 0 : VK_PART_PR;
                    break;
                case F_TOPO:
                case F_VI:
                case F_FETCH: want = VK_PART_VI; break;
                case F_SAMPLES: case F_SAMPLE_OFF: case F_A2C: case F_A2O: case F_COVERAGE:
                    want = shading ? VK_PART_FS | VK_PART_FO : VK_PART_FO;
                    break;
                case F_SHADING: want = VK_PART_FS | VK_PART_FO; break;
                case F_FEEDBACK: want = dynamic ? 0 : VK_PART_FS | VK_PART_FO; break;
                case F_ARRAYS_FS: case F_FS_SPEC: case F_FS: want = VK_PART_FS; break;
                default: want = VK_PART_FO; break;
                }
                char what[160];
                snprintf(what, sizeof what, "%s changes the parts that hold it (dynamic %d, sample shading %d)",
                         g_fields[f], dynamic, shading);
                CHECK(parts_differ(&base, &k, &d) == want, what);
            }
            /* each part made from its own key alone (vk_pipe_part_src) splits back into that key */
            for (int f = 0; f < F_COUNT; f++) {
                PipeKey k = base, src;
                mutate(&k, f);
                PipeViKey vi[2];
                PipePrKey pr[2];
                PipeFsKey fs[2];
                PipeFoKey fo[2];
                VkShaderModule m = k.fs ? k.fs : (VkShaderModule)(uintptr_t)0x9090;
                vk_pipe_split(&k, m, &d, &vi[0], &pr[0], &fs[0], &fo[0]);
                vk_pipe_part_src(VK_PART_VI, &vi[0], &src);
                vk_pipe_split(&src, m, &d, &vi[1], &pr[1], &fs[1], &fo[1]);
                CHECK(!memcmp(&vi[0], &vi[1], sizeof *vi), "the vertex input part's own key");
                vk_pipe_part_src(VK_PART_PR, &pr[0], &src);
                vk_pipe_split(&src, m, &d, &vi[1], &pr[1], &fs[1], &fo[1]);
                CHECK(!memcmp(&pr[0], &pr[1], sizeof *pr), "the pre-rasterization part's own key");
                vk_pipe_part_src(VK_PART_FS, &fs[0], &src);
                vk_pipe_split(&src, fs[0].fs, &d, &vi[1], &pr[1], &fs[1], &fo[1]);
                CHECK(!memcmp(&fs[0], &fs[1], sizeof *fs), "the fragment shader part's own key");
                vk_pipe_part_src(VK_PART_FO, &fo[0], &src);
                vk_pipe_split(&src, m, &d, &vi[1], &pr[1], &fs[1], &fo[1]);
                CHECK(!memcmp(&fo[0], &fo[1], sizeof *fo), "the fragment output part's own key");
            }
            /* without a fragment program the write masks are off, so a mask is no output part of its own then */
            PipeKey a = base, b = base;
            a.fs = b.fs = VK_NULL_HANDLE;
            b.blend[0].mask = 1;
            CHECK(parts_differ(&a, &b, &d) == 0, "a write mask without a fragment program is no new part");
        }
}

/* ---- the fragment module's specialization constants in the key (vk_pipe_fs_spec): every state of the constants a
   module declares gives the pipeline those values back, and a constant it does not declare stays out of the key */
static void check_fs_spec(void) {
    for (u32 declared = 0; declared < 1u << SH_SPEC_COUNT; declared++)
        for (u32 state = 0; state < 128; state++) {
            int alpha_test = state & 1, lower_left = state >> 1 & 1, sprite_origin = state >> 2 & 1;
            int plain = state >> 6 & 1;
            u32 alpha_func = state >> 3 & 7, values[SH_SPEC_COUNT];
            u32 spec = vk_pipe_fs_spec(declared, alpha_test, alpha_func, lower_left, sprite_origin, plain);
            vk_pipe_fs_spec_values(spec, values);
            u32 want[SH_SPEC_COUNT] = {SH_SPEC_ALPHA_ALWAYS, 0, 0, 0};
            if (declared >> SH_SPEC_ALPHA & 1) want[SH_SPEC_ALPHA] = alpha_test ? alpha_func : SH_SPEC_ALPHA_ALWAYS;
            if (declared >> SH_SPEC_LOWER_LEFT & 1) want[SH_SPEC_LOWER_LEFT] = (u32)lower_left;
            if (declared >> SH_SPEC_SPRITE_FLIP & 1) want[SH_SPEC_SPRITE_FLIP] = sprite_origin == lower_left;
            if (declared >> SH_SPEC_DRAW_VARYING & 1) want[SH_SPEC_DRAW_VARYING] = (u32)plain;
            if (memcmp(values, want, sizeof want))
                fprintf(stderr, "constants %x, state %u: the pipeline gives %u %u %u %u, not %u %u %u %u\n", declared,
                        state, values[0], values[1], values[2], values[3], want[0], want[1], want[2], want[3]);
            CHECK(!memcmp(values, want, sizeof want), "a pipeline gives the declared constants the draw's state");
            CHECK(declared || !spec, "a module with no constant takes no pipeline of its own for the state");
        }
    CHECK(!vk_pipe_fs_spec(1u << SH_SPEC_ALPHA, 1, SH_SPEC_ALPHA_ALWAYS, 1, 0, 1) &&
              !vk_pipe_fs_spec(1u << SH_SPEC_ALPHA, 0, 3, 0, 1, 0),
          "the test off and the function always are one pipeline, whatever the origin and the run, for a module "
          "with no other");
}

/* ---- the formats a vertex program fetches in the key (vk_pipe_vs_fetch): each fetched attribute's record word gives
   the pipeline its format fields back, marked as named, whatever the stride in the word's low bits; an attribute the
   program does not fetch takes the constant's default, and a program that fetches none leaves the key as it was */
static void check_vs_fetch(void) {
    u32 word[32], key[16], values[32];
    for (u32 round = 0; round < 64; round++) {
        const u32 mask = round ? 0x9E3779B9u * round : 0;
        for (u32 i = 0; i < 32; i++) /* every format field's bit in some attribute, and a stride under them */
            word[i] =
                ((round * 2654435761u + i * 40503u) & SH_ATTR_FORMAT_MASK) | ((i * 37u + round) & SH_ATTR_STRIDE_MASK);
        vk_pipe_vs_fetch(mask, word, key);
        const int any = vk_pipe_vs_fetch_values(key, values);
        u32 wrong = 0;
        for (u32 i = 0; i < 32; i++) {
            const u32 want = mask >> i & 1 ? SH_FETCH_KNOWN | (word[i] & SH_ATTR_FORMAT_MASK) : 0;
            if (values[i] != want) {
                fprintf(stderr, "round %u, attribute %u of %#x: the pipeline gives %#x, not %#x\n", round, i, mask,
                        values[i], want);
                wrong++;
            }
        }
        CHECK(!wrong, "a pipeline gives each fetched attribute's constant its record word's format");
        CHECK(any == (mask != 0), "a program that fetches no attribute names no format");
        for (u32 i = 0; i < 32; i++) word[i] ^= SH_ATTR_STRIDE_MASK; /* another stride is the same pipeline */
        u32 other[16];
        vk_pipe_vs_fetch(mask, word, other);
        CHECK(!memcmp(key, other, sizeof key), "a stream's stride is not in the key");
    }
}

static void say(const char* line, int warn) {
    (void)warn;
    g_test.said++;
    snprintf(g_test.line, sizeof g_test.line, "%s", line);
}

/* The table's bans on a state as dynamic state hold for the choice: a stand-in device's driver and version, the
   members vk_gpl_bans turns off of a device that has them all, each said with its key, and the states the choice
   then leaves in the part's key. A member the device doesn't have is not said */
static void check_bans(void) {
    static const struct {
        const char* what;
        uint32_t driver, version, off; /* VkDriverId, driverVersion, the VK_DYN_PR_* a ban takes */
        const char* key;               /* in the last line said */
    } cases[] = {
        {"RADV 26.2.6", VK_DRIVER_ID_MESA_RADV, VK_MAKE_VERSION(26, 2, 6), 0, NULL},
        /* its depth clamp line only warns (a ban Eden lifted): the member stays dynamic and nothing is said */
        {"RADV 22.3.0", VK_DRIVER_ID_MESA_RADV, VK_MAKE_VERSION(22, 3, 0), 0, NULL},
        {"PowerVR", VK_DRIVER_ID_IMAGINATION_PROPRIETARY, VK_MAKE_VERSION(1, 21, 0),
         VK_DYN_PR_POLYGON | VK_DYN_PR_DEPTH_CLAMP, "extendedDynamicState3DepthClampEnable"},
        {"Intel on Windows", VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, 101u << 14 | 5000u, VK_DYN_PR_DEPTH_RANGE,
         "extendedDynamicState3DepthClipNegativeOneToOne"},
    };
    char err[512], line[512];
    CHECK(vk_bans_load(snx_vk_extension_bans_text, err, sizeof err), err);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        VkBanDevice device = {cases[i].what, "", "", cases[i].driver, cases[i].version, 0, SNX_VK_BAN_LINUX};
        vk_bans_device(&device);
        VkGplDevice d = full();
        u32 dyn = 0, lines = 0;
        for (u32 bit = cases[i].off; bit; bit &= bit - 1) lines++;
        g_test.said = 0;
        g_test.line[0] = 0;
        vk_gpl_bans(&d, say);
        CHECK(g_test.said == lines, cases[i].what);
        CHECK(!cases[i].key || strstr(g_test.line, cases[i].key), g_test.line);
        CHECK(vk_gpl_choose(&d, &dyn, line, sizeof line) && dyn == (63u & ~cases[i].off), cases[i].what);
        CHECK(!(cases[i].off & VK_DYN_PR_DEPTH_CLAMP) || !strstr(line, "depth clamp"), line);
        /* the depth range a ban takes is the last stage's, and the log says the ban's line and what it is on */
        vk_depth_range_line(&d, dyn, line, sizeof line);
        CHECK(!(cases[i].off & VK_DYN_PR_DEPTH_RANGE) ||
                  (d.depth_range_ban && strstr(line, "extension_bans.txt:") &&
                   strstr(line, "holds for extendedDynamicState3DepthClipNegativeOneToOne on this driver")),
              line);
        CHECK((cases[i].off & VK_DYN_PR_DEPTH_RANGE) || strstr(line, "is the device's"), line);
        /* without the member there is nothing to turn off, and nothing to say */
        d = full();
        d.polygon = d.depth_clamp = d.depth_range = 0;
        g_test.said = 0;
        vk_gpl_bans(&d, say);
        CHECK(g_test.said == 0, "no line for a member the device has not");
    }
}

/* the crash report's note of a pipeline (vk_pipe_key_text): the targets' formats and which blend, the depth and
   stencil formats, the samples and the topology's class always, then only what is set of the rest; cut at its size */
static void check_key_text(void) {
    PipeKey k = {0};
    char text[512];
    k.ncolor = 2;
    k.color[0] = VK_FORMAT_R8G8B8A8_UNORM;
    k.color[1] = VK_FORMAT_R16G16B16A16_SFLOAT;
    k.blend[0].en = 1;
    k.depth = VK_FORMAT_D24_UNORM_S8_UINT;
    k.stencil = VK_FORMAT_D24_UNORM_S8_UINT;
    k.samples = VK_SAMPLE_COUNT_4_BIT;
    k.topo_class = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vk_pipe_key_text(&k, text, sizeof text);
    CHECK(!strcmp(text, "color formats 37+blend 97, depth 129, stencil 129, 4 samples, topology class 3"), text);

    k = (PipeKey){0};
    k.topo_class = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    vk_pipe_key_text(&k, text, sizeof text);
    CHECK(!strcmp(text, "no color targets, depth 0, stencil 0, 1 sample, topology class 0"), text);

    k.tes = (VkShaderModule)(uintptr_t)1;
    k.patch = 4;
    k.topo_class = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
    k.polygon = VK_POLYGON_MODE_LINE;
    k.fs_spec = 0x5;
    k.vs_fetch[0] = 0x80008000u; /* attributes 0 and 1 named */
    k.logic_op = VK_LOGIC_OP_XOR + 1;
    k.advanced.operation = VK_BLEND_OP_MULTIPLY_EXT;
    k.alpha_to_coverage = 1;
    k.sample_shading = 1;
    k.conservative = 1;
    k.depth_clamp = 1;
    k.depth_clip = 1;
    k.provoking_last = 1;
    k.feedback = 1;
    vk_pipe_key_text(&k, text, sizeof text);
    CHECK(!strcmp(text, "no color targets, depth 0, stencil 0, 1 sample, topology class 10, 4 control points, polygon "
                        "mode 1, fragment specialization 0x5, 2 fetched attribute formats, logic op 6, advanced "
                        "blend 1000148012, alpha to coverage, every sample shaded, conservative, depth clamp, depth "
                        "clip off, the last vertex provokes, a feedback loop"),
          text);
    k.depth_clip = 2;
    vk_pipe_key_text(&k, text, sizeof text);
    CHECK(strstr(text, ", depth clamp, depth clip on, ") != NULL, text);

    k = (PipeKey){0};
    k.mesh = 1;
    vk_pipe_key_text(&k, text, sizeof text);
    CHECK(!strcmp(text, "no color targets, depth 0, stencil 0, 1 sample, mesh"), text);

    /* cut at the buffer's end, its end kept; no room writes nothing */
    vk_pipe_key_text(&k, text, 10);
    CHECK(!strcmp(text, "no color "), text);
    text[0] = 'z';
    vk_pipe_key_text(&k, text, 0);
    CHECK(text[0] == 'z', "a buffer of no bytes was written");
}

/* The depth clamp's range (VK_EXT_depth_clamp_control) is the pre-rasterization part's dynamic state, and only where
   the renderer uses the extension */
static void check_clamp_range(void) {
    VkDynamicState s[VK_PIPE_DYN_MAX];
    PipeDynIn in = {0};
    u32 n = vk_pipe_dynamic(VK_PART_ALL, &in, s);
    CHECK(!has(s, n, VK_DYNAMIC_STATE_DEPTH_CLAMP_RANGE_EXT), "no clamp range without the extension");
    in.clamp_range = 1;
    u32 m = vk_pipe_dynamic(VK_PART_ALL, &in, s);
    CHECK(m == n + 1 && s[m - 1] == VK_DYNAMIC_STATE_DEPTH_CLAMP_RANGE_EXT, "the clamp range after the others");
    n = vk_pipe_dynamic(VK_PART_PR, &in, s);
    CHECK(has(s, n, VK_DYNAMIC_STATE_DEPTH_CLAMP_RANGE_EXT), "in the pre-rasterization part");
    n = vk_pipe_dynamic(VK_PART_VI | VK_PART_FS | VK_PART_FO, &in, s);
    CHECK(!has(s, n, VK_DYNAMIC_STATE_DEPTH_CLAMP_RANGE_EXT), "in no other part");
}

/* a conservative draw's dilation: whole within the device's most, else cut to it, and the cut said with both values */
static void check_conservative_dilation(void) {
    char line[256];
    strcpy(line, "left from before");
    CHECK(vk_conservative_dilation(0, 0.75f, line, sizeof line) == 0.0f && !line[0], "no conservative draw");
    CHECK(vk_conservative_dilation(1, 0.0f, line, sizeof line) == 0.0f && !line[0], "no dilation asked for");
    CHECK(vk_conservative_dilation(3, 0.75f, line, sizeof line) == 0.5f && !line[0], "half a pixel within 0.75");
    CHECK(vk_conservative_dilation(4, 0.75f, line, sizeof line) == 0.75f && !line[0], "the most asked, and had");
    /* a device that overestimates by no more than a quarter pixel, and one by none (RADV) */
    CHECK(vk_conservative_dilation(4, 0.25f, line, sizeof line) == 0.25f, "0.75 cut to 0.25");
    CHECK(strstr(line, "a conservative raster dilation of 0.75 pixels is drawn as 0.25") != NULL, line);
    CHECK(vk_conservative_dilation(3, 0.0f, line, sizeof line) == 0.0f, "0.50 cut to none");
    CHECK(strstr(line, "a conservative raster dilation of 0.50 pixels is drawn as 0.00") != NULL, line);
    CHECK(vk_conservative_dilation(3, 0.0f, NULL, 0) == 0.0f, "with no room for a line");
}

/* the color targets a draw writes nothing to, left out of its pipeline (VK_EXT_dynamic_rendering_unused_attachments):
   two draws into passes that differ only there have one key, and a written target, target 0 under alpha to coverage
   and the target of coverage to color keep theirs */
static void check_unwritten_targets(void) {
    PipeKey a = {.ncolor = 3, .color = {37, 44, 97}}, b;
    a.blend[0].mask = 15;
    a.blend[1].en = 1;
    a.blend[1].sc = 6;
    a.blend[2].mask = 1;
    b = a;
    b.color[1] = 50; /* another format where the draw writes nothing */
    vk_pipe_unwritten_targets(&a);
    vk_pipe_unwritten_targets(&b);
    CHECK(!memcmp(&a, &b, sizeof a), "two passes that differ at an unwritten target give one key");
    CHECK(a.color[0] == 37 && a.color[1] == 0 && a.color[2] == 97 && !a.blend[1].en && !a.blend[1].sc,
          "the unwritten target UNDEFINED with no blend, the written ones as they were");
    PipeKey c = {.ncolor = 2, .color = {37, 37}, .alpha_to_coverage = 1, .coverage_to_color = 2};
    vk_pipe_unwritten_targets(&c);
    CHECK(c.color[0] == 37 && c.color[1] == 37, "alpha to coverage's target 0 and coverage to color's target stay");
}

/* the blending as dynamic state: a key's blend and write masks give way to PIPE_BLEND_DYNAMIC, so two blends are one
   key, and the fragment output part lists the three dynamic states; an advanced equation and a key with no color
   target stay as they are */
static void check_blend_key(void) {
    PipeKey a = {.ncolor = 2, .color = {37, 37}}, b, ka, kb;
    a.blend[0].mask = 15;
    b = a;
    b.blend[0].en = 1;
    b.blend[0].sc = 6;
    b.blend[1].mask = 3;
    CHECK(vk_pipe_blend_key(&a, &ka) && vk_pipe_blend_key(&b, &kb), "two blends made dynamic");
    CHECK(!memcmp(&ka, &kb, sizeof ka), "two blends of one draw state give one key");
    CHECK(vk_pipe_blend_dynamic(&ka) && !vk_pipe_blend_dynamic(&a), "the dynamic mark, and a static key without it");
    CHECK(ka.blend[1].mask == PIPE_BLEND_DYNAMIC && ka.blend[2].mask == 0, "the mark on the targets the key has");
    PipeKey adv = a, none = {.ncolor = 0};
    adv.advanced.operation = 1;
    CHECK(!vk_pipe_blend_key(&adv, &ka) && !vk_pipe_blend_key(&none, &ka), "an advanced equation, no target: static");
    VkDynamicState out[VK_PIPE_DYN_MAX];
    const PipeDynIn in = {.blend = 1};
    u32 n = vk_pipe_dynamic(VK_PART_FO, &in, out), found = 0;
    for (u32 i = 0; i < n; i++)
        found += out[i] == VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT ||
                 out[i] == VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT || out[i] == VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT;
    CHECK(found == 3, "the fragment output part's three blend states");
    CHECK(vk_pipe_dynamic(VK_PART_PR, &in, out) == vk_pipe_dynamic(VK_PART_PR, &(PipeDynIn){0}, out),
          "no blend state in the pre-rasterization part");
}

int main(void) {
    check_blend_key();
    check_unwritten_targets();
    check_conservative_dilation();
    check_off();
    check_dynamic();
    check_depth_range();
    check_depth_clip();
    check_clamp_range();
    check_bans();
    check_states();
    check_split();
    check_fs_spec();
    check_vs_fetch();
    check_key_text();
    printf("%s: %u checks, %u failed\n", g_test.failures ? "FAIL" : "PASS", g_test.checks, g_test.failures);
    return g_test.failures != 0;
}
