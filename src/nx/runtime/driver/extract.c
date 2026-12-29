/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* Switch container extraction with hactool in this process (container.h): each NCA read where it lies in the XCI or
   NSP, the ExeFS and RomFS written straight into the output. Nothing hactool prints reaches the console but its last
   error, keys left out */
#include "nx/runtime/driver/extract.h"
#include "nx/runtime/driver/container.h"
#include "nx/runtime/driver/nup.h"
#include "nx/loader/loader.h"
#include "common/utilities/common.h"
#include "common/utilities/game_ini.h"
#include "common/platform/file.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *base, *update, *name, *out, *keys, *title_keys;
    int icon;       /* --icon: the game's icon alone */
    int exefs_only; /* --exefs-only: the ExeFS (and control.nacp, icon.jpg), no RomFS */
    int program; /* --program: the program of the application extracted, 0 its own */
} ExtractOptions;

typedef struct {
    char *base, *update, *out;
    char *exefs, *romfs;
    int made_out;
    SnxDump dump;
    /* the progress row: what the extraction will have written, and when it was said last */
    SnxU64 total, written;
    double said_at;
    int said;
    unsigned long restarts; /* reads of a solid NCZ behind where its stream got to, each decoding it again */
} ExtractState;

static void extract_help(void) {
    puts("Usage: scarletnx -x BASE.xci|BASE.nsp|BASE.xcz|BASE.nsz|BASE.dxci|BASE.dnsp|BASE.nup|FOLDER [options]\n"
         "  FOLDER, an extracted game (exefs/, romfs/), is copied into --out as it is\n"
         "  --update FILE       Apply a same-title update during extraction, or add a DLC's RomFS image\n"
         "  --name NAME         Output name (default: base dump stem)\n"
         "  --out DIR           Output folder (default: work/NAME of the data folder)\n"
         "  --keys FILE         prod.keys (default: the data folder's, then ~/.switch)\n"
         "  --title-keys FILE   title.keys (same discovery order; optional)\n"
         "  --program N         Program N of an application of several (default: 0, the application's own)\n"
         "  --exefs-only        The ExeFS alone, no RomFS: the game's modules, for tools that read them\n"
         "                      (tools/export_census.py), seconds for a game whose RomFS is gigabytes\n"
         "  --icon              The dump's icon, icon.jpg, and what it is, title.ini, into --out DIR (what Games\n"
         "                      shows and groups the dumps by), nothing extracted; a DLC has no icon\n"
         "  --help              Show this help");
    puts("The data folder: --data, else a portable copy's or the user's (scarletnx --help).");
#ifdef SNX_XDG
    puts("The user's data folder keeps work/ in its cache folder, $XDG_CACHE_HOME/scarletnx (~/.cache/scarletnx).");
#endif
    puts("Decrypted content needs no keys. Refuses output containing exefs. A DLC's dump given alone is extracted as\n"
         "its RomFS image, system/archives/<its title ID>.romfs, where the game's aoc:u finds it.");
}

static char* text_copy(const char* text, size_t size) {
    char* copy;
    if (size == SIZE_MAX) return NULL;
    copy = (char*)malloc(size + 1);
    if (copy) {
        memcpy(copy, text, size);
        copy[size] = 0;
    }
    return copy;
}

static int option_is(const char* arg, const char* name) {
    size_t size;
    size = strlen(name);
    return !strncmp(arg, name, size) && (!arg[size] || arg[size] == '=');
}

static int parse_options(int argc, char** argv, ExtractOptions* options) {
    int i, positional;
    const char **slot, *value, *option, *program = NULL;
    memset(options, 0, sizeof *options);
    positional = 0;
    for (i = 0; i < argc; i++) {
        if (!positional && (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))) {
            extract_help();
            return 2;
        }
        if (!positional && !strcmp(argv[i], "--")) {
            positional = 1;
            continue;
        }
        if (!positional && !strcmp(argv[i], "--icon")) {
            options->icon = 1;
            continue;
        }
        if (!positional && !strcmp(argv[i], "--exefs-only")) {
            options->exefs_only = 1;
            continue;
        }
        if (positional || argv[i][0] != '-' || !argv[i][1]) {
            if (options->base) return snx_error("-x takes one base dump, and %s is a second", argv[i]);
            options->base = argv[i];
            continue;
        }
        slot = NULL;
        if (option_is(argv[i], "--update"))
            slot = &options->update;
        else if (option_is(argv[i], "--name"))
            slot = &options->name;
        else if (option_is(argv[i], "--out"))
            slot = &options->out;
        else if (option_is(argv[i], "--keys"))
            slot = &options->keys;
        else if (option_is(argv[i], "--title-keys"))
            slot = &options->title_keys;
        else if (option_is(argv[i], "--program"))
            slot = &program;
        if (!slot) return snx_error("unknown option: %s (scarletnx -x -h lists them)", argv[i]);
        option = argv[i];
        value = strchr(argv[i], '=');
        if (value)
            value++;
        else {
            if (i + 1 == argc || !strncmp(argv[i + 1], "--", 2)) return snx_error("%s requires a value", argv[i]);
            value = argv[++i];
        }
        if (!value[0]) return snx_error("%s has an empty value", option);
        *slot = value;
    }
    if (!options->base) {
        extract_help();
        return 1;
    }
    if (program) {
        char* end;
        long n = strtol(program, &end, 10);
        if (*end || n < 0 || n >= SNX_PROGRAMS_MAX)
            return snx_error("--program %s: not a whole number from 0 to %d, an application's program index", program,
                             SNX_PROGRAMS_MAX - 1);
        options->program = (int)n;
    }
    return 0;
}

static char* dump_name(const char* path) {
    const char *base = snx_path_leaf(path), *dot = strrchr(base, '.');
    if (!dot || dot == base) dot = base + strlen(base);
    return text_copy(base, (size_t)(dot - base));
}

static int prepare_paths(ExtractState* state, const ExtractOptions* options, const SnxPaths* paths) {
    char *name, *work, *target, why[256];
    int made_out, xci, nup;
    state->base = snx_absolute(options->base);
    if (options->update) state->update = snx_absolute(options->update);
    if (!state->base || (options->update && !state->update))
        return snx_error("cannot resolve %s", state->base ? options->update : options->base);
    if (!snx_is_file(state->base) || (state->update && !snx_is_file(state->update)))
        return snx_error("%s is not a file", snx_is_file(state->base) ? state->update : state->base);
    nup = snx_is_nup(state->base);
    if (nup && (state->update || options->program))
        return snx_error("%s is a NUP package, extracted with the update it holds: --update and --program take an XCI "
                         "or an NSP", state->base);
    if (!nup && (snx_container_kind(state->base, &xci) || (state->update && snx_container_kind(state->update, &xci))))
        return 1;
    name = options->name ? text_copy(options->name, strlen(options->name)) : dump_name(state->base);
    if (!name) return snx_error("out of memory resolving extraction output");
    if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..") || strpbrk(name, "/\\:")) {
        snx_error("--name %s: one file name, not a path", name);
        free(name);
        return 1;
    }
    /* only when --out names none: play_dump names one, and has said where an older build's extractions are */
    work = options->out ? NULL : snx_work_dir(paths->repo);
    target = work ? snx_path_join(work, name) : NULL;
    free(work);
    free(name);
    if (!options->out && !target) return snx_error("out of memory resolving extraction output");
    state->out = snx_absolute(options->out ? options->out : target);
    if (!state->out) {
        int r = snx_error("cannot resolve %s", options->out ? options->out : target);
        free(target);
        return r;
    }
    free(target);
    state->exefs = snx_path_join(state->out, "exefs");
    state->romfs = options->exefs_only ? NULL : snx_path_join(state->out, "romfs");
    if (!state->exefs || (!state->romfs && !options->exefs_only))
        return snx_error("out of memory resolving extraction output");
    if (snx_is_file(state->exefs) || snx_is_dir(state->exefs) || snx_is_link(state->exefs))
        return snx_error("output already contains exefs: %s", state->out);
    if (snx_is_file(state->out)) return snx_error("%s is a file, not a folder", state->out);
    made_out = !snx_is_dir(state->out);
    if (snx_mkdirs(state->out)) return snx_error("cannot create %s: %s", state->out, snx_os_error(why, sizeof why));
    state->made_out = made_out;
    return 0;
}

/* "  extracted 1229 of 4096 MB (30%)", ending in a carriage return while hactool writes: a terminal and the launcher's
   console write the next over it, the last one ends the row */
static void progress_say(ExtractState* state, int last) {
    SnxU64 done = state->written > state->total ? state->total : state->written;
    printf("  extracted %lu of %lu MB (%d%%)%s", (unsigned long)(done >> 20), (unsigned long)(state->total >> 20),
           state->total ? (int)(done * 100 / state->total) : 100, last ? "\n" : "\r");
    fflush(stdout);
    state->said = 1;
}

/* once a second at most: hactool writes in pieces of a few megabytes */
static void progress_tick(uint64_t written, void* data) {
    ExtractState* state = (ExtractState*)data;
    double now = snx_seconds();
    state->written = written;
    if (now - state->said_at < 1.0) return;
    state->said_at = now;
    progress_say(state, 0);
}

/* a read of a solid NCZ (an NSZ's) behind where its stream got to, which decodes it again from its start: counted, for
   the line after the extraction */
static void restart_count(const char* line, void* data) {
    (void)line;
    ((ExtractState*)data)->restarts++;
}

/* the files and folders under path and their bytes, added to the counts */
static void tree_count(const char* path, unsigned long* files, unsigned long* folders, SnxU64* bytes) {
    char** names = NULL;
    size_t count = 0, i;
    if (snx_list_dir(path, &names, &count)) return;
    for (i = 0; i < count; i++) {
        char* entry = snx_path_join(path, names[i]);
        if (entry && snx_is_dir(entry)) {
            ++*folders;
            tree_count(entry, files, folders, bytes);
        } else if (entry) {
            ++*files;
            *bytes += snx_file_size(entry);
        }
        free(entry);
    }
    snx_free_strings(names, count);
}
/* what the extraction wrote: the ExeFS's modules by name, the RomFS's files, folders and size */
static void say_extracted(ExtractState* state) {
    char** names = NULL;
    size_t count = 0, i;
    unsigned long files = 0, folders = 0;
    SnxU64 bytes = 0;
    char size[32];
    if (!snx_list_dir(state->exefs, &names, &count)) {
        tree_count(state->exefs, &files, &folders, &bytes);
        snx_size_text(bytes, size, sizeof size);
        printf("  ExeFS: %lu file%s, %s:", files, files == 1 ? "" : "s", size);
        for (i = 0; i < count; i++) printf("%s %s", i ? "," : "", names[i]);
        puts("");
        snx_free_strings(names, count);
    }
    files = folders = 0;
    bytes = 0;
    if (state->romfs && snx_is_dir(state->romfs)) {
        tree_count(state->romfs, &files, &folders, &bytes);
        snx_size_text(bytes, size, sizeof size);
        printf("  RomFS: %lu file%s in %lu folder%s, %s\n", files, files == 1 ? "" : "s", folders + 1,
               folders ? "s" : "", size);
    } else
        puts("  RomFS: none");
    if (state->restarts) /* what reading a solid NCZ cost */
        printf("  The NCZ, one zstd stream, was decoded again from its start %lu time%s, for reads behind where it had "
               "got to\n",
               state->restarts, state->restarts == 1 ? "" : "s");
    fflush(stdout);
}

/* the game's control.nacp beside exefs/, where the loader reads the game's name from, out of the Control NCA's RomFS.
   A game without one, or one that cannot be read, keeps the name of its file, a line saying why */
static void control_nacp(ExtractState* state) {
    char* to = snx_path_join(state->out, "control.nacp");
    const char* why = NULL;
    size_t size = 0;
    unsigned char* nacp = to ? snx_dump_nacp(&state->dump, &size, &why) : NULL;
    char name[0x200], version[0x20], title[17], reason[256];
    if (!to)
        why = "out of memory";
    else if (nacp && snx_write_file(to, nacp, size))
        why = "its control.nacp could not be written beside exefs/";
    if (why) printf("The game keeps the name of its file: %s\n", why);
    if (nacp && !snx_nacp_name_why(nacp, size, name, sizeof name, reason, sizeof reason))
        printf("The game keeps the name of its file: its control.nacp gives it none, %s\n", reason);
    else if (nacp) { /* what it is, from its own control data */
        snx_title_text(state->dump.program.title_id, title);
        printf("  The game: %s", name);
        if (snx_nacp_version(nacp, size, version, sizeof version)) printf(", version %s", version);
        printf(" (%s%s)\n", title, state->dump.control.found && state->dump.control.container == state->dump.update
                                        ? ", its name and version from the update"
                                        : "");
    }
    fflush(stdout);
    free(nacp);
    free(to);
}

/* the game's icon beside control.nacp, icon.jpg, which Games shows on its row: the Control NCA's, a JPEG. A game
   without one shows none there, a line saying why */
static void control_icon(ExtractState* state) {
    char* to = snx_path_join(state->out, "icon.jpg");
    const char* why = NULL;
    size_t size = 0;
    unsigned char* icon = to ? snx_dump_icon(&state->dump, &size, &why) : NULL;
    if (!to)
        why = "out of memory";
    else if (icon && snx_write_file(to, icon, size))
        why = "its icon.jpg could not be written beside exefs/";
    if (why) printf("Games shows no icon for the game: %s\n", why);
    fflush(stdout);
    free(icon);
    free(to);
}
/* A DLC's RomFS image as aoc:u and OpenDataStorageByDataId find it, <out>/system/archives/<its title ID>.romfs:
   written beside it, then moved over it */
static int extract_aoc(ExtractState* state) {
    const SnxNcaRef* aoc = &state->dump.aoc;
    char text[17], *folder = snx_path_join(state->out, "system/archives"), *name, *path = NULL, *tmp = NULL;
    unsigned char* chunk = (unsigned char*)malloc(1 << 22);
    SnxHacFs* fs = NULL;
    SnxU64 size, at;
    size_t n;
    FILE* file = NULL;
    int failed = !folder || !chunk;
    snx_title_text(aoc->title_id, text);
    name = snx_format("%s.romfs", text);
    if (!failed) {
        path = snx_path_join(folder, name);
        tmp = snx_format("%s.tmp", path);
    }
    printf("Extracting the DLC %s\n", text);
    fflush(stdout);
    if (!failed && snx_nca_keys(&state->dump, aoc, "The DLC's Data NCA")) failed = 1;
    if (failed || snx_mkdirs(folder) || !(fs = snx_dump_aoc_fs(&state->dump))) {
        failed = 1;
        goto done;
    }
    size = snx_hac_fs_romfs_size(fs);
    if (!size) {
        failed = snx_error("the DLC's Data NCA has no RomFS");
        goto done;
    }
    state->total = size;
    state->said_at = snx_seconds();
    file = snx_fopen(tmp, "wb");
    failed = !file;
    for (at = 0; !failed && at < size; at += n) {
        n = size - at < (SnxU64)(1 << 22) ? (size_t)(size - at) : (size_t)1 << 22;
        failed = snx_hac_fs_read_romfs(fs, at, chunk, n) || fwrite(chunk, 1, n, file) != n;
        if (!failed) progress_tick(at + n, state);
    }
    if (file && fclose(file)) failed = 1;
    if (state->said) progress_say(state, 1);
    if (failed || plat_replace_file(tmp, path)) {
        failed = snx_error("cannot write the DLC's RomFS image %s", path);
        if (snx_is_file(tmp)) snx_remove_tree(tmp);
    } else {
        char said[32];
        snx_size_text(size, said, sizeof said);
        printf("  its RomFS image, %s, as system/archives/%s\n", said, name);
    }
done:
    snx_hac_fs_free(fs);
    free(chunk);
    free(folder);
    free(name);
    free(path);
    free(tmp);
    return failed;
}

static int extract_files(ExtractState* state, const ExtractOptions* options, const SnxPaths* paths) {
    const SnxNcaRef *program = &state->dump.program, *patch = &state->dump.patch;
    char* main_path;
    SnxU64 title, game;
    int failed;
    /* a game, an add-on over it, or a dump of a DLC alone */
    if (state->update || options->program ? snx_dump_open(&state->dump, state->base, state->update, options->program,
                                                          options->keys, options->title_keys, paths->repo, 1)
                                          : snx_dump_title(&state->dump, state->base, options->keys,
                                                           options->title_keys, paths->repo, 1, &title, &game, NULL))
        return 1;
    if (!program->found && patch->found)
        return snx_error("%s is an update, which goes over its game: give the game's dump, with this one as --update",
                         state->base);
    /* --exefs-only: a DLC has no ExeFS, and its RomFS image is the RomFS left out */
    if (!program->found && options->exefs_only) return snx_error("%s is a DLC, which has no ExeFS", state->base);
    if (!program->found) return extract_aoc(state);
    if (state->dump.aoc.found && !options->exefs_only && extract_aoc(state)) return 1;
    /* the keys each NCA picked needs, said before anything is written */
    if (snx_nca_keys(&state->dump, program, "The game's Program NCA") ||
        (patch->found && snx_nca_keys(&state->dump, patch, "The update's Program NCA")))
        return 1;
    /* the base's program NCA: its RomFS is most of it, and an update's RomFS is about as big */
    state->total = program->size;
    state->written = 0;
    state->said = 0;
    state->said_at = snx_seconds(); /* a quick one says nothing */
    snx_hac_progress(progress_tick, state);
    state->restarts = 0;
    snx_hac_on_restart(restart_count, state);
    if (options->program)
        printf("Extracting program %d of the base%s\n", options->program,
               patch->found ? ", with the update's patch of it applied" : "");
    else
        puts(patch->found ? "Extracting the base with the update applied" : "Extracting the base game");
    fflush(stdout);
    { /* what is used, under the step's line */
        char size[32], other[32], title[17];
        snx_size_text(program->size, size, sizeof size);
        printf("  using the game's Program NCA (%s)", size);
        if (patch->found) {
            snx_size_text(patch->size, other, sizeof other);
            snx_title_text(patch->title_id, title);
            printf(", with %s %s (%s) over it", patch->container == state->dump.base ? "the update bundled with it"
                                                                                     : "the update",
                   title, other);
        }
        puts(state->dump.control.found ? "" : ", and no Control NCA");
    }
    failed = patch->found ? snx_hac_extract(state->dump.hac, patch->container, patch->entry, program->container,
                                            program->entry, state->exefs, state->romfs)
                          : snx_hac_extract(state->dump.hac, program->container, program->entry, -1, 0, state->exefs,
                                            state->romfs);
    snx_hac_progress(NULL, NULL);
    snx_hac_on_restart(NULL, NULL);
    if (state->said) progress_say(state, 1);
    if (failed) return snx_hac_error("the Program NCA cannot be extracted");
    main_path = snx_path_join(state->exefs, "main");
    if (!main_path) return snx_error("out of memory checking the extraction");
    failed = !snx_is_file(main_path);
    free(main_path);
    if (failed) return snx_hac_error("the exefs has no main: the update may not be this game's");
    say_extracted(state);
    control_nacp(state);
    control_icon(state);
    return 0;
}

static int cleanup(ExtractState* state, int result) {
    if (result && state->made_out && state->out && snx_remove_tree(state->out))
        snx_error("cannot remove the unfinished extraction %s", state->out);
    if (!result && state->out) printf("Done: %s\n", state->out);
    snx_dump_close(&state->dump);
    free(state->base);
    free(state->update);
    free(state->out);
    free(state->exefs);
    free(state->romfs);
    memset(state, 0, sizeof *state);
    return result;
}

/* hactool exits on a dump it cannot read: what it said, and the incomplete output removed first */
static void hactool_exit(void* data) {
    ExtractState* state = (ExtractState*)data;
    if (state->said) puts("");
    snx_hac_error("hactool stopped on the dump");
    cleanup(state, 1);
}

/* src's files copied into dst, made, the progress row said as they go. Each file is read and written byte by byte, with
   no link or rename between them, so the two may be on different disks; a link in src is followed */
static int copy_counted(const char* src, const char* dst, ExtractState* state) {
    char** names = NULL;
    size_t count = 0, i;
    int rc = 0;
    if (snx_mkdirs(dst)) return snx_error("cannot create %s", dst);
    if (snx_list_dir(src, &names, &count)) return snx_error("cannot list %s", src);
    for (i = 0; !rc && i < count; i++) {
        char *from = snx_path_join(src, names[i]), *to = snx_path_join(dst, names[i]);
        if (!from || !to)
            rc = snx_error("cannot resolve %s in %s", names[i], src);
        else if (snx_is_dir(from))
            rc = copy_counted(from, to, state);
        else if (snx_copy_file(from, to))
            rc = snx_error("cannot copy %s to %s", from, to);
        else
            progress_tick(state->written + snx_file_size(from), state);
        free(from);
        free(to);
    }
    snx_free_strings(names, count);
    return rc;
}
/* -x of an extracted game (snx_extracted_game): its exefs/, romfs/, control.nacp and icon.jpg copied into --out,
   where an extraction puts them, which Extract dump and Extract to tmpfs ask of a game read from its folder. 0, or
   nonzero with a line saying why */
static int copy_extracted(const ExtractOptions* options) {
    static const char *const parts[] = {"exefs", "romfs"}, *const files[] = {"control.nacp", "icon.jpg"};
    ExtractState state;
    unsigned long count = 0, folders = 0;
    char *from = NULL, *to = NULL;
    int i, rc = 0;
    if (options->update || options->program || options->name || options->icon)
        return snx_error("%s is an extracted game, copied as it is: --update, --program, --name and --icon take a dump",
                         options->base);
    if (!options->out) return snx_error("-x of the extracted game %s needs --out DIR to copy it into", options->base);
    if (snx_path_within(options->out, options->base) || snx_path_within(options->base, options->out))
        return snx_error("--out %s and the extracted game %s are one inside the other", options->out, options->base);
    memset(&state, 0, sizeof state);
    for (i = 0; i < 2; i++)
        if ((from = snx_extracted_part(options->base, i)) != NULL) {
            tree_count(from, &count, &folders, &state.total);
            free(from);
        }
    printf("Copying %s (%lu MB) into %s\n", options->base, (unsigned long)(state.total >> 20), options->out);
    state.said_at = snx_seconds();
    for (i = 0; !rc && i < (options->exefs_only ? 1 : 2); i++) {
        from = snx_extracted_part(options->base, i);
        to = snx_path_join(options->out, parts[i]);
        if (!from) /* no RomFS: a game that has none */
            rc = !i ? snx_error("%s has no exefs/ to copy", options->base) : 0;
        else if (!to || (snx_path_exists(to) && snx_remove_tree(to)))
            rc = snx_error("cannot replace %s/%s", options->out, parts[i]);
        else
            rc = copy_counted(from, to, &state);
        free(from);
        free(to);
    }
    for (i = 0; !rc && i < 2; i++) {
        from = snx_path_join(options->base, files[i]);
        to = snx_path_join(options->out, files[i]);
        if (from && snx_is_file(from) && (!to || snx_copy_file(from, to)))
            rc = snx_error("cannot copy %s to %s", from, to ? to : options->out);
        free(from);
        free(to);
    }
    if (!rc) progress_say(&state, 1);
    return rc;
}
static int dump_icon(const char* dump, const SnxPaths* paths, const char* out, int titled);
int snx_extract(int argc, char** argv, const SnxPaths* paths) {
    ExtractOptions options;
    ExtractState state;
    SnxPaths effective_paths;
    int result;
    result = parse_options(argc, argv, &options);
    if (result) return result == 2 ? 0 : 1;
    if (snx_extracted_game(options.base)) return copy_extracted(&options) ? 1 : 0;
    if (!paths || !paths->repo) return snx_error("-x needs the data folder (--repo)");
    if (!options.keys) options.keys = paths->keys;
    if (!options.title_keys) options.title_keys = paths->title_keys;
    if (options.icon) { /* nothing else read or written */
        if (!options.out) return snx_error("--icon writes icon.jpg into --out DIR, and none is given");
        if (snx_mkdirs(options.out)) return snx_error("cannot create %s for the icon", options.out);
        effective_paths = *paths;
        effective_paths.keys = options.keys;
        effective_paths.title_keys = options.title_keys;
        return dump_icon(options.base, &effective_paths, options.out, 1) ? 1 : 0;
    }
    memset(&state, 0, sizeof state);
    result = prepare_paths(&state, &options, paths);
    if (!result && snx_is_nup(state.base)) {
        result = snx_nup_extract(state.base, state.out, options.exefs_only);
        if (!result) say_extracted(&state);
    } else if (!result) {
        snx_hac_on_exit(hactool_exit, &state);
        result = extract_files(&state, &options, paths);
        snx_hac_on_exit(NULL, NULL);
    }
    return cleanup(&state, result);
}
/* an NRO's icon, from its assets, into to: 0, else said why */
static int nro_icon(const char* nro, const char* to) {
    unsigned char* jpeg;
    size_t size;
    char error[512];
    int none = snx_nro_icon(nro, &jpeg, &size, error, sizeof error), result = 1;
    if (none < 0)
        snx_error("Games shows no icon for %s: %s", nro, error);
    else if (none)
        snx_error("Games shows no icon for %s: its assets hold none", nro);
    else if (snx_write_file(to, jpeg, size))
        snx_error("Games shows no icon for %s: %s cannot be written", nro, to);
    else
        result = 0;
    free(jpeg);
    return result;
}
/* title.ini in out, from what a dump or a NUP package says it is; nacp NULL without a control.nacp, numbered display
   the package's own, taken when the control.nacp gives none. 0, else said why */
static int title_ini(SnxU64 title, SnxU64 game, SnxU64 version, const unsigned char* nacp, size_t size,
                     const char* shown, const char* out) {
    char own[17] = {0}, of[17] = {0}, name[0x200] = {0}, display[0x20] = {0}, numbered[24] = {0}, *path, *text;
    size_t i;
    int failed;
    if (nacp && !snx_nacp_name(nacp, size, name, sizeof name)) name[0] = 0;
    if (nacp && !snx_nacp_version(nacp, size, display, sizeof display)) display[0] = 0;
    if (!display[0] && shown) snprintf(display, sizeof display, "%s", shown);
    for (i = 0; name[i]; ++i) /* one line each */
        if (name[i] == '\r' || name[i] == '\n') name[i] = ' ';
    for (i = 0; display[i]; ++i)
        if (display[i] == '\r' || display[i] == '\n') display[i] = ' ';
    snx_title_text(title, own);
    snx_title_text(game, of);
    if (version != SNX_NO_VERSION) snprintf(numbered, sizeof numbered, "%llu", (unsigned long long)version);
    path = snx_path_join(out, "title.ini");
    text = snx_format("; what this dump is, as scarletnx -x --icon read it from its content meta and control.nacp\n"
                      "title=%s\ngame=%s\nversion=%s\nname=%s\ndisplay_version=%s\n",
                      own, of, numbered, name, display);
    failed = !path || !text || snx_write_file(path, text, strlen(text));
    if (failed) snx_error("%s cannot be written: the launcher lists the dump as a dump", path ? path : out);
    free(text);
    free(path);
    return failed;
}
/* own: its title ID, its game's (its own for a game's dump), its content meta's version, and the name and version its
   control.nacp gives (a DLC has none). 0, else said why */
static int title_write(SnxDump* dump, SnxU64 title, SnxU64 game, SnxU64 version, const char* out) {
    const char* why = NULL;
    size_t size = 0;
    unsigned char* nacp = dump->control.found ? snx_dump_nacp(dump, &size, &why) : NULL;
    int failed = title_ini(title, game, version, nacp, size, NULL, out);
    free(nacp);
    return failed;
}
/* a NUP package's icon into to, and with titled its title.ini into out: 0, else said why */
static int nup_icon(const char* path, const char* out, const char* to, int titled) {
    SnxNupInfo info;
    int result = snx_nup_info(path, &info);
    if (!result && titled)
        result = title_ini(info.title, info.title, info.version, info.nacp, info.nacp_size, info.display, out);
    if (!result && !info.icon)
        result = snx_error("Games shows no icon for %s: the package holds none", path);
    else if (!result && snx_write_file(to, info.icon, info.icon_size))
        result = snx_error("Games shows no icon for %s: %s cannot be written", path, to);
    snx_nup_info_free(&info);
    return result;
}
/* dump's icon into out/icon.jpg, and with titled what it is into out/title.ini first (title_write): a DLC's alone has
   no icon, which is no failure then. 0, else nonzero, said why */
static int dump_icon(const char* dump, const SnxPaths* paths, const char* out, int titled) {
    ExtractState state;
    SnxU64 title, game, version;
    unsigned char* icon = NULL;
    const char* why = NULL;
    char* to = snx_path_join(out, "icon.jpg");
    size_t size = 0;
    int result, dlc = 0;
    if (snx_ends_with_nocase(dump, ".nro")) { /* no extraction: its assets after its code */
        result = to ? nro_icon(dump, to) : snx_error("cannot resolve %s", dump);
        free(to);
        return result;
    }
    if (snx_is_nup(dump)) {
        result = to ? nup_icon(dump, out, to, titled) : snx_error("cannot resolve %s", dump);
        free(to);
        return result;
    }
    memset(&state, 0, sizeof state);
    state.base = snx_absolute(dump);
    if (!state.base || !to)
        result = snx_error("cannot resolve %s", dump);
    else if (!snx_is_file(state.base))
        result = snx_error("%s is not a file", state.base);
    else {
        snx_hac_on_exit(hactool_exit, &state);
        result = snx_dump_title(&state.dump, state.base, paths->keys, paths->title_keys, paths->repo, 0, &title, &game,
                                &version);
        if (!result && titled) result = title_write(&state.dump, title, game, version, out);
        dlc = !result && snx_addon_kind(game, title) == SNX_ADDON_DLC;
        if (!result && !(titled && dlc)) icon = snx_dump_icon(&state.dump, &size, &why);
        snx_hac_on_exit(NULL, NULL);
        if (!result && titled && dlc) {
            char own[17], of[17];
            snx_title_text(title, own);
            snx_title_text(game, of);
            printf("%s is the DLC %s of the game %s: it has no icon of its own\n", state.base, own, of);
        } else if (!result && !icon)
            result = snx_error("Games shows no icon for %s: %s", state.base, why);
        else if (!result && snx_write_file(to, icon, size))
            result = snx_error("Games shows no icon for %s: %s cannot be written", state.base, to);
    }
    free(icon);
    free(to);
    return cleanup(&state, result);
}
int snx_extract_icon(const char* dump, const SnxPaths* paths, const char* out) {
    return dump_icon(dump, paths, out, 0);
}
int snx_extract_title(const char* dump, const SnxPaths* paths, SnxU64* title, SnxU64* game, SnxU64* version,
                      int* programs) {
    ExtractState state;
    int result;
    if (snx_is_nup(dump)) {
        SnxNupInfo info;
        if (snx_nup_info(dump, &info)) return 1;
        *title = *game = info.title;
        if (version) *version = info.version;
        if (programs) *programs = 1;
        snx_nup_info_free(&info);
        return 0;
    }
    memset(&state, 0, sizeof state);
    state.base = snx_absolute(dump);
    if (!state.base)
        result = snx_error("cannot resolve %s", dump);
    else if (!snx_is_file(state.base))
        result = snx_error("%s is not a file", state.base);
    else {
        snx_hac_on_exit(hactool_exit, &state);
        result = snx_dump_title(&state.dump, state.base, paths->keys, paths->title_keys, paths->repo, 0, title,
                                game, version);
        if (programs) *programs = state.dump.programs;
        snx_hac_on_exit(NULL, NULL);
    }
    return cleanup(&state, result);
}
