/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* the .ini's settings tables (ini.h): finding a key, reading a value into its variable, and writing it back */
#include "nx/runtime/ini.h"
#include "common/utilities/c_locale.h"
#include "common/utilities/common.h" /* SNX_IOS */
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

const IniOpt* ini_find(const IniOpt* table, const char* key) {
    for (; table->key; ++table)
        if (!strcmp(table->key, key)) return table;
    return NULL;
}
/* the file's state: where a line is said (ini_set_say), and the names whose older spelling this run said, as
   pointers into the names ini_arg was given; past the room the rest are said each time */
static struct {
    void (*say)(const char* line);
    const char* said_old[64];
    int said_olds;
} g_ini;
void ini_set_say(void (*say)(const char* line)) { g_ini.say = say; }
static void say_line(const char* line) {
    if (g_ini.say)
        g_ini.say(line);
    else
        fprintf(stderr, "%s\n", line);
}

/* name's place in names (count of them, in the order strcmp sorts them), -1 for none */
static int name_at(const char* name, const char* const* names, int count) {
    int low = 0, high = count;
    while (low < high) {
        int middle = low + (high - low) / 2, order = strcmp(name, names[middle]);
        if (!order) return middle;
        if (order < 0)
            high = middle;
        else
            low = middle + 1;
    }
    return -1;
}
const char* ini_arg(const char* arg, char* key, size_t size, const char* const* names, int count) {
    const char* eq = strchr(arg, '=');
    size_t length = eq ? (size_t)(eq - arg - 2) : 0;
    char dashed[128];
    int at, i;
    if (strncmp(arg, "--", 2) || !eq || length >= size) return NULL;
    memcpy(key, arg + 2, length);
    key[length] = 0;
    if (name_at(key, names, count) >= 0) {
        for (char* p = key; *p; p++)
            if (*p == '-') *p = '_';
        return eq + 1;
    }
    /* an older version's key with a - for each _ (--llvm-batch=ipo): that key, for the reader to say (ini_deprecated) */
    if (strchr(key, '-')) {
        char older[64];
        if (length >= sizeof older) return eq + 1;
        for (i = 0; key[i]; i++) older[i] = key[i] == '-' ? '_' : key[i];
        older[i] = 0;
        if (ini_deprecated(older)) memcpy(key, older, length + 1);
        return eq + 1;
    }
    /* the key itself, the older spelling of a name with - (no - in it, as a key has none): read, and said once a
       run with the name now */
    if (length >= sizeof dashed) return eq + 1;
    for (i = 0; key[i]; i++) dashed[i] = key[i] == '_' ? '-' : key[i];
    dashed[i] = 0;
    at = name_at(dashed, names, count);
    if (at < 0) return eq + 1;
    for (i = 0; i < g_ini.said_olds && g_ini.said_old[i] != names[at]; i++) continue;
    if (i == g_ini.said_olds) {
        char line[512];
        if (g_ini.said_olds < (int)(sizeof g_ini.said_old / sizeof *g_ini.said_old))
            g_ini.said_old[g_ini.said_olds++] = names[at];
        snprintf(line, sizeof line, "settings: --%s is the old spelling of --%s: it is read as that; write --%s", key,
                 names[at], names[at]);
        say_line(line);
    }
    return eq + 1;
}
size_t ini_option(char* out, size_t size, const char* key, const char* value) {
    size_t length = (size_t)snprintf(out, size, "--%s=%s", key, value), end = 2 + strlen(key);
    for (size_t i = 2; i < end && i + 1 < size; i++)
        if (out[i] == '_') out[i] = '-';
    return length;
}

/* a value not taken as given: ini_check's why, and the value the setting has now, as the .ini writes it (the default,
   or the value before a reload) */
static void say(const IniOpt* o, const char* v) {
    char why[256], value[64], line[1024];
    ini_check(o, v, why, sizeof why);
    if (o->type == INI_TEXT)
        snprintf(line, sizeof line, "settings: %s: it keeps \"%s\"", why, (const char*)o->var);
    else {
        ini_format(o, value, sizeof value);
        snprintf(line, sizeof line, "settings: %s: it keeps %s", why, value);
    }
    say_line(line);
}

void ini_read(const IniOpt* o, const char* v) {
    char why[256];
    char* end;
    double d;
    if (o->type == INI_TEXT) {
        size_t n = strlen(v);
        if (n >= o->size) {
            say(o, v);
            return;
        }
        memcpy(o->var, v, n + 1);
        if (o->set) o->set(o, v);
        return;
    }
    d = snx_strtod(v, &end);
    if (end == v || d != d) { /* NaN would pass the range unclamped */
        say(o, v);
        return;
    }
    if (d < o->lo) d = o->lo;
    if (d > o->hi) d = o->hi;
    /* atomic: other threads read some of the settings while a reload writes them (the GPU thread's vsync) */
    if (o->type == INI_INT)
        atomic_store_explicit((_Atomic int*)o->var, (int)d, memory_order_relaxed);
    else {
        float f = (float)d;
        atomic_store_explicit((_Atomic float*)o->var, f, memory_order_relaxed);
    }
    /* clamped, an int's whole part, or a number with something after it */
    if (ini_check(o, v, why, sizeof why)) say(o, v);
    if (o->set) o->set(o, v);
}

int ini_check(const IniOpt* o, const char* v, char* out, size_t n) {
    char* end;
    double d;
    if (o->type == INI_TEXT) {
        if (strlen(v) < o->size) return 0;
        snprintf(out, n, "%s's value is longer than %u bytes", o->key, (unsigned)o->size - 1);
        return -1;
    }
    d = snx_strtod(v, &end);
    if (end != v && !*end && d == d && d >= o->lo && d <= o->hi && (o->type == INI_FLOAT || d == (double)(long)d))
        return 0;
    if (o->type == INI_INT)
        snx_snprintf_c(out, n, "%s=%s is not a whole number from %.0f to %.0f", o->key, v, o->lo, o->hi);
    else
        snx_snprintf_c(out, n, "%s=%s is not a number from %g to %g", o->key, v, o->lo, o->hi);
    return -1;
}

void ini_format(const IniOpt* o, char* out, size_t n) {
    if (o->type == INI_INT)
        snprintf(out, n, "%d", *(const int*)o->var);
    else if (o->type == INI_FLOAT)
        snx_snprintf_c(out, n, "%g", (double)*(const float*)o->var);
    else
        snprintf(out, n, "%s", (const char*)o->var);
}

int ini_at_default(const IniOpt* o) {
    if (o->type == INI_TEXT) return !strcmp((const char*)o->var, o->def ? o->def : "");
    if (!o->def) return atomic_load_explicit((_Atomic const int*)o->var, memory_order_relaxed) == INT_MIN;
    double def = snx_strtod(o->def, NULL);
    if (o->type == INI_INT) return atomic_load_explicit((_Atomic const int*)o->var, memory_order_relaxed) == (int)def;
    return atomic_load_explicit((_Atomic const float*)o->var, memory_order_relaxed) == (float)def;
}

size_t ini_perf_keys(const IniOpt* table, const char* skip, char* out, size_t n) {
    size_t at = 0;
    if (n) out[0] = 0;
    for (; table->key; ++table) {
        size_t len = strlen(table->key);
        if (!(table->flags & INI_PERF) || ini_at_default(table) || (skip && !strcmp(table->key, skip))) continue;
        if (at && at < n) snprintf(out + at, n - at, ",");
        at += at ? 1 : 0;
        if (at < n) snprintf(out + at, n - at, "%s", table->key);
        at += len;
    }
    return at;
}

int ini_changed(const IniOpt* table, int flags, char* out, size_t n) {
    size_t at = 0;
    int count = 0;
    if (n) out[0] = 0;
    for (; table->key; ++table) {
        char value[64];
        const char* shown = value;
        if (!table->def || ini_at_default(table)) continue;
        if (table->type == INI_TEXT)
            shown = (const char*)table->var;
        else
            ini_format(table, value, sizeof value);
        if (at < n) {
            if (table->type == INI_TEXT && (flags & INI_CHANGED_NO_TEXT))
                at += (size_t)snprintf(out + at, n - at, "%s%s", count ? ", " : "", table->key);
            else
                at += (size_t)snprintf(out + at, n - at, "%s%s=%s", count ? ", " : "", table->key, shown);
        }
        if (at < n && (flags & INI_CHANGED_DEFAULT))
            at += (size_t)snprintf(out + at, n - at, table->type == INI_TEXT ? " (default \"%s\")" : " (default %s)",
                                   table->def);
        ++count;
    }
    return count;
}

static int step_of(const IniOpt* o) { return o->step > 0 ? o->step : 1; }
void ini_word(const IniOpt* o, int v, char* out, size_t n) {
    const char* w = o->words;
    double at = o->lo;
    size_t len;
    for (; w; w += len + 1, at += step_of(o)) {
        const char* mark;
        len = strcspn(w, "|");
        mark = (const char*)memchr(w, '#', len);
        if (mark) { /* a number from here on */
            snprintf(out, n, "%.*s%d%.*s", (int)(mark - w), w, v + o->shift, (int)(len - (size_t)(mark - w) - 1),
                     mark + 1);
            return;
        }
        if ((double)v == at) {
            snprintf(out, n, "%.*s", (int)len, w);
            return;
        }
        if (!w[len]) break;
    }
    snprintf(out, n, "%d", v); /* no word for it */
}
double ini_float_step(double v, double lo, double hi, int dir) {
    double unit = hi - lo > 2 ? 0.25 : 0.05, at = v / unit, grid = (double)(long long)(at + (at < 0 ? -0.5 : 0.5));
    double to;
    if (at - grid < 1e-9 && grid - at < 1e-9) /* on the grid: the next point of it */
        to = (grid + (dir < 0 ? -1 : 1)) * unit;
    else /* between two points: the one that way */
        to = (dir < 0 ? (double)(long long)(at - (at < 0 ? 1 : 0)) : (double)(long long)(at + (at < 0 ? 0 : 1))) * unit;
    return to < lo ? lo : to > hi ? hi : to;
}
/* the i-th of o's steps (settings.txt's steps), into *v: 1, 0 past the last */
static int step_at(const IniOpt* o, int i, int* v) {
    const char* c = o->steps;
    while (c && i-- > 0 && (c = strchr(c, '|')) != NULL) ++c;
    if (!c || !*c) return 0;
    *v = atoi(c);
    return 1;
}
int ini_step(const IniOpt* o, int v, int dir) {
    int step = step_of(o), count;
    if (o->steps) { /* the next listed value either way, stopping at the ends; from one between two, its neighbour */
        int i, at, prev = (int)o->lo;
        for (i = 0; step_at(o, i, &at); ++i) {
            if (dir > 0 && at > v) return at;
            if (dir < 0 && at >= v) return i ? prev : at;
            prev = at;
        }
        return dir < 0 ? prev : (i ? prev : v);
    }
    if (!o->words || strchr(o->words, '#') || (o->flags & INI_SLIDER)) {
        double n = (double)v + (double)dir * step;
        return n < o->lo ? (int)o->lo : n > o->hi ? (int)o->hi : (int)n;
    }
    count = (int)((o->hi - o->lo) / step) + 1;
    return (int)o->lo + (((v - (int)o->lo) / step + dir) % count + count) % count * step;
}

/* the listing, appended to out as it fits */
typedef struct {
    char* out;
    size_t size, at;
} Listing;
static void put(Listing* l, const char* fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(l->at < l->size ? l->out + l->at : NULL, l->at < l->size ? l->size - l->at : 0, fmt, ap);
    va_end(ap);
    if (n > 0) l->at += (size_t)n;
}
static void list_help(Listing* l, const char* help) {
    for (; *help; help++)
        if (*help == '\n') {
            while (help[1] == ' ' || help[1] == ';') help++;
            put(l, " ");
        } else
            put(l, "%c", *help);
}
static void list_values(Listing* l, const IniOpt* o) {
    int step = o->step > 0 ? o->step : 1, v, first = 1;
    char word[64];
    if (o->flags & INI_BOXES) { /* its items, as they are */
        put(l, "%s", o->words ? o->words : "");
        return;
    }
    if (o->type == INI_TEXT && o->words) { /* value=word already */
        put(l, "%s", o->words);
        return;
    }
    if (o->type != INI_INT) return;
    if (o->steps) { /* the values listed, each with its word */
        for (int i = 0; step_at(o, i, &v); ++i) {
            if (o->words)
                ini_word(o, v, word, sizeof word);
            else
                snprintf(word, sizeof word, "%d", v);
            put(l, "%s%d=%s", i ? "|" : "", v, word);
        }
        return;
    }
    /* typed: a number of no words, or more than the menus step through */
    if (!o->words && (o->lo < 0 || (o->hi - o->lo) / step + 1 > 16)) return;
    if (o->words && strchr(o->words, '#') && (o->hi - o->lo) / step + 1 > 128) return;
    for (v = (int)o->lo; v <= (int)o->hi; v += step) {
        if (o->words)
            ini_word(o, v, word, sizeof word);
        else
            snprintf(word, sizeof word, "%d", v);
        put(l, "%s%d=%s", first ? "" : "|", v, word);
        first = 0;
    }
}
#ifndef SNX_TR_NOOP
#define SNX_TR_NOOP(s) s
#endif
const char* ini_only_words(int flags) {
    switch (flags & INI_ONLY) {
        case INI_ONLY_MACOS: return SNX_TR_NOOP("macOS only");
        case INI_ONLY_WINDOWS: return SNX_TR_NOOP("Windows only");
        case INI_ONLY_ANDROID: return SNX_TR_NOOP("Android only");
        case INI_ONLY_LINUX: return SNX_TR_NOOP("Linux and Android only");
        case INI_ONLY_ARM64_LINUX: return SNX_TR_NOOP("arm64 Linux and Android only");
        case INI_ONLY_NONE: return SNX_TR_NOOP("Not offered");
        case INI_ONLY_APPLE: return SNX_TR_NOOP("macOS and iOS only");
        default: return NULL;
    }
}
/* whether this system is one of those only names */
static int only_here(int only) {
#if defined(__APPLE__) && !defined(SNX_IOS)
    return only == INI_ONLY_MACOS || only == INI_ONLY_APPLE;
#elif defined(__APPLE__)
    return only == INI_ONLY_APPLE;
#elif defined(_WIN32)
    return only == INI_ONLY_WINDOWS;
#elif defined(__linux__)
    if (only == INI_ONLY_LINUX) return 1;
#if defined(__ANDROID__)
    if (only == INI_ONLY_ANDROID) return 1;
#endif
#if defined(__aarch64__)
    if (only == INI_ONLY_ARM64_LINUX) return 1;
#endif
    return 0;
#else
    (void)only;
    return 0;
#endif
}
const char* ini_only(const IniOpt* o) { return only_here(o->flags & INI_ONLY) ? NULL : ini_only_words(o->flags); }
/* the help of a repeated setting's later instance (a player's), which only its first has: that of the row before it
   with its name, "" for none */
static const char* repeated_help(const IniOpt* table, const IniOpt* o) {
    const IniOpt* p;
    for (p = o; p > table;) {
        --p;
        if (p->help && p->name && o->name && !strcmp(p->name, o->name)) return p->help;
    }
    return "";
}
/* a row's marks (ini.h's INI_SLIDER, INI_OPEN, INI_BOXES, INI_PATH), a space between two, into out; empty for none */
static void list_marks(const IniOpt* o, char* out, size_t size) {
    const char* path = (o->flags & INI_PATH) == INI_PATH_FOLDER ? "folder"
                       : (o->flags & INI_PATH) == INI_PATH_FILE ? "file"
                       : (o->flags & INI_PATH) == INI_PATH_SAVE ? "save"
                                                                : NULL;
    const char* marks[] = {o->flags & INI_SLIDER ? "slider" : NULL, (o->flags & INI_OPEN) || o->steps ? "open" : NULL,
                           o->flags & INI_BOXES ? "boxes" : NULL, path};
    size_t n = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof marks / sizeof *marks; ++i)
        if (marks[i] && n < size) n += (size_t)snprintf(out + n, size - n, "%s%s", n ? " " : "", marks[i]);
}
size_t ini_list_text(const IniSection* sections, int count, char* out, size_t size) {
    static const char* const types[] = {"int", "float", "text"};
    Listing l;
    const char* help = "";
    int s, t;
    l.out = out;
    l.size = size;
    l.at = 0;
    if (size) out[0] = 0;
    for (s = 0; s < count; s++)
        for (t = 0; t < INI_SECTION_TABLES && sections[s].table[t]; t++) {
            const IniOpt* o;
            for (o = sections[s].table[t]; o->key; o++) {
                if (o->help)
                    help = o->help;
                else if (repeated_help(sections[s].table[t], o)[0]) /* a later instance: its first's */
                    help = repeated_help(sections[s].table[t], o);
                /* else none: the one before covers it */
                if (o->flags & INI_IN_GAME) continue;
                /* the range in its digits, which the launcher's Settings take and say as they read: %g's six cut
                   1048576 to 1.04858e+06 */
                put(&l, "%s%s%s\t%s\t%s\t%s\t%.15g\t%.15g\t", sections[s].name, sections[s].page[t] ? "/" : "",
                    sections[s].page[t] ? sections[s].page[t] : "", o->key, o->def ? o->def : "", types[o->type], o->lo,
                    o->hi);
                list_help(&l, help);
                put(&l, "\t%s\t", o->name ? o->name : "");
                list_values(&l, o);
                put(&l, "\t%s", ini_only(o) ? ini_only(o) : "");
                char marks[64];
                list_marks(o, marks, sizeof marks);
                if ((o->flags & INI_NEEDS_BUILD) || marks[0])
                    put(&l, "\t%s", o->flags & INI_NEEDS_BUILD ? "needs-build" : "");
                if (marks[0]) put(&l, "\t%s", marks);
                put(&l, "\n");
            }
        }
    return l.at;
}

/* what became of each: the rewritten file keeps them under [Deprecated] with it, and a run names them, for the player
   to delete (the launcher's Settings > App > Clean Old Settings does it). A key ending in * stands for every key it
   begins, LLVM's passes and options, whose names came from the build's LLVM: the first that matches holds */
static const struct {
    const char *key, *now;
} INI_DEPRECATED[] = {
    {"audio_device", "playback follows the system's default"},
    {"renderer", "Vulkan is the only renderer"},
    {"dynamic_resolution", "went with the OpenGL renderer"},
    {"dynamic_resolution_min", "went with the OpenGL renderer"},
    {"game_dynamic_resolution", "went with the OpenGL renderer"},
    {"low_priority_shader_compiler", "went with the OpenGL renderer"},
    {"forced_vsync", "now vsync"},
    {"tracy_perf_map", "now perf_map"},
    {"smooth_recording", "the F7 recorder went with the OpenGL renderer"},
    {"recording_fps", "the F7 recorder went with the OpenGL renderer"},
    {"lsfg", "LSFG went with the OpenGL renderer"},
    {"lsfg_dll", "LSFG went with the OpenGL renderer"},
    {"lsfg_target", "LSFG went with the OpenGL renderer"},
    {"lsfg_multiplier", "LSFG went with the OpenGL renderer"},
    {"lsfg_flow", "LSFG went with the OpenGL renderer"},
    {"lsfg_resolution", "LSFG went with the OpenGL renderer"},
    {"lossless_scaling", "LSFG went with the OpenGL renderer"},
    {"lossless_path", "LSFG went with the OpenGL renderer"},
    {"touch_controls", "now controls"},
    {"touch_controls_opacity", "the on-screen controls are opaque"},
    {"modo_tv", "now docked"},
    {"idioma", "now language"},
    {"resolucion", "now resolution"},
    {"sombras", "now shadows"},
    {"perfil", "now profile"},
    {"gamepad_buttons", "now gamepad_swap_ab; gamepad_map always applies"},
    {"cpu_fallback", "the runtime JIT compiles the code the recompiler missed"},
    {"user", "now user_uid, the uid of the user it named"},
    {"memory_fit", "now memory_fit_mode, whose 0 is Auto (memory_fit's 1) and 1 Off"},
    {"astc_bc", "now astc_textures, whose 0 is Approximate (astc_bc's 1) and 1 Exact (RGBA8)"},
    {"astc_mode", "now astc_textures, whose 0 is Approximate (astc_mode's 0, Auto, and 2), 1 Exact and 2 BC7 at "
                  "load (astc_mode's 3)"},
    {"write_tracking_hot", "now write_tracking_hot_pages, whose 2 is Auto (write_tracking_hot's 0, its "
                           "default) and 1 On"},
    {"emulated_cores", "now emulated_cores_mode, of the same 0 (Off) and 1 (On) and 2, Auto, which "
                       "the 1 a .ini wrote, its default, is"},
    {"controls_opacity", "the on-screen controls are opaque"},
    {"controls_alpha", "the on-screen controls are opaque"},
    {"controls_skin", "the on-screen controls are white shapes, with no skin"},
    {"unit_cache_gb", "the code units are held in memory now, up to unit_cache_ceil_mb: "
                      "units/ of the cache folder is not read, and deleting it frees its room"},
    {"vk_descriptors", "now vk_descriptors_mode, of the same values: the default a .ini wrote, 0 and "
                       "later 3, is its Automatic"},
    {"nvn_direct", "the runtime always runs the game's NVN calls"},
    {"nvn_verify", "went with the game's NVN driver on the emulated Maxwell GPU"},
    {"nvn_trace", "went with the game's NVN driver on the emulated Maxwell GPU"},
    {"mme_hle", "the GPU macros went with the emulated Maxwell GPU"},
    {"mme_jit", "the GPU macros went with the emulated Maxwell GPU"},
    {"mme_verify", "the GPU macros went with the emulated Maxwell GPU"},
    {"astc_background_threads", "astc_background's CPU threads are gone: the GPU encodes alone"},
    {"press", "now script, whose press_at:press is the same press"},
    {"press_at", "now script, whose press_at:press is the same press"},
    {"vk_defrag", "the renderer always defragments a discrete GPU's memory, and never another's"},
    {"vk_heap_budget_mb", "went with no replacement: it was for tests of a GPU with less memory"},
    {"vk_nv_dedicated_allocation_image_aliasing",
     "the renderer no longer uses the extension: it lost the GPU on NVIDIA's driver"},
    {"ctr_separate_windows", "now ctr_screen_layout=4"},
    {"mesh_draws", "the mesh draws are on where the driver has VK_EXT_mesh_shader and no ban holds: "
                   "vk_ext_mesh_shader=off skips them"},
    {"hmma_astat", "went with hmma_mode, which takes its default, 0 (Auto)"},
    {"gl_layer", "the GL layer always takes a 64-bit game's own GL driver; a 32-bit game keeps it"},
    {"compress_shader_cache", "the shader cache is always packed, when the game closes"},
    {"bc7_cache_gb", "the BC7 cache has no file to bound: it holds the levels used most in "
                     "memory, up to an eighth of the machine's"},
    {"dlss_render_size", "now internal_resolution, of the same values"},
    {"dlss_upscaler", "now render_upscaler, whose 3 (None) is dlss_upscaler's 0 (a filtered copy)"},
    {"opt", "went with LLVM: the native back ends make the game's code, with no optimization level"},
    {"jit_opt", "went with LLVM: the JIT's native back end has no optimization level"},
    {"linux_jit_opt", "went with LLVM: the Linux JIT's native back end has no optimization level"},
    {"android_jit_opt", "went with LLVM: the Android JIT's native back end has no optimization level"},
    {"android_jit_keep_ir", "went with LLVM's IR: the native back end keeps none in the folder"},
    {"llvm_batch", "went with LLVM's passes over a unit: the native back end makes each function"},
    {"slp_vectorizer", "went with LLVM's SLP vectorizer: the native back ends have none"},
    {"fpsr_flags", "went with LLVM: the native back ends keep FPSR's flags as the console raises them"},
    {"abi_contract", "went with LLVM's code: the native back ends' calls have no such switch"},
    {"volatile_memory", "went with LLVM's merging of loads and stores: the native back ends have no "
                        "such switch"},
    {"ir_stats", "went with LLVM's IR: the native back ends make none to count"},
    {"ir_dump_pc", "went with LLVM's IR: the native back ends make none to print"},
    {"ir_branch_profile", "went with LLVM's branch odds: the native back ends read no profile"},
    {"llvm_pass_*", "went with LLVM's passes: the native back ends run none"},
    {"llvm_*", "went with LLVM's options: the native back ends have none"},
    {"gpu_mirror_sync", "the GPU mirror always syncs on the GPU: draw_state_check=1 compares it"},
    {"gpu_resolve", "the GPU always resolves the draws' addresses"},
    {"gpu_resolve_check", "now draw_state_check"},
    {"mirror_memo", "the mirror's memo is always on: draw_state_check=1 checks it"},
    {"cb_address", "constant banks go by address where the device has buffer addresses"},
    {"draw_merge", "draws merge into runs where the device has the draw parameters"},
    {"draw_kept_resolve", "the kept resolve is always on"},
    {"draw_kept_entries", "went with no replacement: it saved no time"},
    {"draw_cont", "the draw continuations are always on"},
    {"draw_cont_inputs", "the draw continuations always keep their inputs"},
    {"draw_cont_textures", "went with no replacement: it saved no time"},
    {"tex_part_mapped", "the texture parts always follow the pool map"},
    {"maxwell_texture_table", "Maxwell programs always take the texture table"},
    {"maxwell_vertex_fetch", "Maxwell vertex programs always fetch their own attributes"},
    {"pool_map_skip", "went with no replacement: it saved no time"},
    {"draw_batches", "the renderer thread sets up every draw: the worker thread's batches gave no gain"},
    {"draw_prep", "the renderer thread resolves every draw: the resolve thread gave no gain"},
    {"fs_cold", "went with no replacement: it saved no time"},
    {"pool_map_shadow", "went with no replacement: it only measured"},
    {"tex_events_shadow", "went with no replacement: it only measured"},
    {"tex_recent_ranges", "went with no replacement: it saved no time"},
    {"tic_state", "the pool map always keeps the state of each texture header"},
    {"tic_ways", "each texture header index keeps one state"},
    {"vk_cont_predraw", "a draw that reads its targets always takes the short setup where it can"},
    {"vk_cont_retex", "new fragment textures always take the short setup where they can"},
    {"vk_entry_replan", "a kept draw entry always takes a plan for a new vertex format where it can"},
    {"vk_fetch_unnamed", "no pipeline names the vertex formats that a program fetches"},
    {"vk_kr_retex", "went with no replacement: the full setup takes no new fragment textures"},
    {NULL, NULL}};
const char* ini_deprecated(const char* k) {
    int i;
    for (i = 0; INI_DEPRECATED[i].key; i++) {
        const char* d = INI_DEPRECATED[i].key;
        const size_t n = strlen(d);
        if (d[n - 1] == '*' ? !strncmp(k, d, n - 1) && k[n - 1] : !strcmp(k, d)) return INI_DEPRECATED[i].now;
    }
    return NULL;
}
static const struct {
    const char *key, *now;
} INI_RENAMED[] = {{"vk_descriptors", "vk_descriptors_mode"},
                   {"emulated_cores", "emulated_cores_mode"},
                   {"tracy_perf_map", "perf_map"},
                   {"dlss_render_size", "internal_resolution"},
                   {NULL, NULL}};
const char* ini_renamed(const char* k) {
    int i;
    for (i = 0; INI_RENAMED[i].key; i++)
        if (!strcmp(k, INI_RENAMED[i].key)) return INI_RENAMED[i].now;
    return NULL;
}
void ini_deprecated_head(FILE* f) {
    fprintf(f,
            "\n[Deprecated]\n; keys an older version used, which do nothing now (docs/user/deprecations.md): delete them, "
            "or use Clean Old Settings\n;   in the game's menu or the launcher's Settings > App\n");
}
void ini_deprecated_key(FILE* f, const char* key, const char* value) {
    fprintf(f, "; %s: %s\n%s=%s\n", key, ini_deprecated(key), key, value);
}
int ini_deprecated_note(char* out, size_t size, const char* path, const char* const* keys, int n) {
    size_t at;
    int i;
    if (n <= 0 || !size) return 0;
    at = (size_t)snprintf(out, size, "settings: %s keeps %d key%s this version does not use (", path, n,
                          n > 1 ? "s" : "");
    for (i = 0; i < n && at < size; i++) at += (size_t)snprintf(out + at, size - at, "%s%s", i ? ", " : "", keys[i]);
    if (at < size)
        snprintf(out + at, size - at,
                 "), under [Deprecated]: delete %s, or use Clean Old Settings in the game's menu or the "
                 "launcher's Settings > App",
                 n > 1 ? "them" : "it");
    return 1;
}
