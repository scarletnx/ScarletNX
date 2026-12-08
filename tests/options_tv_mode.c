/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* docked's Auto (runtime/options.c) over a faked host power source: the mode each state picks (the battery handheld,
   the charger TV, a state that cannot be read TV), the log line that names both, am's and hid's change on a switch
   and on no other update, a change only when the watcher marks one, the 15 s query of a host with no watcher, and
   Off and On never asking the host; the steps round On, Off and Auto of hotkey_tv_mode and the game's menu. And a key the .ini gives twice: the last line's value, and a line that names the
   key and both values; and memory_fit, deprecated, read from an old .ini as memory_fit_mode while the file gives that
   one none, and the file written with memory_fit_mode and memory_fit under [Deprecated]. And controls_opacity and
   controls_alpha, deprecated, kept under [Deprecated], and the other keys settings.txt dropped. And vk_descriptors,
   deprecated: the
   default an older version wrote in every game's .ini is no pick, so the game runs Automatic and nothing is said over
   its picture; a pick is carried to vk_descriptors_mode, and --vk_descriptors=N is this run's. And the FPS limit's,
   showcase's and stats's keys: the value now and before it, in the log and the toast alike, and the .ini given it. And
   heap_max_mb's megabytes under a process locale whose decimal point is a comma: "1.5" is a megabyte and a half */
#include "common/utilities/common.h"
#include "nx/hle/services/hid.h"
#include "nx/hle/services/services.h"
#include "nx/memory/mem.h"
#include "nx/runtime/ini.h"
#include "nx/runtime/loader.h"
#include "nx/runtime/main.h"
#include "common/utilities/game_ini.h"
#include "snx_settings.h" /* settings_arg, as a driver and the game read a command line */
#include "nx/runtime/options.h"
#include "support/comma_locale.h"
#include "nx/runtime/platform/backend.h"
#include "nx/runtime/platform/hud.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/plat.h"
#include "nx/runtime/platform/unattended.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* the host the runtime sees: its power source, the watcher's mark and the clock; and what the runtime did with them */
static struct {
    int on_charger; /* plat_power_on_charger's answer: 1, 0 or -1 */
    int watch;      /* plat_power_watch's: 0 watching, -1 no watcher */
    int changed;    /* the watcher's mark, which plat_power_take_change takes */
    u64 ns;         /* plat_ns */
    int queries;    /* plat_power_on_charger's calls */
    int asked;      /* plat_power_watch's calls */
    int am, hid;    /* am_display_mode_changed's and hid_mode_changed's calls */
    int lines;      /* the log's lines */
    char logged[2048]; /* a line as options.c makes its longest (say_deprecated's), never cut */
    char said[4096]; /* every line, one after the other */
    int write;       /* plat_replace_file replaces the file: ini_open writes it */
    /* the notice over the game's first frame (overlay_settings_notice): its lists, and how many were given */
    char game[1024], global[1024], kind[256];
    int notices;
} g_test;

int plat_power_on_charger(void) {
    g_test.queries++;
    return g_test.on_charger;
}
int plat_power_watch(void) {
    g_test.asked++;
    return g_test.watch;
}
int plat_power_take_change(void) {
    int was = g_test.changed;
    g_test.changed = 0;
    return was;
}
void plat_power_mark_changed(void) { g_test.changed = 1; }
u64 plat_ns(void) { return g_test.ns; }
void am_display_mode_changed(void) { g_test.am++; }
void hid_mode_changed(void) { g_test.hid++; }
void logf_(int lvl, const char* fmt, ...) {
    va_list ap;
    (void)lvl;
    va_start(ap, fmt);
    int n = vsnprintf(g_test.logged, sizeof g_test.logged, fmt, ap);
    va_end(ap);
    CHECK(n >= 0 && (size_t)n < sizeof g_test.logged); /* a cut line would fail a check of its end, on a long path */
    if (strlen(g_test.said) + strlen(g_test.logged) < sizeof g_test.said) strcat(g_test.said, g_test.logged);
    g_test.lines++;
}

/* the rest of the runtime options.c calls, which these tests never reach */
char g_exename[256];
u64 g_heap_max;
MemLayout g_layout;
const SnxModule* g_mod;
int g_opt_gdb;
void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    abort();
}
void pm_lock(PMutex* m) { (void)m; }
void pm_unlock(PMutex* m) { (void)m; }
int plat_replace_file(const char* tmp, const char* dst) {
    if (!g_test.write) return -1;
#ifdef _WIN32
    return MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING) ? 0 : -1; /* rename fails over an existing file there */
#else
    return rename(tmp, dst);
#endif
}
int backend_ini(const char* k, const char* v) {
    (void)k;
    (void)v;
    return 0;
}
int hud_debug_set(const char* text) {
    (void)text;
    return 0;
}
void overlay_settings_notice(const char* game, const char* global, const char* kind) {
    snprintf(g_test.game, sizeof g_test.game, "%s", game);
    snprintf(g_test.global, sizeof g_test.global, "%s", global);
    snprintf(g_test.kind, sizeof g_test.kind, "%s", kind);
    g_test.notices++;
}
int unattended_known(const char* k) {
    (void)k;
    return 0;
}
int set_language_count(void) { return 18; }
void options_old_environment(void) {}
void options_old_environment_say(void) {}
/* the set functions of the other modules' tables, which g_ini_sections names */
#define NO_SET(name)                                                                                                   \
    void name(const IniOpt* o, const char* v) {                                                                        \
        (void)o;                                                                                                       \
        (void)v;                                                                                                       \
    }
NO_SET(vpad_showcase_corner_set)
NO_SET(stats_corner_set)
NO_SET(vpad_on_set)
NO_SET(vpad_place_set)
NO_SET(vpad_touch_set)
NO_SET(gamepad_background_set)
NO_SET(gamepad_joycon_pair_set)
NO_SET(gamepad_map_set)
NO_SET(gamepad_player_map_set)
NO_SET(unattended_script_set)
NO_SET(unattended_record_set)
NO_SET(unattended_replay_set)
NO_SET(hotkey_set)

#define POLL_NS (15ull * 1000000000ull)

/* docked as the .ini or the command line gives it: ini_read, then its set function */
static void docked(const char* v) {
    const IniOpt* o = ini_find(g_display_ini, "docked");
    CHECK(o && o->set == options_tv_mode_set);
    ini_read(o, v);
}
static int mode(void) { return atomic_load_explicit((_Atomic int*)&g_settings.tv_mode, memory_order_relaxed); }

/* Off and On are the mode, whatever the host's power: the host is never asked, nothing is watched or switched */
static void test_fixed(void) {
    g_test.on_charger = 0;
    docked("1");
    CHECK(mode() == 1);
    options_tv_mode_start();
    options_tv_mode_update();
    CHECK(mode() == 1);
    g_test.on_charger = 1;
    docked("0");
    CHECK(mode() == 0);
    g_test.changed = 1;
    options_tv_mode_start();
    options_tv_mode_update();
    CHECK(mode() == 0);
    CHECK(g_test.queries == 0 && g_test.am == 0 && g_test.hid == 0 && g_test.lines == 0);
    g_test.changed = 0;
}

/* Auto with a watcher: the battery is handheld from the .ini on; a switch follows the watcher's mark, and only it */
static void test_auto_watched(void) {
    g_test.watch = 0;
    g_test.on_charger = 0;
    docked("2");
    CHECK(mode() == 0);
    CHECK(g_test.queries == 1);
    options_tv_mode_start();
    CHECK(mode() == 0);
    CHECK(!strcmp(g_test.logged, "power: the host is on its battery: TV mode Auto picks handheld mode\n"));
    CHECK(g_test.am == 0 && g_test.hid == 0); /* the mode the game starts in is no change */
    /* the charger, which the watcher has not marked yet: nothing asks, nothing switches */
    g_test.on_charger = 1;
    g_test.queries = 0;
    options_tv_mode_update();
    CHECK(mode() == 0 && g_test.queries == 0 && g_test.am == 0);
    /* marked: TV mode, am's event and message and hid's handheld Npad, once */
    plat_power_mark_changed();
    options_tv_mode_update();
    CHECK(mode() == 1);
    CHECK(g_test.am == 1 && g_test.hid == 1);
    CHECK(!strcmp(g_test.logged, "power: the host is on its charger: TV mode Auto picks TV mode\n"));
    CHECK(!g_test.changed);
    options_tv_mode_update();
    CHECK(mode() == 1 && g_test.am == 1 && g_test.queries == 1);
    /* the battery again */
    g_test.on_charger = 0;
    plat_power_mark_changed();
    options_tv_mode_update();
    CHECK(mode() == 0 && g_test.am == 2 && g_test.hid == 2);
    CHECK(!strcmp(g_test.logged, "power: the host is on its battery: TV mode Auto picks handheld mode\n"));
    /* a state that cannot be read is TV mode, and says so */
    g_test.on_charger = -1;
    plat_power_mark_changed();
    options_tv_mode_update();
    CHECK(mode() == 1 && g_test.am == 3 && g_test.hid == 3);
    CHECK(!strcmp(g_test.logged, "power: the host's power state cannot be read: TV mode Auto picks TV mode\n"));
    /* a mark with the same state: no switch, no line */
    {
        int lines = g_test.lines;
        plat_power_mark_changed();
        options_tv_mode_update();
        CHECK(mode() == 1 && g_test.am == 3 && g_test.lines == lines);
    }
}

/* Auto on a host with no watcher: asked as the game starts, then every 15 s and not before */
static void test_auto_polled(void) {
    int queries;
    g_test.watch = -1;
    g_test.on_charger = 0;
    g_test.ns = 100 * POLL_NS;
    options_tv_mode_start();
    CHECK(mode() == 0 && g_test.am == 4 && g_test.hid == 4);
    CHECK(!strcmp(g_test.logged, "power: the host is on its battery: TV mode Auto picks handheld mode\n"));
    queries = g_test.queries;
    g_test.on_charger = 1;
    g_test.ns += POLL_NS - 1;
    options_tv_mode_update();
    CHECK(mode() == 0 && g_test.queries == queries);
    g_test.ns += 1;
    options_tv_mode_update();
    CHECK(mode() == 1 && g_test.queries == queries + 1 && g_test.am == 5 && g_test.hid == 5);
    CHECK(!strcmp(g_test.logged, "power: the host is on its charger: TV mode Auto picks TV mode\n"));
}

/* hotkey_tv_mode and the game's menu's TV mode row: round On, Off and Auto, and back the other way, in effect at once
   and told to the services on the next update, once for each mode they had not heard of; Auto asks the host and says
   what it picks, and asks the platform for its watcher only where none watches yet */
static void test_cycle(void) {
    char text[64];
    int am, hid, asked;
    docked("1");
    g_test.watch = 0; /* this host has a watcher, which the last test's had not */
    g_test.on_charger = 0;
    am = g_test.am;
    hid = g_test.hid;
    asked = g_test.asked;
    CHECK(options_tv_mode_choice() == 1 && mode() == 1);
    /* On to Off: handheld mode at once, its line, and the toast's words, the choice alone; the services hear of it on
       the update, and once */
    CHECK(options_tv_mode_step(1, text, sizeof text) == 0 && options_tv_mode_choice() == 0 && mode() == 0);
    CHECK(!strcmp(text, "TV mode: Off") && !strcmp(g_test.logged, "TV mode: Off (handheld mode)\n"));
    CHECK(g_test.am == am && g_test.hid == hid);
    options_tv_mode_update();
    CHECK(g_test.am == am + 1 && g_test.hid == hid + 1);
    options_tv_mode_update();
    CHECK(g_test.am == am + 1 && g_test.hid == hid + 1);
    /* Off to Auto on the battery: the watcher asked for, the host read and said; handheld mode still, nothing to tell */
    g_test.said[0] = 0;
    CHECK(options_tv_mode_step(1, text, sizeof text) == 2 && mode() == 0 && g_test.asked == asked + 1);
    CHECK(!strcmp(g_test.said, "power: the host is on its battery: TV mode Auto picks handheld mode\n"
                               "TV mode: Auto (handheld mode)\n"));
    CHECK(!strcmp(text, "TV mode: Auto (handheld)")); /* Auto's with the mode it picks */
    options_tv_mode_update();
    CHECK(g_test.am == am + 1);
    /* Auto follows the watcher, as from the start */
    g_test.on_charger = 1;
    plat_power_mark_changed();
    options_tv_mode_update();
    CHECK(mode() == 1 && g_test.am == am + 2 && g_test.hid == hid + 2);
    /* Auto to On, the mode it had: nothing to tell. On to Off and on to Auto before an update: TV mode again, which
       the services never stopped hearing, and the watcher not asked twice */
    CHECK(options_tv_mode_step(1, NULL, 0) == 1 && mode() == 1);
    CHECK(options_tv_mode_step(1, NULL, 0) == 0 && mode() == 0);
    CHECK(options_tv_mode_step(1, NULL, 0) == 2 && mode() == 1 && g_test.asked == asked + 1);
    options_tv_mode_update();
    CHECK(g_test.am == am + 2 && g_test.hid == hid + 2);
    /* the other way: Auto, Off, On, Auto */
    CHECK(options_tv_mode_step(-1, NULL, 0) == 0 && mode() == 0);
    CHECK(options_tv_mode_step(-1, NULL, 0) == 1 && mode() == 1);
    CHECK(options_tv_mode_step(-1, NULL, 0) == 2 && mode() == 1);
    /* a text too small for the line: cut, ended */
    options_tv_mode_step(1, text, 9);
    CHECK(!strcmp(text, "TV mode:") && !strcmp(g_test.logged, "TV mode: On (TV mode)\n"));
}

/* vk_memory at the top, in no section, and again in [Debug]: the second line's 0 is taken, and a line says so with
   both values, as the runtime writes the file back with that one line. uma_memory, a startup setting of [Debug] as it
   is, takes the file's 2 on this first open, from its default 0 */
static void test_key_twice(void) {
    static const char text[] = "vk_memory=2\n[Debug]\nvk_memory=0\numa_memory=2\nno equals here\n";
    char *dir = snx_temp_dir(NULL), *path;
    CHECK(dir);
    path = snx_path_join(dir, "game.ini");
    CHECK(path && !snx_write_file(path, text, sizeof text - 1));
    g_test.said[0] = 0;
    CHECK(g_settings.guest_memory_in_place == 0);
    ini_open(path);
    CHECK(g_settings.guest_memory == 0 && g_settings.guest_memory_in_place == 2);
    CHECK(strstr(g_test.said, "settings: vk_memory is in the file twice, vk_memory=2 and then vk_memory=0: it takes 0, "
                              "the last, and the file keeps that line only\n"));
    /* a line the file's reading leaves is said, with its number and its text */
    CHECK(strstr(g_test.said, "settings: line 5 of the file, \"no equals here\", has no = and sets nothing\n"));
    CHECK(!snx_remove_tree(dir));
    free(path);
    free(dir);
}

/* a game's .ini of text, opened as a run opens it, with the log's lines from then in g_test.said; the file as ini_open
   wrote it back (g_test.write), else NULL */
static char* open_ini(const char* text) {
    char *dir = snx_temp_dir(NULL), *path, *now = NULL;
    size_t size;
    CHECK(dir);
    path = snx_path_join(dir, "game.ini");
    CHECK(path && !snx_write_file(path, text, strlen(text)));
    g_test.said[0] = 0;
    ini_open(path);
    if (g_test.write) CHECK((now = (char*)snx_read_file(path, &size)));
    CHECK(!snx_remove_tree(dir));
    free(path);
    free(dir);
    return now;
}
/* memory_fit (0 Off, 1 On; 1 by default on iOS) in an old .ini: 1 is memory_fit_mode's Auto, 0 the default every
   game's .ini had written, which leaves memory_fit_mode at its own Auto, and on iOS, whose default was 1, an Off. The
   file is written with memory_fit_mode, and memory_fit under [Deprecated], which the next run does not read */
static void test_memory_fit_old(void) {
    char *text, *again;
    CHECK(options_memory_fit_old("1", 0) == 0 && options_memory_fit_old("1", 1) == 0);
    CHECK(options_memory_fit_old("0", 0) == -1 && options_memory_fit_old("0", 1) == 1);
    CHECK(options_memory_fit_old("2", 0) == -2 && options_memory_fit_old("", 1) == -2);
    g_test.write = 1;
    text = open_ini("[Performance]\nmemory_fit=1\n");
    CHECK(strstr(g_test.said, "settings: memory_fit=1, deprecated, is memory_fit_mode=0 (Auto) now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nmemory_fit_mode=0\n") && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nmemory_fit=1\n"));
    again = open_ini(text); /* the next run: memory_fit_mode given, memory_fit not read again */
    CHECK(!strstr(g_test.said, "settings: memory_fit=") && again && strstr(again, "\nmemory_fit_mode=0\n"));
    free(again);
    free(text);
    text = open_ini("[Performance]\nmemory_fit=0\n");
    CHECK(strstr(g_test.said, "settings: memory_fit=0, deprecated, was its default: memory_fit_mode takes its own, 0 "
                              "(Auto), which fits the game to the device (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nmemory_fit_mode=0\n"));
    free(text);
    text = open_ini("[Performance]\nmemory_fit=yes\n");
    CHECK(strstr(g_test.said, "settings: memory_fit=yes, deprecated, is neither 0 nor 1: memory_fit_mode takes its "
                              "default, 0 (Auto)\n"));
    free(text);
    /* the new key given, the old one is not read */
    text = open_ini("[Performance]\nmemory_fit=1\nmemory_fit_mode=1\n");
    CHECK(!strstr(g_test.said, "settings: memory_fit=") && text && strstr(text, "\nmemory_fit_mode=1\n"));
    free(text);
    g_test.write = 0;
}

/* astc_mode, deprecated for astc_textures, read from an old .ini while astc_textures has no value: its Auto (0) and
   BC7 (2) are astc_textures=0 (Approximate), its Exact (1) is 1, its BC7 at load (3) is 2, written for the next run and said
   once with both values; any other value leaves astc_textures at its default, said with it. astc_bc, which astc_mode had
   taken the place of, is read only where astc_mode has no value either: 1 is astc_textures=0, and 0, the default every
   .ini had written, leaves astc_textures at its own */
static void test_astc_textures_old(void) {
    char *text, *again;
    CHECK(options_astc_mode_old("0") == 0 && options_astc_mode_old("1") == 1 && options_astc_mode_old("2") == 0 &&
          options_astc_mode_old("3") == 2);
    CHECK(options_astc_mode_old("4") == -1 && options_astc_mode_old("") == -1 && options_astc_mode_old("bc7") == -1);
    CHECK(options_astc_bc_old("1") == 0 && options_astc_bc_old("0") == -1);
    CHECK(options_astc_bc_old("2") == -2 && options_astc_bc_old("") == -2);
    g_test.write = 1;
    text = open_ini("[Graphics]\nastc_mode=3\n");
    CHECK(strstr(
        g_test.said,
        "settings: astc_mode=3, deprecated, is astc_textures=2 (BC7 at load) now (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nastc_textures=2\n") && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nastc_mode=3\n"));
    again = open_ini(text); /* the next run: astc_textures given, astc_mode not read again */
    CHECK(!strstr(g_test.said, "settings: astc_mode=") && again && strstr(again, "\nastc_textures=2\n"));
    free(again);
    free(text);
    text = open_ini("[Graphics]\nastc_mode=1\n");
    CHECK(strstr(g_test.said, "settings: astc_mode=1, deprecated, is astc_textures=1 (Exact) now"));
    CHECK(text && strstr(text, "\nastc_textures=1\n"));
    free(text);
    text = open_ini("[Graphics]\nastc_mode=0\n"); /* Auto, the default every .ini had written */
    CHECK(strstr(g_test.said, "settings: astc_mode=0, deprecated, is astc_textures=0 (Approximate) now"));
    free(text);
    text = open_ini("[Graphics]\nastc_mode=9\n");
    CHECK(strstr(
        g_test.said,
        "settings: astc_mode=9, deprecated, is none of 0 to 3: astc_textures takes its default, 0 (Approximate)\n"));
    free(text);
    /* astc_mode given, astc_bc is not read */
    text = open_ini("[Graphics]\nastc_bc=1\nastc_mode=1\n");
    CHECK(!strstr(g_test.said, "settings: astc_bc=") && text && strstr(text, "\nastc_textures=1\n"));
    free(text);
    text = open_ini("[Graphics]\nastc_bc=1\n");
    CHECK(
        strstr(g_test.said,
               "settings: astc_bc=1, deprecated, is astc_textures=0 (Approximate) now (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nastc_textures=0\n"));
    free(text);
    text = open_ini("[Graphics]\nastc_bc=0\n");
    CHECK(strstr(g_test.said,
                 "settings: astc_bc=0, deprecated, was its default: astc_textures takes its own, 0 (Approximate), "
                 "which holds ASTC textures as BC7 where the GPU samples BCn but not ASTC "
                 "(docs/user/deprecations.md)\n"));
    free(text);
    text = open_ini("[Graphics]\nastc_bc=yes\n");
    CHECK(strstr(g_test.said,
                 "settings: astc_bc=yes, deprecated, is neither 0 nor 1: astc_textures takes its default, 0 "
                 "(Approximate)\n"));
    free(text);
    /* the new key given, neither old one is read */
    text = open_ini("[Graphics]\nastc_bc=1\nastc_mode=3\nastc_textures=1\n");
    CHECK(!strstr(g_test.said, "settings: astc_bc=") && !strstr(g_test.said, "settings: astc_mode=") && text &&
          strstr(text, "\nastc_textures=1\n"));
    free(text);
    g_test.write = 0;
}

/* compress_shader_cache, deprecated: the shader cache is always packed, when the game closes. An old .ini's value is
   said with what holds now, whichever it was, and stays in the file under [Deprecated] */
static void test_compress_shader_cache_old(void) {
    char* text;
    g_test.write = 1;
    text = open_ini("[Performance]\ncompress_shader_cache=0\n");
    CHECK(strstr(g_test.said,
                 "settings: compress_shader_cache=0, deprecated, chooses nothing: the shaders and pipelines "
                 "a session makes are held in memory and written when the game closes, packed with zstd "
                 "at its highest level (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\ncompress_shader_cache=0\n"));
    free(text);
    text = open_ini("[Performance]\ncompress_shader_cache=1\n");
    CHECK(strstr(g_test.said, "settings: compress_shader_cache=1, deprecated, chooses nothing: "));
    free(text);
    text = open_ini("[Performance]\nprepare_shaders=2\n"); /* an .ini without it says nothing of it */
    CHECK(!strstr(g_test.said, "compress_shader_cache"));
    free(text);
    g_test.write = 0;
}

/* bc7_cache_gb, deprecated with the BC7 cache's file: an old .ini's value is said with what bounds the cache now, and
   stays in the file under [Deprecated] */
static void test_bc7_cache_gb_old(void) {
    char* text;
    g_test.write = 1;
    text = open_ini("[Graphics]\nbc7_cache_gb=3\n");
    CHECK(strstr(g_test.said,
                 "settings: bc7_cache_gb=3, deprecated, bounds nothing: the BC7 cache has no file now, and "
                 "holds the ASTC levels used most in memory, up to an eighth of the machine's, from 64 MB "
                 "to 2048 MB (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nbc7_cache_gb=3\n"));
    free(text);
    text = open_ini("[Graphics]\nastc_textures=0\n"); /* an .ini without it says nothing of it */
    CHECK(!strstr(g_test.said, "bc7_cache_gb"));
    free(text);
    g_test.write = 0;
}

/* unit_cache_gb, deprecated with the code units' folder: an old .ini's value is said with what bounds the units now,
   and stays in the file under [Deprecated] */
static void test_unit_cache_gb_old(void) {
    char* text;
    g_test.write = 1;
    text = open_ini("[Launch]\nunit_cache_gb=7\n");
    CHECK(strstr(g_test.said,
                 "settings: unit_cache_gb=7, deprecated, bounds nothing: the code units are not kept on the disk now, "
                 "and are held in memory while ScarletNX runs, up to 1% of the machine's memory and at most "
                 "unit_cache_ceil_mb (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nunit_cache_gb=7\n"));
    free(text);
    text = open_ini("[Launch]\nunit_cache_ceil_mb=64\n"); /* an .ini without it says nothing of it */
    CHECK(!strstr(g_test.said, "unit_cache_gb"));
    free(text);
    g_test.write = 0;
}

/* the log's settings line: the Display, Graphics, Audio and Performance settings off their default, each with its
   default */
static void test_settings_line(void) {
    char list[2048];
    g_settings.astc_textures = 1;
    CHECK(options_settings(list, sizeof list) >= 1 && strstr(list, "astc_textures=1 (default 0)"));
    g_settings.astc_textures = 0;
    options_settings(list, sizeof list);
    CHECK(!strstr(list, "astc_textures"));
    g_settings.volume = 40; /* the player's Volume: a silent game's log says why */
    CHECK(options_settings(list, sizeof list) >= 1 && strstr(list, "volume=40 (default 100)"));
    g_settings.volume = 100;
    options_settings(list, sizeof list);
    CHECK(!strstr(list, "volume"));
}


/* controls_opacity and controls_alpha, deprecated (the on-screen controls are opaque): an old .ini keeps both under
   [Deprecated], neither read */
static void test_controls_opacity_old(void) {
    char* text;
    g_test.write = 1;
    text = open_ini("[On-screen controls]\ncontrols=1\ncontrols_opacity=100\ncontrols_alpha=80\n");
    CHECK(text && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\ncontrols_opacity=100\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\ncontrols_alpha=80\n"));
    free(text);
    g_test.write = 0;
}

/* the keys settings.txt dropped that a .ini an older version wrote still holds (scripts/check-deprecations.py finds
   them): each kept under [Deprecated] after what became of it, none under [Other] with a newer version's keys, and the
   run's line naming every one */
static void test_dropped_keys_old(void) {
    static const char* const old[] = {"nvn_direct=1",
                                      "nvn_verify=0",
                                      "nvn_trace=0",
                                      "mme_hle=1",
                                      "mme_jit=1",
                                      "mme_verify=0",
                                      "astc_background_threads=4",
                                      "press=10",
                                      "press_at=2000",
                                      "mesh_draws=0",
                                      "hmma_astat=1"};
    char *text, file[1024] = "[Debug]\n", key[64], line[256];
    size_t i;
    for (i = 0; i < sizeof old / sizeof old[0]; ++i)
        snprintf(file + strlen(file), sizeof file - strlen(file), "%s\n", old[i]);
    g_test.write = 1;
    text = open_ini(file);
    CHECK(text && strstr(text, "\n[Deprecated]\n") && !strstr(text, "\n[Other]\n"));
    for (i = 0; i < sizeof old / sizeof old[0]; ++i) { /* "; key: what became of it", then the line as it was */
        snprintf(key, sizeof key, "%.*s", (int)strcspn(old[i], "="), old[i]);
        CHECK(ini_deprecated(key));
        snprintf(line, sizeof line, "\n; %s: %s\n%s\n", key, ini_deprecated(key), old[i]);
        CHECK(strstr(text, line) && strstr(text, "\n[Deprecated]\n") < strstr(text, line));
    }
    CHECK(strstr(g_test.said, "keeps 11 keys this version does not use (nvn_direct, nvn_verify, nvn_trace, mme_hle, "
                              "mme_jit, mme_verify, astc_background_threads, press, press_at, mesh_draws, "
                              "hmma_astat), under [Deprecated]"));
    free(text);
    g_test.write = 0;
}

/* LLVM's keys, gone with it: a .ini an older version wrote keeps each under [Deprecated] after what became of it, its
   passes and options (llvm_pass_*, llvm_*) by their prefixes, none under [Other], and the run's line names every one */
static void test_llvm_keys_old(void) {
    static const char* const old[] = {"opt=3",
                                      "jit_opt=z",
                                      "llvm_batch=ipo",
                                      "slp_vectorizer=1",
                                      "fpsr_flags=0",
                                      "abi_contract=1",
                                      "volatile_memory=1",
                                      "ir_stats=1",
                                      "ir_dump_pc=1000",
                                      "ir_branch_profile=b.txt",
                                      "linux_jit_opt=0",
                                      "android_jit_opt=1",
                                      "android_jit_keep_ir=ir",
                                      "llvm_pass_gvn=0",
                                      "llvm_fast_isel=1"};
    char *text, file[1024] = "[Debug]\n", key[64], line[256];
    size_t i;
    for (i = 0; i < sizeof old / sizeof old[0]; ++i)
        snprintf(file + strlen(file), sizeof file - strlen(file), "%s\n", old[i]);
    g_test.write = 1;
    text = open_ini(file);
    CHECK(text && strstr(text, "\n[Deprecated]\n") && !strstr(text, "\n[Other]\n"));
    for (i = 0; i < sizeof old / sizeof old[0]; ++i) { /* "; key: what became of it", then the line as it was */
        snprintf(key, sizeof key, "%.*s", (int)strcspn(old[i], "="), old[i]);
        CHECK(ini_deprecated(key));
        snprintf(line, sizeof line, "\n; %s: %s\n%s\n", key, ini_deprecated(key), old[i]);
        CHECK(strstr(text, line) && strstr(text, "\n[Deprecated]\n") < strstr(text, line));
    }
    CHECK(!strcmp(ini_deprecated("llvm_pass_gvn"), "went with LLVM's passes: the native back ends run none") &&
          !strcmp(ini_deprecated("llvm_fast_isel"), "went with LLVM's options: the native back ends have none"));
    CHECK(strstr(g_test.said, "keeps 15 keys this version does not use (opt, jit_opt, llvm_batch, slp_vectorizer, "
                              "fpsr_flags, abi_contract, volatile_memory, ir_stats, ir_dump_pc, ir_branch_profile, "
                              "linux_jit_opt, android_jit_opt, android_jit_keep_ir, llvm_pass_gvn, llvm_fast_isel), "
                              "under [Deprecated]"));
    free(text);
    g_test.write = 0;
}

/* the Debug settings over the picture (options_debug) say the descriptors' setting: its key=value, NULL for none */
static const char* debug_descriptors(void) {
    static char list[1024];
    options_debug(INI_CHANGED_NO_TEXT, list, sizeof list);
    return strstr(list, "vk_descriptors");
}
/* vk_descriptors, deprecated: a game's .ini an older version wrote holds its default then, 0 (sets) before Automatic
   was, 3 after. Neither is a pick: vk_descriptors_mode takes its own, said, and the file is written with it and with
   vk_descriptors under [Deprecated], which the next run does not read. A startup setting's value is the process's first
   ini_open's (options_vk_descriptors_first checks it): here the file says what the run read */
static void test_vk_descriptors_old_default(void) {
    char *text, *again;
    g_test.write = 1;
    text = open_ini("[Debug]\nvk_descriptors=0\n");
    CHECK(strstr(g_test.said, "settings: vk_descriptors=0, deprecated, was its default: vk_descriptors_mode takes its "
                              "own, 3 (Automatic), sets on a GPU with memory of its own and heaps on one that shares "
                              "the system's (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nvk_descriptors_mode=3\n") && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nvk_descriptors=0\n"));
    again = open_ini(text); /* the next run: vk_descriptors_mode given, vk_descriptors not read again */
    CHECK(!strstr(g_test.said, "settings: vk_descriptors=") && again && strstr(again, "\nvk_descriptors_mode=3\n"));
    free(again);
    free(text);
    text = open_ini("[Debug]\nvk_descriptors=3\n");
    CHECK(strstr(g_test.said, "settings: vk_descriptors=3, deprecated, was its default: vk_descriptors_mode takes its "
                              "own, 3"));
    CHECK(text && strstr(text, "\nvk_descriptors_mode=3\n"));
    free(text);
    g_test.write = 0;
}
/* the rest of vk_descriptors: 1 and 2 in an old .ini are picks, carried to vk_descriptors_mode; a value that is no
   whole number from 0 to 3 leaves it its default; the new key given, the old one is not read. On the command line every
   value is that run's choice, 0 too, its override of vk_descriptors_mode, and the file keeps its own */
static void test_vk_descriptors_old(void) {
    char* text;
    CHECK(options_vk_descriptors_old("0", 0) == -1 && options_vk_descriptors_old("3", 0) == -1);
    CHECK(options_vk_descriptors_old("1", 0) == 1 && options_vk_descriptors_old("2", 0) == 2);
    CHECK(options_vk_descriptors_old("0", 1) == 0 && options_vk_descriptors_old("3", 1) == 3);
    CHECK(options_vk_descriptors_old("4", 0) == -2 && options_vk_descriptors_old("-1", 1) == -2 &&
          options_vk_descriptors_old("1.5", 0) == -2 && options_vk_descriptors_old("", 1) == -2);
    g_test.write = 1;
    text = open_ini("[Debug]\nvk_descriptors=1\n");
    CHECK(strstr(g_test.said, "settings: vk_descriptors=1, deprecated, is vk_descriptors_mode=1 (Buffers) now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nvk_descriptors_mode=1\n"));
    free(text);
    text = open_ini("[Debug]\nvk_descriptors=sets\n");
    CHECK(strstr(g_test.said, "settings: vk_descriptors=sets, deprecated, is not a whole number from 0 to 3: "
                              "vk_descriptors_mode takes its default, 3 (Automatic) (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nvk_descriptors_mode=3\n"));
    free(text);
    text = open_ini("[Debug]\nvk_descriptors=1\nvk_descriptors_mode=2\n");
    CHECK(!strstr(g_test.said, "settings: vk_descriptors=") && text && strstr(text, "\nvk_descriptors_mode=2\n"));
    free(text);
    /* --vk_descriptors=0: Sets this run, said, and no "not a setting"; the file keeps its Automatic */
    ini_override("vk_descriptors", "0");
    text = open_ini("[Debug]\nvk_descriptors_mode=3\n");
    CHECK(!strstr(g_test.said, "is not a setting") && ini_overridden("vk_descriptors_mode") &&
          !strcmp(ini_overridden("vk_descriptors_mode"), "0"));
    CHECK(strstr(g_test.said,
                 "settings: --vk_descriptors=0 is deprecated: this run reads it as --vk-descriptors-mode=0 "
                 "(Sets) (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nvk_descriptors_mode=3\n"));
    free(text);
    ini_override("vk_descriptors_mode", NULL); /* the mapping's, which a run keeps: the next file's own again */
    ini_override("vk_descriptors", "many");
    text = open_ini("[Debug]\nvk_descriptors_mode=1\n");
    CHECK(!ini_overridden("vk_descriptors_mode"));
    CHECK(strstr(g_test.said, "settings: --vk_descriptors=many, deprecated, is not a whole number from 0 to 3: "
                              "vk_descriptors_mode=1 this run, the .ini's (docs/user/deprecations.md)\n"));
    free(text);
    ini_override("vk_descriptors", "1");
    ini_override("vk_descriptors_mode", "2");
    text = open_ini("[Debug]\nvk_descriptors_mode=3\n");
    CHECK(!strcmp(ini_overridden("vk_descriptors_mode"), "2"));
    CHECK(strstr(g_test.said, "settings: --vk_descriptors=1 is deprecated, and the command line gives "
                              "--vk-descriptors-mode=2 too: vk_descriptors_mode=2 this run (docs/user/deprecations.md)\n"));
    free(text);
    ini_override("vk_descriptors", NULL);
    ini_override("vk_descriptors_mode", NULL);
    g_test.write = 0;
}
/* write_tracking_hot, deprecated for write_tracking_hot_pages (0 Off, 1 On, 2 Auto, its default): in an old .ini its 1
   is On, carried to the new key, and its 0, the default every .ini had written, leaves the new key at its own Auto; any
   other value is said with the default it leaves; the new key given, the old one is not read. On the command line 0
   is that run's Off, said, with no "not a setting", and the file keeps its own */
/* emulated_cores (0 Off, 1 On; 1 by default) in an old .ini: 1, the default every game's .ini had written, leaves
   emulated_cores_mode at its own Auto; 0 is Off. Said once: the file is written with emulated_cores_mode, and
   emulated_cores under [Deprecated], which the next run does not read. --emulated_cores=N (either name) is this run's
   --emulated-cores-mode=N, unless the command line gives that one too; another value is said with the one in effect */
static void test_emulated_cores_old(void) {
    char *text, *again;
    CHECK(options_emulated_cores_old("0", 0) == 0 && options_emulated_cores_old("0", 1) == 0);
    CHECK(options_emulated_cores_old("1", 0) == -1 && options_emulated_cores_old("1", 1) == 1);
    CHECK(options_emulated_cores_old("2", 0) == -2 && options_emulated_cores_old("", 1) == -2);
    g_test.write = 1;
    text = open_ini("[Debug]\nemulated_cores=1\n");
    CHECK(strstr(g_test.said, "settings: emulated_cores=1, deprecated, was its default: emulated_cores_mode takes its "
                              "own, 2 (Auto), Off for an Ounce program and On for the others "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nemulated_cores_mode=2\n") && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nemulated_cores=1\n"));
    again = open_ini(text); /* the next run: emulated_cores_mode given, emulated_cores not read again */
    CHECK(!strstr(g_test.said, "settings: emulated_cores=") && again && strstr(again, "\nemulated_cores_mode=2\n"));
    free(again);
    free(text);
    text = open_ini("[Debug]\nemulated_cores=0\n");
    CHECK(strstr(g_test.said, "settings: emulated_cores=0, deprecated, is emulated_cores_mode=0 (Off) now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nemulated_cores_mode=0\n"));
    free(text);
    text = open_ini("[Debug]\nemulated_cores=yes\n");
    CHECK(strstr(g_test.said, "settings: emulated_cores=yes, deprecated, is neither 0 nor 1: emulated_cores_mode takes "
                              "its default, 2 (Auto) (docs/user/deprecations.md)\n"));
    free(text);
    text = open_ini("[Debug]\nemulated_cores=0\nemulated_cores_mode=1\n");
    CHECK(!strstr(g_test.said, "settings: emulated_cores=") && text && strstr(text, "\nemulated_cores_mode=1\n"));
    free(text);
    ini_override("emulated_cores", "1");
    text = open_ini("[Debug]\nemulated_cores_mode=2\n");
    CHECK(!strstr(g_test.said, "is not a setting") && ini_overridden("emulated_cores_mode") &&
          !strcmp(ini_overridden("emulated_cores_mode"), "1"));
    CHECK(strstr(g_test.said, "settings: --emulated_cores=1 is deprecated: this run reads it as "
                              "--emulated-cores-mode=1 (On) (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nemulated_cores_mode=2\n"));
    free(text);
    ini_override("emulated_cores", NULL);
    ini_override("emulated_cores_mode", NULL);
    ini_override("emulated-cores", "0"); /* the name, as a driver passes --emulated-cores=0 on */
    text = open_ini("[Debug]\nemulated_cores_mode=2\n");
    CHECK(!strstr(g_test.said, "is not a setting") && ini_overridden("emulated_cores_mode") &&
          !strcmp(ini_overridden("emulated_cores_mode"), "0"));
    free(text);
    ini_override("emulated-cores", NULL);
    ini_override("emulated_cores_mode", "1");
    ini_override("emulated_cores", "0");
    text = open_ini("[Debug]\nemulated_cores_mode=2\n");
    CHECK(strstr(g_test.said,
                 "settings: --emulated_cores=0 is deprecated, and the command line gives "
                 "--emulated-cores-mode=1 too: emulated_cores_mode=1 this run (docs/user/deprecations.md)\n"));
    free(text);
    ini_override("emulated_cores_mode", NULL);
    ini_override("emulated_cores", "5");
    text = open_ini("[Debug]\nemulated_cores_mode=2\n");
    CHECK(strstr(g_test.said,
                 "settings: --emulated_cores=5, deprecated, is neither 0 nor 1: emulated_cores_mode=2 this "
                 "run, its default (Auto) (docs/user/deprecations.md)\n"));
    free(text);
    ini_override("emulated_cores", NULL);
    g_test.write = 0;
}
static void test_write_tracking_hot_old(void) {
    char *text, *again;
    CHECK(options_write_tracking_hot_old("1", 0) == 1 && options_write_tracking_hot_old("1", 1) == 1);
    CHECK(options_write_tracking_hot_old("0", 0) == -1 && options_write_tracking_hot_old("0", 1) == 0);
    CHECK(options_write_tracking_hot_old("2", 0) == -2 && options_write_tracking_hot_old("", 1) == -2);
    g_test.write = 1;
    text = open_ini("[Debug]\nwrite_tracking_hot=1\n");
    CHECK(strstr(g_test.said, "settings: write_tracking_hot=1, deprecated, is write_tracking_hot_pages=1 (On) now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nwrite_tracking_hot_pages=1\n") && strstr(text, "\n[Deprecated]\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\nwrite_tracking_hot=1\n"));
    again = open_ini(text); /* the next run: write_tracking_hot_pages given, write_tracking_hot not read again */
    CHECK(!strstr(g_test.said, "settings: write_tracking_hot=") && again &&
          strstr(again, "\nwrite_tracking_hot_pages=1\n"));
    free(again);
    free(text);
    text = open_ini("[Debug]\nwrite_tracking_hot=0\n");
    CHECK(strstr(g_test.said, "settings: write_tracking_hot=0, deprecated, was its default: write_tracking_hot_pages "
                              "takes its own, 2 (Auto), hot pages where page protection tracks the writes "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nwrite_tracking_hot_pages=2\n"));
    free(text);
    text = open_ini("[Debug]\nwrite_tracking_hot=yes\n");
    CHECK(strstr(g_test.said, "settings: write_tracking_hot=yes, deprecated, is neither 0 nor 1: "
                              "write_tracking_hot_pages takes its default, 2 (Auto) (docs/user/deprecations.md)\n"));
    free(text);
    text = open_ini("[Debug]\nwrite_tracking_hot=1\nwrite_tracking_hot_pages=0\n");
    CHECK(!strstr(g_test.said, "settings: write_tracking_hot=") && text &&
          strstr(text, "\nwrite_tracking_hot_pages=0\n"));
    free(text);
    ini_override("write_tracking_hot", "0");
    text = open_ini("[Debug]\nwrite_tracking_hot_pages=2\n");
    CHECK(!strstr(g_test.said, "is not a setting") && ini_overridden("write_tracking_hot_pages") &&
          !strcmp(ini_overridden("write_tracking_hot_pages"), "0"));
    CHECK(strstr(g_test.said, "settings: --write_tracking_hot=0 is deprecated: this run reads it as "
                              "--write-tracking-hot-pages=0 (Off) (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nwrite_tracking_hot_pages=2\n"));
    free(text);
    ini_override("write_tracking_hot_pages", NULL);
    ini_override("write_tracking_hot", NULL);
    g_test.write = 0;
}
/* dlss_render_size and dlss_upscaler, which internal_resolution and render_upscaler took over: an old .ini's pick is
   carried while the new key has no value, the default every .ini had written is not, a .ini that gives the new key
   keeps it, said. On the command line the old key is that run's value of the new one. internal_resolution is read
   at start alone, so its value is checked in the file and the overrides */
static void test_dlss_old(void) {
    char *text, *again;
    CHECK(options_dlss_render_size_old("0", 0) == -1 && options_dlss_render_size_old("0", 1) == 0);
    CHECK(options_dlss_render_size_old("2", 0) == 2 && options_dlss_render_size_old("5", 1) == 5);
    CHECK(options_dlss_render_size_old("6", 0) == -2 && options_dlss_render_size_old("x", 1) == -2 &&
          options_dlss_render_size_old("", 0) == -2);
    CHECK(options_dlss_upscaler_old("0", 0) == 3 && options_dlss_upscaler_old("1", 1) == -1 &&
          options_dlss_upscaler_old("2", 0) == -2);
    g_test.write = 1;
    text = open_ini("[Graphics]\ndlss_render_size=4\n");
    CHECK(strstr(g_test.said, "settings: dlss_render_size=4, deprecated, is internal_resolution=4 (Performance) now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\ninternal_resolution=4\n") &&
          strstr(text, "\n[Deprecated]\n") < strstr(text, "\ndlss_render_size=4\n"));
    again = open_ini(text); /* the next run: internal_resolution given, dlss_render_size not read again */
    CHECK(!strstr(g_test.said, "settings: dlss_render_size=") && again && strstr(again, "\ninternal_resolution=4\n"));
    free(again);
    free(text);
    text = open_ini("[Graphics]\ndlss_render_size=0\n");
    CHECK(strstr(g_test.said, "settings: dlss_render_size=0, deprecated, was its default: internal_resolution takes "
                              "its own (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\ninternal_resolution=0\n"));
    free(text);
    text = open_ini("[Graphics]\ndlss_upscaler=0\n");
    CHECK(strstr(g_test.said, "settings: dlss_upscaler=0, deprecated, is render_upscaler=3 (None) now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(g_settings.render_upscaler == 3 && text && strstr(text, "\nrender_upscaler=3\n"));
    free(text);
    text = open_ini("[Graphics]\nrender_upscaler=0\ndlss_upscaler=0\n");
    CHECK(strstr(g_test.said, "settings: dlss_upscaler=0, deprecated, is not read: the .ini's render_upscaler=0 stays "
                              "(docs/user/deprecations.md)\n"));
    CHECK(g_settings.render_upscaler == 0 && text && strstr(text, "\nrender_upscaler=0\n"));
    free(text);
    text = open_ini("[Graphics]\ndlss_upscaler=1\n");
    CHECK(strstr(g_test.said, "settings: dlss_upscaler=1, deprecated, was its default: render_upscaler takes its own"));
    CHECK(g_settings.render_upscaler == 0);
    free(text);
    /* --dlss_upscaler=0 and --dlss_render_size=0: None and the game's sizes this run, said. The file keeps its own */
    ini_override("dlss_upscaler", "0");
    ini_override("dlss_render_size", "0");
    text = open_ini("[Graphics]\nrender_upscaler=1\ninternal_resolution=2\n");
    CHECK(ini_overridden("render_upscaler") && !strcmp(ini_overridden("render_upscaler"), "3") &&
          g_settings.render_upscaler == 3);
    CHECK(ini_overridden("internal_resolution") && !strcmp(ini_overridden("internal_resolution"), "0"));
    CHECK(strstr(g_test.said, "settings: --dlss_upscaler=0 is deprecated: this run reads it as --render_upscaler=3 "
                              "(None) (docs/user/deprecations.md)\n"));
    CHECK(text && strstr(text, "\nrender_upscaler=1\n") && strstr(text, "\ninternal_resolution=2\n"));
    free(text);
    ini_override("render_upscaler", NULL);
    ini_override("internal_resolution", NULL);
    /* the new key given on the command line too: it stands */
    ini_override("render_upscaler", "1");
    text = open_ini("[Graphics]\nrender_upscaler=0\n");
    CHECK(!strcmp(ini_overridden("render_upscaler"), "1") && g_settings.render_upscaler == 1);
    CHECK(strstr(g_test.said, "settings: --dlss_upscaler=0 is deprecated, and the command line gives "
                              "--render_upscaler=1 too: render_upscaler=1 this run (docs/user/deprecations.md)\n"));
    free(text);
    ini_override("dlss_upscaler", NULL);
    ini_override("dlss_render_size", NULL);
    ini_override("render_upscaler", NULL);
    g_test.write = 0;
}
/* a startup setting is read by the process's first ini_open alone, so each of these is a process of its own
   (CMakeLists.txt's options_vk_descriptors_*): what the run plays with and says over its picture. old: an older
   version's .ini with vk_descriptors=0, its default then, plays Automatic with nothing over the picture; pick: its 2,
   a pick, plays heaps, said; cli: --vk_descriptors=0 plays sets this run */
static int options_vk_descriptors_first(const char* which) {
    char* text;
    g_test.write = 1;
    if (!strcmp(which, "--vk-descriptors-old")) {
        text = open_ini("[Debug]\nvk_descriptors=0\n");
        CHECK(g_settings.descriptor_buffers == 3 && !debug_descriptors());
    } else if (!strcmp(which, "--vk-descriptors-pick")) {
        text = open_ini("[Debug]\nvk_descriptors=2\n");
        CHECK(g_settings.descriptor_buffers == 2 && debug_descriptors() &&
              !strncmp(debug_descriptors(), "vk_descriptors_mode=2", 21));
    } else if (!strcmp(which, "--vk-descriptors-cli")) {
        ini_override("vk_descriptors", "0");
        text = open_ini("[Debug]\nvk_descriptors_mode=3\n");
        CHECK(g_settings.descriptor_buffers == 0 && text && strstr(text, "\nvk_descriptors_mode=3\n"));
    } else {
        fprintf(stderr, "options_tv_mode: %s is none of --vk-descriptors-old, -pick, -cli\n", which);
        return 2;
    }
    free(text);
    printf("options_tv_mode %s: ok\n", which);
    return 0;
}

/* ---- the game's own picks, <name>.picks beside its .ini: a process each, as the command line's overrides stay ---- */

/* a game's folder with its .ini and, when picks is not NULL, its picks file: the paths in ini and in picks */
static char* picks_game(const char* text, const char* picks_text, char** ini, char** picks) {
    char* dir = snx_temp_dir(NULL);
    CHECK(dir);
    *ini = snx_path_join(dir, "game.ini");
    *picks = snx_path_join(dir, "game.picks");
    CHECK(*ini && *picks && !snx_write_file(*ini, text, strlen(text)));
    if (picks_text) CHECK(!snx_write_file(*picks, picks_text, strlen(picks_text)));
    return dir;
}
static char* file_text(const char* path) {
    size_t size;
    return (char*)snx_read_file(path, &size);
}
/* the order in a launcher's run (--launcher-picks=1): the game's picks, then the launcher's for every game, then the
   .ini. Volume is the launcher's 60 and the game's 40: 40. The FPS limit the launcher's 90 and the game's 30: 30. Stats
   the launcher's alone: on, over the .ini's off. The .ini keeps its own values */
static int picks_order(void) {
    char *ini, *picks,
        *dir = picks_game("[Audio]\nvolume=100\n[Performance]\nfps_limit=120\n[Display]\nstats=0\n",
                          "[Audio]\nvolume=40\n[Performance]\nfps_limit=30\n", &ini, &picks),
        *text;
    { /* the launcher's flag as the driver takes it and passes it on, and as the game reads that: its key */
        char key[64], on[64];
        const char* value = settings_arg("--launcher-picks=1", key, sizeof key);
        CHECK(value && !strcmp(key, SNX_LAUNCHER_PICKS));
        ini_option(on, sizeof on, key, value);
        CHECK(!strcmp(on, "--launcher-picks=1") && (value = settings_arg(on, key, sizeof key)) &&
              !strcmp(key, SNX_LAUNCHER_PICKS) && !strcmp(value, "1"));
    }
    ini_override(SNX_LAUNCHER_PICKS, "1"); /* what it read, in strings that last as argv's do: ini_override keeps them */
    ini_override("volume", "60");
    ini_override("fps_limit", "90");
    ini_override("stats", "1");
    g_test.write = 1;
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(g_settings.volume == 40 && g_opt_fps == 30 && g_settings.stats == 1);
    CHECK(strstr(g_test.said, "settings: this game's own, from ") &&
          strstr(g_test.said, "game.picks: volume=40, fps_limit=30\n"));
    CHECK(!strstr(g_test.said, "is not a setting")); /* --launcher-picks is known */
    CHECK((text = file_text(ini)) && strstr(text, "\nvolume=100\n") && strstr(text, "\nfps_limit=120\n") &&
          strstr(text, "\nstats=0\n"));
    free(text);
    CHECK(ini_picked("volume") && ini_picked("fps_limit") && !ini_picked("stats"));
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* the game's menu: Volume set goes to the game's picks, over the launcher's 60, and the .ini keeps its 100; taken out
   (Del), the launcher's 60 again at the next tick and the picks file gone with its last pick. A control's place, the
   game's own, goes to the .ini and makes no picks file */
static int picks_menu(void) {
    char *ini, *picks, *dir = picks_game("[Audio]\nvolume=100\n", NULL, &ini, &picks), *text, place[32];
    const IniOpt* o;
    ini_override("volume", "60");
    ini_override(SNX_LAUNCHER_PICKS, "volume");
    g_test.write = 1;
    ini_open(ini);
    CHECK(g_settings.volume == 60 && !ini_picked("volume") && !snx_path_exists(picks));
    atomic_store_explicit((_Atomic int*)&g_settings.volume, 30,
                          memory_order_relaxed); /* as the menu's slider sets it */
    ini_set("volume", "30");
    CHECK(ini_picked("volume")); /* shown at once, before the poll saves it */
    ini_poll(0);
    CHECK((text = file_text(picks)) && strstr(text, "\n[Audio]\nvolume=30\n"));
    free(text);
    CHECK((text = file_text(ini)) && strstr(text, "\nvolume=100\n") && !strstr(text, "volume=30"));
    free(text);
    CHECK(ini_picked("volume") && g_settings.volume == 30);
    ini_unpick("volume");
    CHECK(!ini_picked("volume") && ini_poll_due() && !ini_poll_due());
    ini_poll(0);
    CHECK(g_settings.volume == 60 && !ini_picked("volume") && !snx_path_exists(picks));
    for (o = g_vpad_ini; o->key && !(o->flags & INI_IN_GAME); o++) continue;
    CHECK(o->key);
    snprintf(place, sizeof place, "%s", o->key);
    ini_set(place, "0.25 0.5 100");
    ini_poll(0);
    CHECK(!ini_picked(place) && !snx_path_exists(picks));
    CHECK((text = file_text(ini)) && strstr(text, "=0.25 0.5 100\n"));
    free(text);
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* a setting read at the start: its pick is the next start's value, this run keeping the one it started with; taken
   out, the next start's is the value without it (the .ini's, else the default), which ini_next_start says */
static int picks_next(void) {
    char *ini, *picks, *dir = picks_game("[Graphics]\nresolution=2\n", "[Graphics]\nresolution=1.25\n", &ini, &picks),
                      next[32];
    const IniOpt* o = ini_find(g_graphics_ini, "resolution");
    g_test.write = 1;
    ini_open(ini);
    CHECK(o && *(const float*)o->var == 1.25f);
    CHECK(ini_next_start("resolution", next, sizeof next) && !strcmp(next, "1.25"));
    ini_set_apply("resolution", "1.5");
    CHECK(ini_next_start("resolution", next, sizeof next) && !strcmp(next, "1.5") && ini_poll_due());
    ini_poll(0);
    CHECK(*(const float*)o->var == 1.25f && ini_next_start("resolution", next, sizeof next) && !strcmp(next, "1.5"));
    ini_unpick("resolution");
    CHECK(!ini_next_start("resolution", next, sizeof next) && !next[0]); /* until the poll takes it out */
    ini_poll(0);
    CHECK(ini_next_start("resolution", next, sizeof next) && !strcmp(next, "2") && *(const float*)o->var == 1.25f);
    CHECK(!snx_path_exists(picks) && !ini_next_start("vsync", next, sizeof next));
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* a value this run's command line gives by hand, with no --launcher-picks=1, goes over the game's pick, which the log
   says, until the menu sets the key: the menu's from then on, a reload of the .ini too, and its pick taken out gives
   the command line's back */
static int picks_hand(void) {
    char *ini, *picks, *dir = picks_game("[Audio]\nvolume=100\n", "[Audio]\nvolume=40\n", &ini, &picks), *text;
    ini_override("volume", "60");
    g_test.write = 1;
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(g_settings.volume == 60 && ini_picked("volume"));
    CHECK(strstr(g_test.said, "game.picks: volume=40 (this run plays volume=60, its command line's)\n"));
    atomic_store_explicit((_Atomic int*)&g_settings.volume, 30, memory_order_relaxed);
    ini_set("volume", "30");
    ini_poll(0);
    CHECK((text = file_text(picks)) && strstr(text, "\nvolume=30\n"));
    free(text);
    CHECK(!snx_write_file(ini, "[Audio]\nvolume=90\n", strlen("[Audio]\nvolume=90\n"))); /* a hand's edit */
    ini_poll(0);
    ini_poll(0); /* settled: read again */
    CHECK(g_settings.volume == 30);
    ini_unpick("volume");
    ini_poll(0);
    CHECK(g_settings.volume == 60 && !snx_path_exists(picks));
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* the picks file changed while the game runs (the launcher's Settings of the game): read once it settles, applied and
   said. A key no pick takes is named, never with its value, does nothing, and is kept when the menu's change writes the
   file.
   --launcher-picks=2 is said with the 0 it is taken as */
static int picks_reload(void) {
    char *ini, *picks, *dir = picks_game("[Audio]\nvolume=100\n", "[Audio]\nvolume=40\n", &ini, &picks), *text;
    static const char changed[] = "[Audio]\nvolume=20\n[Other]\nnewer_key=5\n";
    ini_override(SNX_LAUNCHER_PICKS, "2");
    g_test.write = 1;
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(g_settings.volume == 40);
    CHECK(strstr(g_test.said, "settings: --launcher-picks=2 is not 0 or 1: it is 0 this run, the command line's "
                              "settings over the game's picks\n"));
    CHECK(!snx_write_file(picks, changed, sizeof changed - 1));
    ini_poll(0);
    CHECK(g_settings.volume == 40); /* maybe still being saved */
    g_test.said[0] = 0;
    ini_poll(0);
    CHECK(g_settings.volume == 20);
    CHECK(strstr(g_test.said, "game.picks reloaded\n"));
    CHECK(strstr(g_test.said, "game.picks: this version does not read newer_key, which stays as it is\n") &&
          !strstr(g_test.said, "newer_key=5"));
    ini_set("fps_limit", "45");
    ini_poll(0);
    CHECK((text = file_text(picks)) && strstr(text, "\n[Audio]\nvolume=20\n") &&
          strstr(text, "\n[Performance]\nfps_limit=45\n") && strstr(text, "\n[Other]\n") &&
          strstr(text, "\nnewer_key=5\n"));
    free(text);
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* the game's menu's Clean Old Settings: the deprecated keys of the .ini and of the picks counted, then at the next
   tick taken out of both files, said in the log with their values, and none counted after; another version's stays */
static int picks_clean(void) {
    char *ini, *picks,
        *dir = picks_game("[Display]\nstats=0\n[Performance]\nmemory_fit=1\n",
                          "[Audio]\nvolume=40\n[Other]\nvk_defrag=1\nnewer_key=5\n", &ini, &picks),
        *text;
    g_test.write = 1;
    ini_open(ini);
    CHECK(ini_old_settings() == 2);
    CHECK((text = file_text(ini)) && strstr(text, "\n[Deprecated]\n") && strstr(text, "\nmemory_fit=1\n"));
    free(text);
    g_test.said[0] = 0;
    ini_clean_old();
    CHECK(ini_poll_due() && !ini_poll_due());
    ini_poll(0);
    CHECK(ini_old_settings() == 0);
    CHECK(strstr(g_test.said, "settings: Clean Old Settings took out memory_fit=1, vk_defrag=1 (") &&
          strstr(g_test.said, "game.picks)\n") && !strstr(g_test.said, "newer_key"));
    CHECK((text = file_text(ini)) && !strstr(text, "[Deprecated]") && !strstr(text, "memory_fit=") &&
          strstr(text, "\nstats=0\n"));
    free(text);
    CHECK((text = file_text(picks)) && strstr(text, "\n[Audio]\nvolume=40\n") && !strstr(text, "vk_defrag") &&
          strstr(text, "\nnewer_key=5\n")); /* another version's stays */
    free(text);
    CHECK(g_settings.volume == 40);
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* the settings that change how fast the game runs, named over its first frame (options_perf_notice), by where each
   came from: the game's picks and its .ini a gamepad's, the launcher's for every game a globe's, with how the game's code
   was made (its .abi's made line). Off its default and perf alone: stats (the screen shows it) and the Volume are not
   named, nor a value nobody gave that the runtime picked itself (an Ounce program's async_pipelines) */
static void abi(const char* dir, const char* text) {
    char* path = snx_format("%s/game.abi", dir);
    CHECK(path && !snx_write_file(path, text, strlen(text)));
    free(path);
}
static int picks_perf(void) {
    char *ini, *picks, *base,
        *dir = picks_game("[Display]\nstats=1\n[Graphics]\nvk_ext_shader_object=off\nresolution=1\n"
                          "[Performance]\nfps_limit=0\nmemory_gb=8\njit_opt=2\nasync_pipelines=0\n",
                          "[Performance]\njit_opt=0\n[Audio]\nvolume=40\n", &ini, &picks);
    ini_override(SNX_LAUNCHER_PICKS, "1");
    ini_override("resolution", "2");
    ini_override("vsync", "0");
    ini_override("fps_limit", "90");              /* the launcher's, over the .ini's 0 */
    ini_override("anisotropy", "0");              /* its default, given: not named */
    ini_override("vk_ext_shader_object", "auto"); /* the launcher's auto over the .ini's off: its default, not named */
    ini_open(ini);
    g_settings.async_pipelines = 1; /* the runtime's own pick, as for an Ounce program: nobody gave it */
    base = snx_path_join(dir, "game");
    CHECK(base);
    /* no .abi: nothing of how it was made; jit_opt, LLVM's and deprecated, is none of the game's settings */
    CHECK(options_perf_notice(base) == 4 && g_test.notices == 1);
    CHECK(!strcmp(g_test.game, "memory_gb"));
    CHECK(!strcmp(g_test.global, "resolution, vsync, fps_limit"));
    /* made by a recompile with its batch and unit size off their defaults: the made line's keys as it names them */
    abi(dir, "14\nmade opt=0 aot=1 found=1 code=2 off=llvm_batch,unit_instructions\n");
    CHECK(options_perf_notice(base) == 6 && g_test.notices == 2);
    CHECK(!strcmp(g_test.game, "memory_gb"));
    CHECK(!strcmp(g_test.global, "resolution, vsync, fps_limit, llvm_batch, unit_instructions"));
    /* the made line's level, LLVM's, names nothing, ahead of time or not, at 0 or at 2 */
    abi(dir, "14\nmade opt=0 aot=1 found=1 code=2\n");
    CHECK(options_perf_notice(base) == 4 && !strcmp(g_test.global, "resolution, vsync, fps_limit"));
    abi(dir, "14\nmade opt=0 aot=0 found=0 code=2\n");
    CHECK(options_perf_notice(base) == 4 && !strcmp(g_test.global, "resolution, vsync, fps_limit"));
    abi(dir, "14\nmade opt=2 aot=1 found=1 code=2\n");
    CHECK(options_perf_notice(base) == 4 && !strcmp(g_test.global, "resolution, vsync, fps_limit"));
    CHECK(!snx_remove_tree(dir));
    free(base);
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* this run's own command line (no --launcher-picks): the launcher's sign, a globe, as a value given for this run */
static int picks_perf_run(void) {
    char *ini, *picks, *dir = picks_game("[Performance]\nmemory_gb=6\n", NULL, &ini, &picks);
    ini_override("fps_limit", "0");
    ini_override("memory_gb", "0"); /* its default over the .ini's 6: the variable at its default, nothing named */
    ini_override("vsync", "1");     /* its default: nothing to name */
    ini_open(ini);
    CHECK(options_perf_notice(dir) == 1 && !strcmp(g_test.game, "") && !strcmp(g_test.global, "fps_limit"));
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    return 0;
}
/* the value emulated_cores_mode's default, Auto, gives a kind of program (options_kind_value, an Ounce program's Off):
   said with how to run it On, and named on the notice's third line, while the setting keeps its Auto, so the Debug list
   at the top of the picture does not name it; the .ini keeps its own. Off or On from the game's .ini, its picks, this
   run's command line or the launcher stays, said with whose it is, and nothing is named; an Auto picked is Auto. Each
   run's list starts empty. Another key, or a value the default does not choose, is refused with the value in effect.
   A process each: emulated_cores_mode is read when the game starts, which only a process's first .ini sets */
static void kind_open(const char* text, const char* picks_text, int took, const char* line) {
    char *ini, *picks, *base, *dir = picks_game(text, picks_text, &ini, &picks);
    g_test.write = 1;
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(options_kind_value("emulated_cores_mode", "0", "an Ounce program") == took);
    if (!strstr(g_test.said, line)) fprintf(stderr, "said:\n%s", g_test.said);
    CHECK(strstr(g_test.said, line));
    CHECK((base = snx_path_join(dir, "game")));
    CHECK(options_perf_notice(base) == took && !strcmp(g_test.kind, took ? "emulated_cores_mode Off" : ""));
    CHECK(!snx_remove_tree(dir));
    free(base);
    free(ini);
    free(picks);
    free(dir);
}
static int picks_kind(void) {
    char *ini, *picks, *text, *dir, list[HUD_DEBUG_MAX];
    /* the .ini every run writes, emulated_cores_mode at its default: the kind's Off, Auto kept */
    dir = picks_game("[Debug]\nemulated_cores_mode=2\n", NULL, &ini, &picks);
    g_test.write = 1;
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(options_kind_value("emulated_cores_mode", "0", "an Ounce program") == 1 &&
          g_settings.emulated_cores_mode == 2);
    CHECK(strstr(g_test.said,
                 "settings: emulated_cores_mode=2 (Auto), its default, gives an Ounce program 0 (Off) this "
                 "run; 1 (On) in the game's own settings, the launcher's or --emulated-cores-mode=1 runs it "
                 "On\n"));
    CHECK((text = snx_path_join(dir, "game")));
    CHECK(options_perf_notice(text) == 1 && !strcmp(g_test.kind, "emulated_cores_mode Off") && !g_test.game[0] &&
          !g_test.global[0]);
    free(text);
    CHECK(!options_debug(0, list, sizeof list) || !strstr(list, "emulated_cores"));
    CHECK((text = file_text(ini)) && strstr(text, "\nemulated_cores_mode=2\n"));
    free(text);
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    /* another key, or a value the default does not choose: refused, with the value in effect */
    g_test.said[0] = 0;
    CHECK(options_kind_value("volume", "40", "an Ounce program") == -1);
    CHECK(strstr(g_test.said, "settings: volume is no setting of three words read at the start whose default chooses "
                              "between the other two, so an Ounce program's volume=40 is not taken: volume=100 this "
                              "run\n"));
    CHECK(options_kind_value("emulated_cores_mode", "2", "an Ounce program") == -1);
    CHECK(strstr(g_test.said,
                 "settings: an Ounce program's emulated_cores_mode=2 is not one of the two values 2 (Auto) "
                 "chooses between: emulated_cores_mode=2 this run\n"));
    CHECK(options_kind_value("no_such_key", "1", "an Ounce program") == -1);
    CHECK(
        strstr(g_test.said, "settings: no_such_key is no setting, so an Ounce program's no_such_key=1 does nothing\n"));
    g_test.write = 0;
    return 0;
}
static int picks_kind_pick(void) {
    kind_open("[Debug]\nemulated_cores_mode=2\n", "[Debug]\nemulated_cores_mode=1\n", 0,
              "settings: emulated_cores_mode=1 (On), the game's own pick, over the 0 (Off) its Auto gives an Ounce "
              "program\n");
    CHECK(g_settings.emulated_cores_mode == 1);
    return 0;
}
static int picks_kind_auto(void) { /* an Auto picked: the kind's, said as the pick's */
    kind_open("[Debug]\nemulated_cores_mode=1\n", "[Debug]\nemulated_cores_mode=2\n", 1,
              "settings: emulated_cores_mode=2 (Auto), the game's own pick, gives an Ounce program 0 (Off) this run");
    return 0;
}
static int picks_kind_cli(void) {
    ini_override("emulated_cores_mode", "0");
    kind_open("[Debug]\nemulated_cores_mode=1\n", NULL, 0,
              "settings: emulated_cores_mode=0 (Off), this run's command line's, the value its Auto gives an Ounce "
              "program too\n");
    return 0;
}
/* an older version's .ini: its 0 is Off, the .ini's */
static int picks_kind_old0(void) {
    kind_open("[Debug]\nemulated_cores=0\n", NULL, 0,
              "settings: emulated_cores_mode=0 (Off), the game's .ini's, the value its Auto gives an Ounce program "
              "too\n");
    CHECK(g_settings.emulated_cores_mode == 0);
    return 0;
}
/* the launcher's --emulated_cores=1 for every game stays the launcher's: the game's own pick of Off goes over it */
static int picks_kind_launcher(void) {
    ini_override(SNX_LAUNCHER_PICKS, "1");
    ini_override("emulated_cores", "1");
    kind_open("[Debug]\nemulated_cores_mode=2\n", "[Debug]\nemulated_cores_mode=0\n", 0,
              "settings: emulated_cores_mode=0 (Off), the game's own pick, the value its Auto gives an Ounce program "
              "too\n");
    CHECK(strstr(g_test.said, "settings: the launcher's --emulated_cores=1 is deprecated: this run reads it as "
                              "--emulated-cores-mode=1 (On) (docs/user/deprecations.md)\n"));
    CHECK(g_settings.emulated_cores_mode == 0);
    return 0;
}
/* an older version's pick of emulated_cores, its On: the pick of emulated_cores_mode, said once, the picks file written
   with that one alone; then the game's own pick of On is over the Off Auto gives an Ounce program. Where the picks give
   emulated_cores_mode too, the old one is kept and does nothing, said so */
static int picks_kind_oldpick(void) {
    char *ini, *picks, *text,
        *dir = picks_game("[Debug]\nemulated_cores_mode=2\n", "[Debug]\nemulated_cores=1\n", &ini, &picks);
    g_test.write = 1;
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(strstr(g_test.said, "settings: emulated_cores=1 in ") &&
          strstr(g_test.said, "game.picks, deprecated, is emulated_cores_mode=1 (On) there now "
                              "(docs/user/deprecations.md)\n"));
    CHECK(!strstr(g_test.said, "does not read emulated_cores")); /* carried over, not kept */
    CHECK(g_settings.emulated_cores_mode == 1 &&
          options_kind_value("emulated_cores_mode", "0", "an Ounce program") == 0);
    CHECK(strstr(g_test.said, "settings: emulated_cores_mode=1 (On), the game's own pick, over the 0 (Off) its Auto "
                              "gives an Ounce program\n"));
    CHECK((text = file_text(picks)) && strstr(text, "\n[Debug]\nemulated_cores_mode=1\n") &&
          !strstr(text, "emulated_cores="));
    free(text);
    g_test.said[0] = 0; /* the next run: nothing to say */
    ini_open(ini);
    CHECK(!strstr(g_test.said, "emulated_cores="));
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    dir = picks_game("[Debug]\nemulated_cores_mode=2\n", "[Debug]\nemulated_cores=1\nemulated_cores_mode=0\n", &ini,
                     &picks);
    g_test.said[0] = 0;
    ini_open(ini);
    CHECK(strstr(g_test.said, "game.picks: this version does not read emulated_cores, which stays as it is\n") &&
          !strstr(g_test.said, "emulated_cores=1"));
    CHECK(!snx_remove_tree(dir));
    free(ini);
    free(picks);
    free(dir);
    g_test.write = 0;
    return 0;
}
static int options_picks(const char* which) {
    int failed = !strcmp(which, "--picks-perf")            ? picks_perf()
                 : !strcmp(which, "--picks-kind")          ? picks_kind()
                 : !strcmp(which, "--picks-kind-pick")     ? picks_kind_pick()
                 : !strcmp(which, "--picks-kind-auto")     ? picks_kind_auto()
                 : !strcmp(which, "--picks-kind-cli")      ? picks_kind_cli()
                 : !strcmp(which, "--picks-kind-old0")     ? picks_kind_old0()
                 : !strcmp(which, "--picks-kind-launcher") ? picks_kind_launcher()
                 : !strcmp(which, "--picks-kind-oldpick")  ? picks_kind_oldpick()
                 : !strcmp(which, "--picks-perf-run")      ? picks_perf_run()
                 : !strcmp(which, "--picks-clean")         ? picks_clean()
                 : !strcmp(which, "--picks-next")          ? picks_next()
                 : !strcmp(which, "--picks-order")         ? picks_order()
                 : !strcmp(which, "--picks-menu")          ? picks_menu()
                 : !strcmp(which, "--picks-hand")          ? picks_hand()
                 : !strcmp(which, "--picks-reload")        ? picks_reload()
                                                           : 2;
    if (failed == 2)
        fprintf(stderr,
                "options_tv_mode: %s is none of --picks-order, -menu, -hand, -reload, -clean, -next, -perf, -perf-run, "
                "-kind, -kind-pick, -kind-auto, -kind-cli, -kind-old0, -kind-launcher, -kind-oldpick\n",
                which);
    if (!failed) printf("options_tv_mode %s: ok\n", which);
    return failed;
}

/* the game's picks beside the .ini at path as the next poll writes them, the menu's and the keys' changes in them */
static char* picks_written(const char* path) {
    size_t size;
    char *text, *picks = snx_game_picks(path);
    ini_poll(0);
    CHECK(picks && (text = (char*)snx_read_file(picks, &size)));
    free(picks);
    return text;
}
/* hotkey_fps_limit, hotkey_showcase and hotkey_stats: each press says the value now and the one before it, the same
   words in the log and over the game (the toast's text), and writes the new one to the game's picks, the .ini keeping
   its own. The FPS limit's three:
   a number off and back to it, the game's pace off and back, and a run that started off going to the game's pace */
void options_heap_max_set(const IniOpt* o, const char* v);
static void test_heap_max_comma(void) {
    const char* name = test_comma_locale();
    if (!name) {
        test_comma_locale_skip("options_tv_mode");
        return;
    }
    g_layout.heap_size = 1ull << 32; /* the cap's own ceiling */
    options_heap_max_set(NULL, "1.5");
    CHECK(g_heap_max == 1572864); /* the host's strtod would read 1 */
    g_heap_max = 0, g_layout.heap_size = 0;
    setlocale(LC_ALL, "C");
}
static void test_key_steps(void) {
    char *dir = snx_temp_dir(NULL), *path, *text, said[64];
    int was = 0;
    CHECK(dir);
    path = snx_path_join(dir, "game.ini");
    CHECK(path && !snx_write_file(path, "[Performance]\nfps_limit=120\n", strlen("[Performance]\nfps_limit=120\n")));
    g_test.write = 1;
    ini_open(path);
    CHECK(g_opt_fps == 120);
    CHECK(options_fps_limit_step(&was, said, sizeof said) == 0 && g_opt_fps == 0 && was == 120);
    CHECK(!strcmp(said, "FPS limit: off") && !strcmp(g_test.logged, "FPS limit: off (was 120)\n")); /* toast, log */
    text = picks_written(path);
    CHECK(strstr(text, "\nfps_limit=0\n"));
    free(text);
    CHECK((text = (char*)snx_read_file(path, &(size_t){0})) && strstr(text, "\nfps_limit=120\n"));
    free(text);
    CHECK(options_fps_limit_step(&was, said, sizeof said) == 120 && g_opt_fps == 120);
    CHECK(!strcmp(said, "FPS limit: 120") && !strcmp(g_test.logged, "FPS limit: 120 (was off)\n"));
    text = picks_written(path);
    CHECK(strstr(text, "\nfps_limit=120\n"));
    free(text);
    /* the game's pace, fps_limit's default */
    was = 0;
    g_opt_fps = SNX_FPS_GAME;
    CHECK(options_fps_limit_step(&was, said, sizeof said) == 0 && was == SNX_FPS_GAME);
    CHECK(!strcmp(said, "FPS limit: off") && !strcmp(g_test.logged, "FPS limit: off (was the game's pace)\n"));
    CHECK(options_fps_limit_step(&was, said, sizeof said) == SNX_FPS_GAME && g_opt_fps == SNX_FPS_GAME);
    CHECK(!strcmp(said, "FPS limit: the game's pace"));
    text = picks_written(path);
    CHECK(strstr(text, "\nfps_limit=game\n"));
    free(text);
    /* fps_limit=0 from the start, nothing taken off yet: the game's pace. No room given: the log's line alone */
    was = 0;
    g_opt_fps = 0;
    CHECK(options_fps_limit_step(&was, NULL, 0) == SNX_FPS_GAME);
    CHECK(!strcmp(g_test.logged, "FPS limit: the game's pace (was off)\n"));

    /* showcase and stats, each in a corner not its default: the log's line names it while on */
    snprintf(g_settings.showcase_corner, sizeof g_settings.showcase_corner, "tr");
    snprintf(g_settings.stats_corner, sizeof g_settings.stats_corner, "br");
    g_settings.showcase = g_settings.stats = 0;
    CHECK(options_showcase_step(said, sizeof said) == 1 && g_settings.showcase == 1);
    CHECK(!strcmp(said, "Showcase: on") && !strcmp(g_test.logged, "Showcase: on (was off), showcase_corner=tr\n"));
    CHECK(options_stats_step(said, sizeof said) == 1 && g_settings.stats == 1);
    CHECK(!strcmp(said, "Stats: on") && !strcmp(g_test.logged, "Stats: on (was off), stats_corner=br\n"));
    text = picks_written(path);
    CHECK(strstr(text, "\nshowcase=1\n") && strstr(text, "\nstats=1\n"));
    free(text);
    CHECK(options_showcase_step(said, sizeof said) == 0 && g_settings.showcase == 0);
    CHECK(!strcmp(said, "Showcase: off") && !strcmp(g_test.logged, "Showcase: off (was on)\n"));
    CHECK(options_stats_step(said, sizeof said) == 0 && g_settings.stats == 0);
    CHECK(!strcmp(said, "Stats: off") && !strcmp(g_test.logged, "Stats: off (was on)\n"));
    text = picks_written(path);
    CHECK(strstr(text, "\nshowcase=0\n") && strstr(text, "\nstats=0\n"));
    free(text);
    /* a toast's buffer too small: cut, ended; the log's line whole */
    options_stats_step(said, 7);
    CHECK(!strcmp(said, "Stats:") && !strcmp(g_test.logged, "Stats: on (was off), stats_corner=br\n"));
    g_test.write = 0;
    CHECK(!snx_remove_tree(dir));
    free(path);
    free(dir);
}

#include "config_files_options.c"

int main(int argc, char** argv) {
    if (argc > 2 && !strcmp(argv[1], "--config-files")) return config_files_options(argv[2]);
    if (argc > 1 && !strncmp(argv[1], "--picks-", 8)) return options_picks(argv[1]);
    if (argc > 1) return options_vk_descriptors_first(argv[1]);
    test_fixed();
    test_auto_watched();
    test_auto_polled();
    test_cycle();
    test_key_twice(); /* after the TV mode tests: the file's every setting applied, which they count from nought */
    test_settings_line();
    test_memory_fit_old();
    test_astc_textures_old();
    test_bc7_cache_gb_old();
    test_unit_cache_gb_old();
    test_compress_shader_cache_old();
    test_controls_opacity_old();
    test_dropped_keys_old();
    test_llvm_keys_old();
    test_vk_descriptors_old_default();
    test_vk_descriptors_old();
    test_write_tracking_hot_old();
    test_emulated_cores_old();
    test_dlss_old();
    test_key_steps();
    test_heap_max_comma();
    printf("options_tv_mode: ok\n");
    return 0;
}
