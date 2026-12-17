/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* The extension bans (common/gpu/vk/extension_bans.c), with no GPU: the table's errors, each named with its line and value;
   each driver's numbering of versions and every kind of bound at its edges; systems and GPUs; the filter taking a
   banned extension out of a stand-in device's list and leaving one a setting owns; the features asked for, said only
   where the device has them; the "off" lines nothing asked for, said; the log lines naming the key, the device, its
   driver and version, and the line; and the table the build carries, read whole, against the drivers its lines are
   about; and vulkan_ban_ignore read from a game's .ini, a key the table has going over its ban, said with the ban, and
   one it has not refused with the nearest keys it has; and the extensions a device found without a command they
   require, taken out by the filter over their settings and said; and the filter saying nothing, each line then said
   on asking, an extension's and the features' warnings.
   Its other uses, for retesting a ban (the workspace's tools/vk-ban-retest.py reads their lines):
     --devices [--table FILE]                     this machine's Vulkan devices, and the lines that hold for each
     --match DRIVER VERSION [SYSTEM [DEVICEID]] [--table FILE]   the lines that hold for a driver given by hand
     --check FILE                                 FILE read as the table: its first error, or that it reads */
#include "common/gpu/vk/extension_bans.h"
#include "nx/runtime/ini.h"
#include "snx_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
    unsigned checks, failures, nsaid;
    char said[32][2048];
    int warned[32];
    char table[70000];            /* a table read from a file */
    char many[16000], big[70000]; /* a table of too many lines, and one of too many bytes */
} g_test;
#define CHECK(c, what)                                                                                                 \
    do {                                                                                                               \
        g_test.checks++;                                                                                               \
        if (!(c)) {                                                                                                    \
            g_test.failures++;                                                                                         \
            printf("FAIL line %d: %s\n", __LINE__, what);                                                              \
        }                                                                                                              \
    } while (0)

static void say(const char* line, int warn) {
    if (g_test.nsaid < 32) {
        snprintf(g_test.said[g_test.nsaid], sizeof g_test.said[0], "%s", line);
        g_test.warned[g_test.nsaid++] = warn;
    }
}
/* the said line with every part, -1 for none */
static int said_with(const char* a, const char* b, const char* c) {
    for (unsigned i = 0; i < g_test.nsaid; i++)
        if (strstr(g_test.said[i], a) && (!b || strstr(g_test.said[i], b)) && (!c || strstr(g_test.said[i], c)))
            return (int)i;
    return -1;
}
static void say_ini(const char* line) { say(line, 1); }
/* how many said lines name a */
static unsigned count_with(const char* a) {
    unsigned n = 0;
    for (unsigned i = 0; i < g_test.nsaid; i++) n += strstr(g_test.said[i], a) != NULL;
    return n;
}
static void show_said(void) {
    for (unsigned i = 0; i < g_test.nsaid; i++)
        printf("  said%s: %s\n", g_test.warned[i] ? " (warn)" : "", g_test.said[i]);
}

#define HEAD "key | action | driver | versions | system | devices | breaks | source | retest | checked | override\n"
#define NV(major, minor, patch)   ((major) << 22 | (minor) << 14 | (patch) << 6)
#define INTEL_WIN(major, minor)   ((major) << 14 | (minor))
#define MESA(major, minor, patch) VK_MAKE_VERSION(major, minor, patch)

static void device(uint32_t id, uint32_t version, uint32_t gpu, uint32_t system) {
    VkBanDevice d = {"AMD Radeon RX 6800 (RADV NAVI21)", "radv", "Mesa 26.0.4", id, version, gpu, system};
    vk_bans_device(&d);
}

/* each table's first error: its line and what it says */
static void check_errors(void) {
    char *many = g_test.many, *big = g_test.big;
    const struct {
        const char* text;
        const char* error;
    } cases[] = {
        {"", "extension_bans.txt has no header"},
        {"# only a comment\n\n", "extension_bans.txt has no header"},
        {"key | action\n", "extension_bans.txt:1: the first line that is not a comment is \"key | action\""},
        {"# c\n\n" HEAD "VK_EXT_x | off | nvidia | * | any | *\n",
         "extension_bans.txt:4: 6 fields, the header names 11"},
        {HEAD "VK_EXT_x | off | nvidia | * | any | * | b | s | headless: | never | - |\n",
         "extension_bans.txt:2: 12 fields"},
        {HEAD "VK_EXT-x | off | nvidia | * | any | * | b | s | headless: | never | -\n",
         "extension_bans.txt:2: key \"VK_EXT-x\" is not a Vulkan name"},
        {HEAD "a..b | off | nvidia | * | any | * | b | s | headless: | never | -\n", "key \"a..b\" is not"},
        {HEAD ".feature | off | nvidia | * | any | * | b | s | headless: | never | -\n", "key \".feature\" is not"},
        {HEAD "VK_X.Feature | off | nvidia | * | any | * | b | s | headless: | never | -\n", "key \"VK_X.Feature\""},
        {HEAD "VK_EXT_x | ban | nvidia | * | any | * | b | s | headless: | never | -\n",
         "action \"ban\" is not off, warn or prefer"},
        {HEAD "VK_EXT_x | off | geforce | * | any | * | b | s | headless: | never | -\n",
         "driver \"geforce\" is none of the drivers"},
        {HEAD "VK_EXT_x | off | nvidia | 580.119.02 | any | * | b | s | headless: | never | -\n",
         "versions \"580.119.02\" are not *, one bound"},
        {HEAD "VK_EXT_x | off | nvidia | < 580.x | any | * | b | s | headless: | never | -\n",
         "\"580.x\" is not numbers between dots"},
        {HEAD "VK_EXT_x | off | nvidia | < 580. | any | * | b | s | headless: | never | -\n",
         "\"580.\" is not numbers between dots"},
        {HEAD "VK_EXT_x | off | nvidia | < 1024.0.0 | any | * | b | s | headless: | never | -\n",
         "\"1024.0.0\" is not NVIDIA's A.B[.C[.D]]"},
        {HEAD "VK_EXT_x | off | nvidia | < 580.119.02.64 | any | * | b | s | headless: | never | -\n",
         "\"580.119.02.64\" is not NVIDIA's"},
        {HEAD "VK_EXT_x | off | intel-windows | < 1.2.3 | any | * | b | s | headless: | never | -\n",
         "\"1.2.3\" is not Intel's four numbers or their last two"},
        {HEAD "VK_EXT_x | off | intel-windows | < 100.16384 | any | * | b | s | headless: | never | -\n",
         "\"100.16384\" is not Intel's"},
        {HEAD "VK_EXT_x | off | moltenvk | < 1.100.0 | any | * | b | s | headless: | never | -\n",
         "\"1.100.0\" is not MoltenVK's A.B[.C]"},
        {HEAD "VK_EXT_x | off | radv | < 26 | any | * | b | s | headless: | never | -\n",
         "\"26\" is not A.B[.C] of VK_MAKE_VERSION"},
        {HEAD "VK_EXT_x | off | qualcomm | < 512.1024.0 | any | * | b | s | headless: | never | -\n",
         "\"512.1024.0\" is not A.B[.C]"},
        {HEAD "VK_EXT_x | off | radv | >= 26.0 >= 27.0 | any | * | b | s | headless: | never | -\n",
         "versions \">= 26.0 >= 27.0\" are not *"},
        {HEAD "VK_EXT_x | off | radv | < 26.0 >= 25.0 | any | * | b | s | headless: | never | -\n",
         "versions \"< 26.0 >= 25.0\" are not *"},
        {HEAD "VK_EXT_x | off | radv | >= 25.0 < 26.0 < 27.0 | any | * | b | s | headless: | never | -\n", "are not *"},
        {HEAD "VK_EXT_x | off | radv | >= 27.0 < 26.0 | any | * | b | s | headless: | never | -\n",
         "versions \">= 27.0 < 26.0\" hold for no version"},
        {HEAD "VK_EXT_x | off | radv | > 26.0.0 < 26.0.1 | any | * | b | s | headless: | never | -\n",
         "hold for no version"},
        {HEAD "VK_EXT_x | off | radv | < 0.0.0 | any | * | b | s | headless: | never | -\n", "hold for no version"},
        {HEAD "VK_EXT_x | off | radv | * | linx | * | b | s | headless: | never | -\n", "system \"linx\" is not any"},
        {HEAD "VK_EXT_x | off | radv | * | linux,dos | * | b | s | headless: | never | -\n", "system \"linux,dos\""},
        {HEAD "VK_EXT_x | off | radv | * | , | * | b | s | headless: | never | -\n", "system is empty"},
        {HEAD "VK_EXT_x | off | radv | * | any | 6020200 | b | s | headless: | never | -\n",
         "devices \"6020200\" are not * or up to 4 deviceIDs"},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x60202G0 | b | s | headless: | never | -\n", "devices \"0x60202G0\""},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x1,0x2,0x3,0x4,0x5 | b | s | headless: | never | -\n",
         "devices \"0x1,0x2,0x3,0x4,0x5\" are not * or up to 4"},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x1e00- | b | s | headless: | never | -\n", "devices \"0x1e00-\""},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x21ff-0x1e00 | b | s | headless: | never | -\n",
         "devices \"0x21ff-0x1e00\""},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x1-0x2-0x3 | b | s | headless: | never | -\n",
         "devices \"0x1-0x2-0x3\""},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x1e00-1fff | b | s | headless: | never | -\n",
         "devices \"0x1e00-1fff\""},
        {HEAD "VK_EXT_x | off | radv | * | any | 0x123456789 | b | s | headless: | never | -\n",
         "devices \"0x123456789\""},
        {HEAD "VK_EXT_x | off | radv | * | any | * |  | s | headless: | never | -\n",
         "breaks: what goes wrong is empty"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | - | headless: | never | -\n",
         "source: where it is known from is empty"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | edenprobe: | never | -\n", "retest \"edenprobe:\" is not"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | amberlith: | never | -\n",
         "retest \"amberlith:\" is not headless:ARGS, amberlith:SUITE, new:headless:WHAT or new:amberlith:WHAT"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | new:amberlith: | never | -\n",
         "retest \"new:amberlith:\""},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | new:headless: | never | -\n", "retest \"new:headless:\""},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | rerun it | never | -\n", "retest \"rerun it\" is not"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | headless: | yesterday | -\n",
         "checked \"yesterday\" is not never, or a date"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | headless: | 2026-11-07 | -\n", "checked \"2026-11-07\""},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | headless: | 2026/11/07 broken | -\n", "checked \"2026/11"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | headless: | never | vertex_input\n",
         "override \"vertex_input\" is not - or a setting's key=value"},
        {HEAD "VK_EXT_x | off | radv | * | any | * | b | s | headless: | never | key=\n", "override \"key=\""},
        {HEAD "VK_EXT_x | warn | radv | * | any | * | b | s | headless: | never | key=on\n",
         "override \"key=on\" is for an off or a prefer line: a warn line chooses nothing"},
        {many, "extension_bans.txt:194: past the 192 bans this reader holds"},
        {big, "bytes, past the 65535 this reader holds"},
    };
    size_t at = (size_t)snprintf(many, sizeof g_test.many, "%s", HEAD);
    for (int i = 0; i < 193; i++)
        at += (size_t)snprintf(many + at, sizeof g_test.many - at,
                               "VK_EXT_x | off | radv | * | any | * | b | s | headless: | never | -\n");
    memset(big, '#', sizeof g_test.big - 1);
    big[sizeof g_test.big - 1] = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char err[512] = "", what[1200];
        int ok = vk_bans_load(cases[i].text, err, sizeof err);
        snprintf(what, sizeof what, "case %zu: wanted \"%s\", got %d \"%s\"", i, cases[i].error, ok, err);
        CHECK(!ok && strstr(err, cases[i].error), what);
    }
    /* comments, blank lines, spaces and CRLF endings read */
    char err[512] = "";
    CHECK(vk_bans_load("  # a comment\r\n\r\n" HEAD "\t  \r\n"
                       "VK_EXT_x|off|radv|*|any|*|b|s|headless:|never|-\r\n",
                       err, sizeof err),
          err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    CHECK(vk_bans_holding(0) == 5 && vk_ban_find("VK_EXT_x") == 5, "a CRLF table's line 5 holds");
}

static void check_versions(void) {
    static const struct {
        uint32_t id, v;
        const char* text;
    } cases[] = {{VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), "580.119.02"},
                 {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(575u, 64u, 5u) | 3u, "575.64.05"},
                 {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4502u), "101.4502"},
                 {VK_DRIVER_ID_MESA_RADV, MESA(26u, 1u, 8u), "26.1.8"},
                 {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 676u, 0u), "512.676.0"},
                 {VK_DRIVER_ID_MOLTENVK, 10211u, "1.2.11"},
                 {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(48u, 1u, 0u), "48.1.0"}};
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char got[32], what[128], why[256];
        uint32_t parsed = 0;
        vk_driver_version_text(cases[i].id, cases[i].v, got, sizeof got);
        snprintf(what, sizeof what, "driver %u version %#x is %s, not %s", (unsigned)cases[i].id, (unsigned)cases[i].v,
                 cases[i].text, got);
        CHECK(!strcmp(got, cases[i].text), what);
        /* and the text reads back as the driver numbers it, but NVIDIA's fourth number, which the text leaves out */
        uint32_t want = cases[i].id == VK_DRIVER_ID_NVIDIA_PROPRIETARY ? cases[i].v & ~63u : cases[i].v;
        CHECK(vk_ban_parse_version(cases[i].id, cases[i].text, &parsed, why, sizeof why) && parsed == want, what);
    }
    uint32_t v = 0;
    char why[256];
    CHECK(vk_ban_parse_version(VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, "31.0.101.4502", &v, why, sizeof why) &&
              v == INTEL_WIN(101u, 4502u),
          "Intel's four numbers read as their last two");
    CHECK(vk_ban_parse_version(VK_DRIVER_ID_NVIDIA_PROPRIETARY, "580.119.02.1", &v, why, sizeof why) &&
              v == (NV(580u, 119u, 2u) | 1u),
          "NVIDIA's fourth number");
    /* every VkDriverId the header has up to the reserved ones, named and named back */
    for (uint32_t id = VK_DRIVER_ID_AMD_PROPRIETARY; id <= VK_DRIVER_ID_APE_SOFT; id++) {
        char what[64];
        snprintf(what, sizeof what, "driver ID %u has a name", (unsigned)id);
        CHECK(vk_ban_driver_name(id) && vk_ban_driver_id(vk_ban_driver_name(id)) == id, what);
    }
    CHECK(!vk_ban_driver_name(0) && !vk_ban_driver_name(VK_DRIVER_ID_APE_SOFT + 1) && !vk_ban_driver_id("geforce"),
          "no name for what is no driver");
}

/* a line on the driver *: it holds for each driver on its systems, and takes no versions */
static void check_any_driver(void) {
    char err[512] = "", text[256];
    CHECK(vk_bans_load(HEAD "featureA | off | * | * | android | * | breaks a | src a | headless: | never | -\n", err,
                       sizeof err),
          err);
    device(VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0x6020200, SNX_VK_BAN_ANDROID);
    CHECK(vk_ban_find("featureA") == 2, "a line on * holds for Qualcomm's driver on Android");
    device(VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0x2684, SNX_VK_BAN_ANDROID);
    CHECK(vk_ban_find("featureA") == 2, "and for NVIDIA's driver on Android");
    device(VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0x2684, SNX_VK_BAN_WINDOWS);
    CHECK(vk_ban_find("featureA") == 0, "but not on a system it does not name");
    vk_ban_scope(2, text, sizeof text);
    CHECK(!strcmp(text, "Each driver on Android"), text);
    CHECK(!vk_bans_load(HEAD "featureA | off | * | < 1.0.0 | any | * | b | s | headless: | never | -\n", err,
                        sizeof err) &&
              strstr(err, "are not * for the driver *"),
          err);
}

static const char g_table[] =
    "# a table of every kind of line\n" HEAD
    "VK_EXT_a | off | nvidia | < 580.119.02 | any | * | breaks a | src a | headless: | never | -\n"
    "VK_EXT_b | off | radv | >= 25.0.3 < 26.1 | linux | * | breaks b | src b | headless:--x=1 | never | -\n"
    "VK_EXT_c | warn | radv | * | any | * | breaks c | src c | new:headless:a case | never | -\n"
    "featureD | off | radv | <= 26.0.99 | any | 0x73bf,0x1636 | breaks d | src d | new:amberlith:d | 2026-11-07 broken "
    "on 26.0.4 | -\n"
    "VK_EXT_e | off | radv | > 20.0.0 | android, linux | * | breaks e | src e | edenprobe:coherence | never | e=on\n"
    "featureF | warn | radv | * | any | * | breaks f | src f | amberlith:coherence: a case | never | -\n"
    "featureG | off | radv | * | windows | * | breaks g | src g | headless: | never | -\n"
    "VK_EXT_b | off | radv | * | any | * | breaks b again | src b2 | headless: | never | -\n"
    "VK_EXT_h | off | moltenvk | < 1.2.11 | any | * | breaks h | src h | headless: | never | -\n"
    "VK_EXT_i | off | intel-windows | < 27.20.100.9684 | any | * | breaks i | src i | headless: | never | -\n"
    "VK_EXT_j | off | radv | >= 26.0.0 | any | * | breaks j | src j | headless: | never | -\n"
    "VK_EXT_k | off | nvidia | * | any | 0x1e00-0x1fff,0x2180-0x21ff | breaks k | src k | headless: | never | -\n";

static void check_matching(void) {
    char err[512] = "", text[512];
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    /* one driver, its versions at each bound's edge */
    static const struct {
        uint32_t id, v, gpu, system;
        const char* key;
        uint32_t line;
    } cases[] = {
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 1u), 0, SNX_VK_BAN_WINDOWS, "VK_EXT_a", 3},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 118u, 255u) | 63u, 0, SNX_VK_BAN_LINUX, "VK_EXT_a", 3},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0, SNX_VK_BAN_LINUX, "VK_EXT_a", 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u) | 1u, 0, SNX_VK_BAN_LINUX, "VK_EXT_a", 0},
        {VK_DRIVER_ID_MESA_NVK, NV(470u, 1u, 1u), 0, SNX_VK_BAN_LINUX, "VK_EXT_a", 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(470u, 1u, 1u), 0, 0, "VK_EXT_a", 3}, /* any takes an unnamed system */
        {VK_DRIVER_ID_MESA_RADV, MESA(25u, 0u, 3u), 0, SNX_VK_BAN_LINUX, "VK_EXT_b", 4},
        {VK_DRIVER_ID_MESA_RADV, MESA(25u, 0u, 2u), 0, SNX_VK_BAN_LINUX, "VK_EXT_b", 10},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4095u), 0, SNX_VK_BAN_LINUX, "VK_EXT_b", 4},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 1u, 0u), 0, SNX_VK_BAN_LINUX, "VK_EXT_b", 10},
        {VK_DRIVER_ID_MESA_RADV, MESA(25u, 0u, 3u), 0, SNX_VK_BAN_WINDOWS, "VK_EXT_b", 10},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 99u), 0x73bf, SNX_VK_BAN_LINUX, "featureD", 6},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 100u), 0x73bf, SNX_VK_BAN_LINUX, "featureD", 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x1636, SNX_VK_BAN_LINUX, "featureD", 6},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x1637, SNX_VK_BAN_LINUX, "featureD", 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(20u, 0u, 1u), 0, SNX_VK_BAN_ANDROID, "VK_EXT_e", 7},
        {VK_DRIVER_ID_MESA_RADV, MESA(20u, 0u, 0u), 0, SNX_VK_BAN_ANDROID, "VK_EXT_e", 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(20u, 0u, 1u), 0, SNX_VK_BAN_FREEBSD, "VK_EXT_e", 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(20u, 0u, 1u), 0, 0, "VK_EXT_e", 0}, /* a list takes no unnamed system */
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0, SNX_VK_BAN_WINDOWS, "featureG", 9},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0, SNX_VK_BAN_LINUX, "featureG", 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0, SNX_VK_BAN_LINUX, "featureF", 0}, /* a warning bans nothing */
        {VK_DRIVER_ID_MOLTENVK, 10210u, 0, SNX_VK_BAN_MACOS, "VK_EXT_h", 11},
        {VK_DRIVER_ID_MOLTENVK, 10211u, 0, SNX_VK_BAN_MACOS, "VK_EXT_h", 0},
        {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(100u, 9683u), 0, SNX_VK_BAN_WINDOWS, "VK_EXT_i", 12},
        {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(100u, 9684u), 0, SNX_VK_BAN_WINDOWS, "VK_EXT_i", 0},
        {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 0u), 0, SNX_VK_BAN_WINDOWS, "VK_EXT_i", 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 0u), 0, SNX_VK_BAN_LINUX, "VK_EXT_j", 13},
        {VK_DRIVER_ID_MESA_RADV, MESA(25u, 99u, 99u), 0, SNX_VK_BAN_LINUX, "VK_EXT_j", 0},
        /* ranges of deviceIDs, at each one's edges: one GPU family's, around another's between them */
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x1dff, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x1e00, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 14},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x1e87, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 14},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x1fff, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 14},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x20b0, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x2180, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 14},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x21ff, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 14},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x2200, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x2684, SNX_VK_BAN_WINDOWS, "VK_EXT_k", 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char what[160];
        device(cases[i].id, cases[i].v, cases[i].gpu, cases[i].system);
        uint32_t got = vk_ban_find(cases[i].key);
        snprintf(what, sizeof what, "case %zu: %s holds at line %u, not %u", i, cases[i].key, (unsigned)cases[i].line,
                 (unsigned)got);
        CHECK(got == cases[i].line, what);
    }
    /* each line's driver and versions as the log says them */
    static const struct {
        uint32_t line;
        const char* scope;
    } scopes[] = {{3, "NVIDIA's driver before 580.119.02"},
                  {4, "RADV from 25.0.3 to before 26.1 on Linux"},
                  {5, "RADV"},
                  {6, "RADV up to 26.0.99 on the GPUs 0x73bf, 0x1636"},
                  {7, "RADV after 20.0.0 on Linux, Android"},
                  {9, "RADV on Windows"},
                  {11, "MoltenVK before 1.2.11"},
                  {12, "Intel's Windows driver before 27.20.100.9684"},
                  {13, "RADV from 26.0.0 on"},
                  {14, "NVIDIA's driver on the GPUs 0x1e00 to 0x1fff, 0x2180 to 0x21ff"}};
    for (size_t i = 0; i < sizeof scopes / sizeof *scopes; i++) {
        char what[400];
        vk_ban_scope(scopes[i].line, text, sizeof text);
        snprintf(what, sizeof what, "line %u reads \"%s\", not \"%s\"", (unsigned)scopes[i].line, text,
                 scopes[i].scope);
        CHECK(!strcmp(text, scopes[i].scope), what);
    }
    vk_ban_why(6, text, sizeof text);
    CHECK(!strcmp(text, "RADV up to 26.0.99 on the GPUs 0x73bf, 0x1636 breaks d (src d; extension_bans.txt:6)"), text);
    vk_ban_field(4, VK_BAN_RETEST, text, sizeof text);
    CHECK(!strcmp(text, "headless:--x=1"), text);
    vk_ban_field(6, VK_BAN_CHECKED, text, sizeof text);
    CHECK(!strcmp(text, "2026-11-07 broken on 26.0.4"), text);
    vk_ban_field(7, VK_BAN_OVERRIDE, text, sizeof text);
    CHECK(!strcmp(text, "e=on"), text);
    vk_ban_field(2, VK_BAN_KEY, text, sizeof text);
    CHECK(strstr(text, "has no line 2"), "the header is no ban");
    vk_ban_scope(99, text, sizeof text);
    CHECK(strstr(text, "has no ban at line 99"), "a line past the table says so");
}

/* a stand-in device's extensions through the filter, then the features asked for and the lines nothing asked for */
static void check_filter(void) {
    static const char* const names[] = {"VK_KHR_swapchain", "VK_EXT_b", "VK_EXT_c", "VK_EXT_e", "VK_EXT_j"};
    VkExtensionProperties list[5];
    SnxVkExtensions e = {list, 5};
    char err[512] = "";
    for (int i = 0; i < 5; i++) snprintf(list[i].extensionName, sizeof list[i].extensionName, "%s", names[i]);
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    uint32_t removed = vk_bans_filter(&e, say);
    int b = 0, c = 0, ext_e = 0, j = 0;
    for (uint32_t i = 0; i < e.count; i++) {
        b |= !strcmp(list[i].extensionName, "VK_EXT_b");
        c |= !strcmp(list[i].extensionName, "VK_EXT_c");
        ext_e |= !strcmp(list[i].extensionName, "VK_EXT_e");
        j |= !strcmp(list[i].extensionName, "VK_EXT_j");
    }
    CHECK(
        removed == 2 && e.count == 3 && !b && !j && c && ext_e && !strcmp(list[0].extensionName, "VK_KHR_swapchain"),
        "the filter takes out VK_EXT_b and VK_EXT_j, keeping the warned one, the overridden one and the rest in order");
    int off = said_with("vulkan: VK_EXT_b is off on AMD Radeon RX 6800 (RADV NAVI21) (radv, Mesa 26.0.4, driver "
                        "version 26.0.4): RADV from 25.0.3 to before 26.1 on Linux breaks b (src b; "
                        "extension_bans.txt:4)",
                        NULL, NULL);
    CHECK(off >= 0 && !g_test.warned[off], "VK_EXT_b's line says it is off, with the device, its version and why");
    CHECK(said_with("VK_EXT_b", "breaks b again", NULL) < 0, "a second line on an extension already out says nothing");
    int warned = said_with("vulkan: a known problem the extension bans do not turn off: VK_EXT_c on AMD Radeon",
                           "driver version 26.0.4): RADV breaks c (src c; extension_bans.txt:5)", NULL);
    CHECK(warned >= 0 && g_test.warned[warned], "VK_EXT_c's warning is a warning");
    CHECK(said_with("featureF on", "RADV breaks f (src f; extension_bans.txt:8)", NULL) >= 0,
          "a feature's warning comes with the filter");
    CHECK(said_with("VK_EXT_e", NULL, NULL) < 0 && said_with("featureD", NULL, NULL) < 0,
          "the filter leaves an overridden extension and an off feature unsaid");
    CHECK(g_test.nsaid == 4, "the filter says four lines");
    if (g_test.nsaid != 4) show_said();
    /* nothing asked yet: the overridden extension and the feature are said as the bans nothing asked for */
    g_test.nsaid = 0;
    vk_bans_unclaimed(say);
    CHECK(said_with("vulkan: the extension bans turn VK_EXT_e off on AMD Radeon",
                    "which this renderer does not ask for: RADV after 20.0.0 on Linux, Android breaks e (src e; "
                    "extension_bans.txt:7)",
                    NULL) >= 0 &&
              said_with("featureD off on", "does not ask for", NULL) >= 0 && g_test.nsaid == 2,
          "the lines nothing asked for are said");
    if (g_test.nsaid != 2) show_said();
    /* asked for: a feature the device lacks is claimed unsaid, one it has is said off; the owner reads its own */
    g_test.nsaid = 0;
    CHECK(vk_ban("featureD", 0, say) == 0 && g_test.nsaid == 0, "a feature the device lacks bans nothing unsaid");
    CHECK(vk_ban("featureG", 1, say) == 0 && g_test.nsaid == 0, "a ban that does not hold says nothing");
    CHECK(vk_ban_find("VK_EXT_e") == 7, "the setting's code finds its ban");
    vk_bans_unclaimed(say);
    CHECK(g_test.nsaid == 0, "nothing left unclaimed once asked");
    if (g_test.nsaid) show_said();
    CHECK(vk_ban("featureD", 1, say) == 6 &&
              said_with("vulkan: featureD is off on AMD Radeon RX 6800",
                        "RADV up to 26.0.99 on the GPUs 0x73bf, 0x1636 breaks d (src d; extension_bans.txt:6)",
                        NULL) >= 0,
          "a feature the device has is said off");
    /* the lines that hold, in order */
    uint32_t holding[16], n = 0;
    for (uint32_t line = vk_bans_holding(0); line && n < 16; line = vk_bans_holding(line)) holding[n++] = line;
    CHECK(n == 7 && holding[0] == 4 && holding[1] == 5 && holding[2] == 6 && holding[3] == 7 && holding[4] == 8 &&
              holding[5] == 10 && holding[6] == 13,
          "the lines that hold, 4 5 6 7 8 10 13");
    /* a new device starts unclaimed */
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    vk_bans_unclaimed(say);
    CHECK(said_with("VK_EXT_e", NULL, NULL) >= 0, "a new device's lines are unclaimed again");
}

/* the extension settings (vk_extension_settings): off takes its extension out, on goes over its bans, auto leaves it to
   them, and each is said with its value in effect and why; a value not auto, on or off, and off for a needed extension
   the driver has, are refused */
static void check_settings(void) {
    static const char* const names[] = {"VK_KHR_swapchain", "VK_EXT_b", "VK_EXT_c", "VK_EXT_e", "VK_EXT_j", "VK_EXT_k"};
    VkExtensionProperties list[6];
    SnxVkExtensions e = {list, 6};
    char err[512] = "";
    for (int i = 0; i < 6; i++) snprintf(list[i].extensionName, sizeof list[i].extensionName, "%s", names[i]);
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    const VkExtensionSetting settings[] = {
        {"VK_KHR_swapchain", "auto", 0}, {"VK_EXT_b", "on", 0},  {"VK_EXT_c", "auto", 13}, {"VK_EXT_e", "auto", 0},
        {"VK_EXT_j", "auto", 0},         {"VK_EXT_k", "off", 0}, {"VK_EXT_z", "on", 0},    {"VK_EXT_y", "off", 0}};
    const VkExtensionNeed need[] = {{"VK_KHR_swapchain", "the window is drawn with it"}, {"VK_EXT_y", "y is needed"}};
    const VkExtensionSetting maybe[] = {{"VK_EXT_c", "maybe", 0}};
    CHECK(!vk_extension_settings(&e, maybe, 1, NULL, 0, err, sizeof err) &&
              !strcmp(err, "vk_ext_c=maybe is not auto, on or off"),
          "a value not auto, on or off is refused, with the setting's key");
    const VkExtensionSetting no_window[] = {{"VK_KHR_swapchain", "off", 0}};
    CHECK(!vk_extension_settings(&e, no_window, 1, need, 2, err, sizeof err) &&
              !strcmp(err, "vk_khr_swapchain=off turns off VK_KHR_swapchain, which ScarletNX can't run without on this "
                           "device: the window is drawn with it") &&
              e.count == 6,
          "off for a needed extension the driver has is refused, the list left whole");
    CHECK(vk_extension_settings(&e, settings, 8, need, 2, err, sizeof err), err);
    CHECK(e.count == 5, "off takes VK_EXT_k out; off for a needed one the driver has not (VK_EXT_y) is no matter");
    g_test.nsaid = 0;
    CHECK(vk_bans_filter(&e, say) == 1 && e.count == 4, "the bans take out VK_EXT_j alone: on goes over VK_EXT_b's");
    CHECK(vk_ban_find("VK_EXT_b") == 0, "and vk_ban_find finds no ban on it either");
    g_test.nsaid = 0;
    for (int k = 0; k < 8; k++) vk_extension_setting_say(&e, VK_API_VERSION_1_3, settings[k].name, say);
    vk_extension_setting_say(&e, VK_API_VERSION_1_3, "VK_EXT_named_by_none", say);
    CHECK(g_test.nsaid == 8, "a line for each setting, none for an extension no setting names");
    CHECK(said_with("vulkan: VK_KHR_swapchain: on (auto: the driver has it, and no ban holds)", NULL, NULL) >= 0,
          "auto with no ban: on");
    int over = said_with("vulkan: VK_EXT_b: on (vk_ext_b=on goes over the ban: RADV from 25.0.3 to before 26.1 on "
                         "Linux breaks b (src b; extension_bans.txt:4))",
                         NULL, NULL);
    CHECK(over >= 0 && g_test.warned[over], "on over a ban: a warning naming the ban");
    CHECK(said_with("vulkan: VK_EXT_c: on (auto: the driver has it, and no ban holds; core in Vulkan 1.3, which the "
                    "renderer runs this device at)",
                    NULL, NULL) >= 0,
          "an extension core in the device's version says so");
    CHECK(said_with("vulkan: VK_EXT_e: on (auto, with a ban that e applies: ", "breaks e", NULL) >= 0,
          "a ban another setting applies leaves the extension on, naming that setting");
    CHECK(said_with("vulkan: VK_EXT_j: off (auto, as the ban holds: ", "breaks j", NULL) >= 0, "auto under a ban: off");
    CHECK(said_with("vulkan: VK_EXT_k: off (vk_ext_k=off)", NULL, NULL) >= 0, "off: off");
    CHECK(said_with("vulkan: VK_EXT_z: off (the driver has it not, which vk_ext_z=on can't change)", NULL, NULL) >= 0,
          "on for one the driver has not: off");
    CHECK(said_with("vulkan: VK_EXT_y: off (vk_ext_y=off, and the driver has it not)", NULL, NULL) >= 0,
          "off for one the driver has not says both");
    if (g_test.nsaid != 8) show_said();
}

/* the filter with no say (common/gpu/vk/device.c): it takes out what it does with one and says nothing; the lines it
   held are said on asking, an extension's (vk_bans_say) and the features' warnings (vk_bans_features_say) */
static void check_quiet(void) {
    static const char* const names[] = {"VK_KHR_swapchain", "VK_EXT_b", "VK_EXT_c", "VK_EXT_j"};
    VkExtensionProperties list[4];
    SnxVkExtensions e = {list, 4};
    char err[512] = "";
    for (int i = 0; i < 4; i++) snprintf(list[i].extensionName, sizeof list[i].extensionName, "%s", names[i]);
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    CHECK(vk_bans_filter(&e, NULL) == 2 && e.count == 2 && !strcmp(list[1].extensionName, "VK_EXT_c") &&
              g_test.nsaid == 0,
          "with no say it takes out VK_EXT_b and VK_EXT_j, saying nothing");
    vk_bans_say("VK_EXT_b", say);
    int b = said_with("vulkan: VK_EXT_b is off on AMD Radeon", "breaks b (src b; extension_bans.txt:4)", NULL);
    CHECK(b >= 0 && !g_test.warned[b] && g_test.nsaid == 1, "an extension's line, the one that took it out");
    vk_bans_say("VK_EXT_c", say);
    int c = said_with("vulkan: a known problem the extension bans do not turn off: VK_EXT_c on AMD Radeon", "breaks c",
                      NULL);
    CHECK(c >= 0 && g_test.warned[c] && g_test.nsaid == 2, "a warn line on an extension the device has");
    vk_bans_say("VK_KHR_swapchain", say);
    CHECK(g_test.nsaid == 2, "none on one no line holds for");
    vk_bans_features_say(say);
    int f = said_with("vulkan: a known problem the extension bans do not turn off: featureF on AMD Radeon", "breaks f",
                      NULL);
    CHECK(f >= 0 && g_test.warned[f] && g_test.nsaid == 3, "the features' warn lines, featureF's alone");
    if (g_test.nsaid != 3) show_said();
}

/* an extension a device made before found without a command it requires (vk_bans_lacking): the filter takes it out
   over its setting's on, saying the device, the extension and each such command, and the hide list where that named
   one; its setting's line says why it is off; a new load lets them go; past VK_BANS_LACKING, or a name longer than any
   Vulkan has, is refused */
static void check_lacking(void) {
    static const char* const names[] = {"VK_KHR_swapchain", "VK_EXT_b", "VK_EXT_depth_clamp_control", "VK_EXT_m"};
    VkExtensionProperties list[4];
    SnxVkExtensions e = {list, 4};
    char err[512] = "", long_name[400];
    for (int i = 0; i < 4; i++) snprintf(list[i].extensionName, sizeof list[i].extensionName, "%s", names[i]);
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    CHECK(vk_bans_lacking("VK_EXT_depth_clamp_control", "vkCmdSetDepthClampRangeEXT", 0) &&
              vk_bans_lacking("VK_EXT_m", "vkCmdM1", 1) && vk_bans_lacking("VK_EXT_m", "vkCmdM2", 0),
          "three commands lacking are kept");
    const VkExtensionSetting on[] = {{"VK_EXT_depth_clamp_control", "on", 0}, {"VK_EXT_b", "on", 0}};
    CHECK(vk_extension_settings(&e, on, 2, NULL, 0, err, sizeof err), err);
    g_test.nsaid = 0;
    CHECK(vk_bans_filter(&e, say) == 2 && e.count == 2 && !strcmp(list[0].extensionName, "VK_KHR_swapchain") &&
              !strcmp(list[1].extensionName, "VK_EXT_b"),
          "the filter takes out both extensions a command lacks, over on, as VK_EXT_b's on goes over its ban");
    int clamp = said_with("vulkan: VK_EXT_depth_clamp_control is off on AMD Radeon RX 6800 (RADV NAVI21) (radv, Mesa "
                          "26.0.4, driver version 26.0.4): its driver lists it without vkCmdSetDepthClampRangeEXT, "
                          "which it requires",
                          NULL, NULL);
    CHECK(clamp >= 0 && !g_test.warned[clamp], "the line names the extension, the device, its driver and version");
    CHECK(said_with("vulkan: VK_EXT_m is off on AMD Radeon",
                    "its driver lists it without vkCmdM1, vkCmdM2, which it requires (vk_debug_hide_commands hides "
                    "from the check what the driver has)",
                    NULL) >= 0,
          "one line for an extension with each command it lacks, and the hide list where it named one");
    CHECK(g_test.nsaid == 3, "the filter says those two and featureF's warning");
    if (g_test.nsaid != 3) show_said();
    g_test.nsaid = 0;
    for (int k = 0; k < 2; k++) vk_extension_setting_say(&e, VK_API_VERSION_1_3, on[k].name, say);
    CHECK(said_with("vulkan: VK_EXT_depth_clamp_control: off (its driver lists it without vkCmdSetDepthClampRangeEXT, "
                    "which it requires, which vk_ext_depth_clamp_control=on can't change)",
                    NULL, NULL) >= 0,
          "on: the setting's line says it is off, and why on can't change that");
    if (g_test.nsaid != 2) show_said();
    /* auto, the default: the same, without on */
    for (int i = 0; i < 4; i++) snprintf(list[i].extensionName, sizeof list[i].extensionName, "%s", names[i]);
    e.count = 4;
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    CHECK(vk_bans_lacking("VK_EXT_depth_clamp_control", "vkCmdSetDepthClampRangeEXT", 0), "kept again");
    const VkExtensionSetting automatic[] = {{"VK_EXT_depth_clamp_control", "auto", 0}};
    CHECK(vk_extension_settings(&e, automatic, 1, NULL, 0, err, sizeof err), err);
    vk_bans_filter(&e, say);
    g_test.nsaid = 0;
    vk_extension_setting_say(&e, VK_API_VERSION_1_3, automatic[0].name, say);
    CHECK(said_with("vulkan: VK_EXT_depth_clamp_control: off (its driver lists it without vkCmdSetDepthClampRangeEXT, "
                    "which it requires)",
                    NULL, NULL) >= 0 &&
              g_test.nsaid == 1,
          "auto: off, and why");
    /* a new load lets them go: the extension stays */
    for (int i = 0; i < 4; i++) snprintf(list[i].extensionName, sizeof list[i].extensionName, "%s", names[i]);
    e.count = 4;
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    CHECK(vk_bans_filter(&e, say) == 1 && e.count == 3 && !strcmp(list[2].extensionName, "VK_EXT_m"),
          "after a new load only the table's ban on VK_EXT_b takes an extension out");
    /* the room: VK_BANS_LACKING, and names no longer than Vulkan's */
    int taken = 1;
    for (int i = 0; i < VK_BANS_LACKING; i++) taken &= vk_bans_lacking("VK_EXT_x", "vkCmdX", 0);
    CHECK(taken && !vk_bans_lacking("VK_EXT_x", "vkCmdY", 0), "past VK_BANS_LACKING is refused");
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    memset(long_name, 'a', sizeof long_name - 1);
    long_name[sizeof long_name - 1] = 0;
    CHECK(!vk_bans_lacking(long_name, "vkCmdX", 0) && !vk_bans_lacking("VK_EXT_x", long_name, 0),
          "a name past VK_MAX_EXTENSION_NAME_SIZE is refused");
}

/* the table the build carries, read whole, against the drivers its lines are about */
static void check_shipped(void) {
    char err[512] = "", text[1200];
    CHECK(vk_bans_load(snx_vk_extension_bans_text, err, sizeof err), err);
    static const struct {
        uint32_t id, v, gpu, system;
        const char* key;
        int banned;
        const char* scope;
    } cases[] = {
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(575u, 64u, 5u), 0, SNX_VK_BAN_LINUX, "VK_EXT_vertex_input_dynamic_state",
         1, "NVIDIA's driver before 580.119.02"},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0, SNX_VK_BAN_LINUX, "VK_EXT_vertex_input_dynamic_state",
         0, NULL},
        {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(99u, 16383u), 0, SNX_VK_BAN_WINDOWS,
         "VK_EXT_vertex_input_dynamic_state", 1, "Intel's Windows driver before 27.20.100.0"},
        /* from 27.20.100.0 on, ANGLE's ban is off too: nobody here runs Intel's Windows driver to prove it wrong */
        {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4502u), 0, SNX_VK_BAN_WINDOWS,
         "VK_EXT_vertex_input_dynamic_state", 1, "Intel's Windows driver from 27.20.100.0 on"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0, SNX_VK_BAN_ANDROID,
         "VK_EXT_vertex_input_dynamic_state", 1, "Qualcomm's driver on Android"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0, SNX_VK_BAN_WINDOWS,
         "VK_EXT_vertex_input_dynamic_state", 0, NULL},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 0u, 0u), 0, SNX_VK_BAN_ANDROID, "VK_EXT_vertex_input_dynamic_state", 0,
         NULL},
        {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(47u, 1u, 0u), 0, SNX_VK_BAN_ANDROID, "VK_EXT_vertex_input_dynamic_state", 1,
         "Arm's Mali driver before 48.0.0"},
        {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(47u, 1u, 0u), 0, SNX_VK_BAN_ANDROID,
         "VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE", 1, "Arm's Mali driver before 48.0.0"},
        {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(48u, 0u, 0u), 0, SNX_VK_BAN_ANDROID,
         "VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE", 0, NULL},
        {VK_DRIVER_ID_MOLTENVK, 10211u, 0, SNX_VK_BAN_MACOS, "VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE", 1,
         "MoltenVK"},
        {VK_DRIVER_ID_MESA_KOSMICKRISP, MESA(26u, 0u, 0u), 0, SNX_VK_BAN_MACOS,
         "VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE", 0, NULL},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 676u, 0u), 0, SNX_VK_BAN_ANDROID,
         "shaderDenormFlushToZeroFloat32", 1, "Qualcomm's driver"},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 0u, 0u), 0, SNX_VK_BAN_ANDROID, "shaderDenormFlushToZeroFloat32", 0, NULL},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(590u, 48u, 1u), 0, SNX_VK_BAN_LINUX, "VK_KHR_present_id2", 1,
         "NVIDIA's driver before 595.0.0"},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(595u, 0u, 0u), 0, SNX_VK_BAN_LINUX, "VK_KHR_present_id2", 0, NULL},
        {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4502u), 0, SNX_VK_BAN_WINDOWS, "shaderFloat16", 1,
         "Intel's Windows driver"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0x6020200, SNX_VK_BAN_ANDROID,
         "VK_EXT_blend_operation_advanced", 1, "Qualcomm's driver on the GPUs 0x6020200, 0x7000201"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0x43050a01, SNX_VK_BAN_ANDROID,
         "VK_EXT_blend_operation_advanced", 0, NULL},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 0u, 0u), 0, SNX_VK_BAN_ANDROID, "VK_SHADER_STAGE_GEOMETRY_BIT", 1,
         "Turnip"},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 0u, 0u), 0, SNX_VK_BAN_LINUX, "VK_SHADER_STAGE_GEOMETRY_BIT", 1, "Turnip"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0, SNX_VK_BAN_ANDROID,
         "VK_SHADER_STAGE_GEOMETRY_BIT", 0, NULL},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0, SNX_VK_BAN_LINUX, "VK_SHADER_STAGE_GEOMETRY_BIT", 0, NULL},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u), 0, SNX_VK_BAN_ANDROID, "OpConvertSToF", 1, "Turnip"},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u), 0, SNX_VK_BAN_ANDROID, "OpConvertUToF", 1, "Turnip"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0, SNX_VK_BAN_ANDROID, "OpConvertSToF", 0, NULL},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0, SNX_VK_BAN_LINUX, "OpConvertUToF", 0, NULL},
        /* the shuffle whose index differs between lanes: a loop on Turnip, the phones' Adreno 610 among its GPUs; the
           Adreno 830's own driver and RADV shuffle in hardware */
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u), 0x6010000, SNX_VK_BAN_ANDROID, "OpGroupNonUniformShuffle", 1,
         "Turnip"},
        {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 0u, 0u), 0x43050a01, SNX_VK_BAN_LINUX, "OpGroupNonUniformShuffle", 1,
         "Turnip"},
        {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), 0x44050a01, SNX_VK_BAN_ANDROID,
         "OpGroupNonUniformShuffle", 0, NULL},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0x73df, SNX_VK_BAN_LINUX, "OpGroupNonUniformShuffle", 0, NULL},
        /* another project's ban is off on the drivers nobody here runs (NVIDIA's, AMD's and Intel's own), warn on the
           ones that run here */
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0x2503, SNX_VK_BAN_WINDOWS, "shaderFloat16", 1,
         "NVIDIA's driver"},
        {VK_DRIVER_ID_AMD_PROPRIETARY, MESA(2u, 0u, 302u), 0x744c, SNX_VK_BAN_WINDOWS, "shaderFloat16", 1,
         "AMD's proprietary driver"},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0x73df, SNX_VK_BAN_LINUX, "shaderFloat16", 0, NULL},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0x2503, SNX_VK_BAN_LINUX, "shaderDenormPreserveFloat16",
         1, "NVIDIA's driver"},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(590u, 48u, 1u), 0x2503, SNX_VK_BAN_LINUX, "VK_EXT_descriptor_heap", 1,
         "NVIDIA's driver before 595.84.0"},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(595u, 84u, 0u), 0x2503, SNX_VK_BAN_LINUX, "VK_EXT_descriptor_heap", 0,
         NULL},
        /* lifted by Eden, or with no way around: still warn on AMD's drivers */
        {VK_DRIVER_ID_AMD_PROPRIETARY, MESA(2u, 0u, 302u), 0x744c, SNX_VK_BAN_WINDOWS, "primitiveRestartEnable", 0,
         NULL},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 119u, 2u), 0x2503, SNX_VK_BAN_WINDOWS, "vkCmdClearAttachments", 0,
         NULL},
        /* the depth clamp's own range: wrong depth values on AMD's drivers, not on RADV; NVIDIA's lists it with no
           vkCmdSetDepthClampRangeEXT */
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(621u, 1u, 0u), 0x2684, SNX_VK_BAN_WINDOWS, "VK_EXT_depth_clamp_control", 1,
         "NVIDIA's driver"},
        {VK_DRIVER_ID_AMD_PROPRIETARY, MESA(2u, 0u, 302u), 0x744c, SNX_VK_BAN_WINDOWS, "VK_EXT_depth_clamp_control", 1,
         "AMD's proprietary driver"},
        {VK_DRIVER_ID_AMD_OPEN_SOURCE, MESA(2u, 0u, 302u), 0x744c, SNX_VK_BAN_LINUX, "VK_EXT_depth_clamp_control", 1,
         "AMDVLK"},
        {VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0x73df, SNX_VK_BAN_LINUX, "VK_EXT_depth_clamp_control", 0, NULL},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char what[400];
        device(cases[i].id, cases[i].v, cases[i].gpu, cases[i].system);
        uint32_t line = vk_ban_find(cases[i].key);
        if (line) vk_ban_scope(line, text, sizeof text);
        snprintf(what, sizeof what, "case %zu: %s banned %d, got line %u (%s)", i, cases[i].key, cases[i].banned,
                 (unsigned)line, line ? text : "none");
        CHECK(cases[i].banned ? line && !strcmp(text, cases[i].scope) : !line, what);
    }
    /* the line docs/dev/development.md shows, as the filter says it for an NVIDIA driver before 595 */
    {
        VkExtensionProperties list[2] = {{"VK_KHR_present_id2", 1}, {"VK_KHR_present_wait2", 1}};
        SnxVkExtensions e = {list, 2};
        VkBanDevice d = {"NVIDIA GeForce RTX 3060", "NVIDIA", "590.48.01",     VK_DRIVER_ID_NVIDIA_PROPRIETARY,
                         NV(590u, 48u, 1u),         0x2503,   SNX_VK_BAN_LINUX};
        vk_bans_device(&d);
        g_test.nsaid = 0;
        CHECK(vk_bans_filter(&e, say) == 1 && e.count == 1 && !strcmp(list[0].extensionName, "VK_KHR_present_wait2"),
              "present_id2 leaves an NVIDIA 590's list, present_wait2 stays");
        CHECK(said_with("vulkan: VK_KHR_present_id2 is off on NVIDIA GeForce RTX 3060 (NVIDIA, 590.48.01, driver "
                        "version 590.48.01): NVIDIA's driver before 595.0.0 hangs games at their first frames with "
                        "present_id2 and present_wait2 (590.48, with Smooth Motion on) (DXVK dxvk_device_info.cpp:610, "
                        "issue 5507; extension_bans.txt:",
                        NULL, NULL) >= 0,
              "the log line docs/dev/development.md shows");
        if (said_with("VK_KHR_present_id2", NULL, NULL) < 0) show_said();
    }
    /* subgroup operations leave Turnip's geometry stage as device.c asks, the line naming the driver and its version;
       a device that does not list the stage is told nothing */
    {
        VkBanDevice d = {"Turnip Adreno (TM) 740", "turnip Mesa driver", "Mesa 26.0.3",     VK_DRIVER_ID_MESA_TURNIP,
                         MESA(26u, 0u, 3u),        0x43050a01,           SNX_VK_BAN_ANDROID};
        vk_bans_device(&d);
        g_test.nsaid = 0;
        CHECK(vk_ban("VK_SHADER_STAGE_GEOMETRY_BIT", 0, say) == 0 && g_test.nsaid == 0,
              "a Turnip that does not list the geometry stage is told nothing");
        CHECK(vk_ban("VK_SHADER_STAGE_GEOMETRY_BIT", 1, say) != 0, "Turnip's geometry stage is banned");
        CHECK(said_with("vulkan: VK_SHADER_STAGE_GEOMETRY_BIT is off on Turnip Adreno (TM) 740 (turnip Mesa driver, "
                        "Mesa 26.0.3, driver version 26.0.3): Turnip lists the geometry stage for subgroup operations",
                        "wrong ballot and shuffle results", "Eden PR 4344 (b846577037") >= 0,
              "the line says the stage, the device, the driver's version and why");
        if (said_with("VK_SHADER_STAGE_GEOMETRY_BIT", NULL, NULL) < 0) show_said();
    }
    /* native ASTC on Turnip: a warning at the filter with the device, its version and the way around, nothing off */
    {
        VkExtensionProperties list[1] = {{"VK_KHR_swapchain", 1}};
        SnxVkExtensions e = {list, 1};
        VkBanDevice d = {"Turnip Adreno (TM) 610", "turnip Mesa driver", "Mesa 26.3.0-devel",
                         VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u),   0x6010001,
                         SNX_VK_BAN_ANDROID};
        vk_bans_device(&d);
        g_test.nsaid = 0;
        CHECK(vk_bans_filter(&e, say) == 0 && e.count == 1, "a warn line takes no extension out");
        int w = said_with("vulkan: a known problem the extension bans do not turn off: textureCompressionASTC_LDR on "
                          "Turnip Adreno (TM) 610 (turnip Mesa driver, Mesa 26.3.0-devel, driver version 26.2.99): "
                          "Turnip decodes an illegal or HDR ASTC block as transparent black",
                          "native_astc=0", "#1655");
        CHECK(w >= 0 && g_test.warned[w], "native ASTC on Turnip is a warning naming native_astc=0 and the issue");
        if (w < 0) show_said();
        CHECK(vk_ban_find("textureCompressionASTC_LDR") == 0, "and turns native ASTC off nowhere");
    }
    /* native ASTC on PanVK: the same warning, the Mali's decoder making illegal and HDR blocks black */
    {
        VkExtensionProperties list[1] = {{"VK_KHR_swapchain", 1}};
        SnxVkExtensions e = {list, 1};
        VkBanDevice d = {"Mali-G76 MC4",
                         "panvk",
                         "FristOneRR v3.7.0 (Mesa 27.0.0-devel)",
                         VK_DRIVER_ID_MESA_PANVK,
                         MESA(26u, 99u, 99u),
                         0x72120000,
                         SNX_VK_BAN_ANDROID};
        vk_bans_device(&d);
        g_test.nsaid = 0;
        CHECK(vk_bans_filter(&e, say) == 0 && e.count == 1, "a warn line takes no extension out on PanVK");
        int w = said_with("vulkan: a known problem the extension bans do not turn off: textureCompressionASTC_LDR on "
                          "Mali-G76 MC4 (panvk, FristOneRR v3.7.0 (Mesa 27.0.0-devel), driver version 26.99.99): "
                          "PanVK decodes an illegal or HDR ASTC block as transparent black",
                          "native_astc=0", "#1898");
        CHECK(w >= 0 && g_test.warned[w], "native ASTC on PanVK is a warning naming native_astc=0 and the issue");
        if (w < 0) show_said();
        CHECK(vk_ban_find("textureCompressionASTC_LDR") == 0, "and turns native ASTC off nowhere on PanVK");
    }
    /* the Adreno drivers' shader deviations no setting goes around, each a warning at the filter with its issue or its
       suite: Qualcomm's driver on an Adreno 830 all four, Turnip on an Adreno 610 the two of the sampler and the FMA */
    {
        static const struct {
            const char* name;
            const char* driver;
            const char* info;
            uint32_t id, v, gpu;
        } adreno[2] = {{"Adreno (TM) 830", "Qualcomm Technologies Inc. Adreno Vulkan Driver",
                        "Driver Build: 512.800.48", VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u),
                        0x43050a01},
                       {"Turnip Adreno (TM) 610", "turnip Mesa driver", "Mesa 26.3.0-devel", VK_DRIVER_ID_MESA_TURNIP,
                        MESA(26u, 2u, 99u), 0x6010001}};
        static const struct {
            const char* said;
            const char* source;
            int turnip;
        } warns[4] = {{"Fma on ", "#1654", 1},
                      {"OpImageSampleExplicitLod on ", "#1916", 1},
                      {"VK_STENCIL_FACE_BACK_BIT on ", "stencil suite", 0},
                      {"ClipDistance on ", "geometry suite", 0}};
        for (int a = 0; a < 2; a++) {
            VkExtensionProperties list[1] = {{"VK_KHR_swapchain", 1}};
            SnxVkExtensions e = {list, 1};
            VkBanDevice d = {adreno[a].name, adreno[a].driver, adreno[a].info,    adreno[a].id,
                             adreno[a].v,    adreno[a].gpu,    SNX_VK_BAN_ANDROID};
            vk_bans_device(&d);
            g_test.nsaid = 0;
            CHECK(vk_bans_filter(&e, say) == 0 && e.count == 1, "the Adreno warnings take no extension out");
            for (int i = 0; i < 4; i++) {
                char what[200];
                int w = said_with("vulkan: a known problem the extension bans do not turn off: ", warns[i].said,
                                  warns[i].source);
                snprintf(what, sizeof what, "%s: %s%s, a warning naming %s", adreno[a].name, warns[i].said,
                         a && !warns[i].turnip ? "not said" : "said", warns[i].source);
                CHECK(a && !warns[i].turnip ? w < 0
                                            : w >= 0 && g_test.warned[w] && strstr(g_test.said[w], adreno[a].name),
                      what);
            }
        }
    }
    /* the rows of Eden's driver bug list the renderer reaches, each a warning at the filter on its driver alone, within
       its bounds and system, and a ban nowhere */
    {
        static const struct {
            uint32_t id, v, system;
            const char *key, *source;
            int said;
        } eden[] = {
            {VK_DRIVER_ID_AMD_PROPRIETARY, MESA(2u, 0u, 302u), SNX_VK_BAN_WINDOWS,
             "VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT", "list:11", 1},
            {VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), SNX_VK_BAN_LINUX, "VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT", NULL,
             0},
            {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4096u), SNX_VK_BAN_WINDOWS,
             "VK_SHADER_STAGE_COMPUTE_BIT", "list:26", 1},
            {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4381u), SNX_VK_BAN_WINDOWS,
             "VK_SHADER_STAGE_COMPUTE_BIT", "list:26", 1},
            {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4382u), SNX_VK_BAN_WINDOWS,
             "VK_SHADER_STAGE_COMPUTE_BIT", NULL, 0},
            {VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, INTEL_WIN(101u, 4095u), SNX_VK_BAN_WINDOWS,
             "VK_SHADER_STAGE_COMPUTE_BIT", NULL, 0},
            {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), SNX_VK_BAN_ANDROID,
             "VkVertexInputAttributeDescription.format", "158a1896ec", 1},
            {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(48u, 0u, 0u), SNX_VK_BAN_ANDROID,
             "VkVertexInputAttributeDescription.format", "158a1896ec", 1},
            {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), SNX_VK_BAN_ANDROID, "maxVertexInputBindings",
             "list:33", 1},
            {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u), SNX_VK_BAN_ANDROID, "maxVertexInputBindings", "list:33", 1},
            {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), SNX_VK_BAN_ANDROID,
             "VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE", "list:34", 1},
            {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u), SNX_VK_BAN_ANDROID,
             "VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE", "list:34", 1},
            {VK_DRIVER_ID_QUALCOMM_PROPRIETARY, MESA(512u, 800u, 48u), SNX_VK_BAN_ANDROID, "vkCmdCopyImageToBuffer",
             "81c817c54d", 1},
            {VK_DRIVER_ID_MESA_TURNIP, MESA(26u, 2u, 99u), SNX_VK_BAN_ANDROID, "vkCmdCopyImageToBuffer", NULL, 0},
            {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(48u, 0u, 0u), SNX_VK_BAN_ANDROID, "VK_MEMORY_PROPERTY_HOST_CACHED_BIT",
             "list:43", 1},
            {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(42u, 0u, 0u), SNX_VK_BAN_ANDROID, "VK_DYNAMIC_STATE_STENCIL_WRITE_MASK",
             "list:44", 1},
            {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(43u, 0u, 0u), SNX_VK_BAN_ANDROID, "VK_DYNAMIC_STATE_STENCIL_WRITE_MASK",
             NULL, 0},
            {VK_DRIVER_ID_ARM_PROPRIETARY, MESA(48u, 0u, 0u), SNX_VK_BAN_ANDROID, "VK_FORMAT_R32G32B32A32_SFLOAT",
             "list:48", 1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_MACOS, "maxVertexInputAttributes", "list:50", 1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_MACOS, "EarlyFragmentTests", "list:51", 1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_MACOS, "HelperInvocation", "list:17", 1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_MACOS, "shaderSampledImageArrayNonUniformIndexing", "list:27",
             1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_MACOS, "OpGroupNonUniformUMax", "list:28", 1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_IOS, "VK_EXT_robustness2.nullDescriptor", "list:52", 1},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_MACOS, "VK_EXT_robustness2.nullDescriptor", NULL, 0},
            {VK_DRIVER_ID_MOLTENVK, 10211u, SNX_VK_BAN_IOS, "HelperInvocation", NULL, 0},
        };
        for (size_t i = 0; i < sizeof eden / sizeof *eden; i++) {
            char what[300], on[200];
            VkExtensionProperties list[1] = {{"VK_KHR_swapchain", 1}};
            SnxVkExtensions e = {list, 1};
            VkBanDevice d = {"a stand-in", "its driver", "its info", eden[i].id, eden[i].v, 0, eden[i].system};
            vk_bans_device(&d);
            g_test.nsaid = 0;
            snprintf(on, sizeof on, "%s on a stand-in", eden[i].key);
            CHECK(vk_bans_filter(&e, say) == 0 && e.count == 1, "a row of Eden's list takes no extension out");
            int w = said_with("vulkan: a known problem the extension bans do not turn off: ", on, eden[i].source);
            snprintf(what, sizeof what, "Eden's list case %zu: %s %s, a warning naming %s", i, eden[i].key,
                     eden[i].said ? "said" : "not said", eden[i].source ? eden[i].source : "nothing");
            CHECK(eden[i].said ? w >= 0 && g_test.warned[w] : w < 0, what);
            if (eden[i].said && w < 0) show_said();
            CHECK(vk_ban_find(eden[i].key) == 0, "and a ban nowhere");
        }
    }
    /* this machine's drivers, RADV and lavapipe: the "off" lines that hold are the ones named here; RADV's warnings
       are the lifted bans, and its prefer lines the ways it takes */
    static const char* const off_here[] = {
        "maxPushConstantsSize",                                   /* lavapipe's windows of constant buffers */
        "VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT", /* RADV's imports, dear on amdgpu */
    };
    static const struct {
        uint32_t id, v;
    } here[] = {{VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u)}, {VK_DRIVER_ID_MESA_LLVMPIPE, MESA(26u, 2u, 6u)}};
    for (size_t i = 0; i < 2; i++) {
        device(here[i].id, here[i].v, 0x73bf, SNX_VK_BAN_LINUX);
        for (uint32_t line = vk_bans_holding(0); line; line = vk_bans_holding(line)) {
            char action[8], key[160], what[320];
            int named = 0;
            vk_ban_field(line, VK_BAN_ACTION, action, sizeof action);
            vk_ban_field(line, VK_BAN_KEY, key, sizeof key);
            for (size_t k = 0; k < sizeof off_here / sizeof *off_here; k++) named |= !strcmp(key, off_here[k]);
            snprintf(what, sizeof what, "line %u (%s) holds for %s 26.2.6 as %s", (unsigned)line, key,
                     vk_ban_driver_name(here[i].id), action);
            CHECK(strcmp(action, "off") || named, what);
        }
    }
}

/* a game's .ini read into the Graphics table as the runtime reads its rows (ini_read) */
static void read_graphics(const char* text) {
    char line[700];
    int graphics = 0;
    while (*text) {
        size_t n = strcspn(text, "\n");
        snprintf(line, sizeof line, "%.*s", (int)n, text);
        text += n + (text[n] == '\n');
        if (line[0] == '[') graphics = !strcmp(line, "[Graphics]");
        char* eq = strchr(line, '=');
        if (!graphics || line[0] == ';' || !eq) continue;
        *eq = 0;
        const IniOpt* o = ini_find(g_graphics_ini, line);
        if (o) ini_read(o, eq + 1);
    }
}

/* vulkan_ban_ignore: its row, a .ini with a key the table has and one with a key it has not, and what each does */
static void check_ignore(void) {
    char err[1024] = "";
    const IniOpt* o = ini_find(g_graphics_ini, "vulkan_ban_ignore");
    CHECK(o && o->type == INI_TEXT && o->def && !o->def[0] && (o->flags & INI_STARTUP) &&
              sizeof g_settings.vulkan_ban_ignore == 512,
          "vulkan_ban_ignore is a startup text of the Graphics table, empty by default");
    /* a key the table has: present_id2 stays in an NVIDIA 590's list, and the log says over which ban */
    read_graphics("[Display]\nfullscreen=0\n[Graphics]\nvulkan_ban_ignore=VK_KHR_present_id2\n");
    CHECK(!strcmp(g_settings.vulkan_ban_ignore, "VK_KHR_present_id2"), "vulkan_ban_ignore reads from the .ini");
    CHECK(vk_bans_load(snx_vk_extension_bans_text, err, sizeof err), err);
    CHECK(vk_bans_ignore(g_settings.vulkan_ban_ignore, err, sizeof err), err);
    VkExtensionProperties list[2] = {{"VK_KHR_present_id2", 1}, {"VK_KHR_present_wait2", 1}};
    SnxVkExtensions e = {list, 2};
    VkBanDevice nv = {"NVIDIA GeForce RTX 3060", "NVIDIA", "590.48.01",     VK_DRIVER_ID_NVIDIA_PROPRIETARY,
                      NV(590u, 48u, 1u),         0x2503,   SNX_VK_BAN_LINUX};
    vk_bans_device(&nv);
    g_test.nsaid = 0;
    vk_bans_ignored(say);
    CHECK(vk_bans_filter(&e, say) == 0 && e.count == 2, "the ban vulkan_ban_ignore goes over takes nothing out");
    int over = said_with("vulkan: VK_KHR_present_id2 is not banned on NVIDIA GeForce RTX 3060 (NVIDIA, 590.48.01, "
                         "driver version 590.48.01): vulkan_ban_ignore=VK_KHR_present_id2 goes over the ban: NVIDIA's "
                         "driver before 595.0.0 hangs games",
                         "extension_bans.txt:", NULL);
    CHECK(over >= 0 && g_test.warned[over], "the key gone over is a warning with the value and the ban");
    CHECK(said_with("VK_KHR_present_id2 is off", NULL, NULL) < 0, "and not said off");
    vk_bans_unclaimed(say);
    CHECK(count_with("VK_KHR_present_id2") == 1, "one line names present_id2 in all");
    if (count_with("VK_KHR_present_id2") != 1) show_said();
    /* the same key where no ban on it holds: said plainly, no warning */
    VkBanDevice nv595 = nv;
    nv595.driver_version = NV(595u, 0u, 0u);
    nv595.driver_info = "595.0.00";
    vk_bans_device(&nv595);
    g_test.nsaid = 0;
    vk_bans_ignored(say);
    CHECK(
        g_test.nsaid == 1 && !g_test.warned[0] &&
            said_with("vulkan: VK_KHR_present_id2 is not banned on NVIDIA GeForce RTX 3060 (NVIDIA, 595.0.00, driver "
                      "version 595.0.00), with or without vulkan_ban_ignore=VK_KHR_present_id2: no off or prefer line "
                      "on it holds there",
                      NULL, NULL) >= 0,
        "a key no ban holds for says so");
    if (g_test.nsaid != 1) show_said();
    /* the setting's own ban: dynamic vertex input on NVIDIA 575 holds no more */
    CHECK(vk_bans_ignore("VK_EXT_vertex_input_dynamic_state", err, sizeof err), err);
    VkBanDevice nv575 = nv;
    nv575.driver_version = NV(575u, 64u, 5u);
    vk_bans_device(&nv575);
    CHECK(vk_ban_find("VK_EXT_vertex_input_dynamic_state") == 0, "vulkan_ban_ignore goes over an owned ban too");
    CHECK(vk_bans_ignore("", err, sizeof err) && vk_ban_find("VK_EXT_vertex_input_dynamic_state") != 0,
          "an empty vulkan_ban_ignore lets every ban hold again");

    /* the Settings' boxes for it (settings.txt's boxes bans), made from the table itself: each is a key it has */
    CHECK(o && (o->flags & INI_BOXES) && o->words && *o->words, "vulkan_ban_ignore has a box for each ban's key");
    int keys = 0;
    for (const char* c = o && o->words ? o->words : ""; *c; keys++) {
        char key[128];
        size_t n = strcspn(c, "=");
        CHECK(n < sizeof key && c[n] == '=', "each box is a key and its label");
        snprintf(key, sizeof key, "%.*s", (int)n, c);
        CHECK(vk_bans_ignore(key, err, sizeof err), err);
        c += strcspn(c, "|");
        if (*c) c++;
    }
    CHECK(keys >= 50, "a box for every key of the table");
    /* a key the table has not: refused with the key and the nearest ones it has */
    read_graphics("[Graphics]\nvulkan_ban_ignore=VK_KHR_present_id\n");
    CHECK(!strcmp(g_settings.vulkan_ban_ignore, "VK_KHR_present_id"), "the wrong key reads from the .ini as written");
    CHECK(!vk_bans_ignore(g_settings.vulkan_ban_ignore, err, sizeof err) &&
              strstr(err, "vulkan_ban_ignore=VK_KHR_present_id: VK_KHR_present_id is no key of the extension bans; "
                          "the nearest it has: VK_KHR_present_id2,"),
          err);
    CHECK(!vk_bans_ignore("shaderFloat16, VK_EXT_custom_border_colour", err, sizeof err) &&
              strstr(err, ": VK_EXT_custom_border_colour is no key of the extension bans; the nearest it has: "
                          "VK_EXT_custom_border_color,"),
          err);
    char longer[600];
    memset(longer, 'a', sizeof longer - 1);
    longer[sizeof longer - 1] = 0;
    CHECK(!vk_bans_ignore(longer, err, sizeof err) &&
              strstr(err, "vulkan_ban_ignore is 599 bytes, past the 511 it holds"),
          err);

    /* the stand-in table: an off feature and an off extension gone over, a warning's key, separators */
    CHECK(vk_bans_load(g_table, err, sizeof err), err);
    CHECK(vk_bans_ignore(" featureD ,, VK_EXT_b,featureF ", err, sizeof err), err);
    VkExtensionProperties radv[2] = {{"VK_EXT_b", 1}, {"VK_EXT_j", 1}};
    SnxVkExtensions er = {radv, 2};
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 0u, 4u), 0x73bf, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    vk_bans_ignored(say);
    CHECK(said_with("vulkan: featureD is not banned on", "goes over the ban: RADV up to 26.0.99", NULL) >= 0 &&
              said_with("vulkan: VK_EXT_b is not banned on",
                        "vulkan_ban_ignore= featureD ,, VK_EXT_b,featureF  goes over the ban: RADV from 25.0.3",
                        NULL) >= 0 &&
              said_with("vulkan: featureF is not banned on", "no off or prefer line on it holds there", NULL) >= 0 &&
              g_test.nsaid == 3,
          "each key of the list said once, with the value as given");
    if (g_test.nsaid != 3) show_said();
    g_test.nsaid = 0;
    CHECK(vk_bans_filter(&er, say) == 1 && er.count == 1 && !strcmp(radv[0].extensionName, "VK_EXT_b"),
          "the filter leaves VK_EXT_b, which both its lines ban, and takes VK_EXT_j");
    CHECK(vk_ban("featureD", 1, say) == 0 && said_with("featureD is off", NULL, NULL) < 0, "featureD stays on unsaid");
    vk_bans_unclaimed(say);
    CHECK(said_with("VK_EXT_b", NULL, NULL) < 0 && said_with("featureD", NULL, NULL) < 0,
          "a ban gone over is no unclaimed one");
    CHECK(vk_bans_load(g_table, err, sizeof err) && vk_ban_find("featureD") == 6,
          "a new load lets every ban hold again");
}

/* prefer lines: the way a key names taken on the drivers listed and no other, said where the device can take it;
   they ban nothing, the filter leaves their extension in and says nothing, and vulkan_ban_ignore goes over them */
static void check_prefer(void) {
    static const char table[] =
        HEAD "wayA | prefer | radv | * | any | * | runs wayA 9.7% faster | src a | headless: | never | way_a=0\n"
             "wayA | prefer | nvidia | >= 580.0.0 | linux | * | runs wayA faster | src n | headless: | never | -\n"
             "VK_EXT_p | prefer | radv | * | any | * | runs p faster | src p | headless: | never | -\n"
             "featureQ | off | radv | * | any | * | breaks q | src q | headless: | never | -\n";
    char err[512] = "";
    CHECK(vk_bans_load(table, err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0x73df, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    CHECK(vk_prefer("wayA", 1, say) == 2 && g_test.nsaid == 1 && !g_test.warned[0] &&
              said_with("vulkan: wayA is preferred on AMD Radeon RX 6800 (RADV NAVI21) (radv, Mesa 26.0.4, driver "
                        "version 26.2.6): RADV runs wayA 9.7% faster (src a; extension_bans.txt:2)",
                        NULL, NULL) == 0,
          "RADV takes wayA, said with the line's text and number");
    if (g_test.nsaid != 1) show_said();
    g_test.nsaid = 0;
    CHECK(vk_prefer("wayA", 0, say) == 0 && !g_test.nsaid, "a device that can't take the way takes none, unsaid");
    CHECK(vk_ban_find("wayA") == 0 && vk_ban("wayA", 1, say) == 0 && !g_test.nsaid, "a prefer line bans nothing");
    CHECK(vk_prefer("featureQ", 1, say) == 0 && vk_prefer("wayB", 1, say) == 0 && !g_test.nsaid,
          "an off line, and a key the table has not, prefer nothing");
    VkExtensionProperties list[1] = {{"VK_EXT_p", 1}};
    SnxVkExtensions e = {list, 1};
    CHECK(vk_bans_filter(&e, say) == 0 && e.count == 1 && !g_test.nsaid,
          "the filter leaves a preferred extension in and says nothing of it");
    vk_bans_features_say(say);
    vk_bans_say("VK_EXT_p", say);
    vk_bans_unclaimed(say);
    CHECK(said_with("wayA", NULL, NULL) < 0 && said_with("VK_EXT_p", NULL, NULL) < 0,
          "no warning and no unclaimed ban is a prefer line's");
    CHECK(vk_prefer("VK_EXT_p", 1, say) == 4, "an extension's own way is asked like a feature's");
    static const struct {
        uint32_t id, v, system, line;
    } cases[] = {
        {VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, MESA(26u, 2u, 6u), SNX_VK_BAN_LINUX, 0},
        {VK_DRIVER_ID_AMD_PROPRIETARY, MESA(2u, 0u, 302u), SNX_VK_BAN_WINDOWS, 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(575u, 64u, 5u), SNX_VK_BAN_LINUX, 0},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 0u, 0u), SNX_VK_BAN_LINUX, 3},
        {VK_DRIVER_ID_NVIDIA_PROPRIETARY, NV(580u, 0u, 0u), SNX_VK_BAN_WINDOWS, 0},
        {VK_DRIVER_ID_MESA_RADV, MESA(23u, 0u, 0u), SNX_VK_BAN_FREEBSD, 2},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char what[160];
        device(cases[i].id, cases[i].v, 0, cases[i].system);
        uint32_t line = vk_prefer("wayA", 1, say);
        snprintf(what, sizeof what, "case %zu: wayA preferred by line %u, got %u", i, (unsigned)cases[i].line,
                 (unsigned)line);
        CHECK(line == cases[i].line, what);
    }
    /* vulkan_ban_ignore goes over a prefer line: the way is not taken, and the line that says so names it */
    CHECK(vk_bans_ignore("wayA", err, sizeof err), err);
    device(VK_DRIVER_ID_MESA_RADV, MESA(26u, 2u, 6u), 0x73df, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    CHECK(vk_prefer("wayA", 1, say) == 0 && !g_test.nsaid, "vulkan_ban_ignore=wayA leaves wayA untaken");
    vk_bans_ignored(say);
    CHECK(g_test.nsaid == 1 && g_test.warned[0] &&
              said_with("vulkan: wayA is not preferred on",
                        "vulkan_ban_ignore=wayA goes over the preference: RADV "
                        "runs wayA 9.7% faster (src a; extension_bans.txt:2)",
                        NULL) == 0,
          "and the log says which preference it goes over");
    if (g_test.nsaid != 1) show_said();
    device(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, MESA(26u, 2u, 6u), 0, SNX_VK_BAN_LINUX);
    g_test.nsaid = 0;
    vk_bans_ignored(say);
    CHECK(said_with("vulkan: wayA is not banned on", "no off or prefer line on it holds there", NULL) == 0,
          "where no line on the key holds, the log says that");
}

/* The ways the code chose by driver or vendor before the table's prefer and off lines took them: for each driver the
   table names, on each system, the line's answer is the old rule's. A row is a key, how it is asked, and the rule as
   the code had it, by VkDriverId and system (the vendor of a driver's GPUs where the rule read vendorID) */
static int nvidia_or_amd(uint32_t id, uint32_t system) {
    (void)system;
    /* vendorID 0x10DE: NVIDIA's driver and NVK; 0x1002: AMD's driver, AMDVLK and RADV */
    return id == VK_DRIVER_ID_NVIDIA_PROPRIETARY || id == VK_DRIVER_ID_MESA_NVK || id == VK_DRIVER_ID_AMD_PROPRIETARY ||
           id == VK_DRIVER_ID_AMD_OPEN_SOURCE || id == VK_DRIVER_ID_MESA_RADV;
}
static int nvidia_only(uint32_t id, uint32_t system) {
    (void)system;
    return id == VK_DRIVER_ID_NVIDIA_PROPRIETARY;
}
static int radv_only(uint32_t id, uint32_t system) {
    (void)system;
    return id == VK_DRIVER_ID_MESA_RADV;
}
static int anv_only(uint32_t id, uint32_t system) {
    (void)system;
    return id == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
}
static int lavapipe_only(uint32_t id, uint32_t system) {
    (void)system;
    return id == VK_DRIVER_ID_MESA_LLVMPIPE;
}
static int amdgpu_drivers(uint32_t id, uint32_t system) {
    return id == VK_DRIVER_ID_MESA_RADV || id == VK_DRIVER_ID_AMD_OPEN_SOURCE ||
           (id == VK_DRIVER_ID_AMD_PROPRIETARY && system == SNX_VK_BAN_LINUX);
}
static int nvidia_unix(uint32_t id, uint32_t system) {
    /* #ifndef _WIN32: every system the table names but Windows. A system it names none of (0) made them one at a
       time too, and no line can say so: NVIDIA's driver runs on none of those */
    return id == VK_DRIVER_ID_NVIDIA_PROPRIETARY && system && system != SNX_VK_BAN_WINDOWS;
}
static int moltenvk_only(uint32_t id, uint32_t system) {
    (void)system;
    return id == VK_DRIVER_ID_MOLTENVK;
}
static void check_choices(void) {
    static const struct {
        const char* key;
        int prefer; /* asked with vk_prefer, else with vk_ban_find */
        int (*was)(uint32_t id, uint32_t system);
    } rules[] = {
        {"VK_EXT_fragment_shader_interlock.fragmentShaderPixelInterlock", 1, nvidia_or_amd},
        {"Location", 1, nvidia_only},
        {"OpGroupNonUniformShuffleXor", 1, radv_only},
        {"VK_MEMORY_PROPERTY_HOST_CACHED_BIT", 1, anv_only},
        {"maxPushConstantsSize", 0, lavapipe_only},
        {"VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT", 0, amdgpu_drivers},
        {"vkCreateGraphicsPipelines", 0, nvidia_unix},
        {"vkCreatePipelineCache", 0, moltenvk_only},
    };
    static const uint32_t systems[] = {0,
                                       SNX_VK_BAN_LINUX,
                                       SNX_VK_BAN_ANDROID,
                                       SNX_VK_BAN_WINDOWS,
                                       SNX_VK_BAN_MACOS,
                                       SNX_VK_BAN_IOS,
                                       SNX_VK_BAN_FREEBSD,
                                       SNX_VK_BAN_OPENBSD,
                                       SNX_VK_BAN_NETBSD};
    char err[512] = "";
    unsigned drivers = 0;
    CHECK(vk_bans_load(snx_vk_extension_bans_text, err, sizeof err), err);
    for (uint32_t id = 1; id < 64; id++) {
        const char* name = vk_ban_driver_name(id);
        if (!name) continue;
        drivers++;
        for (size_t s = 0; s < sizeof systems / sizeof *systems; s++)
            for (size_t r = 0; r < sizeof rules / sizeof *rules; r++) {
                char what[320];
                /* a version no line's bounds leave out would hide a line that holds for some: both ends */
                for (uint32_t v = 0; v < 2; v++) {
                    device(id, v ? 0xffffffffu : 0u, 0x73df, systems[s]);
                    g_test.nsaid = 0;
                    int now = (rules[r].prefer ? vk_prefer(rules[r].key, 1, say) : vk_ban_find(rules[r].key)) != 0;
                    int was = rules[r].was(id, systems[s]);
                    snprintf(what, sizeof what, "%s on %s, system %#x, version %#x: the code chose %d, the table %d",
                             rules[r].key, name, (unsigned)systems[s], v ? 0xffffffffu : 0u, was, now);
                    CHECK(now == was, what);
                }
            }
    }
    CHECK(drivers >= 30, "every driver the table names was asked");
}

/* text as a whole file */
static int read_table(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        printf("error\t%s can't be opened\n", path);
        return 0;
    }
    size_t n = fread(g_test.table, 1, sizeof g_test.table - 1, f);
    int more = fgetc(f) != EOF;
    fclose(f);
    g_test.table[n] = 0;
    if (more) printf("error\t%s is past the %zu bytes this reads\n", path, sizeof g_test.table - 1);
    return !more;
}

/* the lines that hold for the device given, a line each: ban, line, key, action, whether the device has the extension
   (yes, no, or - for a feature), retest, checked, override, why */
static void print_holding(const SnxVkExtensions* e) {
    for (uint32_t line = vk_bans_holding(0); line; line = vk_bans_holding(line)) {
        char f[VK_BAN_FIELDS][600], why[1200];
        for (int i = 0; i < VK_BAN_FIELDS; i++) vk_ban_field(line, i, f[i], sizeof f[i]);
        vk_ban_why(line, why, sizeof why);
        int extension = !strncmp(f[VK_BAN_KEY], "VK_", 3) && !strchr(f[VK_BAN_KEY], '.') &&
                        strpbrk(f[VK_BAN_KEY], "abcdefghijklmnopqrstuvwxyz");
        const char* has = !extension || !e ? "-" : snx_vk_extensions_has(e, f[VK_BAN_KEY]) ? "yes" : "no";
        printf("ban\t%u\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", (unsigned)line, f[VK_BAN_KEY], f[VK_BAN_ACTION], has,
               f[VK_BAN_RETEST], f[VK_BAN_CHECKED], f[VK_BAN_OVERRIDE], why);
    }
}

static int load_for_use(const char* path) {
    char err[512];
    if (path && !read_table(path)) return 0;
    if (!vk_bans_load(path ? g_test.table : snx_vk_extension_bans_text, err, sizeof err)) {
        printf("error\t%s\n", err);
        return 0;
    }
    return 1;
}

/* this machine's devices, each with the lines that hold for it */
static int run_devices(const char* path) {
    if (!load_for_use(path)) return 2;
    if (volkInitialize() != VK_SUCCESS) {
        printf("error\tno Vulkan loader\n");
        return 2;
    }
    SnxVkInstanceInfo info = {.app_name = "snx-test-vk-bans", .portability = true};
    SnxVkInstance made;
    VkResult r = snx_vk_instance_create(&info, &made);
    if (r != VK_SUCCESS) {
        printf("error\tvkCreateInstance: %s\n", snx_vk_result_str(r));
        return 2;
    }
    VkPhysicalDevice phys[16];
    uint32_t n = 16;
    r = vkEnumeratePhysicalDevices(made.instance, &n, phys);
    if (r < 0) n = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceDriverProperties dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 pp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
        vkGetPhysicalDeviceProperties2(phys[i], &pp);
        char version[32];
        const char* driver = vk_ban_driver_name((uint32_t)dp.driverID);
        vk_driver_version_text((uint32_t)dp.driverID, pp.properties.driverVersion, version, sizeof version);
        printf("device\t%u\t%s\t%s\t%s\t%s\t%s\t%#x\n", (unsigned)i, pp.properties.deviceName, driver ? driver : "?",
               version, dp.driverName, dp.driverInfo, (unsigned)pp.properties.deviceID);
        VkBanDevice d = {pp.properties.deviceName,    dp.driverName,          dp.driverInfo,  (uint32_t)dp.driverID,
                         pp.properties.driverVersion, pp.properties.deviceID, vk_ban_system()};
        SnxVkExtensions e;
        int listed = snx_vk_device_extensions(phys[i], &e);
        vk_bans_device(&d);
        print_holding(listed ? &e : NULL);
        if (listed) snx_vk_extensions_free(&e);
    }
    if (!n) printf("error\tno Vulkan device\n");
    snx_vk_instance_free(&made);
    return n ? 0 : 2;
}

/* the lines that hold for a driver given by hand */
static int run_match(int argc, char** argv, const char* path) {
    static const char* const systems[] = {"linux", "android", "windows", "macos",
                                          "ios",   "freebsd", "openbsd", "netbsd"};
    uint32_t id = argc > 0 ? vk_ban_driver_id(argv[0]) : 0, v = 0, system = vk_ban_system(), gpu = 0;
    char why[256];
    if (!id || argc < 2 || !vk_ban_parse_version(id, argv[1], &v, why, sizeof why)) {
        printf("error\t--match takes a driver the table names, its version in its numbering (%s), a system and a "
               "deviceID\n",
               id ? why : "the driver first");
        return 2;
    }
    if (argc > 2) {
        system = 0;
        for (uint32_t s = 0; s < 8; s++)
            if (!strcmp(argv[2], systems[s])) system = 1u << s;
        if (!system) {
            printf("error\tsystem %s is none of linux, android, windows, macos, ios, freebsd, openbsd and netbsd\n",
                   argv[2]);
            return 2;
        }
    }
    if (argc > 3) gpu = (uint32_t)strtoul(argv[3], NULL, 16);
    if (!load_for_use(path)) return 2;
    char version[32];
    vk_driver_version_text(id, v, version, sizeof version);
    printf("device\t-\t(given)\t%s\t%s\t%s\t-\t%#x\n", argv[0], version, argc > 2 ? argv[2] : "this system",
           (unsigned)gpu);
    VkBanDevice d = {"(given)", argv[0], argv[1], id, v, gpu, system};
    vk_bans_device(&d);
    print_holding(NULL);
    return 0;
}

int main(int argc, char** argv) {
    const char* table = NULL;
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--table")) table = argv[i + 1];
    if (argc > 1 && !strcmp(argv[1], "--devices")) return run_devices(table);
    if (argc > 1 && !strcmp(argv[1], "--match")) {
        int n = 0;
        while (2 + n < argc && strcmp(argv[2 + n], "--table")) n++;
        return run_match(n, argv + 2, table);
    }
    if (argc == 3 && !strcmp(argv[1], "--check")) {
        if (!load_for_use(argv[2])) return 1;
        printf("ok\t%s reads\n", argv[2]);
        return 0;
    }
    if (argc > 1) {
        printf("error\tunknown arguments: --devices, --match DRIVER VERSION [SYSTEM [DEVICEID]], --check FILE, and "
               "--table FILE with the first two\n");
        return 2;
    }
    check_errors();
    check_versions();
    check_any_driver();
    check_matching();
    check_filter();
    check_settings();
    check_lacking();
    check_quiet();
    check_shipped();
    check_prefer();
    check_choices();
    ini_set_say(say_ini);
    check_ignore();
    printf("%s: %u checks, %u failed\n", g_test.failures ? "FAIL" : "PASS", g_test.checks, g_test.failures);
    return g_test.failures != 0;
}
