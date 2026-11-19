/* SPDX-License-Identifier: MPL-2.0
   Copyright 2026 the mGBA contributors
   Copyright 2026 the ScarletNX contributors */
/* scarletnx-agb: the AGB (Game Boy Advance) system type. A ROM goes through the ARM recompiler into a
   native module, then runs on the emulated board, the way the NX and GNU ABI system types prepare their
   code before playing. */
#include "agb/board/board.h"
#include "common/utilities/game_log.h"
#include "common/utilities/tracy.h"
#include "common/utilities/menu_window.h"
#include "agb/board/mobile.h"
#include "agb/cpu/agb_cpu.h"
#include "agb/cpu/memmap.h"
#include "agb/cpu/recomp.h"
#include "agb/runtime/host.h"
#include "agb/runtime/main.h"
#include "common/cpu/recompiler/jit/jit_settings.h"
#include "common/network/net.h"
#include "common/platform/time.h"
#include "common/utilities/build_info.h"
#include "common/utilities/cli.h"
#include "common/utilities/common.h"
#include "common/utilities/error_kind.h"
#include "common/utilities/game_ini.h"
#include "common/utilities/script.h"
#include "common/utilities/vpad_consoles.h"
#include "common/utilities/vpad_sdl.h"
#include "common/utilities/console_settings.h"
#include "common/utilities/state_header.h"
#include "agb/runtime/state.h"
#include "common/utilities/hotkeys.h"
#include "snx_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* a save the game writes goes on disk this many frames (a second) after its first write, and at the end */
#define SAVE_QUIET_FRAMES 60
/* a frame's time in ms, the console's: the clock a script's presses go by, the same with a window or without */
#define FRAME_MS          ((double)AGB_SCANLINE_CYCLES * AGB_FRAME_LINES * 1000.0 / 16777216.0)
/* KEYINPUT's ten keys, the bits a script's press may hold */
#define SCRIPT_KEYS       0x3FFu

/* the common options scarletnx-agb takes (common/utilities/cli.h): a ROM is read as it is, never extracted, and the
   AGB has no keys, updates, time limit or window-less run but --frames */
static const unsigned agb_cli = SNX_CLI_BIT(SNX_CLI_RECOMPILE) | SNX_CLI_BIT(SNX_CLI_GAME) | SNX_CLI_BIT(SNX_CLI_DATA) |
                                SNX_CLI_BIT(SNX_CLI_OUTDIR) | SNX_CLI_BIT(SNX_CLI_OUTPUT) |
                                SNX_CLI_BIT(SNX_CLI_FRAMES) | SNX_CLI_BIT(SNX_CLI_SHOT) | SNX_CLI_BIT(SNX_CLI_SCRIPT) |
                                SNX_CLI_BIT(SNX_CLI_FULLSCREEN) | SNX_CLI_BIT(SNX_CLI_HELP) |
                                SNX_CLI_BIT(SNX_CLI_FROM_LAUNCHER) | SNX_CLI_RECOMPILE_OPTIONS;
static void usage(FILE* out) {
    fputs("Usage: scarletnx-agb [OPTIONS] ROM.gba|ROM.mb\n"
          "       scarletnx-agb [OPTIONS] --game=recompiled/<name>\n"
          "       <name> [OPTIONS]   (the game's copy of the runtime, in its folder)\n"
          "Recompiles a Game Boy Advance ROM and plays it on the AGB board, in a window. A .mb is a MultiBoot ROM, a\n"
          "program the console receives through the link cable: it plays with no cartridge, from EWRAM.\n"
          "\n",
          out);
    snx_cli_help(out, agb_cli);
    fputs("AGB options:\n"
          "  --press-len=MS         How long each scripted press is held (default 300)\n"
          "  --registers            Print the CPU's registers when the run ends\n"
          "  --gba-color=gba|raw    The screen's colours: gba as the original GBA's unlit screen shows them\n"
          "                         (default), raw as the game writes them\n"
          "  --controls=0|1|2       The on-screen controls: 1 shown, 0 hidden, 2 (Auto, the default) shown on a touch\n"
          "                         screen while no gamepad is connected. --controls-scale=N, --controls-snap=0|1,\n"
          "                         --controls-dpad-slide=0|1, --controls-haptics=0|1 and --controls-<ID>-shown=0|1\n"
          "                         (ID one of a, b, l, r, plus for Start, minus for Select, dpad) as a Switch game's\n"
          "  --gba-mobile=0|1       1: the Mobile Adapter GB on the link port (libmobile), for REON's service; its\n"
          "                         configuration in mobile_adapter.bin of the launcher's config folder (default 0)\n"
          "  --gba-mobile-dns=IPV4  The DNS server the adapter asks when the game gives none (REON's)\n"
          "  --aot-threads=N        The threads a recompile may take (0 to 1024), as the other drivers': a ROM's code\n"
          "                         is one module, which compiles on 1 thread whatever N, and the recompile says so;\n"
          "                         --aot-threads-most=N the same\n"
          "\n"
          "Each of these settings with an _ for each - (--press_len=MS), the older spelling, is still read, and said\n"
          "once.\n"
          "\n"
          "On the GBA, a ROM's code is one module, compiled on 1 thread as one unit: --jobs and --chunk change\n"
          "nothing, which the recompile says. --jit-cache FILE is the map of the blocks runs reached that the\n"
          "recompile starts from, another game folder's <name>_code.map (default: the game's own), and --jit-only\n"
          "plays with no module, every block compiled as the run reaches it. -O and --keep-ir, LLVM's, went with it:\n"
          "said, and nothing done.\n"
          "\n"
          "F2, or Android's Back, edits the on-screen controls' layout: a control dragged moves, and one tapped is\n"
          "sized from the bar; Done, Esc, F2 or Back ends it, and <name>.ini keeps it. Back twice quits.\n"
          "\n"
          "On the AGB, --frames runs with no window, sound or pacing, for tests. --shot writes the final frame as a\n"
          "PPM image. --script=MS:KEYS,... presses keys MS after the run's start, KEYS in hex as KEYINPUT has them (1\n"
          "A, 2 B, 4 Select, 8 Start, 10 Right, 20 Left, 40 Up, 80 Down, 100 R, 200 L).\n"
          "\n"
          "The game's folder, named after the ROM's file, holds its save (<name>.sav), the recompiled module\n"
          "(<name>_code.so), the copy of the runtime that plays it from then on (<name>) and <name>.ini, which names\n"
          "the ROM, its header's game code and the console (source=, code=, system=). A <ROM>.sav beside the ROM is\n"
          "read once when the folder has none; a MultiBoot ROM has no save memory.\n",
          out);
}

/* The frame the host presents: 240x160 RGB, straight out of the display device. */
static int write_shot(const char* path, const uint32_t* framebuffer) {
    FILE* file = fopen(path, "wb");
    if (!file) return -1;
    (void)snx_ppm_write(file, AGB_SCREEN_WIDTH, AGB_SCREEN_HEIGHT, (const unsigned char*)framebuffer, 4,
                        AGB_SCREEN_WIDTH * 4, SNX_PPM_WORD);
    fclose(file);
    return 0;
}

/* a MultiBoot ROM, by its extension: the image the console receives through the link cable, which plays from EWRAM */
static int multiboot_rom(const char* path) { return snx_ends_with_nocase(path, ".mb"); }

/* the ROM's file name without its folder and its last extension: the game's folder's name */
/* the GBA's pair as the window's save states call it */
typedef struct {
    AgbBoard* board;
    AgbCpu* cpu;
} StateGame;
static int state_save(void* game, const char* path, const uint8_t* thumb, char* why, size_t whysize) {
    StateGame* g = (StateGame*)game;
    return snx_agb_state_save(g->board, g->cpu, path, thumb, why, whysize);
}
static int state_load(void* game, const char* path, char* why, size_t whysize) {
    StateGame* g = (StateGame*)game;
    return snx_agb_state_load(g->board, g->cpu, path, why, whysize);
}
/* between two frames: a save states' key asked of host (none without a window), and the unattended saves and loads
   due at ms of the run's clock, the frame shown their picture */
static void states_step(AgbHost* host, AgbBoard* board, AgbCpu* cpu, const char* folder, const char* name, double ms) {
    int ask = host ? agb_host_state_ask(host) : -1;
    if (ask < 0 && !snx_vpad_window_states_waiting()) return;
    uint8_t* thumb = malloc((size_t)SNX_STATE_THUMB_W * SNX_STATE_THUMB_H * 4);
    char* prefix = folder ? snx_format("%s/", folder) : NULL;
    StateGame game = {board, cpu};
    SnxVpadStates states = {prefix ? prefix : "./", name, &game, state_save, state_load};
    if (thumb)
        snx_state_thumb((const uint8_t*)board->ppu.framebuffer, AGB_SCREEN_WIDTH, AGB_SCREEN_HEIGHT,
                        AGB_SCREEN_WIDTH * 4, thumb);
    if (ask >= 0) snx_vpad_window_states(ask, &states, thumb);
    snx_vpad_window_states_due((uint64_t)ms, &states, thumb);
    free(prefix);
    free(thumb);
}
static char* game_name(const char* rom) {
    char* name = snx_strdup(snx_path_leaf(rom));
    char* dot = strrchr(name, '.');
    if (dot && dot != name) *dot = 0;
    return name;
}

/* a program's file name without its folder, and without .exe on Windows: the game a copy of the runtime is named
   after, dots and all */
static char* program_name(const char* exe) {
    const char* leaf = exe;
    for (const char* c = exe; *c; ++c)
        if (*c == '/' || *c == '\\') leaf = c + 1;
    char* name = snx_strdup(leaf);
#ifdef _WIN32
    size_t n = strlen(name);
    if (n > 4 && !_stricmp(name + n - 4, ".exe")) name[n - 4] = 0;
#endif
    return name;
}

/* <ROM>.sav: the ROM's path, its last extension a .sav, where another emulator keeps the game's save */
static char* save_beside(const char* rom) {
    const char *leaf = rom, *dot;
    for (const char* c = rom; *c; ++c)
        if (*c == '/' || *c == '\\') leaf = c + 1;
    dot = strrchr(leaf, '.');
    return snx_format("%.*s.sav", (int)(dot && dot != leaf ? (size_t)(dot - rom) : strlen(rom)), rom);
}

/* The folder of the game this program is the copy of, as a 3DS or Vita game's copy is: named after the game, beside
   its module <name>_code.so. NULL for the runtime under its own name */
static char* own_game(const char* argv0) {
    char *exe = snx_executable(argv0), *dir = exe ? snx_dirname(exe) : NULL, *name = exe ? program_name(exe) : NULL;
    char* module = dir && name ? snx_format("%s/%s_code.so", dir, name) : NULL;
    char* folder = name && strncmp(name, "scarletnx", 9) && module && snx_is_file(module) ? snx_strdup(dir) : NULL;
    free(module);
    free(name);
    free(dir);
    free(exe);
    return folder;
}

bool snx_agb_game_name(const char* argv0) {
    char *folder = own_game(argv0), *exe = folder ? snx_executable(argv0) : NULL, *name = exe ? program_name(exe) : NULL;
    bool gba = name && snx_game_system(folder, name) == SNX_SYSTEM_GBA;
    free(name);
    free(exe);
    free(folder);
    return gba;
}

/* The game's folder: in outdir, else the data folder's recompiled/ as the Switch and 3DS drivers make theirs. Made,
   resolved; NULL with a line saying why */

/* The save into the board's save memory from path, at most its kind's size: 1 read, 0 no file, -1 a file it cannot */
static int save_read(AgbBoard* board, const char* path) {
    size_t size = 0;
    if (!snx_is_file(path)) return 0;
    unsigned char* bytes = snx_read_file(path, &size);
    if (!bytes) return -1;
    if (board->save.type == AGB_SAVE_EEPROM && size > agb_save_size(board)) board->save.type = AGB_SAVE_EEPROM8K;
    memcpy(board->memory.sram, bytes, size < agb_save_size(board) ? size : agb_save_size(board));
    free(bytes);
    return 1;
}

/* the board's save memory, its kind's size, to path: 0, else -1 with a line saying why */
static int save_write(AgbBoard* board, const char* path) {
    char why[256];
    if (!snx_write_file(path, board->memory.sram, agb_save_size(board))) {
        board->save.dirty = 0;
        return 0;
    }
    fprintf(stderr, "scarletnx-agb: cannot write the save %s: %s\n", path, snx_os_error(why, sizeof why));
    return -1;
}

int snx_agb_main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    const char* path = NULL;
    long press_len = 300;
    const char *threads = NULL, *most = NULL; /* the values of aot_threads and aot_threads_most, as given */
    int registers = 0;
    int lcd = 1; /* --gba-color: the original GBA's screen colours, raw the game's (settings.txt's gba_color) */
    int mobile = 0;              /* --gba-mobile: the Mobile Adapter GB on the cable */
    uint8_t mobile_dns[4] = {0}; /* --gba-mobile-dns, all zeros for none */
    int mobile_dns_given = 0;
    char mobile_dns_text[16] = ""; /* as given, for the line that says it */
    SnxCli cli;
    vpad_console(&snx_vpad_gba);
    snx_vpad_sdl_settings(SNX_SYSTEM_GBA);
    snx_cli_init(&cli, "scarletnx-agb", agb_cli);
    for (int i = 1; i < argc; ++i) {
        char error[256];
        int common = snx_cli_take(&cli, argc, argv, &i, error, sizeof error);
        if (common < 0 || common == SNX_CLI_HELP) {
            if (common < 0)
                fprintf(stderr, "%s\n", error);
            else
                usage(stdout);
            snx_cli_free(&cli);
            return common < 0 ? 2 : 0;
        }
        if (common) continue;
        /* the on-screen controls' settings, read with the game's own once its folder is known (vpad_settings) */
        int controls = vpad_arg(argv[i], error, sizeof error);
        if (controls < 0) {
            fprintf(stderr, "scarletnx-agb: %s\n", error);
            snx_cli_free(&cli);
            return 2;
        }
        if (controls) continue;
        /* one of the Switch's settings a GBA game does not take, said with why */
        if (snx_console_arg(SNX_SYSTEM_GBA, argv[i], error, sizeof error) < 0) {
            fprintf(stderr, "scarletnx-agb: %s\n", error);
            snx_cli_free(&cli);
            return 2;
        }
        /* the settings it takes, their keys' _ a - or not */
        char key[64];
        const char* value = settings_arg(argv[i], key, sizeof key);
        if (value && !strcmp(key, "press_len")) {
            char* end;
            press_len = strtol(value, &end, 10);
            if (end == value || *end || press_len < 0 || press_len > 0x7FFFFFFF) {
                fprintf(stderr, "scarletnx-agb: --press-len=%s is not a whole number of ms\n", value);
                snx_cli_free(&cli);
                return 2;
            }
        } else if (value && (!strcmp(key, "aot_threads") || !strcmp(key, "aot_threads_most"))) {
            /* the launcher's Gentle queue gives every driver both */
            char* end;
            long n = strtol(value, &end, 10);
            if (end == value || *end || n < 0 || n > 1024) {
                fprintf(stderr, "scarletnx-agb: %s=%s is not a whole number from 0 to 1024\n", key, value);
                snx_cli_free(&cli);
                return 2;
            }
            *(strcmp(key, "aot_threads") ? &most : &threads) = value;
        } else if (value && !strcmp(key, "gba_color")) {
            if (strcmp(value, "raw") && strcmp(value, "gba")) {
                fprintf(stderr, "scarletnx-agb: --gba-color=%s is not raw or gba\n", value);
                snx_cli_free(&cli);
                return 2;
            }
            lcd = !strcmp(value, "gba");
        } else if (value && !strcmp(key, "gba_mobile")) {
            if (strcmp(value, "0") && strcmp(value, "1")) {
                fprintf(stderr, "scarletnx-agb: --gba-mobile=%s is not 0 or 1\n", value);
                snx_cli_free(&cli);
                return 2;
            }
            mobile = value[0] == '1';
        } else if (value && !strcmp(key, "gba_mobile_dns")) {
            mobile_dns_given = value[0] != 0;
            snprintf(mobile_dns_text, sizeof mobile_dns_text, "%s", value);
            if (mobile_dns_given && !snx_net_parse_ipv4(value, mobile_dns)) {
                fprintf(stderr, "scarletnx-agb: --gba-mobile-dns=%s is not an IPv4 address such as 10.0.0.53\n", value);
                snx_cli_free(&cli);
                return 2;
            }
        } else if (!strcmp(argv[i], "--registers"))
            registers = 1;
        else if (!strcmp(argv[i], "--"))
            continue;
        else if (!path && argv[i][0] != '-')
            path = argv[i];
        else {
            fprintf(stderr, "scarletnx-agb: unexpected argument: %s\n", argv[i]);
            snx_cli_free(&cli);
            return 2;
        }
    }
    const char *shot = cli.value[SNX_CLI_SHOT], *data = cli.value[SNX_CLI_DATA], *outdir = cli.value[SNX_CLI_OUTDIR];
    const char *output = cli.value[SNX_CLI_OUTPUT], *game = cli.value[SNX_CLI_GAME], *script = cli.value[SNX_CLI_SCRIPT];
    long frames = cli.frames;
    int recompile = !!(cli.flags & SNX_CLI_BIT(SNX_CLI_RECOMPILE));
    /* a stop shows its panel where someone is at the window: not a recompile, whose launcher says it, nor a run of a
       set of frames */
    snx_error_note_quiet(recompile || frames >= 0);
    snx_error_launched(cli.value[SNX_CLI_FROM_LAUNCHER] != NULL);
    SnxCliRecompile asked = snx_cli_recompile(&cli);
    int jobs = cli.jobs;
    snx_cli_free(&cli);
    char* own = path || game ? NULL : own_game(argv[0]); /* the game's copy of the runtime plays its game */
    if ((!path && !game && !own) || (path && game) || (game && (data || outdir || output))) {
        free(own);
        usage(stderr);
        return 2;
    }
    {
        AgbBoard board;
        AgbMap map;
        AgbCpu cpu;
        AgbRecomp recomp;
        AgbHost* host = NULL;
        char error[512] = {0};
        char *name = NULL, *folder = NULL, *base = NULL, *save = NULL, *rom = NULL, *ini = NULL;
        unsigned char* image = NULL;
        size_t length = 0;
        int16_t* audio = NULL;
        int status = 1, played = 0; /* played: the frames ran to their end or the window closed */
        SnxPress* presses = NULL;   /* --script's */
        size_t press_count = 0;
        long written_at = -1; /* the frame the game last wrote its save at, -1 for none since it was kept */
        /* a ROM's game is made in its folder; a game's folder (--game=, or the copy's own) names its ROM */
        if (path) {
            name = game_name(path);
            if (name) snx_error_note_game(name); /* until the cartridge says its title */
            folder = !output                ? snx_game_folder(data, outdir, argv[0], name, 1)
                     : snx_mkdirs(output) ? NULL
                                          : snx_absolute(output);
            if (!folder) {
                char why[256];
                fprintf(stderr, "scarletnx-agb: cannot make the folder of %s: %s\n", name,
                        snx_os_error(why, sizeof why));
            }
            rom = folder ? snx_absolute(path) : NULL;
        } else {
            folder = own ? own : snx_absolute(game);
            own = NULL;
            name = folder ? program_name(folder) : NULL;
        }
        /* the game's log, before any thread of the run's: every line from here in <name>.log too */
        char logged[1600];
        if (folder && name && snx_game_log_start(folder, name, &g_settings.log_size_limit, logged, sizeof logged))
            fprintf(stderr, "scarletnx-agb: %s: the run's lines are on the terminal alone\n", logged);
        /* the folder's own, as a 3DS or Vita game's: source= and system=, which the launcher and the deploy read */
        ini = folder && name ? snx_format("%s/%s.ini", folder, name) : NULL;
        if (!rom && ini && !(rom = snx_ini_value(ini, "source")))
            snx_error_note(SNX_ERROR_DUMP_MISSING, "scarletnx-agb", "%s names no ROM: source= in %s", folder, ini);
        if (!rom || !(image = snx_read_file(rom, &length))) {
            char why[256];
            if (rom)
                snx_error_note(SNX_ERROR_DUMP_MISSING, "scarletnx-agb", "cannot read %s: %s", rom,
                               snx_os_error(why, sizeof why));
            free(ini);
            free(rom);
            free(folder);
            free(name);
            return 1;
        }
        path = rom;
        agb_board_init(&board);
        agb_ppu_lcd(&board, lcd);
        if (mobile) { /* the adapter's configuration is the launcher's, kept whatever game plays */
            char *config = snx_menu_dir(data ? data : folder, SNX_USER_CONFIG), *file = NULL;
            if (config && !snx_mkdirs(config)) file = snx_path_join(config, "mobile_adapter.bin");
            board.mobile =
                file ? agb_mobile_open(file, mobile_dns_given ? mobile_dns : NULL, error, sizeof error) : NULL;
            if (!board.mobile)
                fprintf(stderr, "scarletnx-agb: gba_mobile=1: %s: the game plays with no adapter on the cable\n",
                        file ? error : "the launcher's config folder cannot be made");
            else
                printf("The Mobile Adapter GB is on the cable, its configuration %s, its DNS server %s\n", file,
                       mobile_dns_given ? mobile_dns_text : "the game's");
            free(file);
            free(config);
        }
        if (!multiboot_rom(path) && agb_board_insert(&board, image, length, error, sizeof error)) {
            snx_error_note(SNX_ERROR_BAD_FILE, "scarletnx-agb", "%s: %s", path, error);
            free(image);
            agb_board_destroy(&board);
            free(ini);
            free(rom);
            free(folder);
            free(name);
            return 1;
        }
        snx_error_note_game(board.cartridge.title[0] ? board.cartridge.title : name);
        if (board.has_cartridge && board.cartridge.checksum != board.cartridge.checksum_title)
            printf("The ROM header's checksum is 0x%02X and its title block sums to 0x%02X: it runs, as mGBA runs it, "
                   "where the console's BIOS stops\n",
                   board.cartridge.checksum, board.cartridge.checksum_title);
        base = snx_format("%s/%s_code", folder, name);
        save = snx_format("%s/%s.sav", folder, name);
        if (agb_map_init(&map, &board, error, sizeof error)) {
            snx_error_note(SNX_ERROR_INTERNAL, "scarletnx-agb", "%s", error);
            free(image);
            goto board;
        }
        /* a MultiBoot ROM goes where the BIOS receives one, in EWRAM, which is the map's now */
        if (multiboot_rom(path) && agb_board_multiboot(&board, image, length, error, sizeof error)) {
            snx_error_note(SNX_ERROR_BAD_FILE, "scarletnx-agb", "%s: %s", path, error);
            free(image);
            goto map;
        }
        free(image);
        if (!map.mirrored)
            fprintf(stderr,
                    "scarletnx-agb: the host's pages are %zu bytes, past the %u a memory mirror can be a view at: each "
                    "mirror is RAM of its own\n",
                    map.page, AGB_MAP_VIEW_MAX);
        /* the save: the game folder's, else once a .sav beside the ROM that another emulator wrote */
        if (agb_save_size(&board)) {
            int read = save_read(&board, save);
            if (!read) {
                char* beside = save_beside(path);
                if ((read = save_read(&board, beside)) == 1) {
                    printf("Read the save %s, which %s keeps from now on\n", beside, save);
                    board.save.dirty = 1; /* written to the game's folder at the first chance */
                }
                free(beside);
            }
            if (read < 0) {
                char why[256];
                fprintf(stderr, "scarletnx-agb: cannot read the save %s: %s\n", save, snx_os_error(why, sizeof why));
                goto map;
            }
        }
        agb_cpu_init(&cpu, &board, map.base);
        snx_jit_settings("scarletnx-agb", g_settings.perf_map, g_settings.gdb_jit_symbols);
        agb_recomp_init(&recomp, base);
        /* a recompile builds the module from every block the runs reached, the map's (another's that --jit-cache
           names); else the cache is loaded, and made when it is not there. --jit-only loads and makes none: the run
           compiles every block as it reaches it */
        int make = !asked.jit_only && (recompile || agb_recomp_load_cache(&recomp, &board, error, sizeof error));
        if (asked.jit_only && !asked.quiet)
            puts("No code ahead of time (--jit-only): the run-time compiler compiles every block");
        if (make && asked.jit_cache) {
            if (!recompile) { /* what the cache's own map gave before its module was missing */
                agb_recomp_free(&recomp);
                agb_recomp_init(&recomp, base);
            }
            if (agb_recomp_load_map_from(&recomp, &board, asked.jit_cache, error, sizeof error)) {
                fprintf(stderr, "scarletnx-agb: --jit-cache %s: %s\n", asked.jit_cache, error);
                goto done;
            }
        } else if (make && recompile)
            agb_recomp_load_map(&recomp, &board, error, sizeof error);
        if (make) {
            if (!asked.quiet && error[0])
                printf("Recompiling %s: %s\n", path, error);
            else if (!asked.quiet)
                printf("Recompiling %s\n", path);
            /* the queue's and a script's --aot-threads=, --jobs and --chunk, which every driver takes: nothing here to
               give them to */
            if (threads) printf("aot_threads=%s: a ROM's code is one module, compiled on 1 thread\n", threads);
            if (most) printf("aot_threads_most=%s: a ROM's code is one module, compiled on 1 thread\n", most);
            if (jobs >= 0) printf("--jobs %d: a ROM's code is one module, compiled on 1 thread\n", jobs);
            if (asked.chunk) printf("--chunk %d: a ROM's code is one module, compiled as one unit\n", asked.chunk);
            error[0] = 0;
            if (agb_recomp_build(&recomp, &board, error, sizeof error)) {
                fprintf(stderr, "scarletnx-agb: %s\n", error);
                goto done;
            }
            snx_arm_aot_report(&recomp.made, asked.quiet ? NULL : stdout);
            if (!asked.quiet) printf("Built %zu blocks\n", recomp.count);
        }
        /* the game's copy of the runtime and its .ini, so the launcher's Games plays it as any game made */
        {
#ifdef _WIN32
            char* copy = snx_format("%s/%s.exe", folder, name);
#else
            char* copy = snx_format("%s/%s", folder, name);
#endif
            char* runtime = snx_executable(argv[0]);
            int placed = runtime ? snx_place_runtime(runtime, copy, error, sizeof error) : -1;
            if (placed == 1) printf("The game's runtime is %s\n", copy);
            if (placed < 0) fprintf(stderr, "scarletnx-agb: %s\n", runtime ? error : "cannot name this program");
            error[0] = 0;
            /* code=, the header's game code (empty for none, or for a multiboot program), which the launcher's Locate...
               says beside the hash its map names: its printable characters up to the first other, as the launcher reads
               them */
            char code[5] = "";
            for (size_t i = 0; board.has_cartridge && i < 4 && board.cartridge.game_code[i] >= 0x20 &&
                               board.cartridge.game_code[i] < 0x7F;
                 ++i)
                code[i] = board.cartridge.game_code[i];
            placed = snx_ini_record(ini, "source", path) || snx_ini_record(ini, "code", code) ||
                     snx_record_system(folder, name, SNX_SYSTEM_GBA);
            free(runtime);
            free(copy);
            if (placed) goto done; /* the record said why */
        }
        if (recompile) { /* R's: the game made, nothing played */
            status = 0;
            goto done;
        }
        audio = (int16_t*)malloc(2 * sizeof(int16_t) * AGB_APU_RATE);
        if (!audio) goto done;
        /* the window's settings, and a run's with none (state_save, state_load) */
        vpad_set_say(agb_host_say);
        vpad_settings(folder, name, argc, argv);
        snx_menu_window_open(SNX_SYSTEM_GBA, folder, name); /* the game's menu: Back, F2 or a pad's Home */
        if (snx_tracy_console(folder, name, frames >= 0))
            fputs("scarletnx-agb: tracy: no capture this run; it goes on without one\n", stderr);
        if (snx_cli_fullscreen_flag(argc, argv)) g_settings.fullscreen = 1; /* -f's over the settings' */
        if (frames < 0) {
            char* title = snx_format("ScarletNX - %s (GBA)", board.cartridge.title[0] ? board.cartridge.title : name);
            host = agb_host_open(title, ini, g_settings.fullscreen, error, sizeof error);
            free(title);
            if (!host) {
                snx_error_note(SNX_ERROR_GPU_START, "scarletnx-agb", "%s", error);
                goto done;
            }
        }
        printf("ScarletNX - %s (GBA)\n", board.cartridge.title[0] ? board.cartridge.title : name);
        /* the build and the cartridge's game code, which the log summary reads (common/utilities/logscan.c): the code
           names the game where the cartridge's title is 12 letters at most */
        printf("build: %s\n", snx_build_log_line());
        {
            char run[SNX_RUN_LOG_LINE];
            snx_run_log_line(run, (long long)time(NULL));
            printf("%s\n", run);
        }
        if (board.cartridge.game_code[0]) printf("cartridge: %s\n", board.cartridge.game_code);
        press_count = snx_script_parse("scarletnx-agb", script, SCRIPT_KEYS, &presses);
        int told_swi = 0; /* the last BIOS function the BIOS does not have that the run said, to say each once */
        uint32_t told_swi_number = 0;
        for (long frame = 0; frames < 0 || frame < frames; ++frame) {
            uint32_t written = 0;
            uint16_t keys = 0;
            if (host && !agb_host_poll(host, &keys)) break;
            if (host && agb_host_held(host, board.ppu.framebuffer)) { /* paused: the board stopped */
                states_step(host, &board, &cpu, folder, name, (double)frame * FRAME_MS);
                --frame;
                continue;
            }
            keys |= (uint16_t)snx_script_held(presses, press_count, (double)frame * FRAME_MS, (uint32_t)press_len);
            agb_board_keys(&board, keys);
            /* a cartridge's clock keeps the host's local time, as the console's keeps its own on the cartridge's battery */
            board.gpio.clock = plat_unix_time() + plat_tz_offset() - AGB_RTC_EPOCH;
            if (agb_cpu_run(&board, &cpu, &recomp, AGB_SCANLINE_CYCLES * AGB_FRAME_LINES, audio, AGB_APU_RATE, &written,
                            error, sizeof error)) {
                snx_error_note(SNX_ERROR_NOT_YET, "scarletnx-agb", "%s", error);
                goto done;
            }
            if (cpu.unknown_swi_count && (!told_swi || cpu.unknown_swi != told_swi_number)) {
                printf(
                    "The game called BIOS function 0x%02X at 0x%08X, which the BIOS does not have: it returned at once, "
                    "as mGBA's HLE BIOS answers it\n",
                    cpu.unknown_swi, cpu.unknown_swi_at);
                told_swi = 1;
                told_swi_number = cpu.unknown_swi;
            }
            if (host) agb_host_frame(host, board.ppu.framebuffer, audio, written);
            if (host)
                agb_host_rumble(host, (float)agb_gpio_motor_take(&board) / (AGB_SCANLINE_CYCLES * AGB_FRAME_LINES));
            states_step(host, &board, &cpu, folder, name, (double)frame * FRAME_MS);
            if (board.mobile) agb_mobile_loop(board.mobile); /* each frame: well within libmobile's 100 ms */
            if (board.save.dirty && written_at < 0) written_at = frame;
            if (written_at >= 0 && frame - written_at >= SAVE_QUIET_FRAMES && board.save.dirty &&
                agb_save_size(&board)) {
                save_write(&board, save);
                written_at = -1;
            }
        }
        if (shot && write_shot(shot, board.ppu.framebuffer)) fprintf(stderr, "scarletnx-agb: cannot write %s\n", shot);
        if (registers) {
            for (int i = 0; i < 16; ++i) printf("r%d=%08X ", i, cpu.arm.r[i]);
            printf("cpsr=%08X\n", cpu.arm.cpsr);
        }
        status = 0;
        played = 1;
    done:
        agb_host_close(host);
        if (board.save.dirty && agb_save_size(&board) && save_write(&board, save)) status = 1;
        error[0] = 0;
        if (recomp.compiled)
            printf("%zu blocks compiled at run time were added to the hints, which a recompile (-r) starts from\n",
                   recomp.compiled);
        if (agb_recomp_save(&recomp, &board, error, sizeof error))
            fprintf(stderr, "scarletnx-agb: cannot save the recompiled ROM: %s\n", error);
        snx_tracy_shutdown();                 /* a capture's lines before the last */
        if (played && !status) puts("Exit."); /* a run that ended well says so last, as every driver's */
        free(audio);
        free(presses);
        agb_recomp_free(&recomp);
    map:
        agb_map_destroy(&map, &board);
    board:
        agb_board_destroy(&board);
        free(save);
        free(base);
        free(ini);
        free(rom);
        free(folder);
        free(name);
        return status;
    }
}
