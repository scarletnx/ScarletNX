/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* glslc: the OpenGL ES shading language compiled into SPIR-V, for the backends that run OpenGL ES programs on Vulkan.
   It takes GLSL ES 1.00, 3.00, 3.10 and 3.20 (what an OpenGL ES 3.2 GPU of the Mali-G52's class takes) for the
   vertex, fragment and compute stages, and writes a SPIR-V 1.3 module for Vulkan 1.1. docs/layers/gpu/glslc.md lists what it
   compiles, what it does not yet, and how the OpenGL ES interface (locations, bindings, loose uniforms) maps onto
   Vulkan's. Nothing in the build compiles a shader with it: ScarletNX's own shaders are Vulkan GLSL, compiled by the
   host's glslangValidator (cmake/glsl.cmake).

   Locations follow declaration order. An in or out variable without layout(location) takes the first free location
   after the given ones, in the order the shader declares them: a matrix one per column, an array one per element.
   OpenGL ES links a vertex output to a fragment input by name, and SPIR-V by location, so a backend matches the two
   stages' result.reflect lists by name, or keeps their declarations in the same order.

   The source stays where the caller keeps it: every token and name is a view of it, a 16-bit position and length.
   Tokens, syntax nodes, types and symbols are arrays of fixed-size records that refer to each other by 16-bit index,
   carved from the caller's workspace by each compilation. Each array has the upper bound below; a shader that needs
   more is refused with an error that names the bound and how much it needed. */
#ifndef SNX_GLSLC_H
#define SNX_GLSLC_H
#include <stddef.h>
#include <stdint.h>

/* The bounds of one compilation. Positions and indices are 16 bits, so none is past 65535 */
#define SNX_GLSLC_MAX_SOURCE       65535u  /* bytes of source: a view's position is 16 bits */
#define SNX_GLSLC_MAX_TOKENS       32768u  /* tokens after preprocessing, the end included */
#define SNX_GLSLC_MAX_MACROS       512u    /* #define'd names, the predefined ones the shader reads included */
#define SNX_GLSLC_MAX_NAMES        8192u   /* distinct names the preprocessor reads, predefined macros' included */
#define SNX_GLSLC_MAX_MACRO_TOKENS 8192u   /* the parameters and bodies of every macro */
#define SNX_GLSLC_MAX_EXPANSION    4096u   /* the tokens one macro use expands to, with its arguments */
#define SNX_GLSLC_MAX_MACRO_DEPTH  32u     /* macros expanding inside each other */
#define SNX_GLSLC_MAX_IF_DEPTH     64u     /* #if, #ifdef and #ifndef nested */
#define SNX_GLSLC_MAX_LINE_MARKS   256u    /* #line directives */
#define SNX_GLSLC_MAX_SYNTH        4096u   /* bytes of text glslc writes: predefined macros, __LINE__'s numbers */
#define SNX_GLSLC_MAX_NODES        32768u  /* syntax nodes: no construct makes more than it has tokens */
#define SNX_GLSLC_MAX_TYPES        2048u   /* types: the built-in ones, arrays, structs and blocks */
#define SNX_GLSLC_MAX_MEMBERS      2048u   /* members of every struct and block */
#define SNX_GLSLC_MAX_SYMBOLS      4096u   /* variables, parameters, functions and struct names declared */
#define SNX_GLSLC_MAX_PARAMS       2048u   /* parameters of every function prototype */
#define SNX_GLSLC_MAX_CALLS        4096u   /* calls between user functions, for the recursion check */
#define SNX_GLSLC_MAX_DEPTH        96u     /* expressions and statements nested in each other */
#define SNX_GLSLC_MAX_SCOPES       64u     /* scopes nested in each other */
#define SNX_GLSLC_MAX_WORDS        262144u /* words of SPIR-V the module may have */
#define SNX_GLSLC_MAX_REFLECT      256u    /* entries of GlslcResult.reflect */
#define SNX_GLSLC_MAX_BOOLS        256u    /* entries of GlslcResult.bools */

typedef enum { SNX_GLSLC_VERTEX = 0, SNX_GLSLC_FRAGMENT = 1, SNX_GLSLC_COMPUTE = 2 } GlslcStage;

/* A piece of the source: source[pos, pos + len) */
typedef struct {
    uint16_t pos, len;
} GlslcView;

/* What the shader's interface became, for the caller to bind: GLSL ES names its inputs and resources, Vulkan numbers
   them */
typedef enum {
    SNX_GLSLC_REFLECT_INPUT = 0,         /* an in (or attribute, varying) variable: location */
    SNX_GLSLC_REFLECT_OUTPUT = 1,        /* an out variable, gl_FragColor and gl_FragData included: location */
    SNX_GLSLC_REFLECT_UNIFORM = 2,       /* a uniform outside a block, a member of the default uniform block: offset */
    SNX_GLSLC_REFLECT_SAMPLER = 3,       /* binding, set */
    SNX_GLSLC_REFLECT_IMAGE = 4,         /* binding, set */
    SNX_GLSLC_REFLECT_UNIFORM_BLOCK = 5, /* binding, set, size; the default uniform block has an empty name, and the
                                            first free binding of set 0 once the other resources are placed */
    SNX_GLSLC_REFLECT_BUFFER_BLOCK = 6   /* binding, set, size (without a runtime-sized last member) */
} GlslcReflectKind;

typedef enum {
    SNX_GLSLC_BASE_BOOL = 0,
    SNX_GLSLC_BASE_INT = 1,
    SNX_GLSLC_BASE_UINT = 2,
    SNX_GLSLC_BASE_FLOAT = 3,
    SNX_GLSLC_BASE_STRUCT = 4, /* a struct, or a block */
    SNX_GLSLC_BASE_OPAQUE = 5  /* a sampler or an image */
} GlslcBase;

typedef struct {
    GlslcView name;    /* the name the source declares it with; a gl_ name is a view of its first use */
    GlslcView member;  /* a sampler inside a struct: its member's name, name being the uniform's; empty otherwise */
    uint8_t kind;      /* GlslcReflectKind */
    uint8_t base;      /* GlslcBase of the type, or of an array's elements */
    uint8_t rows;      /* components of a vector, rows of a matrix, 1 for a scalar */
    uint8_t cols;      /* columns of a matrix, 1 otherwise */
    uint16_t array;    /* elements of an array, 0 when it is not one */
    uint16_t location; /* inputs and outputs: the location; samplers, images and blocks: the binding */
    uint16_t set;      /* samplers, images and blocks: the descriptor set */
    uint16_t pad;
    uint32_t offset; /* uniforms: the byte offset in the default uniform block; blocks: their size in bytes */
} GlslcReflect;

typedef struct {
    uint32_t words;        /* SPIR-V words of the module: written when they fit the buffer, else what it must hold */
    uint32_t line, column; /* the error's place, from 1 (the #line directives applied); 0 without an error */
    uint16_t version;      /* the GLSL ES version compiled: 100, 300, 310 or 320 */
    uint16_t warnings;     /* how many warnings there were; warning holds the first */
    uint16_t reflect_count;
    uint16_t bool_count;
    char error[256];   /* the error, "" when the compilation worked */
    char warning[256]; /* the first warning, "" without one */
    GlslcReflect reflect[SNX_GLSLC_MAX_REFLECT];
    /* The members of the module's laid-out structs (a block's, the default uniform block's, a struct's in them) that
       hold a GLSL bool, a bvec or an array of them, which memory keeps as 32-bit unsigned integers: each the struct's
       SPIR-V id and the member's index, for a backend that reads the module's types and says a bool uniform is one */
    struct {
        uint32_t type, member;
    } bools[SNX_GLSLC_MAX_BOOLS];
} GlslcResult;

/* A sampler, image or block as the backend's binding map sees it, in the order the shader declares them */
typedef struct {
    GlslcView name;       /* a sampler's or image's name, a block's own (not its instance's) */
    GlslcView member;     /* a sampler inside a struct: its member's name, name being the uniform's; empty otherwise */
    uint8_t kind;         /* SNX_GLSLC_REFLECT_SAMPLER, IMAGE, UNIFORM_BLOCK or BUFFER_BLOCK */
    uint8_t texel_buffer; /* 1 for a samplerBuffer or imageBuffer: a texel buffer's descriptor */
    uint16_t array;       /* elements of an array of them, 0 for one */
    int16_t set, binding; /* as the source gave them, -1 where it gave none */
    uint16_t pad;
    uint32_t size; /* a block's bytes, as laid out */
} GlslcResource;

/* The backend's binding map: writes the set and binding the resource takes and returns 0, or returns something else
   to refuse the shader. Two resources at one set and binding are an error */
typedef int (*GlslcBindFn)(void* user, const GlslcResource* resource, uint32_t* set, uint32_t* binding);

/* How the shader reads a uniform block, as a backend that binds them as a translator binds a GPU's constant buffers
   wants (GlslcBlockFn's answer) */
enum {
    SNX_GLSLC_BLOCK_UNIFORM = 0, /* a uniform buffer that holds the block from its start */
    SNX_GLSLC_BLOCK_STORAGE = 1, /* a read-only storage buffer of the same layout */
    /* a window: a uniform buffer of up to 64 KiB that holds the block's bytes at an offset, in 16-byte units, that the
       shader reads from the 16 bits of its push constants from *offset_bit on (a multiple of 16). The block takes no
       more than 65536 bytes */
    SNX_GLSLC_BLOCK_WINDOW = 2
};
/* The backend's map of how each uniform block it placed (the default one too, with map_default) is read: one of
   SNX_GLSLC_BLOCK_*, with a window's *offset_bit. Any other answer refuses the shader, saying it */
typedef int (*GlslcBlockFn)(void* user, uint32_t set, uint32_t binding, uint32_t* offset_bit);

typedef struct {
    GlslcStage stage;
    /* NULL: each resource at the set and binding it gives, else at the first free binding of set 0. The default
       uniform block takes the first free binding of set 0 after the others, unless map_default gives it to the map */
    GlslcBindFn bind;
    void* bind_user; /* bind's first argument */
    /* nonzero: bind places the default uniform block too, as a UNIFORM_BLOCK with an empty name and its size, after
       the other resources. A program's stages each have a default block, and the backend puts them apart */
    int map_default;
    /* nonzero: a fragment shader reads gl_FragCoord.y as y * flip.x + flip.y and gl_PointCoord.y as y * flip.z +
       flip.w, flip a vec4 at offset 0 of a push constant block. A backend that draws a framebuffer with a negative
       viewport height (GL's origin) gives (-1, height, 1, 0) there, and (1, 0, -1, 1) for one drawn upright */
    int flip_y;
    /* nonzero: the shader is a desktop OpenGL context's, so it may also be desktop GLSL: #version 110 and 120 compile
       as GLSL ES 1.00 (120 with the f suffix), 330 and 330 core as GLSL ES 3.00, and no #version as 110. Such a
       shader has no GL_ES macro, __VERSION__ is its own version, and every type is highp by default in every stage,
       as desktop GLSL has no precision of its own. GLSL ES versions compile as they are */
    int desktop;
    /* NULL: each uniform block a uniform buffer that holds it from its start. Else how each one bind placed is read,
       bind_user its first argument. A shader with a window reads its offsets from push constants, and so takes no
       flip_y that reads gl_FragCoord or gl_PointCoord */
    GlslcBlockFn block;
    /* nonzero: accept #version 300, 310 and 320 without 'es' as GLSL ES (Switch's NVIDIA driver accepts them) */
    int bare_es_version;
} GlslcOptions;

/* The scratch memory of compilations: every array of the bounds above, carved anew by each compilation, so nothing
   lives in it from one to the next. A caller keeps one for each thread that compiles and gives it to every
   compilation there; glslc allocates nothing. */
typedef struct {
    void* memory; /* 16-byte aligned, as malloc's memory is */
    size_t size;
} GlslcWorkspace;

/* the bytes a workspace takes */
size_t snx_glslc_workspace_size(void);

/* size bytes at memory as workspace: 0, or -1 (and result->error) when memory is NULL, smaller than
   snx_glslc_workspace_size() or not 16-byte aligned. The memory stays the caller's */
int snx_glslc_workspace_init(GlslcWorkspace* workspace, void* memory, size_t size, GlslcResult* result);

/* Compiles size bytes of GLSL ES at source for options->stage into a SPIR-V module at words, which holds capacity
   words, in workspace, which one compilation uses at a time; options->bind places the resources. Returns 0 when the
   module is written, -1 when the source has an error (result->error, line, column) or the module needs more than
   capacity words (result->words says how many). The source needs no terminating NUL, and must stay while result's
   views are read */
int snx_glslc_compile(GlslcWorkspace* workspace, const GlslcOptions* options, const char* source, size_t size,
                      uint32_t* words, size_t capacity, GlslcResult* result);
#endif
