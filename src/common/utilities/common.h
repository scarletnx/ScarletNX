/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#ifndef SNX_TOOL_COMMON_H
#define SNX_TOOL_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ISO C; fixed-width types come from <stdint.h>. */
typedef uint32_t SnxU32;
typedef uint64_t SnxU64;
typedef struct {
    const char* repo; /* the data folder: games/, work/, the keys */
    const char* build;
    const char* executable;
    const char* source; /* the checkout the build came from (snx_checkout), to build tools in; NULL without one */
    const char* keys; /* optional prod.keys path supplied with --keys */
    const char* title_keys; /* optional title.keys path supplied with --title-keys */
} SnxPaths;

void* snx_alloc(size_t size);
void* snx_realloc(void* ptr, size_t size);
char* snx_strdup(const char* s);
char* snx_format(const char* fmt, ...);
/* fmt's text appended to out (size bytes) at at, the length of what out holds; returns the new length. A text past
   the buffer's end is cut there, the line then ending in "...", and later calls add nothing: a line built piece by
   piece never writes past out, as at += snprintf(out + at, size - at, ...) does once at passes size */
int snx_appendf(char* out, size_t size, int at, const char* fmt, ...);
/* 1 when text ends with ending, ASCII letters of either case alike (a file's extension) */
int snx_ends_with_nocase(const char* text, const char* ending);
/* a path's / turned into \ on Windows, the separator its system shows (C:\Users\...); nothing elsewhere */
void snx_path_native(char* path);
/* the room of a path made in a caller's buffer: Linux's PATH_MAX, past what Windows takes without its long paths */
#define SNX_PATH_SIZE 4096
/* fmt's path into out, of size bytes, its separators the system's (snx_path_native). 0; -1 when it does not fit,
   said with snx_error, out empty */
int snx_path_format(char* out, size_t size, const char* fmt, ...);
/* a screenshot's file in prefix's captures/ (prefix a folder's path ending with its separator, as the runtime's g_exedir
   does), the folder made where it is missing: <prefix>captures/screenshot_YYYYMMDD_HHMMSS by the local time, without
   its extension, into out (size bytes) */
void snx_capture_path(char* out, size_t size, const char* prefix);
/* says a line of error, "scarletnx: " and the line on stderr, or to the sink given to snx_error_sink. Returns 1 */
int snx_error(const char* fmt, ...);
/* an option given by the name an older version had, old (a literal), said once a run with its name now */
void snx_option_renamed(const char* old, const char* now);
/* where snx_error's lines go from now on instead of stderr (the runtime's log, which a game's process on Android has
   no other way to keep them in), NULL for stderr again. Set before the threads that say errors start */
void snx_error_sink(void (*sink)(const char* line));
/* the system's reason for the file or folder call that just failed, into out: strerror(errno), or on Windows the
   text of GetLastError, which its calls set instead of errno (snx_windows_reason) */
char* snx_os_error(char* out, size_t size);
/* the reason Windows gives for an error code, the n UTF-16 units of text (FormatMessageW's, in the system's language),
   into out as UTF-8 without the line break and full stop it ends in, the code after it: "<text> (Windows error
   <code>)", or "Windows error <code>" for no text. A unit that is no character is U+FFFD; a short out keeps whole
   characters of the text, and the code after them only whole */
char* snx_windows_reason(const uint16_t* text, size_t n, unsigned long code, char* out, size_t size);
/* a, then b, a separator between: one path in the system's separators (snx_path_native) */
char* snx_path_join(const char* a, const char* b);
char* snx_dirname(const char* path);
char* snx_absolute(const char* path);
/* the last part of a path, after its last '/' or '\\' (either, on any host: names from other systems' paths too) */
const char* snx_path_leaf(const char* path);
/* the full path of a game's folder: outdir/title when outdir is given, else title's folder under recompiled/ in repo
   or, without one, in the data folder beside the program argv0 names (snx_data_dir); made first when make is set.
   NULL when it cannot be resolved (or made), the reason in errno (snx_os_error). The caller's to free */
char* snx_game_folder(const char* repo, const char* outdir, const char* argv0, const char* title, int make);
/* a run length in seconds from text ("90", "2.5"): above zero, at most 1e9, nothing after the number. 0 otherwise */
int snx_parse_seconds(const char* text, double* seconds);
/* whether path is a full one, from a root (a drive's or a share's on Windows), not one relative to a working folder */
int snx_path_is_full(const char* path);
/* the running program's full path, as the system tells it (/proc/self/exe on Linux, KERN_PROC_PATHNAME on FreeBSD),
   else argv0 found on PATH; NULL when neither says it (argv0 NULL). The caller's to free */
char* snx_executable(const char* argv0);
int snx_is_file(const char* path);
int snx_is_dir(const char* path);
int snx_is_link(const char* path);
/* Any existing directory entry, including dangling symlinks and special files. */
int snx_path_exists(const char* path);
int snx_mkdirs(const char* path);
/* path and everything in it removed: refused, said, with nothing removed, when a disk or another folder is mounted at
   or inside it (snx_mount_within), whose files would go with it */
int snx_remove_tree(const char* path);
/* the first mount point that is root or inside it in mountinfo, a /proc/self/mountinfo's text (its fifth field, \040
   and the other escapes read), owned, else NULL. root absolute, without a trailing separator */
char* snx_mount_in(const char* mountinfo, const char* root);
/* the first mount point at or inside path on this system, a disk or a folder mounted there (a bind mount), owned, else
   NULL. Linux and Android read /proc/self/mountinfo, macOS and FreeBSD getmntinfo; Windows has none of them */
char* snx_mount_within(const char* path);
/* the folder at path taken away when it is empty, and only then (0); nonzero, and nothing touched, when it is not */
int snx_remove_empty_dir(const char* path);
int snx_copy_file(const char* src, const char* dst);
/* size bytes of src from offset into a new dst, in pieces: never the whole range in memory */
int snx_copy_file_range(const char* src, SnxU64 offset, SnxU64 size, const char* dst);
int snx_copy_tree(const char* src, const char* dst);
/* dst a second name of the file src, on the same disk: nonzero when dst is there already, or the disk or system takes
   none (another volume, FAT), for the caller to copy instead */
int snx_link_file(const char* src, const char* dst);
/* link a symbolic link to target, which it names as given: nonzero when it cannot be made (on Windows, without the
   right to make one: developer mode or an administrator) */
int snx_symlink(const char* target, const char* link);
/* what the symbolic link at path names, as it was made (a junction's too on Windows), there or not: owned, NULL for
   anything that is no link, or one the system does not let read */
char* snx_link_target(const char* path);
/* on Apple, the Vulkan driver a program's own folders carry, for SDL to load instead of the system's loader: the
   MoltenVK beside it (a game's runtime copy), the app bundle's Frameworks, or the framework in an iOS app. NULL
   elsewhere, and when its folders have none (the system's loader, which the app's own bundle finds by itself) */
char* snx_vulkan_driver(const char* program);
/* the KosmicKrisp ICD JSON that a program's folders carry, beside the driver and the Vulkan loader it names (an app
   built with SNX_KOSMICKRISP, or a game's runtime copy of it). NULL when it carries none */
char* snx_vulkan_kosmickrisp_icd(const char* program);
/* the Vulkan driver a macOS run picks (the vulkan_driver setting of a game): the library to load, and the ICD JSON
   when the Vulkan loader must choose the driver for it */
typedef struct {
    char* library;    /* the library to load: the driver's, or the loader's that takes icd; NULL for the system's */
    char* icd;        /* the ICD JSON for the loader (VK_DRIVER_FILES), NULL when library is the driver itself */
    const char* name; /* "MoltenVK", "KosmicKrisp", or "the system's", for the log */
    int instead;      /* 1 when it plays in place of the driver asked for, which the Mac has not */
} SnxVulkanDriver;
/* where a pick's files are looked for: this system's folders (snx_vulkan_driver_choose), or a test's */
typedef struct {
    const char* program;        /* beside it and in its app's Frameworks: what the app carries; NULL for none */
    const char* prefixes[2];    /* each with lib/ and share/vulkan/icd.d: Homebrew's /opt/homebrew, /usr/local */
    const char* sdks;           /* the folder of the LunarG Vulkan SDKs, $HOME/VulkanSDK; NULL for none */
    const char* no_kosmickrisp; /* why KosmicKrisp cannot run on this system, NULL where it can */
    const char* system_driver;  /* the driver every run takes on a system that is not a Mac's, which the setting does
                                   not change, as the log names it; NULL on a Mac */
    const char* driver_files;   /* the Vulkan loader's variable that names a driver, as NAME=value (VK_DRIVER_FILES,
                                   else VK_ICD_FILENAMES); NULL where the environment names none */
} SnxVulkanPlaces;
/* The pick's files, found in at's folders. auto is the driver the environment names (driver_files) through the Vulkan
   loader, else KosmicKrisp where the Mac has it and can run it (the program's, else an installed one), else the
   MoltenVK the program's folders carry, else the system's loader; moltenvk and kosmickrisp are that one driver,
   carried or installed on the Mac. 1 with the driver in out and reason naming it and why, for the log; where the Mac
   has not the one asked for, auto's plays instead, with instead set and reason saying why and what plays; on another
   system, the system's driver, which moltenvk and kosmickrisp also take, said as for a driver the Mac has not, and
   auto said nothing of. 0 for a value that is no driver, with the reason */
int snx_vulkan_driver_find(const SnxVulkanPlaces* at, const char* pick, SnxVulkanDriver* out, char* reason,
                           size_t reason_size);
/* 1 where KosmicKrisp runs on a Mac whose kernel is darwin (uname's release: 25.0.0 is macOS 26), else 0 with why */
int snx_vulkan_kosmickrisp_runs(const char* darwin, char* why, size_t why_size);
/* snx_vulkan_driver_find in this system's folders, for the program that runs */
int snx_vulkan_driver_choose(const char* program, const char* pick, SnxVulkanDriver* out, char* reason,
                             size_t reason_size);
void snx_vulkan_driver_free(SnxVulkanDriver* driver);
/* put the Vulkan drivers program carries in folder, beside the program a game runs there: its copy of the runtime is
   outside the app's bundle, where neither SDL's search nor a system's loader reaches the libraries. 0, or 1 with the
   reason said. Nothing to do, and 0, where the system's loader serves or the program carries none */
int snx_deploy_vulkan_driver(const char* program, const char* folder);
int snx_path_within(const char* path, const char* parent);
int snx_list_dir(const char* path, char*** names, size_t* count);
void snx_free_strings(char** strings, size_t count);
unsigned char* snx_read_file(const char* path, size_t* size);
/* Whether the file at path holds a record of size bytes, its first magic_size bytes magic, that accept takes: it is
   given each such record in the file, at any offset, until it takes one. What a compiled module was compiled for,
   read from its descriptor in the file before the module is loaded */
int snx_file_has_record(const char* path, const void* magic, size_t magic_size, size_t size,
                        int (*accept)(const unsigned char* record, const void* context), const void* context);
int snx_write_file(const char* path, const void* data, size_t size);
int snx_write_changed(const char* path, const void* data, size_t size);
/* The orders of the 4 bytes of a pixel that snx_ppm_write reads: R, G, B and one it skips; B, G, R and one skipped; or
   a 32-bit word in the host's order with red in its low byte, then green and blue */
enum { SNX_PPM_RGBA, SNX_PPM_BGRA, SNX_PPM_WORD };
/* A binary PPM (P6) of width by height pixels into f. The first pixel is at pixels, the next one in a row pixel_step
   bytes on, and the next row row_step bytes on (a step can be negative, as a rotated read takes). 0, or -1 when a
   write fails */
int snx_ppm_write(FILE* f, uint32_t width, uint32_t height, const unsigned char* pixels, ptrdiff_t pixel_step,
                  ptrdiff_t row_step, int order);
char* snx_temp_dir(const char* parent);
/* the system's folder for temporary files: TMPDIR, else /tmp; on Windows GetTempPath's */
char* snx_temp_root(void);
/* Extract to tmpfs: where a game's extraction goes, <temp root>/scarletnx/work/<title ID as snx_title_text writes it>,
   and its RomFS is read from when the game's data folder has none. NULL for a title ID that is no game's own */
char* snx_tmpfs_work(SnxU64 title);
/* 1 when path is on a tmpfs, 0 when it is not, -1 when this system does not say. fs, when not NULL, gets the
   filesystem's name, or its number when it has no name here */
int snx_tmpfs_check(const char* path, char* fs, size_t fs_size);
char* snx_user_data_dir(void);
/* Systems that follow the XDG Base Directory spec, where settings, state and caches have folders of their own */
#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)
#define SNX_XDG 1
#endif
enum { SNX_USER_DATA, SNX_USER_CONFIG, SNX_USER_STATE, SNX_USER_CACHE };
/* A portable copy's data folder: this folder beside the AppImage or the program */
#define SNX_PORTABLE_DIR ".scarletnx"
/* iOS: the app (dist/apple), which starts no other process and keeps its data in its Documents folder */
#ifdef __APPLE__
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#define SNX_IOS 1
#endif
#endif
/* An older version's data folder on Android, the shared storage's: a game there still runs as one of a data folder */
#define SNX_ANDROID_DIR "/sdcard/ScarletNX"
/* The user's folder for one kind of file: $XDG_CONFIG_HOME/scarletnx (~/.config), $XDG_STATE_HOME/scarletnx
   (~/.local/state) or $XDG_CACHE_HOME/scarletnx (~/.cache), a relative path ignored. Without SNX_XDG config/, state/
   and cache/ of the data folder. NULL when the environment names no home */
char* snx_user_dir(int kind);
/* 1 for a data folder that keeps each kind of file apart: the user's, a portable copy's (SNX_PORTABLE_DIR), Android's.
   Another folder's games (--repo, --outdir) keep their files in their folders */
int snx_app_dir(const char* folder);
/* Such a data folder's folder for one kind of file: for SNX_USER_STATE and SNX_USER_CACHE the one its config folder's
   app.ini names, [folders] state = and cache = (Settings > App > Folders' Logs and Caches), a full path; else
   snx_app_kind_default's. One app.ini names wrongly is said once */
char* snx_app_kind_dir(const char* app, int kind);
/* Its folder for one kind of file before Folders picks one: the user's as snx_user_dir says, another's config/, state/
   and cache/ in it; the data folder itself for SNX_USER_DATA */
char* snx_app_kind_default(const char* app, int kind);
/* A path in a data folder (snx_app_dir), moved to the same place in its folder of kind: games/X/X.ini of the data
   folder is games/X/X.ini of the config folder. Any other path (another --repo, an --outdir) is returned as it is */
char* snx_user_path(const char* path, int kind);
/* The folder of kind of the launcher's own files (settings.ini and gamecontrollerdb.txt in config, recent.txt in
   state) for a program in folder: the data folder's (snx_app_dir) that folder is in, else the user's. The launcher
   names its data folder, a game its own folder, so a game finds the files of the launcher whose games/ it is in */
char* snx_menu_dir(const char* folder, int kind);
/* The same before Folders picks one: snx_app_kind_default's */
char* snx_menu_kind_default(const char* folder, int kind);
/* 1 while what an older build left at old is still there, for the caller to say each run where it is and that this
   build keeps it at now. Nothing is moved: the player does that */
int snx_left_behind(const char* old, const char* now);
/* 1 for a name the program has as the launcher, not as a game's copy: scarletnx, scarletnx-switch, the
   AppImage's (ScarletNX-x86_64), in any case, without .exe or .AppImage. Started bare under another name it is a
   game's copy, which says what is missing and never opens the menu */
int snx_launcher_name(const char* name);
/* A game's own files in its folder, where an older build kept them, and the kind of folder this one keeps each in: its
   log and threads.txt, its settings, its pipeline cache. A name starting with '.' follows the game's name; the others
   the folder has once, for all its games. The runtime says so for a game it runs, the menu for every game */
#define SNX_GAME_FILES 4
typedef struct {
    const char* name;
    int kind;
} SnxGameFile;
extern const SnxGameFile snx_game_files[SNX_GAME_FILES];
/* work/ of a data folder, the drivers' extractions: the user's is in its cache folder. An older build's
   work/ in the data folder stays, a line on stdout saying so */
char* snx_work_dir(const char* data_dir);
/* recompiled/ of a data folder, where the drivers make its games. An older version made them in games/, which stays
   and is still run from until the player moves it (docs/user/deprecations.md): snx_recompiled_game is game name's folder,
   recompiled/<name>, else games/<name> when only that one is there; snx_recompiled_left says on stderr that games/ is
   still there */
char* snx_recompiled_dir(const char* data_dir);
char* snx_recompiled_game(const char* data_dir, const char* name);
void snx_recompiled_left(const char* data_dir);
/* The folder work/, games/ and the keys are in when a run names none (--repo), and the menu's games/: SNX_PORTABLE_DIR
   beside the AppImage or the program, when it is there (a portable copy); else the user's data folder. NULL when none
   can be named */
char* snx_data_dir(const char* program_dir);
/* iOS gives an app's data container a new <UUID> when the app is updated, and every absolute path kept in it (source=,
   recent.txt, <name>.folders, a .source link) then names a folder that is not there. Points those under folder at
   home's container, <...>/Containers/Data/Application/<UUID>: the .ini, .txt, .folders and .source files and the
   symbolic links, the games' own files (romfs, exefs, saves) left alone. The files and links changed; 0 when home is
   no such container */
int snx_rebase_container(const char* folder, const char* home);
/* SNX_PORTABLE_DIR beside the AppImage or the program in program_dir, there or not; NULL when none can be named */
char* snx_portable_dir(const char* program_dir);
/* The checkout a program run from its build tree (build; NULL: any program) was built from, for what only a checkout
   has: its sources, and what an older version kept in it. NULL for any other program */
char* snx_checkout(const char* checkout, const char* build, const char* program_dir);
/* What an older version kept in the checkout of a build tree's program, its data folder then: games/, work/, the
   keys and scarletnx-gnuabi's sysroot, linux/. snx_checkout_now names where this one keeps each for the data folder data; snx_checkout_left says so on
   stderr for each still there. Nothing is moved: the player does that (docs/user/deprecations.md) */
#define SNX_CHECKOUT_FILES 5
extern const char* const snx_checkout_files[SNX_CHECKOUT_FILES];
char* snx_checkout_now(const char* data, int file);
void snx_checkout_left(const char* checkout, const char* data);
/* The name of a dump's extraction in work/: its file's name without the extension, kept to letters, digits, UTF-8,
   spaces, '-' and '_', trailing spaces cut; "Game" when nothing is left */
char* snx_dump_name(const char* input);
/* Why folder cannot take what the drivers write there, and with run the games run from it: "is not there", "is not a
   folder", "cannot be written" or "is on a disk that runs no programs (noexec)"; NULL when it can */
const char* snx_folder_unfit(const char* folder, int run);
SnxU64 snx_free_space(const char* path);
/* The disk path is on: its bytes free to this user and its size. 0, or -1 with the system's reason (snx_os_error) */
int snx_disk_room(const char* path, SnxU64* free_bytes, SnxU64* total);
/* 1 when a and b are on one disk (one file system), each a folder or one still to be made under the nearest folder
   there: what goes into one takes the other's free space */
int snx_same_disk(const char* a, const char* b);
/* a and b name the same file, through links: 1, else 0 (one of them missing too) */
int snx_same_file(const char* a, const char* b);
SnxU64 snx_file_size(const char* path);
/* path's last modification in seconds since 1970; 0 when there is no file to give one */
SnxU64 snx_file_time(const char* path);
/* path's last modification and access set to seconds since 1970: 0, or nonzero with the system's reason
   (snx_os_error) */
int snx_set_file_time(const char* path, SnxU64 seconds);
int snx_make_executable(const char* path);
unsigned snx_cpu_count(void);
/* how many host CPUs the process may run on, for workers that run on any of them: plat_cpus's where it lists them
   (desktop Linux, whose affinity a taskset narrows), else the system's every one (snx_cpu_count). At least 1 */
int plat_cpu_count(void);
/* the threads an AOT pass (a game's recompile) is given when its count is left open: the physical cores where the
   system says them, else the processors, capped at 75% of that (a reserve of one whole core, or a quarter), so a
   part of the computer stays free; at least 1, never more than snx_cpu_count() */
unsigned snx_build_threads(void);
/* A game's recompile whose threads are left open (the setting aot_threads at 0, Auto) opens them as it goes. Every
   thread compiles a code unit at once, and what a unit takes follows the game, the unit's size and the optimization
   level, so no table says it: the recompile starts on 1 thread, measures what its own units take while they compile,
   and each tick opens one thread more while the memory holds it, up to what the cores give (snx_build_threads). It
   only stops opening: a unit under way is never ended.
   The memory holds one more when what the system can still give covers what the threads already open may still take,
   the new thread's unit, and a unit more, since a unit can be larger than any seen yet. No thread opens before the
   first unit has ended, when what a whole unit takes is first known, nor while the system says memory is short
   (snx_memory_pressure). Where the system says neither what the process takes nor what it can still give, the cores
   alone decide, as before the memory counted.
   A second a tick: a unit compiles for 12 to 90 s at -O2 (20000 instructions on a phone's core, 90000 on a desktop's),
   so its memory is seen growing, and the threads the cores give are all open that many seconds after the first unit */
#define SNX_AOT_TICK_MS 1000
/* what a tick reads */
typedef struct {
    SnxU64 footprint;    /* what the process is charged for now (snx_footprint), 0 when the system does not tell */
    SnxU64 held;         /* of it, the finished units' code kept until the module is linked */
    SnxU64 available;    /* what the system can still give (snx_memory_available) */
    int available_known; /* whether it told */
    int pressure;        /* snx_memory_pressure's answer */
    unsigned active;     /* the units being compiled now */
    size_t done;         /* the units finished */
    size_t left;         /* the units no thread has taken yet */
} SnxAotReading;
typedef struct {
    unsigned most;    /* the threads the cores give, or aot_threads_most */
    unsigned threads; /* the threads open */
    SnxU64 base;      /* the footprint before the first unit: the recompile's own, with no unit under way */
    SnxU64 unit;      /* the most a unit under way was seen to take: the units' memory over the units under way */
    int said;         /* why the last tick opened none, so each reason is said once: 0 none, 1 no room, 2 pressure */
} SnxAotGovernor;
/* Starts the control on 1 thread of most, with the footprint before the first unit and the words of the system's
   pressure signal (snx_memory_pressure's), and writes its first line into line, without a newline. most_key: most is
   the setting aot_threads_most's, not the cores' */
void snx_aot_governor_start(SnxAotGovernor* g, unsigned most, int most_key, SnxU64 footprint, const char* pressure,
                            char* line, size_t size);
/* The threads a recompile compiles on, from the settings aot_threads and aot_threads_most: threads when it names a
   count; for 0 (Auto) the most it opens, most when it names one, else what the cores give (snx_build_threads). A most
   given beside a count changes nothing, and note says so with both values, without a newline; "" otherwise */
unsigned snx_aot_threads(int threads, int most, char* note, size_t size);
/* A tick: 1 when one more thread opens (g->threads counts it already), 0 when none does. line gets what was decided
   and the numbers it came from, without a newline: every thread opened, and a reason not to open the first tick it
   holds; "" when there is nothing new to say. pressure is the words of r->pressure */
int snx_aot_governor_tick(SnxAotGovernor* g, const SnxAotReading* r, const char* pressure, char* line, size_t size);
/* The system's part of a reading (footprint, available, available_known, pressure) and the words of its pressure
   signal into pressure */
void snx_aot_read(SnxAotReading* r, char* pressure, size_t size);
/* plat_ns in seconds, for durations */
double snx_seconds(void);
/* A run that cannot be killed (the driver on a thread of the app, where an app may start no process) is stopped by
   asking: the player's abort sets this, and the long loops (the recompiler's units) end early once it is set */
void snx_abort_request(int on);
int snx_abort_requested(void);
/* the memory this process is charged for now, in bytes: its footprint on macOS and iOS, its resident set on Linux,
   Android and FreeBSD, its working set on Windows; 0 where the system does not tell */
SnxU64 snx_footprint(void);
/* the most this process was charged for since it started, in bytes: its resident set's peak on Linux, Android, macOS,
   iOS and FreeBSD, its working set's on Windows; 0 where the system does not tell */
SnxU64 snx_footprint_peak(void);
/* Where a recompile's time went, in seconds of wall time: finding the functions, compiling them (units: the seconds
   its threads spent in them, summed), the module's descriptor, the link and the file's write. pack: link is the write
   of a pack of objects, which takes the place of both */
typedef struct {
    double discovery, compile, units, descriptor, link, write;
    unsigned threads; /* the threads that compiled */
    int pack;
    int streamed; /* the link wrote the file as it went: link is both, write what was left (the file put in place) */
    SnxU64 peak;  /* snx_footprint_peak's */
} SnxRecompilePhases;
/* The line a module's making ends with, into out, without a newline: "code: discovery 1.2 s, compile 3.1 s (12.4 s
   of units on 4 threads), descriptor 0.2 s, link 1.5 s, write 0.6 s; peak 2230 MiB"; a link that wrote the file as it
   went, "link and write 2.1 s" */
void snx_phases_line(char* out, size_t size, const SnxRecompilePhases* p);
/* A module's SSA as its back end holds it before the bytes: the instructions each region of code kept once its
   optimizing pass had run, the bytes those take in the back end's own structure, and the bytes they would take
   in its stored form (tools/sailgen/mach.h's sgx_pack, from which each region is made again before it is assembled),
   in how many regions */
typedef struct {
    SnxU64 instructions, bytes, packed, region_count;
    /* the most bytes of regions closed and waiting for their assembly at once: a unit's, made whole, and of a module
       its units' together, as many as its budget lets wait (SnxModuleBuild.wait_bytes; mach.h's SgXHeld, with what
       each function's assembly reads of its making) */
    SnxU64 held;
    /* the instructions by kind, as snx_ssa_kinds_line names them (the back end's order: mach.h's SGX_K_* and
       SGX_SEEN_*) */
    SnxU64 kinds[16];
    /* the bytes of the functions' code, and of them those the regions became, the cold paths and the constants: the
       rest is what the back end writes between regions (frames, jumps, pins, checks, dispatch) */
    SnxU64 code, regions, cold, pool;
    /* the functions' leaders past their first instruction, where a region ends: those after a call, and of the others
       those one, several or no instruction of their function leads to */
    SnxU64 leaders, after_call, one_way, more_ways, no_way;
    /* the bytes between regions by part, as snx_ssa_between_line names them (mach_codegen.inc's GLUE_*) */
    SnxU64 glue[16];
} SnxSsaCount;
/* The line that says it, after snx_phases_line's, for guest's instructions: "ssa: 5850000 instructions for 1000000
   guest instructions (5.85 each) in 250000 regions, 3072.0 MiB as the back end holds it, 700.0 MiB stored"; a back end
   that stores no region (packed 0) ends it "none stored" */
void snx_ssa_line(char* out, size_t size, const SnxSsaCount* ssa, SnxU64 guest);
/* What waited for its assembly: "ssa held: 12.5 MiB at most at once, code units' regions waiting for their assembly" */
void snx_ssa_held_line(char* out, size_t size, const SnxSsaCount* ssa);
/* The kinds' line, each a guest instruction's share: "ssa kinds a guest instruction: forms 1.20, X loads 0.40, X
   stores 0.30, other loads 0.10, other stores 0.05, flag stores 0.20, flag reads 0.02, vector 0.10, vector state 0.05,
   cold 0.01, machine 0.15, pin reads 0.03, pin writes 0.02, ends 0.00" */
void snx_ssa_kinds_line(char* out, size_t size, const SnxSsaCount* ssa, SnxU64 guest);
/* The code's line: "ssa code: 600.0 MiB of functions: regions 400.0, cold paths 20.0, constants 10.0, between regions
   170.0 (28%)" */
void snx_ssa_code_line(char* out, size_t size, const SnxSsaCount* ssa);
/* The leaders' line: "ssa leaders: 900000 inside functions: 400000 after a call, 300000 with one way in from their
   function, 150000 with more, 50000 with none" */
void snx_ssa_leaders_line(char* out, size_t size, const SnxSsaCount* ssa);
/* The line of the code between regions, in MiB: "ssa between regions: frames 60.0, checks 40.0, jumps 30.0, pins 50.0,
   calls 20.0, dispatch 15.0, traps 2.0, constant islands 1.0, other 8.0" */
void snx_ssa_between_line(char* out, size_t size, const SnxSsaCount* ssa);
/* The line a program's recompile ends with, before its "Built": the seconds it took, those before its code (the
   program read, its calls bound), its code's (every module's, snx_phases_line's each) and those after (the runtime's
   copy, the stamp): "recompile: 8.1 s in all: 2.9 s before the code, 4.9 s the code, 0.3 s after it" */
void snx_recompile_line(char* out, size_t size, double before, double code, double after);
/* A recompile's progress, a line for each unit, the form every driver prints and the launcher reads
   (gui/steps.c): unit `done` of `count` finished, "  compiled block 3/40: code_002, <label> (4.2 s)", or "(cached)" */
void snx_report_unit(size_t done, size_t count, const char* name, const char* label, int cached, double seconds);
/* snx_report_unit's line, into out: the unit's place, name and label, then cached, or its time and the memory the
   process holds when used tells it (0: the system does not) */
void snx_unit_line(char* out, size_t size, size_t done, size_t count, const char* name, const char* label, int cached,
                   double seconds, SnxU64 used);
/* the processor time this process has used, every thread's together, in ns; 0 where the system does not tell */
SnxU64 snx_process_cpu_ns(void);
#define SNX_DEBUGGER_NAME 32 /* a debugger's name, as snx_debugger gives it, with its NUL */
/* the debugger tracing this process now: 1 with its name into name (size bytes), ? where the system says one does but
   not which (Windows, macOS and iOS) or its name can't be read; 0 for none, and where the system does not tell.
   Linux and Android read /proc/self/status's TracerPid and the tracer's comm, FreeBSD the process's kinfo_proc. Any
   thread */
int snx_debugger(char* name, size_t size);
/* the tracer's process id in the text of a Linux /proc/<pid>/status, its TracerPid line's: 0 for none, and for a text
   without the line or a number on it */
long snx_status_tracer(const char* status);
/* a thread's time on the processors, which any thread of the process reads: snx_thread_clock gives the calling
   thread's clock, never 0, or 0 where the system gives none; snx_thread_cpu_ns the time its thread has run so far, in
   ns, into *ns, and -1 once the thread has ended; snx_thread_clock_close lets go of the clock (a handle on Windows),
   after which no thread reads it */
SnxU64 snx_thread_clock(void);
int snx_thread_cpu_ns(SnxU64 clock, SnxU64* ns);
void snx_thread_clock_close(SnxU64 clock);
/* names the calling thread for the system, which debuggers, crash reports, the system's tools and snx_threads show:
   Linux and Android keep its first 15 bytes, FreeBSD 19, the others 63 (Windows from 10 1607; earlier ones none) */
void snx_thread_name(const char* name);
/* the calling thread's name as the system keeps it, into out (n bytes): "" where the system gives none (Windows
   before 10 1607, the BSDs but FreeBSD). On Linux and Android a system call alone, which a crash handler may make */
void snx_thread_name_get(char* out, size_t n);
/* The nice a thread snx_thread_priority_low lowers gets above its own on Linux and Android. Their scheduler shares a
   busy CPU by weight, 1.25 times less a step of nice (sched_prio_to_weight: 1024 at 0, 110 at 10, 15 at 19): at 10 a
   game thread at 0 keeps 90% of a CPU it shares with one and is given it first when it wakes, while a pipeline the
   frame waits on still gets a tenth of it, where at 19 it would crawl at 1.4%. Android's background threads take 10
   too */
#define SNX_THREAD_LOW_NICE 10
/* The calling thread at the system's low priority, where it takes the CPUs only as far as the process's other threads
   leave them free: on Linux and Android SNX_THREAD_LOW_NICE above the nice it has, 19 at most; on macOS and iOS the
   utility QoS class; on Windows below normal; on FreeBSD the idle class, which needs root, the idletime group with
   mac_priority, or security.bsd.unprivileged_idprio=1. 0 when it runs there now; -1 when the system refused it or has
   none for a thread, with what was asked, the system's reason and the priority the thread runs at instead into why */
int snx_thread_priority_low(char* why, size_t size);
/* what snx_thread_priority_low asks of this system, for a log: "nice +10", "the utility QoS class"... */
const char* snx_thread_priority_low_name(void);
/* one of the process's threads, as snx_threads reads it */
typedef struct {
    /* the system's id for it, with its start where the system gives an ended thread's id to a new one (Linux,
       Android, Windows), so no later thread of the run has it; FreeBSD's alone */
    SnxU64 id;
    SnxU64 cpu_ns; /* its time on the processors so far */
    char name[64]; /* its name for the system, "" for none */
} SnxThreadInfo;
/* the process's threads, into out up to max of them: how many the system listed (more than max when some did not
   fit), or -1 where it lists none. Linux and Android count the time in the system's ticks (10 ms), FreeBSD in
   microseconds, the others finer. Any thread; it reads a file for each thread on Linux and Android */
int snx_threads(SnxThreadInfo* out, int max);
/* the memory the system can still give this process, in bytes, into *bytes: what iOS lets the app take before it ends
   it, the memory available on Linux and Android (MemAvailable), on macOS (free, inactive and purgeable pages), on
   FreeBSD (free and inactive pages) and on Windows (available physical memory); whether the system told it */
int snx_memory_available(SnxU64* bytes);
/* Whether the system says memory is short now: 1 it does, 0 it does not, -1 it gives this process no such signal.
   words gets the signal and what it said, or why there is none. Linux: the pressure stall information's "some" line
   (/proc/pressure/memory), short from SNX_PSI_SHORT; Android lets no app read it. Windows: the low memory resource
   notification. macOS: the pressure level (kern.memorystatus_vm_pressure_level) at warning or critical. The others
   have none */
int snx_memory_pressure(char* words, size_t size);
/* The avg10 of a pressure stall file's "some" line from which memory is short, in hundredths of a percent: the
   system's tasks waiting for memory a tenth of the time, the share the runtime's low memory watch warns at
   (plat_posix.c's trigger, 0.2 s of 2 s). Any stall at all is not it: a desktop with 12 GiB still to give read 0.36
   while a 3 GB file was read, 37 ms of waiting, and took 45 s to read 0.00 again */
#define SNX_PSI_SHORT 1000u
/* The "some" line of a pressure stall file's text: its avg10 in hundredths of a percent and its total in microseconds.
   1 when text holds one */
int snx_psi_some(const char* text, unsigned* avg10, SnxU64* total);
/* Whether a pressure stall file's text says memory is short: 1 with its avg10 at SNX_PSI_SHORT or more, 0 under it,
   -1 when it holds no "some" line. *avg10 gets the line's, in hundredths of a percent */
int snx_psi_short(const char* text, unsigned* avg10);
/* the machine's physical memory, in bytes, into *bytes: what the system counts as installed (sysconf's _SC_PHYS_PAGES
   on Linux, Android, FreeBSD, macOS and iOS, GlobalMemoryStatusEx on Windows); whether the system told it */
int snx_memory_total(SnxU64* bytes);
/* Makes instructions written to [p, p + size) visible to instruction fetch, once the pages are executable. Another
   core needs nothing more when the pages were never executable before: it cannot hold old instructions for them */
void snx_vm_flush_code(void* p, size_t size);
void snx_tool_console(void);
/* 1 when stdin and stdout are a terminal's, which a person types into and reads */
int snx_terminal(void);
/* The program name names: a path, or a file of that name in a folder of PATH (with .exe on Windows). Its folder is
   resolved and its name kept, as a link's name can say what the program does; NULL when there is none */
char* snx_find_tool(const char* name);
/* argv is NULL terminated. No shell. Captured output is heap-owned by caller.
   home isolates HOME/USERPROFILE and removes XDG_CONFIG_HOME in the child. */
int snx_run(const char* const* argv, const char* cwd, const char* home, char** output);
/* snx_run's, the whole output: snx_run keeps the last megabyte of a long one, a listing needs all of it */
int snx_run_all(const char* const* argv, const char* cwd, const char* home, char** output);
/* snx_run calling tick(data) about once a second while the child runs: a long tool can say how far it is */
int snx_run_ticking(const char* const* argv, const char* cwd, const char* home, char** output, void (*tick)(void*),
                    void* data);
/* Foreground workflow stage with inherited stdio, interruption forwarding and diagnostics.
   A stopped POSIX child is aborted so a rerun can restart that stage. Not thread safe. */
int snx_run_stage(const char* const* argv, const char* cwd, const char* stage);
/* iOS starts no process: a stage then calls run(argc, argv) in this one, argv[0] being the program a child would be.
   Set once by the driver, whose own main it is */
void snx_set_stage_runner(int (*run)(int argc, char** argv));
/* As above, but intentional debugger stops do not abort the game. */
int snx_run_debug_stage(const char* const* argv, const char* cwd, const char* stage);
FILE* snx_fopen(const char* path, const char* mode);
#ifdef _WIN32
/* a UTF-8 text as the UTF-16 Windows' W calls take, NULL when it is no valid UTF-8; snx_utf8 the other way, NULL when
   Windows cannot convert it. The caller's to free */
wchar_t* snx_wide(const char* s);
char* snx_utf8(const wchar_t* s);
#endif
/* The launcher's logs, in its state folder (docs/user/usage.md#folders): what it says, a file a day named after this one
   (gui/log.h's gui_log_console_name; this name the versions before wrote, kept), and a fatal error of it or of a game
   in the other one too */
#define SNX_CONSOLE_LOG "scarletnx-console.log"
#define SNX_ERROR_LOG   "scarletnx-error.log"
/* The runtime's exit status when its recompiled code was made from another copy of the game: the driver recompiles
   the game from its dump and plays it again. Nothing else exits with it */
#define SNX_EXIT_REMAKE 75

/* The line a game's runtime prints as it makes the game's log, on the console and in the log, before the log's
   absolute path: the launcher's Share Log takes the last run's game log from it, whatever the program is named */
#define SNX_LOG_WRITTEN "log: written to "
/* text appended to the file at path, each of its lines after the local time and this process's id
   ("2026-10-25 11:30:02 [4242] "), in one write: two programs appending at once keep each line whole and named, and a
   text without an ending newline gets one. 0, or -1 with errno set */
int snx_log_lines(const char* path, const char* text);
/* An exclusive lock on the file at path, made when it is not there and left as it is, held until snx_unlock_file: 0
   with *lock set, 1 when another holder has it (another program, or another lock of this one), -1 with errno. The
   file's bytes stay free to be read and written by anyone: POSIX's flock, which only other locks see, and on Windows a
   lock of one byte past any end the file reaches */
int snx_lock_file(const char* path, intptr_t* lock);
/* The same lock on a file that is there, never made: 0, 1, or -1 with errno, ENOENT when it is not there */
int snx_lock_existing(const char* path, intptr_t* lock);
void snx_unlock_file(intptr_t lock);
/* f to offset from its start, past 2 GiB too (fseek takes a long, 32 bits on Windows); 0, or nonzero */
int snx_seek(FILE* f, SnxU64 offset);
/* f's offset from its start, past 2 GiB too; signed, so that -1 can report an error */
int64_t snx_tell(FILE* f);
/* f's file cut to size bytes, past 2 GiB too, with nothing of f's own buffered (its writes flushed); 0, or -1 */
int snx_cut(FILE* f, SnxU64 size);

/* 1 when the n bytes at text are well-formed UTF-8 (no overlong form, surrogate, or code point past U+10FFFF), else 0
   and the first 16 of them in hex into hex ("2a 9c e3", "..." after when there are more), when hex_size is not 0 */
int snx_utf8_valid(const char* text, size_t n, char* hex, size_t hex_size);
/* The game's name in a control.nacp: American English's, else the first language's that has one, in UTF-8 without
   control characters, its titles inflated when the NACP keeps them in deflate (TitleCompression). A name whose bytes
   are not UTF-8 counts as none. 1 when it has one, else 0 and "" */
int snx_nacp_name(const unsigned char* nacp, size_t size, char* name, size_t name_size);
/* A Vita game's param.sfo string under key (TITLE_ID, TITLE), UTF-8, owned; NULL without one */
char* snx_sfo_string(const unsigned char* sfo, size_t size, const char* key);
/* snx_nacp_name, and when it has no name, why into why (its bytes in hex for a name that is not UTF-8); "" else */
int snx_nacp_name_why(const unsigned char* nacp, size_t size, char* name, size_t name_size, char* why, size_t why_size);
/* The title ID of a program without an NPDM (an NRO, an ExeFS without main.npdm): none of its own */
#define SNX_NPDM_DEFAULT_TITLE 0x0100000000001000ull
/* The title ID a main.npdm's ACI0 gives its program, as the loader reads it, for one not loaded; SNX_NPDM_DEFAULT_TITLE
   for none */
SnxU64 snx_npdm_title(const unsigned char* npdm, size_t size);
/* id as a game's folder and files are named, 16 hex digits into out (17 bytes): 1, or 0 for an ID that is none of the
   game's own (0, SNX_NPDM_DEFAULT_TITLE) */
int snx_title_text(SnxU64 id, char* out);
/* text as snx_title_text writes a title ID, 16 hex digits in capitals and nothing more, into *id: 1, else 0 */
int snx_title_parse(const char* text, SnxU64* id);
/* An add-on of a game, an update or a DLC (add-on content), is made in the game's folder beside it and named
   <base>_<its entry>, base the game's title ID: its game is the folder's, recorded as the add-on's content meta named
   it, never worked out from the add-on's own ID. Its entry is its title ID as snx_title_text writes it, and for an
   update v and its version (its content meta's), as every version of a game's update has the same title ID:
   0100ABCD12340800v65536. The game's addons= lists entries. 1 when name is such an add-on of base, its title ID in
   *id when id is not NULL */
int snx_addon_name(const char* base, const char* name, SnxU64* id);
/* 1 when entry is an add-on entry of the game, its title ID in *id when id is not NULL */
int snx_addon_entry_id(SnxU64 game, const char* entry, SnxU64* id);
/* no version known: an update made before versions were kept, or from a dump without a content meta */
#define SNX_NO_VERSION (~(SnxU64)0)
/* the entry of the game's add-on id, an update's of version (SNX_NO_VERSION for none) */
void snx_addon_entry(SnxU64 game, SnxU64 id, SnxU64 version, char entry[32]);
/* the version an update's entry names, SNX_NO_VERSION for none */
SnxU64 snx_addon_version(const char* entry);
/* a save's note, <its folder> and this beside the folder: which program and version committed the save last (fs.c's
   save_note). What moves a save's folder moves its note with it */
#define SNX_SAVE_NOTE ".version"
/* A save kept as the console keeps one in a folder: in its folder, SNX_SAVE_COMMITTED holds its last commit,
   SNX_SAVE_WORKING the copy the game works in, and the file SNX_SAVE_JOURNALED says the folder is laid out so (fs.c's
   "A save's commit"). A folder without the file holds the game's own files, as the versions before kept a save: one of
   those may have folders named 0 and 1 itself. What lays a save's folder out so writes the file first */
#define SNX_SAVE_JOURNALED "snx-journaled"
#define SNX_SAVE_COMMITTED "0"
#define SNX_SAVE_WORKING   "1"
/* An entry whose name starts with a dot, in a folder of saves or at a save's top beside its SNX_SAVE_COMMITTED: a sync
   tool's or the system's (Syncthing's .stfolder and .stversions, a desktop's .directory), never a save nor one of its
   files, as ScarletNX names everything there. In a save's 0/ and 1/ every name is the game's */
#define SNX_SAVE_HIDDEN(name) ((name)[0] == '.')
enum { SNX_ADDON_NONE, SNX_ADDON_UPDATE, SNX_ADDON_DLC, SNX_ADDON_PROGRAM };
/* what the title id is to the game: SNX_ADDON_UPDATE for its patch (its ID with 0x800, as the console makes every
   patch's), SNX_ADDON_PROGRAM for another program of its application or that program's patch (snx_program_index),
   SNX_ADDON_DLC for any other, SNX_ADDON_NONE for the game's own (or 0). A 3DS application's (0x00040000 its ID's high
   half) has an update, its ID's low half under 0x0004000E, and a DLC, the low half's 28 bits under 0x0004008C, and
   nothing else: its update's code is the game's own, run by the game's program, which has no other */
int snx_addon_kind(SnxU64 game, SnxU64 id);
/* 1 when the update id of game is recompiled into a program of its own, which plays it (a Switch game's); 0 for any
   other add-on, and for a 3DS game's update, whose code its game's program reads */
int snx_addon_own_program(SnxU64 game, SnxU64 id);
/* An application of several programs (a collection whose menu starts each game, nn::oe::ExecuteProgram) numbers them
   from its own ID, as the console does: program i is the application's ID plus i, and that program's patch the
   update's ID plus i. The index is a byte (fs's ProgramIndexMapInfo), 0 the application's own program */
#define SNX_PROGRAMS_MAX 256
/* id's program index in the application game: 0 for the game or its update, i for its program i or that program's
   patch, -1 for an ID that is none of its programs (a DLC's) */
int snx_program_index(SnxU64 game, SnxU64 id);
/* the program of index of the application game (its title ID as snx_title_text writes it) as the game's folder names
   it, played with the update whose entry is update (snx_addon_entry, its version in it; NULL or "" for none) into
   out: <game> or <game>_<update> for 0, <game>_<game + index> or <game>_<the update's ID + index>v<version> for
   another. 0, or nonzero for an index past SNX_PROGRAMS_MAX or an out too short */
int snx_program_name(const char* game, const char* update, int index, char* out, size_t size);
/* the game an add-on's ID would belong to by the usual numbering, for a dump without a content meta to name it: a
   patch's ID (a program's too) less its 0x800 and index, add-on content's below its 0x1000 */
SnxU64 snx_addon_guess(SnxU64 id);
/* the ID a game's add-on content is numbered from, its control.nacp's AddOnContentBaseId (aoc:u's base ID): a DLC's
   data ID is it plus the DLC's index, 1 to 2047. The SDK's default for application when nacp is NULL or sets none */
SnxU64 snx_nacp_aoc_base(const unsigned char* nacp, size_t size, SnxU64 application);
/* the display version in a control.nacp ("1.2.0"), printable ASCII into version: 1, or 0 for none */
int snx_nacp_version(const unsigned char* nacp, size_t size, char* version, size_t version_size);
#endif
