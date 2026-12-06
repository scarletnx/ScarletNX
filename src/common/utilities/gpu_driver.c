/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* gpu_driver.h. meta.json's fields and its size limit, and the check of a device that loads packages, after Eden's
   GpuDriverMetadata.kt and native.cpp (SupportsCustomDriver); the rest is ScarletNX's */
#include "common/utilities/gpu_driver.h"
#include "common/utilities/common.h"
#include "common/utilities/c_locale.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif
#ifdef __linux__ /* Android too: a render node's kernel driver, asked by DRM's version ioctl */
#include <drm/drm.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#endif
#ifdef __ANDROID__
#include <android/api-level.h>
#endif

/* a field's text: a string as it is, a number as JSON writes it; 1, else 0 with why naming the key, its value and why */
static int field(yyjson_val* root, const char* key, int needed, char* out, size_t size, char* why, size_t why_size) {
    yyjson_val* item = yyjson_obj_get(root, key);
    const char* text = NULL;
    char number[64], *shown;
    out[0] = 0;
    if (!item) {
        if (needed) snprintf(why, why_size, "meta.json has no %s", key);
        return !needed;
    }
    if (yyjson_is_str(item))
        text = yyjson_get_str(item);
    else if (yyjson_is_num(item)) {
        snx_snprintf_c(number, sizeof number, "%.17g", yyjson_get_num(item));
        text = number;
    } else {
        shown = yyjson_val_write(item, 0, NULL);
        snprintf(why, why_size, "meta.json's %s is %s, not a text", key, shown ? shown : "a value it cannot write");
        free(shown);
        return 0;
    }
    if (strlen(text) >= size) {
        snprintf(why, why_size, "meta.json's %s is %zu bytes, over the %zu it takes", key, strlen(text), size - 1);
        return 0;
    }
    if (needed && !text[0]) {
        snprintf(why, why_size, "meta.json's %s is empty", key);
        return 0;
    }
    memcpy(out, text, strlen(text) + 1);
    return 1;
}

int snx_gpu_driver_meta(const char* text, size_t n, SnxGpuDriverMeta* meta, char* why, size_t size) {
    yyjson_read_err err;
    yyjson_doc* doc;
    yyjson_val *root, *api;
    char* shown;
    int ok;
    memset(meta, 0, sizeof *meta);
    if (n > SNX_GPU_DRIVER_META_MAX) {
        snprintf(why, size, "meta.json is %zu bytes, over the %d a driver's takes", n, SNX_GPU_DRIVER_META_MAX);
        return 0;
    }
    doc = yyjson_read_opts((char*)text, n, YYJSON_READ_NOFLAG, NULL, &err);
    if (!doc) {
        if (err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION)
            snprintf(why, size, "no memory to read meta.json's %zu bytes", n);
        else
            snprintf(why, size, "meta.json is not JSON near byte %zu of %zu", err.pos, n);
        return 0;
    }
    root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        snprintf(why, size, "meta.json is not a JSON object");
        yyjson_doc_free(doc);
        return 0;
    }
    ok = field(root, "name", 1, meta->name, sizeof meta->name, why, size) &&
         field(root, "libraryName", 1, meta->library, sizeof meta->library, why, size) &&
         field(root, "description", 0, meta->description, sizeof meta->description, why, size) &&
         field(root, "author", 0, meta->author, sizeof meta->author, why, size) &&
         field(root, "vendor", 0, meta->vendor, sizeof meta->vendor, why, size) &&
         field(root, "driverVersion", 0, meta->driver_version, sizeof meta->driver_version, why, size) &&
         field(root, "packageVersion", 0, meta->package_version, sizeof meta->package_version, why, size);
    api = yyjson_obj_get(root, "minApi");
    if (ok && !api) {
        snprintf(why, size, "meta.json has no minApi");
        ok = 0;
    } else if (ok && (!yyjson_is_num(api) || yyjson_get_num(api) < 0 || yyjson_get_num(api) > 1000 ||
                      yyjson_get_num(api) != (double)(int)yyjson_get_num(api))) {
        shown = yyjson_val_write(api, 0, NULL);
        snprintf(why, size, "meta.json's minApi is %s, not an Android API level (a whole number)",
                 shown ? shown : "a value it cannot write");
        free(shown);
        ok = 0;
    } else if (ok)
        meta->min_api = (int)yyjson_get_num(api);
    /* the hook opens it by name in the package's folder: a file name, which a path in it would leave */
    if (ok && (strchr(meta->library, '/') || strchr(meta->library, '\\') || meta->library[0] == '.' ||
               !snx_ends_with_nocase(meta->library, ".so") || strlen(meta->library) < 4)) {
        snprintf(why, size,
                 "meta.json's libraryName \"%s\" is not a library's file name (a name ending in .so, no "
                 "folder)",
                 meta->library);
        ok = 0;
    }
    yyjson_doc_free(doc);
    return ok;
}

char* snx_gpu_drivers_dir(void) {
    char *data = snx_user_dir(SNX_USER_DATA), *dir = data ? snx_path_join(data, SNX_GPU_DRIVERS_DIR) : NULL;
    free(data);
    return dir;
}

static int id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ||
           c == '_';
}
int snx_gpu_driver_id_valid(const char* id) {
    size_t i, n = id ? strlen(id) : 0;
    if (!n || n > 96 || id[0] == '.') return 0;
    for (i = 0; i < n; ++i)
        if (!id_char(id[i])) return 0;
    return 1;
}
int snx_gpu_driver_id(const char* file, char* id, size_t size, char* why, size_t why_size) {
    const char* leaf = file;
    size_t i, n;
    for (const char* s = file; *s; ++s)
        if (*s == '/' || *s == '\\' || *s == ':') leaf = s + 1;
    n = strlen(leaf);
    if (n >= 10 && snx_ends_with_nocase(leaf, ".adpkg.zip"))
        n -= 10;
    else if (n >= 4 && snx_ends_with_nocase(leaf, ".zip"))
        n -= 4;
    while (n && leaf[0] == '.') { /* a hidden name stays visible: the leading dots go */
        ++leaf;
        --n;
    }
    if (!n || n > 96 || n >= size) {
        snprintf(why, why_size, "\"%s\" makes no folder name: %zu characters, from 1 to %d", file, n,
                 size - 1 < 96 ? (int)(size - 1) : 96);
        return 0;
    }
    for (i = 0; i < n; ++i) id[i] = id_char(leaf[i]) ? leaf[i] : '_';
    id[n] = 0;
    return 1;
}

int snx_gpu_driver_elf(const unsigned char* head, size_t n, char* why, size_t size) {
    unsigned machine;
    if (n < 20 || memcmp(head, "\177ELF", 4)) {
        snprintf(why, size, "is not an ELF library (it starts %02x %02x %02x %02x)", n > 0 ? head[0] : 0,
                 n > 1 ? head[1] : 0, n > 2 ? head[2] : 0, n > 3 ? head[3] : 0);
        return 0;
    }
    machine = head[5] == 2 ? (unsigned)head[18] << 8 | head[19] : (unsigned)head[19] << 8 | head[18];
    if (head[4] != 2 || machine != 183) {
        snprintf(why, size, "is a %d-bit library for machine %u, not arm64's (64-bit, machine 183)",
                 head[4] == 1   ? 32
                 : head[4] == 2 ? 64
                                : 0,
                 machine);
        return 0;
    }
    return 1;
}

/* the render node whose kernel driver is amdgpu, as Mesa's RADV looks for its device (it takes each node of /dev/dri
   and keeps the one DRM's version names amdgpu); else the first node there is, with its driver or with why it did not
   answer */
void snx_gpu_driver_render_node(SnxGpuDriverHost* host) {
    host->amdgpu = 0;
    host->render[0] = 0;
#ifdef __linux__
    /* DRM's render nodes are minors 128 to 191 */
    for (int minor = 128; minor < 192 && !host->amdgpu; ++minor) {
        char path[32], name[32] = "", said[sizeof host->render];
        struct drm_version version = {.name = name, .name_len = sizeof name - 1};
        int fd, failed;
        snprintf(path, sizeof path, "/dev/dri/renderD%d", minor);
        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0 && errno == ENOENT) continue;
        failed = fd < 0 || ioctl(fd, DRM_IOCTL_VERSION, &version) != 0;
        if (failed)
            snprintf(said, sizeof said, "%s did not %s: %s", path, fd < 0 ? "open" : "name its kernel driver",
                     strerror(errno));
        else {
            name[version.name_len < sizeof name ? version.name_len : sizeof name - 1] = 0;
            snprintf(said, sizeof said, "%s, kernel driver %s", path, name);
            host->amdgpu = !strcmp(name, "amdgpu");
        }
        if (fd >= 0) close(fd);
        if (host->amdgpu || !host->render[0]) memcpy(host->render, said, sizeof said);
    }
#endif
}

void snx_gpu_driver_host(SnxGpuDriverHost* host) {
    memset(host, 0, sizeof *host);
#if defined(__ANDROID__)
    host->system = "Android";
    host->api = android_get_device_api_level();
#elif defined(_WIN32)
    host->system = "Windows";
#elif defined(__APPLE__)
#if defined(SNX_IOS)
    host->system = "iOS";
#else
    host->system = "macOS";
#endif
#elif defined(__linux__)
    host->system = "Linux";
#elif defined(__FreeBSD__)
    host->system = "FreeBSD";
#else
    host->system = "this system";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    host->arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    host->arch = "x86_64";
#elif defined(__powerpc64__)
    host->arch = "ppc64";
#elif defined(__riscv)
    host->arch = "riscv64";
#elif defined(__mips64)
    host->arch = "mips64";
#elif defined(__s390x__)
    host->arch = "s390x";
#else
    host->arch = "this CPU";
#endif
#if defined(__unix__) || defined(__APPLE__)
    host->kgsl = access("/dev/kgsl-3d0", F_OK) == 0;
    host->mali = access("/dev/mali0", F_OK) == 0 || access("/dev/mali", F_OK) == 0; /* panvk's kbase opens mali0 */
#endif
#ifdef __ANDROID__ /* elsewhere no package loads whatever the GPU is, and opening a node wakes a GPU that sleeps */
    if (!host->kgsl && !host->mali) snx_gpu_driver_render_node(host);
#endif
#if defined(__ANDROID__) && defined(__aarch64__)
    host->built = 1;
#endif
}

SnxGpuDriverLack snx_gpu_driver_lack(const SnxGpuDriverHost* host) {
    if (strcmp(host->system, "Android")) return SNX_GPU_DRIVER_NOT_ANDROID;
    if (strcmp(host->arch, "arm64")) return SNX_GPU_DRIVER_NOT_ARM64;
    if (!host->kgsl && !host->mali && !host->amdgpu) return SNX_GPU_DRIVER_NO_GPU;
    if (host->api < SNX_GPU_DRIVER_MIN_API) return SNX_GPU_DRIVER_OLD_ANDROID;
    return host->built ? SNX_GPU_DRIVER_LOADS : SNX_GPU_DRIVER_NOT_BUILT;
}

/* host's GPU as a line names it: the kernel driver found, or what was found in place of the three a package drives */
static void gpu_text(const SnxGpuDriverHost* host, char* out, size_t size) {
    if (host->kgsl)
        snprintf(out, size, "Adreno GPU (/dev/kgsl-3d0)");
    else if (host->mali)
        snprintf(out, size, "Mali GPU (/dev/mali0 or /dev/mali)");
    else if (host->amdgpu)
        snprintf(out, size, "Xclipse GPU (%s)", host->render);
    else
        snprintf(out, size, "no Adreno GPU (no /dev/kgsl-3d0), no Mali GPU (/dev/mali0) and no Xclipse GPU (%s)",
                 host->render[0] ? host->render : "no render node in /dev/dri");
}

int snx_gpu_driver_loads(const SnxGpuDriverHost* host, char* what, size_t size) {
    char device[320], gpu[224];
    SnxGpuDriverLack lack = snx_gpu_driver_lack(host);
    if (lack == SNX_GPU_DRIVER_NOT_ANDROID)
        snprintf(device, sizeof device, "%s %s", host->system, host->arch);
    else {
        gpu_text(host, gpu, sizeof gpu);
        snprintf(device, sizeof device, "Android API %d, %s, %s", host->api, host->arch, gpu);
    }
    if (lack == SNX_GPU_DRIVER_LOADS)
        snprintf(what, size, "This device: %s: custom drivers load.", device);
    else if (lack == SNX_GPU_DRIVER_OLD_ANDROID)
        snprintf(what, size, "This device: %s: custom drivers load on Android 9 (API %d) or newer.", device,
                 SNX_GPU_DRIVER_MIN_API);
    else if (lack == SNX_GPU_DRIVER_NOT_BUILT)
        snprintf(what, size, "This device: %s: this build of ScarletNX carries no loader for custom drivers.", device);
    else
        snprintf(what, size,
                 "This device: %s: custom drivers load on Android 9 (API %d) or newer, arm64, with an Adreno GPU "
                 "(/dev/kgsl-3d0), a Mali GPU (/dev/mali0) or an Xclipse GPU (a render node of the amdgpu kernel "
                 "driver). Games here use the system driver.",
                 device, SNX_GPU_DRIVER_MIN_API);
    return lack == SNX_GPU_DRIVER_LOADS;
}

void snx_gpu_driver_no_device(const char* id, const char* name, const SnxGpuDriverHost* host, char* out, size_t size) {
    char gpu[224];
    gpu_text(host, gpu, sizeof gpu);
    snprintf(out, size,
             "GPU driver %s (%s) lists no Vulkan device on this device's %s: the package is for another GPU, or "
             "does not drive this model. Pick the System driver, or a package for this GPU, in Settings > App > GPU "
             "Drivers",
             id, name, gpu);
}

/* a folder of path, its first len bytes, is dir by its device and inode */
static int mapped_under(const char* path, size_t len, const char* dir) {
    char folder[4096];
    if (len >= sizeof folder) return 0;
    memcpy(folder, path, len);
    folder[len] = 0;
    for (char* cut = strrchr(folder, '/'); cut && cut > folder; cut = strrchr(folder, '/')) {
        *cut = 0;
        if (snx_same_file(folder, dir)) return 1;
    }
    return 0;
}

int snx_gpu_driver_mapped(const char* maps, const char* dir) {
    const char* last = NULL;
    size_t n = strlen(dir), last_len = 0;
    while (n > 1 && dir[n - 1] == '/') --n;
    for (const char* line = maps; line && *line;) {
        const char* end = strchr(line, '\n');
        const char* path = memchr(line, '/', end ? (size_t)(end - line) : strlen(line));
        size_t len = end ? (size_t)(end - line) : strlen(line);
        /* the path is the line's last field, the only one starting with '/' */
        if (path && (size_t)(line + len - path) > n && !strncmp(path, dir, n) && path[n] == '/') return 1;
        /* the kernel may name the folder otherwise (Android's /data/data for /data/user/0); a file's mappings follow
           each other, so each path is looked up once */
        if (path && !(last && last_len == (size_t)(line + len - path) && !memcmp(last, path, last_len))) {
            last = path;
            last_len = (size_t)(line + len - path);
            if (mapped_under(path, last_len, dir)) return 1;
        }
        line = end ? end + 1 : NULL;
    }
    return 0;
}

int snx_freedreno_name_valid(const char* name) {
    size_t i, n = strlen(name);
    if (n >= sizeof(((SnxFreedrenoVar*)0)->name) ||
        (strncmp(name, "TU_", 3) && strncmp(name, "FD_", 3) && strncmp(name, "IR3_", 4)))
        return 0;
    for (i = 0; i < n; ++i)
        if (!((name[i] >= 'A' && name[i] <= 'Z') || (name[i] >= '0' && name[i] <= '9') || name[i] == '_')) return 0;
    return n > 3 && name[n - 1] != '_';
}

int snx_freedreno_parse(const char* text, SnxFreedrenoVar* vars, int max, char* why, size_t size) {
    int count = 0, i;
    const char* s = text ? text : "";
    while (*s) {
        const char *end = strchr(s, ';'), *eq;
        size_t len = end ? (size_t)(end - s) : strlen(s), name_len;
        SnxFreedrenoVar v = {0};
        while (len && *s == ' ') {
            ++s;
            --len;
        }
        if (!len) {
            s = end ? end + 1 : s + len;
            continue;
        }
        eq = memchr(s, '=', len);
        name_len = eq ? (size_t)(eq - s) : len;
        while (name_len && s[name_len - 1] == ' ') --name_len;
        if (name_len >= sizeof v.name) {
            snprintf(why, size, "\"%.*s\" is %zu bytes, over the %zu a variable's name takes", (int)name_len, s,
                     name_len, sizeof v.name - 1);
            return -1;
        }
        memcpy(v.name, s, name_len);
        if (!snx_freedreno_name_valid(v.name)) {
            snprintf(why, size,
                     "\"%s\" is not one of Freedreno's variables (capitals, digits and _, starting TU_, FD_ "
                     "or IR3_)",
                     v.name);
            return -1;
        }
        if (!eq) {
            snprintf(why, size, "%s has no value: NAME=value", v.name);
            return -1;
        }
        {
            const char* value = eq + 1;
            size_t value_len = len - (size_t)(value - s);
            while (value_len && *value == ' ') {
                ++value;
                --value_len;
            }
            while (value_len && value[value_len - 1] == ' ') --value_len;
            if (value_len >= sizeof v.value) {
                snprintf(why, size, "%s's value is %zu bytes, over the %zu it takes", v.name, value_len,
                         sizeof v.value - 1);
                return -1;
            }
            memcpy(v.value, value, value_len);
        }
        for (i = 0; i < count && strcmp(vars[i].name, v.name); ++i) {}
        if (i == count) {
            if (count == max) {
                snprintf(why, size, "%s is variable %d, over the %d a run sets", v.name, count + 1, max);
                return -1;
            }
            ++count;
        }
        vars[i] = v;
        s = end ? end + 1 : s + len;
    }
    return count;
}

int snx_freedreno_text(const SnxFreedrenoVar* vars, int count, char* out, size_t size) {
    size_t at = 0;
    int i, n;
    if (!size) return 0;
    out[0] = 0;
    for (i = 0; i < count; ++i) {
        n = snprintf(out + at, size - at, "%s%s=%s", i ? ";" : "", vars[i].name, vars[i].value);
        if (n < 0 || (size_t)n >= size - at) {
            out[at] = 0;
            return 0;
        }
        at += (size_t)n;
    }
    return 1;
}
