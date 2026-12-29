/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
#ifndef SNX_COMMON_VK_COMMON_H
#define SNX_COMMON_VK_COMMON_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <volk.h>
/* What the Vulkan frontends (the Switch's src/nx/gpu/vk, the 3DS's src/3ds/gpu/vk, the Vita's src/vita/gpu) share of
   setting up a device: the instance, the extension and layer queries, the choice of a physical device and queue
   family, memory types, pNext chains and the names of results. A renderer makes its device through device.h, the one
   way that applies the bans, the settings and the command check. Each frontend keeps its own feature lists, queues
   and resources. The calls go through volk, whose loader the frontend initialized. */

/* VkResult's name ("VkResult" for one it doesn't name) */
const char* snx_vk_result_str(VkResult r);
/* The samplers' anisotropy for the Switch's anisotropy setting (asked): none below 2 or on a device without the
   samplerAnisotropy feature (feature), else asked held to the device's most. line gets what the run says of it on the
   standard error, with the value asked and the one in effect ("" below 2) */
float snx_vk_anisotropy(int asked, bool feature, float most, char* line, size_t line_size);

/* the instance has the layer, or the extension (of the loader or its implicit layers) */
bool snx_vk_has_layer(const char* name);
bool snx_vk_has_instance_extension(const char* name);

/* An instance of Vulkan 1.3, or of api_version when it is given, volk loaded for it. extensions are the window's
   (SDL's or a backend's). validation adds VK_LAYER_KHRONOS_validation with VK_EXT_debug_utils when it is installed,
   and a messenger of warnings and errors to debug when that is given, and gpu_assisted asks it for GPU-assisted
   validation too; portability enumerates portability drivers (MoltenVK) when the loader can */
typedef struct {
    const char* app_name;
    const char* const* extensions;
    uint32_t extension_count;
    uint32_t api_version; /* the most Vulkan version the application uses, 0 for 1.3 */
    bool validation, gpu_assisted, portability;
    PFN_vkDebugUtilsMessengerCallbackEXT debug;
} SnxVkInstanceInfo;
typedef struct {
    VkInstance instance;
    VkDebugUtilsMessengerEXT messenger;
    bool validation;  /* the layer is on: false when it was asked for and is not installed */
    /* validation was asked for with no layer, and MoltenVK's debug mode is on in its place: Metal reports the state of
       each encoder of a failed command buffer, with its signposts, to the messenger at the info level */
    bool driver_debug;
    bool portability; /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */
} SnxVkInstance;
VkResult snx_vk_instance_create(const SnxVkInstanceInfo* info, SnxVkInstance* out);
void snx_vk_instance_free(SnxVkInstance* instance);

/* a physical device's extensions, queried once and asked for by name */
typedef struct {
    VkExtensionProperties* list;
    uint32_t count;
} SnxVkExtensions;
bool snx_vk_device_extensions(VkPhysicalDevice phys, SnxVkExtensions* out);
bool snx_vk_extensions_has(const SnxVkExtensions* extensions, const char* name);
void snx_vk_extensions_free(SnxVkExtensions* extensions);

/* a physical device's queue families, *count of them (calloc'd, NULL when it has none or memory ran out) */
VkQueueFamilyProperties* snx_vk_queue_families(VkPhysicalDevice phys, uint32_t* count);
/* the first queue family from first on with every flag of flags that presents to surface (any, when surface is
   VK_NULL_HANDLE); UINT32_MAX for none */
uint32_t snx_vk_queue_family(VkPhysicalDevice phys, VkQueueFlags flags, VkSurfaceKHR surface, uint32_t first);

/* the instance's physical devices in the loader's order, *count of them (calloc'd, NULL for none) */
VkPhysicalDevice* snx_vk_physical_devices(VkInstance instance, uint32_t* count);
/* a physical device's rating (common/gpu/vk/device.h's score): higher is better, a negative one rejects it */
typedef int (*SnxVkScore)(VkPhysicalDevice phys, const VkPhysicalDeviceProperties* properties, void* user);

/* Links the structures of links that are not NULL (each a Vulkan structure with sType and pNext) into one pNext chain
   in their order, the last one ending it. The first, NULL when there is none */
void* snx_vk_chain(void* const* links, size_t count);

/* a memory type of the bits with the properties, UINT32_MAX for none */
uint32_t snx_vk_memory_type(const VkPhysicalDeviceMemoryProperties* memory, uint32_t bits,
                            VkMemoryPropertyFlags properties);
/* Where a device's memory is, which decides whether the GPU reads and writes guest memory in place or copies it:
   - UMA, the system's memory: an integrated GPU, a CPU's, or a GPU neither discrete nor integrated whose biggest
     device-local heap the CPU maps and holds most of the memory;
   - REBAR, a discrete GPU's own, which the CPU maps all of (resizable BAR): device-local, host-visible memory is at
     least half of its biggest device-local heap;
   - SMALL_BAR, a discrete GPU's own, which the CPU maps a small window of (256 MiB without resizable BAR) */
typedef enum { SNX_VK_SMALL_BAR, SNX_VK_REBAR, SNX_VK_UMA } SnxVkMemoryModel;
SnxVkMemoryModel snx_vk_memory_model(VkPhysicalDeviceType type, const VkPhysicalDeviceMemoryProperties* memory);

/* The threads that make new pipelines (pipeline_threads): setting when it is one or more, else all of cpus but two,
   two to twelve */
int snx_vk_pipeline_workers(int setting, int cpus);
/* Of that many pipeline workers, the ones past the first two, which run at the system's low priority
   (snx_thread_priority_low) */
int snx_vk_pipeline_low_workers(int workers);

/* Each driver keeps a cache of its own: <dir>/<name>.<tag><ext>, the tag the driver's, so a game run with another
   driver and then with this one again finds this one's shaders and pipelines. A driver is its ID (VkDriverId), the
   GPU's vendor and device, and the gpu_driver package it was loaded from (none or empty for the system's), in the
   letters a file name keeps: d<ID>-<vendor>-<device>[-<package>] */
#define SNX_VK_DRIVER_TAG 96
void snx_vk_driver_tag(char* out, size_t n, uint32_t driver_id, uint32_t vendor, uint32_t device, const char* package);
void snx_vk_driver_path(char* out, size_t n, const char* dir, const char* name, const char* tag, const char* ext);
/* The file of a game's Vulkan cache kept between runs (vk_pipeline_cache), name's on the device phys and its driver:
   <directory>/shader_cache/<name>-<the driver's tag>.bin, as the Switch's and the 3DS's are, its folder made where it
   is missing. 0, else -1 with why saying the folder that could not be made and the system's reason */
/* The resolution setting (asked, the Switch's 0.25 to 16) as a renderer that scales by whole steps takes it: 1 to
   most, below 1 as 1, a fraction down to the step under it, past most as most. line gets what a run says where the
   scale is not the value asked, with both ("" where it is) */
int snx_vk_whole_scale(float asked, int most, char* line, size_t size);
int snx_vk_cache_file(VkPhysicalDevice phys, const char* directory, const char* name, char* path, size_t n, char* why,
                      size_t wn);
/* Whether size bytes at data, a pipeline cache's file, may go to the driver: they start with the header Vulkan puts
   first in a pipeline cache's data (VkPipelineCacheHeaderVersionOne, least significant byte first), and it names
   props' device: its vendor, device and pipelineCacheUUID, which changes with the driver's build. Vulkan lets a driver
   be given only data it gave out, whole, and some drivers do not check what they are given. 0, or -1 with what was
   found, against the device's, in why */
int snx_vk_pipeline_cache_check(const void* data, size_t size, const VkPhysicalDeviceProperties* props, char* why,
                                size_t n);
/* A pipeline cache started from size bytes at data, a file's (NULL for no file), when snx_vk_pipeline_cache_check takes
   them; else, or when the driver refuses them, an empty one, which why says with the reason. *taken gets the bytes the
   driver was given, 0 for none. VK_NULL_HANDLE when the device refuses even an empty cache, which why says too; why
   is empty when there is nothing to say */
VkPipelineCache snx_vk_pipeline_cache_new(VkDevice dev, const VkPhysicalDeviceProperties* props, const void* data,
                                          size_t size, size_t* taken, char* why, size_t n);
/* The same from the file at path, when it is there; why also says a file there that cannot be read */
VkPipelineCache snx_vk_pipeline_cache_load(VkDevice dev, const VkPhysicalDeviceProperties* props, const char* path,
                                           size_t* loaded, char* why, size_t n);
/* The cache's data written to path, through a temporary file of this process's: a run that stops while it writes
   leaves the earlier file whole, and two runs at once do not write one file. The driver holds the cache while it
   copies its data out, so a pipeline made meanwhile waits for the copy. 0 when written, its bytes in *saved; -1 with
   the reason in why */
int snx_vk_pipeline_cache_save(VkDevice dev, VkPipelineCache cache, const char* path, size_t* saved, char* why,
                               size_t n);
/* size bytes of data written to path that way, through a temporary file of this process's. 0 when written; -1 with
   the reason in why */
int snx_vk_write_replace(const char* path, const void* data, size_t size, char* why, size_t n);

/* a shader module of size bytes of SPIR-V */
VkResult snx_vk_shader_module(VkDevice dev, const uint32_t* words, size_t size, VkShaderModule* out);
/* Pipelines made one at a time, for a driver whose compiler deadlocks when several threads make pipelines at once (the
   extension bans' off lines on vkCreateGraphicsPipelines). With serial on, each pipeline the helpers here make, and
   each call between snx_vk_compile_enter and snx_vk_compile_leave, is made alone; with it off, enter takes nothing
   (0) */
void snx_vk_compile_serial(int on);
int snx_vk_compile_enter(void);
void snx_vk_compile_leave(int entered);
/* a compute pipeline of module's "main" in layout, spec (NULL for none) giving its specialization constants */
VkResult snx_vk_module_pipeline(VkDevice dev, VkPipelineCache cache, VkPipelineLayout layout, VkShaderModule module,
                                const VkSpecializationInfo* spec, VkPipeline* out);
/* a compute pipeline of size bytes of SPIR-V's "main" in layout, through a module that it frees again */
VkResult snx_vk_compute_pipeline(VkDevice dev, VkPipelineCache cache, VkPipelineLayout layout, const uint32_t* words,
                                 size_t size, VkPipeline* out);
/* the same with subgroups of subgroup lanes (0: the driver's choice), and every one of them whole when full: a program
   whose lanes are a warp's needs 32 of them in one subgroup. The device must have subgroupSizeControl, subgroup within
   its sizes for compute, and computeFullSubgroups for full */
VkResult snx_vk_compute_pipeline_subgroups(VkDevice dev, VkPipelineCache cache, VkPipelineLayout layout,
                                           const uint32_t* words, size_t size, uint32_t subgroup, bool full,
                                           VkPipeline* out);
/* the same made with flags (VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR for the driver's statistics) */
VkResult snx_vk_compute_pipeline_flags(VkDevice dev, VkPipelineCache cache, VkPipelineLayout layout,
                                       const uint32_t* words, size_t size, uint32_t subgroup, bool full,
                                       VkPipelineCreateFlags flags, VkPipeline* out);
/* A compute program's layouts: a descriptor set layout of buffers storage buffers at bindings 0 on, then images storage
   images, the compute stage's, and a pipeline layout of that one set with push bytes of push constants (0: none).
   Neither is left when one cannot be made, nor with more than SNX_VK_COMPUTE_BINDINGS bindings, which gives
   VK_ERROR_TOO_MANY_OBJECTS */
#define SNX_VK_COMPUTE_BINDINGS 16
VkResult snx_vk_compute_layouts(VkDevice dev, uint32_t buffers, uint32_t images, uint32_t push,
                                VkDescriptorSetLayout* set, VkPipelineLayout* layout);
/* count storage buffers written to set's bindings 0 on, in infos' order */
void snx_vk_storage_buffers(VkDevice dev, VkDescriptorSet set, const VkDescriptorBufferInfo* infos, uint32_t count);
#endif
