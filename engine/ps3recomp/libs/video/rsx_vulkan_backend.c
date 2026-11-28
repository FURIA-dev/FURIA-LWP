/*
 * ps3recomp - Vulkan RSX Backend. See rsx_vulkan_backend.h.
 *
 * The file, in order:
 *   loader and device      libvulkan (vulkan-1.dll on Windows) loaded at run
 *                          time, Vulkan 1.0 entry points only;
 *                          device choice, BC textures when the device has them
 *   memory, images, submit helpers
 *   vtable fallback path   the null backend's fixed-function contract:
 *                          position = attribute 0, flat colour = attribute 3
 *                          of each triangle's first vertex, texcoord0 =
 *                          attribute 8, fetched and expanded through the
 *                          shared rsx_fetch_attrib(); unit 0 decoded through
 *                          rsx_texture_decode(); depth test, no blend/stencil
 *   vtable guest programs  the same path running the decompilers' HLSL, with
 *                          whole mip chains and per-unit samplers
 *   optional window        SDL2 (Win32 on Windows) + swapchain; a present
 *                          blits the frame into it
 *   draw engine backend    rsx_draw_backend: targets, clears, present and
 *                          readback (E1), pipelines and draws (E2), textures,
 *                          surface views and samplers (E3), depth snapshots
 *                          (E4) -- the stage names in the commit history
 *   public entry points    init picks the path, shutdown undoes everything
 *
 * Deliberately synchronous: every clear, draw and present is one one-shot
 * command buffer, submitted and waited on. Slow and trivially correct; it is
 * what lets the engine's submit_and_wait and staging reuse cost nothing, and
 * batching is the first thing to change once correctness is settled.
 *
 * Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life: legal for
 * transfers, sampling and as attachments, so there is no layout bookkeeping.
 *
 * Shaders: libs/video/vulkan/rsx_vk_fallback.{vert,frag}, embedded as SPIR-V.
 * Regenerate after editing them with:
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_vert_spv \
 *       -o rsx_vk_fallback_vert.spv.h rsx_vk_fallback.vert
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_frag_spv \
 *       -o rsx_vk_fallback_frag.spv.h rsx_vk_fallback.frag
 * then `expand -t 4` both outputs: glslang indents with tabs, the project
 * with spaces.
 */

#define VK_NO_PROTOTYPES
#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  define COBJMACROS
#  include <dxgi1_4.h>
#  define PSAPI_VERSION 2
#  include <psapi.h>
#  define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "rsx_vulkan_backend.h"
#include "rsx_vs_const_blocks.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_draw_engine.h"
#include "rsx_backend_queue.h"
#include "rsx_set_cache.h"
#include "rsx_sampler_key.h"
#include "rsx_caption_fps.h"
#include "rsx_window_fit.h"
#include "rsx_vk_ms_key.h"
#include "vulkan/rsx_vk_fallback_vert.spv.h"
#include "vulkan/rsx_vk_fallback_frag.spv.h"

#ifdef _WIN32
/* Windows needs no SDL: the window is a plain Win32 one (input does not go
 * through it -- cellPad reads XInput and the keyboard itself). */
typedef HMODULE vk_lib_t;
typedef HWND    vk_window_t;
typedef SRWLOCK vk_mutex;
#  define vk_mutex_init(m)    InitializeSRWLock(m)
#  define vk_mutex_lock(m)    AcquireSRWLockExclusive(m)
#  define vk_mutex_unlock(m)  ReleaseSRWLockExclusive(m)
#  define vk_mutex_destroy(m) ((void)(m))
#else
/* SDL2 is already required off Windows (cellPad, cellAudio); here it only
 * opens the optional window. Same include style as those two. */
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>
typedef void*         vk_lib_t;
typedef SDL_Window*     vk_window_t;
typedef pthread_mutex_t vk_mutex;
#  define vk_mutex_init(m)    pthread_mutex_init((m), NULL)
#  define vk_mutex_lock(m)    pthread_mutex_lock(m)
#  define vk_mutex_unlock(m)  pthread_mutex_unlock(m)
#  define vk_mutex_destroy(m) pthread_mutex_destroy(m)
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Run-time loaded entry points (Vulkan 1.0 core only)
 * -------------------------------------------------------------------------*/
#define VK_GLOBAL_FNS(X) X(vkCreateInstance)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceImageFormatProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdCopyBuffer) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBounds) X(vkCmdSetBlendConstants) X(vkCmdSetDepthBias) \
    X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCmdBlitImage)
/* Window-system entry points, loaded only when a window was requested, so a
 * headless run never depends on a driver that can present. */
#define VK_WSI_INSTANCE_FNS(X) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_WSI_DEVICE_FNS(X) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)

#define VK_DECLARE(name) static PFN_##name p##name;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr;
VK_GLOBAL_FNS(VK_DECLARE)
VK_INSTANCE_FNS(VK_DECLARE)
VK_DEVICE_FNS(VK_DECLARE)
VK_WSI_INSTANCE_FNS(VK_DECLARE)
VK_WSI_DEVICE_FNS(VK_DECLARE)

/* ---------------------------------------------------------------------------
 * Backend state
 * -------------------------------------------------------------------------*/
typedef struct vk_vertex {
    float pos[4];
    float col[4];
    float uv[2];
} vk_vertex;

typedef struct vk_buffer {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
    int            coherent;
} vk_buffer;

typedef struct vk_image {
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
} vk_image;

#define VK_SAMPLER_CACHE 32
#define VK_PIPELINE_SLOTS (2 * 2 * 8)   /* ztest x zwrite x compare op */

typedef struct vk_state {
    vk_lib_t         lib;
    VkInstance       instance;
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    u32              queue_family;
    VkPhysicalDeviceMemoryProperties memprops;

    u32              width, height;
    vk_image         color;           /* R8G8B8A8_UNORM                 */
    vk_image         depth;           /* D32_SFLOAT or fallback         */
    VkFormat         depth_format;
    VkImageAspectFlags depth_aspect;  /* DEPTH, plus STENCIL if it has one  */

    VkRenderPass     render_pass;
    VkFramebuffer    framebuffer;
    VkShaderModule   vs, fs;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc_set;
    VkPipelineLayout pipe_layout;
    VkPipeline       pipelines[VK_PIPELINE_SLOTS];
    VkSampler        sampler;

    vk_image         dummy;           /* 1x1 magenta: "nothing bound"    */
    vk_image         tex[RSX_MAX_TEXTURES];   /* decoded guest textures  */
    int              tex_ready[RSX_MAX_TEXTURES];
    /* Guest path only: each unit's sampler, built from its wrap, filter and
     * LOD registers (the fallback path keeps `sampler`, the null backend's
     * nearest + repeat). Cached by register value; VK_NULL_HANDLE = use
     * `sampler`. */
    VkSampler        tex_sampler[RSX_MAX_TEXTURES];
    struct { u64 key; VkSampler s; } samp_cache[VK_SAMPLER_CACHE];
    u32              samp_count;

    vk_buffer        vertices;        /* expanded triangle list          */
    vk_vertex*       cpu_verts;
    size_t           cpu_cap, cpu_count;

    vk_buffer        readback;
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;

    /* A present records and submits on its own pool, command buffer and
     * fences, so its second half can run on a host thread of its own while
     * the FIFO walker records the next frame (rsx_vulkan_backend.h,
     * present_begin/_finish). The queue is shared, and Vulkan wants every
     * vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle on it externally
     * synchronised: queue_mu. present_mu keeps the present's own objects to
     * one present at a time, which matters when a flip in the command stream
     * presents on the walker's thread while a host thread finishes the last. */
    VkCommandPool    present_pool;
    VkCommandBuffer  present_cmd;
    VkFence          present_fence;   /* the copy out of the presented surface */
    VkFence          window_fence;    /* the blit into the swapchain image     */
    int              present_inflight;/* copy submitted, not yet finished      */
    int              present_split;   /* inside rsx_vulkan_backend_present_begin */
    int              present_order;   /* the walker's next command buffer waits */
    vk_mutex         queue_mu;
    vk_mutex         present_mu;

    /* Optional window (PS3RECOMP_VK_WINDOW=1). Rendering stays offscreen
     * either way -- readback and the tests are unchanged -- and a present
     * additionally blits the frame into the window's swapchain. */
    int              eng_active;      /* the register-file engine drives us */
    int              bc_ok;           /* textureCompressionBC enabled       */
    int              depth_bounds_ok; /* depthBounds enabled                */
    int              indep_blend_ok;  /* independentBlend: per-target MRT state */
    int              sample_shading_ok; /* sampleRateShading: multisampled targets */
    int              a2one_ok;        /* alphaToOne: ANTI_ALIASING_CONTROL bit 8 */
    VkSampleCountFlags ms_counts;     /* sample counts every target kind supports */
    int              std_sample_loc;  /* standardSampleLocations of the device */
    u32              max_dim;         /* maxImageDimension2D of the device  */
    float            max_lod_bias;    /* maxSamplerLodBias of the device    */
    int              windowed;
    vk_window_t      window;
    int              quit_requested;  /* Win32: window closed or Esc pressed */
    int              sc_stale;        /* swapchain out of date while the window
                                         has no area (minimized): retry later */
    const char*      inst_exts[16];
    u32              inst_ext_count;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkExtent2D       sc_extent;
    u32              sc_count;
    VkImage          sc_images[8];
    VkSemaphore      sc_done[8];      /* per image: the present waits on it */
    VkSemaphore      sem_acquire;
    double           hold_seconds;
    char             title[128];      /* caption base; FPS etc. appended */
    VkPipelineCache  pipe_cache;      /* every pipeline goes through it  */
    const char*      pipe_cache_path; /* PS3RECOMP_VK_PIPELINE_CACHE     */
    int              pipe_cache_dirty;
    unsigned long long pipe_cache_saved_ms;
    u32              frames;          /* presents since init             */
    rsx_caption_fps  caption_fps;
    u32              vendor_id, device_id; /* the device's, for the caption's VRAM */

    const rsx_state* state;          /* live RSX state, for draws       */
    u32              clear_argb;
    u32              last_center;
    u32              presented;
    const char*      dump_path;
    u32              dump_every;       /* write every nth presented frame */
    FILE*            record;           /* ffmpeg's stdin, PS3RECOMP_VK_RECORD */
    u32              record_left;      /* frames still to record            */
} vk_state;

static vk_state s_vk;

#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
#define VK_CHECK(call, what)                                               \
    do { VkResult r_ = (call);                                             \
         if (r_ != VK_SUCCESS) {                                           \
             VK_LOG("%s failed (VkResult %d)\n", (what), (int)r_);         \
             return -1; } } while (0)

/* ---------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------*/
static int vk_load_library(void)
{
#ifdef _WIN32
    s_vk.lib = LoadLibraryA("vulkan-1.dll");
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (vulkan-1.dll, error %lu)\n", GetLastError());
        return -1;
    }
    pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void (*)(void))
        GetProcAddress(s_vk.lib, "vkGetInstanceProcAddr");
#else
    static const char* names[] = { "libvulkan.so.1", "libvulkan.so" };
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !s_vk.lib; i++)
        s_vk.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (dlopen libvulkan.so.1: %s)\n", dlerror());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(s_vk.lib, "vkGetInstanceProcAddr");
#endif
    if (!pvkGetInstanceProcAddr) { VK_LOG("libvulkan has no vkGetInstanceProcAddr\n"); return -1; }
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
    return 0;
}

static int vk_load_instance_functions(void)
{
#define LOAD_I(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(s_vk.instance, #name))) \
        { VK_LOG("missing instance function " #name "\n"); return -1; }
    VK_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_wsi_instance_functions(void)
{
    VK_WSI_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_device_functions(void)
{
#define LOAD_D(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(s_vk.device, #name))) \
        { VK_LOG("missing device function " #name "\n"); return -1; }
    VK_DEVICE_FNS(LOAD_D)
    return 0;
}

static int vk_load_wsi_device_functions(void)
{
    VK_WSI_DEVICE_FNS(LOAD_D)
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device selection: PS3RECOMP_VK_DEVICE if set, else the first discrete GPU,
 * else integrated, else anything that is not a CPU rasteriser, else whatever
 * is there (llvmpipe/lavapipe on a GPU-less CI runner).
 * -------------------------------------------------------------------------*/
static int vk_device_rank(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 0;
    default:                                     return 1;
    }
}

static int vk_find_graphics_queue(VkPhysicalDevice pd, u32* family)
{
    u32 n = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0 || n > 64) return -1;
    VkQueueFamilyProperties props[64];
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, props);
    for (u32 i = 0; i < n; i++) {
        if (!(props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (s_vk.windowed) {           /* the same queue must also present */
            VkBool32 ok = VK_FALSE;
            if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, i, s_vk.surface, &ok) != VK_SUCCESS || !ok)
                continue;
        }
        *family = i; return 0;
    }
    return -1;
}

static int vk_has_device_extension(VkPhysicalDevice pd, const char* name)
{
    u32 n = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return 0;
    VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (u32 i = 0; i < n && !found; i++) found = strcmp(e[i].extensionName, name) == 0;
    free(e);
    return found;
}

static int vk_pick_device(void)
{
    u32 n = 0;
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, NULL), "vkEnumeratePhysicalDevices");
    if (n == 0) { VK_LOG("no Vulkan physical devices\n"); return -1; }
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, devs), "vkEnumeratePhysicalDevices");

    int best = -1, best_rank = -1;
    const char* forced = getenv("PS3RECOMP_VK_DEVICE");
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(devs[i], &p);
        u32 fam;
        int usable = vk_find_graphics_queue(devs[i], &fam) == 0 &&
                     (!s_vk.windowed ||
                      vk_has_device_extension(devs[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        VK_LOG("device %u: %s (type %d, api %u.%u.%u)%s\n", i, p.deviceName,
               (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
               usable ? "" : (s_vk.windowed ? " -- cannot present to the window"
                                            : " -- no graphics queue"));
        if (!usable) continue;
        if (forced) {
            if ((u32)atoi(forced) == i) { best = (int)i; break; }
            continue;
        }
        int rank = vk_device_rank(p.deviceType);
        if (rank > best_rank) { best = (int)i; best_rank = rank; }
    }
    if (best < 0) {
        if (forced) VK_LOG("PS3RECOMP_VK_DEVICE=%s is not a usable device\n", forced);
        else        VK_LOG("no device with a graphics queue\n");
        return -1;
    }
    s_vk.phys = devs[best];
    vk_find_graphics_queue(s_vk.phys, &s_vk.queue_family);
    pvkGetPhysicalDeviceMemoryProperties(s_vk.phys, &s_vk.memprops);
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_vk.vendor_id = p.vendorID;
    s_vk.device_id = p.deviceID;
    /* Vulkan guarantees 4096; the engine's targets and textures may use what
     * the device really has (a title's 4608-wide target on RADV). */
    s_vk.max_dim = p.limits.maxImageDimension2D >= 4096u ? p.limits.maxImageDimension2D : 4096u;
    /* The guest's texture LOD bias (-16 .. 16) is clamped to this. */
    s_vk.max_lod_bias = p.limits.maxSamplerLodBias;
    VK_LOG("using device %d: %s\n", best, p.deviceName);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Memory, images, buffers
 * -------------------------------------------------------------------------*/
static int vk_find_memory_type(u32 type_bits, VkMemoryPropertyFlags want, u32* out)
{
    for (u32 i = 0; i < s_vk.memprops.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) &&
            (s_vk.memprops.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 0;
        }
    return -1;
}

/* The sRGB format that reads the same bytes as `f`, or UNDEFINED. Images in
 * these formats are created MUTABLE_FORMAT so a texture unit that decodes
 * gamma can sample them through an sRGB view (vk_eng_srgb_view). */
static VkFormat vk_srgb_twin(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:     return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_B8G8R8A8_UNORM:     return VK_FORMAT_B8G8R8A8_SRGB;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK:    return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK:    return VK_FORMAT_BC3_SRGB_BLOCK;
    default:                           return VK_FORMAT_UNDEFINED;
    }
}

static int vk_create_image_samples(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                   VkSampleCountFlagBits samples,
                                   VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!levels) levels = 1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .flags = vk_srgb_twin(fmt) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1,
        .samples = samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(pvkCreateImage(s_vk.device, &ici, NULL, &im->img), "vkCreateImage");
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) {
        VK_LOG("no memory type for an image\n"); return -1;
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &im->mem), "vkAllocateMemory(image)");
    VK_CHECK(pvkBindImageMemory(s_vk.device, im->img, im->mem, 0), "vkBindImageMemory");
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VK_CHECK(pvkCreateImageView(s_vk.device, &vci, NULL, &im->view), "vkCreateImageView");
    return 0;
}

static int vk_create_image_levels(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_samples(im, fmt, w, h, levels, VK_SAMPLE_COUNT_1_BIT, usage, aspect);
}

static int vk_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_levels(im, fmt, w, h, 1, usage, aspect);
}

static void vk_present_wait_gpu(void);

/* VK_DRAW_BATCH (vk_eng_draw): draws recorded into s_vk.cmd and not yet
 * submitted. Anything that records other work, destroys an object or reads
 * results flushes them first, so everything else keeps the invariant that
 * all earlier work has completed. */
static u32 s_eb_pending;

/* The render pass batched draws are recording into, left open while
 * consecutive draws go to the same targets. Anything else recorded into
 * s_vk.cmd (a barrier, a copy, a clear) and every submission closes it
 * first; a draw sampling one of its own attachments has already had a
 * snapshot copied, which closed it. */
static struct { VkRenderPass rp; VkFramebuffer fb; u32 w, h; int open; } s_pass;
/* What the engine's draws last bound and set on s_vk.cmd since it began:
 * pipelines and dynamic state persist across render passes, so a draw sets
 * only what changed. Anything else that binds a graphics pipeline or sets
 * state on s_vk.cmd calls vk_cs_forget. VK_STATE_FILTER=0 sets everything
 * every draw. */
static struct {
    int        on;               /* -1 undecided */
    int        valid;
    VkPipeline pipe;
    VkViewport vp;
    VkRect2D   sc;
    u32        sref;
    float      db[2];
    float      bc[4];
    float      dbias[2];
} s_cs = { -1 };
static void vk_cs_forget(void) { s_cs.valid = 0; }
static void vk_pass_close(void)
{
    if (!s_pass.open) return;
    pvkCmdEndRenderPass(s_vk.cmd);
    s_pass.open = 0;
}
static void vk_eng_flush(void);
static void vk_eng_idle(void);      /* flush, then wait for every batch in flight */
static int vk_eb_active(void);       /* batching decided on and on */
static u32 vk_eb_max(void);
static void vk_eb_recorded(void);   /* one more command in the open batch */
static void vk_eb_release(void);    /* engine shutdown: rings and pool */
/* Views a release dropped while the open batch may still sample them (a
 * feedback snapshot's crossbar view): destroyed by the next flush, after its
 * wait, so dropping one does not cut the batch. */
#define VK_EB_DEAD_VIEWS 64u
static VkImageView s_eb_dead_views[2][VK_EB_DEAD_VIEWS];
static u32 s_eb_dead_n[2];
/* Buffers the open batch may still read (resident geometry it replaced, the
 * staging of its copy), destroyed the same way. */
#define VK_EB_DEAD_BUFS 16u
static vk_buffer s_eb_dead_bufs[2][VK_EB_DEAD_BUFS];
static u32 s_eb_dead_bn[2];
static void vk_eb_dead_free(u32 slot);
static u32 s_eb_slot;               /* the batch slot being recorded (vk_eng_flush) */
static u32 s_eb_epoch;              /* bumped whenever the rings restart */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes);   /* -2: not batched, do it the old way */

static void vk_destroy_image(vk_image* im)
{
    vk_eng_idle();
    /* Never under a present's copy that may still read it. */
    if (im->img) vk_present_wait_gpu();
    if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    if (im->mem)  pvkFreeMemory(s_vk.device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

/* VK_SET_CACHE=1: the guest-program set layouts bind their three buffers
 * (vertex constants, fragment constants, shader-fetch bytes) with offsets given
 * at bind time, so a batch writes one descriptor set per distinct group of
 * images and samplers (rsx_set_cache.h) instead of one per draw. Decided once,
 * before the layouts exist; pipelines are built against them, so the driver's
 * pipeline cache from the other setting does not apply. */
static int vk_dyn_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_SET_CACHE"); on = e && *e == '1'; }
    return on;
}
#define VK_G_UBO_TYPE (vk_dyn_on() ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
#define VK_G_SBO_TYPE (vk_dyn_on() ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
/* The shader-fetch range a kept set spans; the vertex ring is that much longer
 * than its last slice can start at. A larger draw gets a set of its own. */
#define VK_SET_FETCH_RANGE (1u << 20)
/* Offsets for the three dynamic bindings, in binding order (0 vertex
 * constants, 1 fragment constants, 2 shader fetch). */
static const u32 s_dyn_zero[3];
#define VK_G_DYN_COUNT (vk_dyn_on() ? 3u : 0u)

static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags coh = vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    /* A buffer the GPU only copies into is one the CPU reads back, and the
     * first coherent type is usually write-combined and uncached (RADV's
     * GTT): there the readback memcpy was 82% of the FIFO thread's time in
     * Twisted Metal. Take a cached type for it when there is one; reads
     * invalidate, so a non-coherent one is fine. */
    const VkMemoryPropertyFlags cached = vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const int readback = usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (readback && vk_find_memory_type(req.memoryTypeBits, cached | coh, &type) == 0) b->coherent = 1;
    else if (readback && vk_find_memory_type(req.memoryTypeBits, cached, &type) == 0) b->coherent = 0;
    else if (vk_find_memory_type(req.memoryTypeBits, coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis, &type) == 0) b->coherent = 0;
    else { VK_LOG("no host-visible memory for a buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory");
    b->size = size;
    return 0;
}

/* A buffer only the GPU touches (copies through it stay in VRAM). */
static int vk_create_device_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) { VK_LOG("no memory for a device buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(device buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    b->ptr = NULL; b->coherent = 0; b->size = size;
    return 0;
}

static void vk_destroy_buffer(vk_buffer* b)
{
    vk_eng_idle();
    if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
    if (b->buf) pvkDestroyBuffer(s_vk.device, b->buf, NULL);
    if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

/* Host writes to non-coherent memory need a flush; there is no
 * vkFlushMappedMemoryRanges loaded, so writes only ever go to coherent
 * buffers (every desktop/L4T driver exposes one). Reads invalidate. */
static void vk_invalidate(vk_buffer* b)
{
    if (b->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                              .memory = b->mem, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
}

/* ---------------------------------------------------------------------------
 * One-shot command submission
 *
 * The queue is shared with the present (see present_mu in vk_state), so every
 * operation on it goes through these.
 * -------------------------------------------------------------------------*/
/* For rsx_draw_backend.frame_stats: submissions and time waiting for the GPU,
 * charged to the engine entry point that caused them (VK_FS_CAUSE at the top
 * of each one that can submit). */
static struct { int cause; rsx_be_frame_stats st; } s_vk_fs = { RSX_BE_CAUSE_OTHER, { { 0 }, { 0 } } };
#define VK_FS_CAUSE(c) (s_vk_fs.cause = RSX_BE_CAUSE_##c)
static unsigned long long vk_ticks_us(void);

/* PS3RECOMP_VK_DRAW_STATS=1: where vk_eng_draw's time goes, and the GPU
 * waits of the walker's own thread, logged every 300 presents. */
static struct {
    int on;
    unsigned long tid;
    unsigned long long draws, pre, desc, copy, rec, flush, wait, pass, npass, state, bind, same_pipe, same_vp, b_first, b_again, n_first, n_again; VkPipeline seen[256]; u32 nseen; unsigned long long vsb, psb, vb, ib, vs_same, ps_same, tex_same, vs_kept, vc_blocks, set_rep, alloc, set_kept; unsigned long long vsr, vsr_kept, vsr_keep_ok, vsr_same, vsr_blocks, vsr_tail; u8 lvs[65536], lps[65536]; u32 ltex[16], lmask; VkPipeline last_pipe; VkCommandBuffer last_cmd; float last_vp[4];
} s_ds = { -1 };
static int vk_ds_on(void)
{
    if (s_ds.on < 0) { const char* e = getenv("PS3RECOMP_VK_DRAW_STATS"); s_ds.on = e && *e == '1'; }
    return s_ds.on;
}
/* RSX_ENGINE_VS_DIRTY=2: every file update_vs_constants leaves in ucpu is
 * compared with the whole file, and every batched draw's ring slice, for the
 * blocks its shader reads and the tail, with ucpu (what a draw must read);
 * differences counted and logged every 600 presents. */
static struct { int on; unsigned long long updates, update_diff, slices, kept, slice_diff; } s_vsck = { -1 };
static int vk_vsd_check(void)
{
    if (s_vsck.on < 0) { const char* e = getenv("RSX_ENGINE_VS_DIRTY"); s_vsck.on = e && *e == '2'; }
    return s_vsck.on;
}
static unsigned long vk_thread_id(void)
{
#ifdef _WIN32
    return (unsigned long)GetCurrentThreadId();
#else
    return (unsigned long)pthread_self();
#endif
}

static void vk_wait_fence(VkFence fence, int cause)
{
    const unsigned long long t0 = vk_ticks_us();
    pvkWaitForFences(s_vk.device, 1, &fence, VK_TRUE, UINT64_MAX);
    const unsigned long long dt = vk_ticks_us() - t0;
    s_vk_fs.st.wait_us[cause] += dt;
    if (s_ds.on > 0 && vk_thread_id() == s_ds.tid) s_ds.wait += dt;
}

static VkResult vk_queue_submit(const VkSubmitInfo* si, VkFence fence)
{
    s_vk_fs.st.submits[s_vk_fs.cause]++;
    vk_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueueSubmit(s_vk.queue, 1, si, fence);
    vk_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static VkResult vk_queue_present(const VkPresentInfoKHR* pi)
{
    vk_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, pi);
    vk_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static void vk_device_idle(void)
{
    if (!s_vk.device || !pvkDeviceWaitIdle) return;
    vk_mutex_lock(&s_vk.queue_mu);
    pvkDeviceWaitIdle(s_vk.device);
    vk_mutex_unlock(&s_vk.queue_mu);
}

/* A full execution and memory dependency on everything submitted before
 * this command buffer, the present's copy included. */
static void vk_cmd_after_everything(VkCommandBuffer cb)
{
    if (cb == s_vk.cmd) vk_pass_close();
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

/* Begins s_vk.cmd for the open batch: the slot's buffer, idle since the
 * flush that made it current; batches in flight keep running. */
static int vk_begin_batch(void)
{
    s_pass.open = 0;
    vk_cs_forget();
    VK_CHECK(pvkResetCommandBuffer(s_vk.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(pvkBeginCommandBuffer(s_vk.cmd, &bi), "vkBeginCommandBuffer");
    /* A present's copy may still be reading the surface this frame is about
     * to draw over: order everything here after it. Set only by a present,
     * which never runs alongside the walker's recording. */
    if (s_vk.present_order) { vk_cmd_after_everything(s_vk.cmd); s_vk.present_order = 0; }
    return 0;
}

/* Begins s_vk.cmd for one synchronous operation: everything submitted before,
 * batches in flight included, has completed. */
static int vk_begin(void)
{
    vk_eng_idle();
    return vk_begin_batch();
}

static int vk_submit_and_wait(void)
{
    vk_pass_close();
    VK_CHECK(pvkEndCommandBuffer(s_vk.cmd), "vkEndCommandBuffer");
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &s_vk.cmd };
    VK_CHECK(pvkResetFences(s_vk.device, 1, &s_vk.fence), "vkResetFences");
    VK_CHECK(vk_queue_submit(&si, s_vk.fence), "vkQueueSubmit");
    const unsigned long long t0 = vk_ticks_us();
    VK_CHECK(pvkWaitForFences(s_vk.device, 1, &s_vk.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    s_vk_fs.st.wait_us[s_vk_fs.cause] += vk_ticks_us() - t0;
    return 0;
}

/* Order this command buffer's use of an image after everything submitted
 * before it; from UNDEFINED it is also the one-time move to GENERAL. */
static void vk_barrier_image_on(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                                VkImageLayout old_layout)
{
    if (cb == s_vk.cmd) vk_pass_close();
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = old_layout, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void vk_barrier_image(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout)
{
    vk_barrier_image_on(s_vk.cmd, img, aspect, old_layout);
}

/* ---------------------------------------------------------------------------
 * Texture unit 0
 * -------------------------------------------------------------------------*/
static void vk_write_texture_descriptor(void)
{
    VkDescriptorImageInfo ii = { .sampler = s_vk.sampler,
                                 .imageView = s_vk.tex_ready[0] ? s_vk.tex[0].view
                                                                : s_vk.dummy.view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = s_vk.desc_set, .dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
}

/* Replace *dst with an RGBA8 image of `nlv` levels: level m is lw[m] x lh[m]
 * texels, tightly packed, the levels one after another in `rgba`. */
static int vk_upload_texture_levels(vk_image* dst, const u8* rgba,
                                    const u32* lw, const u32* lh, u32 nlv)
{
    VkBufferImageCopy regions[RSX_MAX_TEXTURE_LEVELS];
    if (!nlv || nlv > RSX_MAX_TEXTURE_LEVELS) return -1;
    VkDeviceSize total = 0;
    for (u32 m = 0; m < nlv; m++) {
        regions[m] = (VkBufferImageCopy){
            .bufferOffset = total,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 },
            .imageExtent = { lw[m], lh[m], 1 },
        };
        total += (VkDeviceSize)lw[m] * lh[m] * 4u;
    }
    vk_buffer staging = {0};
    if (vk_create_host_buffer(&staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !staging.coherent) {
        vk_destroy_buffer(&staging); return -1;
    }
    memcpy(staging.ptr, rgba, (size_t)total);

    vk_image fresh = {0};
    if (vk_create_image_levels(&fresh, VK_FORMAT_R8G8B8A8_UNORM, lw[0], lh[0], nlv,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&fresh); vk_destroy_buffer(&staging); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(fresh.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdCopyBufferToImage(s_vk.cmd, staging.buf, fresh.img, VK_IMAGE_LAYOUT_GENERAL,
                                nlv, regions);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&staging);
    if (rc) { vk_destroy_image(&fresh); return -1; }

    vk_destroy_image(dst);          /* idle: every submission is waited on */
    *dst = fresh;
    return 0;
}

static int vk_upload_texture(vk_image* dst, const u8* rgba, u32 w, u32 h)
{
    return vk_upload_texture_levels(dst, rgba, &w, &h, 1);
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field, one per axis -- the table the Metal
 * backend and the live draw engine use: 1 WRAP, 2 MIRROR, 3 CLAMP_TO_EDGE,
 * 4 BORDER, 5 CLAMP, 6..8 MIRROR_ONCE. Vulkan 1.0 has MIRROR_CLAMP_TO_EDGE
 * only behind an extension, so the MIRROR_ONCE family clamps to edge here --
 * exact for texcoords in [0,1], the mirrored half is what is lost. */
static VkSamplerAddressMode vk_gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;      /* 3, 5..8, unset */
    }
}

/* A unit's sampler from its registers, decoded as the Metal backend's
 * samp_slot_for does: SET_TEXTURE_FILTER min at [18:16] (1 NEAREST,
 * 2 LINEAR, 3..6 the four nearest/linear x nearest/linear-mip pairs), mag at
 * [26:24]; SET_TEXTURE_CONTROL0 max LOD at [18:7], min LOD at [30:19], 4.8
 * fixed point. The LOD bias, FILTER [12:0] (rsx_be_lod_bias), is applied
 * within the device's maxSamplerLodBias unless RSX_ENGINE_LOD_BIAS=0; the
 * Metal backend does not apply it.
 * VK_NULL_HANDLE on failure: the caller falls back to `sampler`. */
static VkSampler vk_unit_sampler(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const int bias_on = rsx_draw_engine_lod_bias_on();
    const u64 key  = rsx_sampler_key_regs(t->filter, t->address, t->control0, bias_on);
    for (u32 i = 0; i < s_vk.samp_count; i++)
        if (s_vk.samp_cache[i].key == key) return s_vk.samp_cache[i].s;
    if (s_vk.samp_count >= VK_SAMPLER_CACHE) return VK_NULL_HANDLE;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);
    /* A min filter with no mip term samples level 0 only: pin the range. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (magf == 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (minf == 2 || minf == 4 || minf == 6) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(t->address),
        .addressModeV = vk_gcm_wrap(t->address >> 8),
        .addressModeW = vk_gcm_wrap(t->address >> 16),
        .mipLodBias = bias_on ? rsx_sampler_bias_clamp(rsx_be_lod_bias(t->filter), s_vk.max_lod_bias)
                              : 0.0f,
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    VkSampler smp = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_NULL_HANDLE;
    s_vk.samp_cache[s_vk.samp_count].key = key;
    s_vk.samp_cache[s_vk.samp_count].s   = smp;
    s_vk.samp_count++;
    return smp;
}

/* One level of a guest texture into tightly packed RGBA8, with the null
 * backend's decode (rsx_null_backend.c, nullsw_bind_texture): formats that
 * decode to fewer than four bytes are splayed, alpha forced opaque. */
static int vk_decode_level_rgba8(u8* dst, const u8* src, u32 w, u32 h,
                                 const rsx_tex_layout* tl)
{
    const u32 pitch = w * 4u;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, pitch, src, w, h, tl, rsx_texture_argb_is_rgba());
        return 0;
    }
    const u32 srcp = tl->row_bytes;
    u8* tmp = (u8*)malloc((size_t)srcp * h);
    if (!tmp) return -1;
    rsx_texture_decode(tmp, srcp, src, w, h, tl, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl->bytes_per_texel;
            u8* dp = dst + (size_t)y * pitch + (size_t)x * 4u;
            dp[0] = sp[0];
            dp[1] = tl->bytes_per_texel > 1 ? sp[1] : sp[0];
            dp[2] = tl->bytes_per_texel > 2 ? sp[2] : sp[0];
            dp[3] = 255;
        }
    free(tmp);
    return 0;
}

/* Unit `unit` has nothing usable bound. The fallback path's descriptor only
 * ever shows unit 0, so only that one needs rewriting. */
static void vk_tex_off(u32 unit)
{
    s_vk.tex_ready[unit] = 0;
    s_vk.tex_sampler[unit] = VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* Same decode as the headless null backend (rsx_null_backend.c,
 * nullsw_bind_texture), so both backends sample identical texels. */
static void vk_cb_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit >= RSX_MAX_TEXTURES || !t || !s_vk.device) return;
    if (!(t->control0 & 0x80000000u) || !t->offset) { vk_tex_off(unit); return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { vk_tex_off(unit); return; }

    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { vk_tex_off(unit); return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    /* The whole mip chain, as the Metal backend reads it: SET_TEXTURE_FORMAT's
     * level count above bit 15 and SET_TEXTURE_CONTROL3's row pitch, laid out
     * by the shared rsx_texture_mip_chain() (which clamps the count to what
     * the dimensions allow). Cube maps are not handled yet: face 0 only. */
    const u32 levels    = (t->format >> 16) & 0xFFFFu;
    const u32 row_pitch = t->control3 & 0xFFFFFu;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, row_pitch, lv);
    if (!nlv || lv[0].tl.compressed) { vk_tex_off(unit); return; }   /* no BC path yet */

    size_t total = 0, off[RSX_MAX_TEXTURE_LEVELS];
    u32 lw[RSX_MAX_TEXTURE_LEVELS], lh[RSX_MAX_TEXTURE_LEVELS];
    for (u32 m = 0; m < nlv; m++) {
        off[m] = total;
        lw[m] = lv[m].w; lh[m] = lv[m].h;
        total += (size_t)lv[m].w * lv[m].h * 4u;
    }
    u8* buf = (u8*)malloc(total);
    if (!buf) { vk_tex_off(unit); return; }
    for (u32 m = 0; m < nlv; m++)
        if (vk_decode_level_rgba8(buf + off[m], vm_base + ea + lv[m].offset,
                                  lv[m].w, lv[m].h, &lv[m].tl)) {
            free(buf); vk_tex_off(unit); return;
        }
    s_vk.tex_ready[unit] = vk_upload_texture_levels(&s_vk.tex[unit], buf, lw, lh, nlv) == 0;
    free(buf);
    s_vk.tex_sampler[unit] = s_vk.tex_ready[unit] ? vk_unit_sampler(t) : VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* ---------------------------------------------------------------------------
 * Render pass, framebuffer, pipelines
 * -------------------------------------------------------------------------*/
static int vk_pick_depth_format(void)
{
    /* With stencil first -- titles use it for shadows, reflections and UI
     * masks -- and D32 first within each group: a D32 depth aspect copies out
     * as 32-bit floats, which is what depth snapshots are built from. */
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if ((fp.optimalTilingFeatures & need) == need) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    /* TRANSFER_DST is a 1.1 format feature bit; 1.0 drivers may not report
     * it although clears work. Retry on the attachment bit alone. */
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    VK_LOG("no usable depth format\n");
    return -1;
chosen:
    s_vk.depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
        s_vk.depth_format == VK_FORMAT_D24_UNORM_S8_UINT)
        s_vk.depth_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return 0;
}

static int vk_create_render_pass(void)
{
    VkAttachmentDescription att[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,     /* ignored without stencil */
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 2, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VK_CHECK(pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_vk.render_pass), "vkCreateRenderPass");

    VkImageView views[2] = { s_vk.color.view, s_vk.depth.view };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_vk.render_pass, .attachmentCount = 2,
                                    .pAttachments = views, .width = s_vk.width,
                                    .height = s_vk.height, .layers = 1 };
    VK_CHECK(pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_vk.framebuffer), "vkCreateFramebuffer");
    return 0;
}

static int vk_create_shader(const uint32_t* code, size_t bytes, VkShaderModule* out)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VK_CHECK(pvkCreateShaderModule(s_vk.device, &ci, NULL, out), "vkCreateShaderModule");
    return 0;
}

static int vk_create_pipeline_objects(void)
{
    if (vk_create_shader(rsx_vk_fallback_vert_spv, sizeof rsx_vk_fallback_vert_spv, &s_vk.vs) ||
        vk_create_shader(rsx_vk_fallback_frag_spv, sizeof rsx_vk_fallback_frag_spv, &s_vk.fs))
        return -1;

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_vk.set_layout),
             "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_vk.desc_pool), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_vk.desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &s_vk.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_vk.desc_set), "vkAllocateDescriptorSets");

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int32_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_vk.set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_vk.pipe_layout),
             "vkCreatePipelineLayout");

    /* Nearest + repeat: the null backend's point sample with wrapping. */
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .maxLod = 0.0f };
    VK_CHECK(pvkCreateSampler(s_vk.device, &sci, NULL, &s_vk.sampler), "vkCreateSampler");

    /* A 1x1 magenta dummy keeps the descriptor valid before any bind --
     * the same "not bound" colour the null backend's sampler returns. */
    static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
    if (vk_upload_texture(&s_vk.dummy, magenta, 1, 1)) return -1;
    vk_write_texture_descriptor();
    return 0;
}

/* NV4097 depth function is the GL enum 0x200 NEVER .. 0x207 ALWAYS, which is
 * VkCompareOp 0..7 in the same order. Anything else passes, as in the null
 * and D3D12 backends (including the 1 rsx_state_init seeds). */
static u32 vk_compare_slot(u32 gl_func)
{
    return (gl_func >= 0x200u && gl_func <= 0x207u) ? gl_func - 0x200u
                                                    : (u32)VK_COMPARE_OP_ALWAYS;
}

static VkPipeline vk_get_pipeline(int ztest, int zwrite, u32 cmp)
{
    u32 slot = ((u32)ztest * 2u + (u32)zwrite) * 8u + cmp;
    if (s_vk.pipelines[slot]) return s_vk.pipelines[slot];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_vk.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_vk.fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, sizeof(vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, pos) },
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, col) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(vk_vertex, uv)  },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* No culling: the null backend fills both windings. */
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_vk.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL, &p);
    s_vk.pipe_cache_dirty = 1;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateGraphicsPipelines failed (%d)\n", (int)r); return VK_NULL_HANDLE; }
    s_vk.pipelines[slot] = p;
    return p;
}

/* ---------------------------------------------------------------------------
 * Draw path
 * -------------------------------------------------------------------------*/
static void vk_cb_track_state(void* ud, const rsx_state* state)
{
    (void)ud; s_vk.state = state;
}

static int vk_push_vertex(const float pos[4], const float col[4], const float uv[4])
{
    if (s_vk.cpu_count == s_vk.cpu_cap) {
        size_t cap = s_vk.cpu_cap ? s_vk.cpu_cap * 2 : 1024;
        vk_vertex* n = (vk_vertex*)realloc(s_vk.cpu_verts, cap * sizeof *n);
        if (!n) return -1;
        s_vk.cpu_verts = n; s_vk.cpu_cap = cap;
    }
    vk_vertex* v = &s_vk.cpu_verts[s_vk.cpu_count++];
    memcpy(v->pos, pos, sizeof v->pos);
    memcpy(v->col, col, sizeof v->col);
    v->uv[0] = uv[0]; v->uv[1] = uv[1];
    return 0;
}

/* One triangle, colour from its first vertex (the null backend's flat shade). */
static void vk_emit_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    float p[3][4], uv[3][4], col[4];
    rsx_fetch_attrib(st, 0, i0, p[0]);
    rsx_fetch_attrib(st, 0, i1, p[1]);
    rsx_fetch_attrib(st, 0, i2, p[2]);
    rsx_fetch_attrib(st, 3, i0, col);
    rsx_fetch_attrib(st, 8, i0, uv[0]);
    rsx_fetch_attrib(st, 8, i1, uv[1]);
    rsx_fetch_attrib(st, 8, i2, uv[2]);
    for (int k = 0; k < 3; k++) vk_push_vertex(p[k], col, uv[k]);
}

/* Called once per expanded triangle: the fixed-function path records the
 * null backend's flat-shaded vertex, the guest path all sixteen attributes. */
typedef void (*vk_tri_fn)(const rsx_state* st, u32 i0, u32 i1, u32 i2);

/* Primitive expansion, identical to the null backend's draw_prim(). */
static void vk_expand(const rsx_state* st, u32 prim, u32 first, u32 count, vk_tri_fn emit)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3) emit(st, first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            emit(st, first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++) emit(st, first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            emit(st, first + i, first + i + 1, first + i + 2);
            emit(st, first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            emit(st, first + i, first + i + 1, first + i + 3);
            emit(st, first + i, first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines: no coverage, as in the null backend */
    }
}

static int vk_ensure_vertex_buffer(VkDeviceSize bytes)
{
    if (s_vk.vertices.buf && s_vk.vertices.size >= bytes) return 0;
    VkDeviceSize size = s_vk.vertices.size ? s_vk.vertices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_vk.vertices);   /* idle: every submission is waited on */
    if (vk_create_host_buffer(&s_vk.vertices, size,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return -1;
    if (!s_vk.vertices.coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest programs (stage V3)
 *
 * With the HLSL -> SPIR-V translator built and PS3RECOMP_VK_GUEST_PROGRAMS=1,
 * a draw runs the guest's own vertex and fragment programs, as the Metal
 * backend's guest path does and keyed the same way: decompiled to HLSL by the
 * shared decompilers, translated by rsx_shader_spirv.cpp, cached per program.
 * Constants use the Metal/D3D12 layout: VPConst is the 512 transform
 * constants plus the viewport epilogue, PSConstants the fragment program's
 * inline constants plus fp_alpha.
 *
 * Vertices are still fetched and expanded on the CPU through the shared
 * rsx_fetch_attrib(), now all sixteen attributes (a disabled one reads its
 * constant register, as on the hardware). Every RSX vertex format therefore
 * arrives as float4, and the pipeline has one fixed input layout: location n
 * is attribute n, which is what the vertex decompiler declares.
 *
 * A program that needs a cube map or a vertex texture falls back to the
 * fixed-function path, with a message. Not honoured on this path yet: the RSX
 * viewport and scissor (the whole target is used, as on the fallback path),
 * blending, stencil, culling, per-unit sampler state.
 * -------------------------------------------------------------------------*/
#define VK_VP_CACHE      256
#define VK_FP_CACHE      512
#define VK_GPIPE_CACHE   512
#define VK_FP_MAX_BYTES  4096u              /* bound on a fragment program, as Metal/D3D12 */
#define VK_HLSL_BYTES    (256u * 1024u)
#define VK_SPV_WORDS     (256u * 1024u)
#define VK_VPCONST_BYTES ((RSX_MAX_VERTEX_CONSTANTS + 2u) * 16u)
#define VK_GUEST_ATTRS   16u
#define VK_GUEST_FLOATS  (VK_GUEST_ATTRS * 4u)   /* per vertex */

typedef struct { u32 hash; VkShaderModule mod; } vk_vp_entry;
typedef struct { u64 key; VkShaderModule mod; u32 nconst; } vk_fp_entry;
typedef struct { int vs, fs; u32 depth_key; VkPipeline pipe; } vk_gpipe_entry;

static struct {
    int                   on;
    char*                 hlsl;
    u32*                  spv;
    char                  log[4096];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    vk_buffer             ubo;              /* VPConst at 0, PSConstants at ps_off */
    VkDeviceSize          ps_off;
    VkDeviceSize          max_ubo_range;
    VkDeviceSize          sb_align, max_sb_range;   /* shader-fetch storage buffers */
    vk_buffer             vertices;
    float*                cpu;
    size_t                cpu_cap, cpu_count;   /* in vertices */
    vk_vp_entry           vp[VK_VP_CACHE];     u32 vp_count;
    vk_fp_entry           fp[VK_FP_CACHE];     u32 fp_count;
    vk_gpipe_entry        pipes[VK_GPIPE_CACHE]; u32 pipe_count;
    rsx_fp_constant_block consts;
    u32                   draws, last_draws;
    u32                   warned;
} s_g;

int rsx_vulkan_backend_guest_programs(void)
{
    const char* v = getenv("PS3RECOMP_VK_GUEST_PROGRAMS");
    return rsx_hlsl_to_spirv_available() && v && v[0] && v[0] != '0';
}

static u32 vk_fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 vk_fnv1a64(const void* d, size_t n, u64 h)
{
    const u8* p = (const u8*)d;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Built from the registers, as the Metal and D3D12 backends do. */
static u32 vk_cube_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
        if ((t->control0 & 0x80000000u) && (t->format & 4u) && w && w == h) m |= 1u << u;
    }
    return m;
}

static u32 vk_vtex_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u) m |= 1u << u;
    return m;
}

static VkShaderModule vk_guest_module(const char* what, int stage)
{
    u32 n = 0;
    if (rsx_hlsl_to_spirv(s_g.hlsl, stage, s_g.spv, VK_SPV_WORDS, &n,
                          s_g.log, sizeof s_g.log) != 0) {
        VK_LOG("%s: %s\n", what, s_g.log);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)n * 4u, .pCode = s_g.spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        VK_LOG("%s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    return m;
}

/* The vertex program, keyed on its own bytes to its end bit (as Metal). */
static int vk_vp_slot(const rsx_state* st)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    const u32 hash = vk_fnv1a32(uc, len);
    for (u32 i = 0; i < s_g.vp_count; i++)
        if (s_g.vp[i].hash == hash) return s_g.vp[i].mod ? (int)i : -1;
    if (s_g.vp_count >= VK_VP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "vertex program %08X", hash);
    VkShaderModule m = VK_NULL_HANDLE;
    const int ni = rsx_vp_decompile_ex(uc, len, 0, s_g.hlsl, VK_HLSL_BYTES);
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_VERTEX);
    if (s_g.vp_count < 32)
        VK_LOG("%s: %d instrs -> %s\n", what, ni, m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.vp_count++;
    s_g.vp[slot].hash = hash;
    s_g.vp[slot].mod  = m;
    return m ? slot : -1;
}

/* The fragment program, resolved and keyed as the Metal backend's
 * fp_slot_for: structure (inline constants live in PSConstants), export
 * width, and the alpha test patched into the source. No cube units here --
 * the caller has already sent those to the fixed-function path. */
static int vk_fp_slot(const rsx_state* st, const u8** uc)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;
    u64 key = rsx_fp_structural_hash(*uc, VK_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                       /* malformed or unterminated */
    const u32 ctrl     = st->shader_control;
    const u32 ctrl_key = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn = alpha_en ? st->alpha_func : 0u;
    key = vk_fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = vk_fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = vk_fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    for (u32 i = 0; i < s_g.fp_count; i++)
        if (s_g.fp[i].key == key) return s_g.fp[i].mod ? (int)i : -1;
    if (s_g.fp_count >= VK_FP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "fragment program %016llX", (unsigned long long)key);
    VkShaderModule m = VK_NULL_HANDLE;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, VK_FP_MAX_BYTES, ctrl, 0,
                                          s_g.hlsl, VK_HLSL_BYTES, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_g.hlsl, VK_HLSL_BYTES, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_FRAGMENT);
    if (s_g.fp_count < 32)
        VK_LOG("%s: %d instrs, %u constants -> %s\n", what, ni, nconst,
               m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.fp_count++;
    s_g.fp[slot].key    = key;
    s_g.fp[slot].mod    = m;
    s_g.fp[slot].nconst = nconst;
    return m ? slot : -1;
}

static VkPipeline vk_guest_pipeline(int vs, int fs, int ztest, int zwrite, u32 cmp)
{
    const u32 dkey = (u32)ztest | ((u32)zwrite << 1) | (cmp << 2);
    for (u32 i = 0; i < s_g.pipe_count; i++)
        if (s_g.pipes[i].vs == vs && s_g.pipes[i].fs == fs && s_g.pipes[i].depth_key == dkey)
            return s_g.pipes[i].pipe;
    if (s_g.pipe_count >= VK_GPIPE_CACHE) return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_g.vp[vs].mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_g.fp[fs].mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, VK_GUEST_FLOATS * 4u, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) {
        va[a].location = a;
        va[a].binding  = 0;
        va[a].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[a].offset   = a * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = VK_GUEST_ATTRS, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_g.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL, &p);
    s_vk.pipe_cache_dirty = 1;
    if (r != VK_SUCCESS) {
        VK_LOG("guest pipeline: vkCreateGraphicsPipelines failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    vk_gpipe_entry* e = &s_g.pipes[s_g.pipe_count++];
    e->vs = vs; e->fs = fs; e->depth_key = dkey; e->pipe = p;
    return p;
}

/* One vertex: all sixteen attributes as float4, attribute n at float 4n. */
static int vk_guest_push(const rsx_state* st, u32 idx)
{
    if (s_g.cpu_count == s_g.cpu_cap) {
        size_t cap = s_g.cpu_cap ? s_g.cpu_cap * 2 : 1024;
        float* n = (float*)realloc(s_g.cpu, cap * VK_GUEST_FLOATS * sizeof(float));
        if (!n) return -1;
        s_g.cpu = n; s_g.cpu_cap = cap;
    }
    float* v = s_g.cpu + s_g.cpu_count * VK_GUEST_FLOATS;
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) rsx_fetch_attrib(st, (int)a, idx, v + a * 4u);
    s_g.cpu_count++;
    return 0;
}

static void vk_guest_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    vk_guest_push(st, i0);
    vk_guest_push(st, i1);
    vk_guest_push(st, i2);
}

static int vk_guest_init(void)
{
    if (!rsx_vulkan_backend_guest_programs()) return 0;
    s_g.hlsl = (char*)malloc(VK_HLSL_BYTES);
    s_g.spv  = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!s_g.hlsl || !s_g.spv) { VK_LOG("guest programs: out of memory\n"); return -1; }

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_g.max_ubo_range = p.limits.maxUniformBufferRange;
    VkDeviceSize align = p.limits.minUniformBufferOffsetAlignment;
    if (align == 0) align = 256;
    s_g.ps_off = (VK_VPCONST_BYTES + align - 1u) / align * align;
    if (VK_VPCONST_BYTES > s_g.max_ubo_range) {
        VK_LOG("guest programs: maxUniformBufferRange %llu < VPConst\n",
               (unsigned long long)s_g.max_ubo_range);
        return -1;
    }

    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[5] = {
        { RSX_SPIRV_VPCONST_BINDING, VK_G_UBO_TYPE, 1, both, NULL },
        { RSX_SPIRV_PSCONST_BINDING, VK_G_UBO_TYPE, 1, both, NULL },
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_VFETCH_BINDING, VK_G_SBO_TYPE, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 5, .pBindings = b };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_g.set_layout),
             "vkCreateDescriptorSetLayout(guest)");
    VkDescriptorPoolSize ps[4] = {
        { VK_G_UBO_TYPE, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
        { VK_G_SBO_TYPE, 1 },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 4, .pPoolSizes = ps };
    {
        VkPhysicalDeviceProperties pp;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &pp);
        s_g.sb_align = pp.limits.minStorageBufferOffsetAlignment > 16u
                     ? pp.limits.minStorageBufferOffsetAlignment : 16u;
        s_g.max_sb_range = pp.limits.maxStorageBufferRange;
    }
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_g.pool),
             "vkCreateDescriptorPool(guest)");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_g.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_g.set), "vkAllocateDescriptorSets(guest)");
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_g.pipe_layout),
             "vkCreatePipelineLayout(guest)");
    if (vk_create_host_buffer(&s_g.ubo,
                              s_g.ps_off + (RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_g.ubo.coherent) {
        VK_LOG("guest programs: no host-coherent uniform memory\n");
        return -1;
    }
    s_g.on = 1;
    VK_LOG("guest programs: on (HLSL -> SPIR-V through glslang)\n");
    return 0;
}

static void vk_guest_shutdown(void)
{
    if (s_vk.device) {
        for (u32 i = 0; i < s_g.pipe_count; i++)
            if (s_g.pipes[i].pipe) pvkDestroyPipeline(s_vk.device, s_g.pipes[i].pipe, NULL);
        for (u32 i = 0; i < s_g.vp_count; i++)
            if (s_g.vp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.vp[i].mod, NULL);
        for (u32 i = 0; i < s_g.fp_count; i++)
            if (s_g.fp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.fp[i].mod, NULL);
        if (s_g.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_g.pipe_layout, NULL);
        if (s_g.pool)        pvkDestroyDescriptorPool(s_vk.device, s_g.pool, NULL);
        if (s_g.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_g.set_layout, NULL);
        vk_destroy_buffer(&s_g.ubo);
        vk_destroy_buffer(&s_g.vertices);
    }
    free(s_g.hlsl);
    free(s_g.spv);
    free(s_g.cpu);
    memset(&s_g, 0, sizeof s_g);
}

static int vk_ensure_buffer(vk_buffer* b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= bytes) return 0;
    VkDeviceSize size = b->size ? b->size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(b);                 /* idle: every submission is waited on */
    if (vk_create_host_buffer(b, size, usage)) return -1;
    if (!b->coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}


/* Returns 1 when the draw went through the guest programs (or had nothing to
 * draw), 0 when the caller must use the fixed-function path instead. */
static int vk_guest_draw(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!s_g.on) return 0;
    if (vk_cube_mask(st) || vk_vtex_mask(st)) {
        if (!(s_g.warned & 1u)) {
            VK_LOG("guest programs: cube maps and vertex textures are not supported "
                   "yet; those draws use the fixed-function path\n");
            s_g.warned |= 1u;
        }
        return 0;
    }
    const int vs = vk_vp_slot(st);
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = vk_fp_slot(st, &fp_uc);
    if (fs < 0) return 0;
    /* The constant count must be what the program was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, VK_FP_MAX_BYTES, &s_g.consts) < 0 ||
        s_g.consts.count != s_g.fp[fs].nconst)
        return 0;
    const u32 nslots = s_g.consts.count ? s_g.consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;
    if (fp_len > s_g.max_ubo_range) return 0;

    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_guest_pipeline(vs, fs, ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return 0;

    s_g.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_guest_tri);
    if (!s_g.cpu_count) return 1;
    const VkDeviceSize bytes = (VkDeviceSize)s_g.cpu_count * VK_GUEST_FLOATS * sizeof(float);
    if (vk_ensure_buffer(&s_g.vertices, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return 0;
    memcpy(s_g.vertices.ptr, s_g.cpu, (size_t)bytes);

    /* VPConst: the 512 transform constants, then the viewport epilogue as the
     * Metal and D3D12 backends write it -- x/y identity, and z remapped from
     * GL clip space to [0, 1] when the guest programmed a z scale. */
    u8* vpc = (u8*)s_g.ubo.ptr;
    memcpy(vpc, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16u);
    float* vpx = (float*)(vpc + RSX_MAX_VERTEX_CONSTANTS * 16u);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    /* PSConstants: inline constants as host-order bit patterns, then fp_alpha. */
    u8* fpc = (u8*)s_g.ubo.ptr + s_g.ps_off;
    memset(fpc, 0, fp_len);
    if (s_g.consts.count) memcpy(fpc, s_g.consts.values, s_g.consts.count * 16u);
    float* alpha = (float*)(fpc + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);

    /* Descriptors: rewritten per draw, which is safe because every submission
     * is waited on before the next one is recorded. */
    VkDescriptorBufferInfo bi[2] = {
        { s_g.ubo.buf, 0, VK_VPCONST_BYTES },
        { s_g.ubo.buf, s_g.ps_off, fp_len },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         s_vk.tex_ready[u] ? s_vk.tex[u].view : s_vk.dummy.view,
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ s_vk.tex_sampler[u] ? s_vk.tex_sampler[u] : s_vk.sampler,
                                         VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_G_UBO_TYPE, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_G_UBO_TYPE, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);

    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vk_cs_forget();
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vpt = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vpt);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                             0, 1, &s_g.set, VK_G_DYN_COUNT, s_dyn_zero);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_g.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_g.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (vk_submit_and_wait()) return 0;
    s_g.draws++;
    return 1;
}

static void vk_draw(u32 prim, u32 first, u32 count)
{
    const rsx_state* st = s_vk.state;
    if (!st || !s_vk.device || count < 3) return;
    if (vk_guest_draw(st, prim, first, count)) return;

    s_vk.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_emit_tri);
    if (!s_vk.cpu_count) return;

    const VkDeviceSize bytes = (VkDeviceSize)s_vk.cpu_count * sizeof(vk_vertex);
    if (vk_ensure_vertex_buffer(bytes)) return;
    memcpy(s_vk.vertices.ptr, s_vk.cpu_verts, (size_t)bytes);

    /* Depth writes need the test enabled, as on the hardware and in both
     * reference backends. */
    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_get_pipeline(ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return;
    const int32_t textured = (s_vk.tex_ready[0] && st->vertex_attribs[8].enabled) ? 1 : 0;

    if (vk_begin()) return;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vk_cs_forget();
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* Whole target, as the null backend's ndc_to_px maps it. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_vk.pipe_layout,
                             0, 1, &s_vk.desc_set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_vk.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof textured, &textured);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_vk.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_vk.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}

static void vk_cb_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    vk_draw(primitive, first, count);
}

static void vk_cb_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* Not read yet, as in the null backend: the harness geometry is
     * non-indexed. Real titles need this; it lands with the index fetch. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

/* ---------------------------------------------------------------------------
 * Clear and present
 * -------------------------------------------------------------------------*/
static void vk_cb_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud; (void)stencil;                       /* no stencil buffer yet */
    s_vk.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the colour channels
     * (all or nothing, as in the null backend). */
    const int do_color = (flags & 0xF0u) != 0;
    const int do_depth = (flags & 0x01u) != 0;
    if (!s_vk.device || (!do_color && !do_depth)) return;

    if (vk_begin()) return;
    if (do_color) {
        VkClearColorValue v;
        v.float32[0] = (float)((color >> 16) & 0xFFu) / 255.0f;   /* R */
        v.float32[1] = (float)((color >>  8) & 0xFFu) / 255.0f;   /* G */
        v.float32[2] = (float)( color        & 0xFFu) / 255.0f;   /* B */
        v.float32[3] = (float)((color >> 24) & 0xFFu) / 255.0f;   /* A */
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    if (do_depth) {
        VkClearDepthStencilValue d = { depth, 0 };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    }
    vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Optional window: PS3RECOMP_VK_WINDOW=1
 *
 * An SDL2 window with a Vulkan swapchain. Rendering still targets the
 * offscreen image, so readback and every test are unchanged; a present then
 * also blits that image into the next swapchain image. Any failure on this
 * path drops back to headless with a message instead of failing the run.
 * -------------------------------------------------------------------------*/
static int vk_env_on(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] && v[0] != '0';
}

static void vk_window_drop(const char* why)
{
    if (why) VK_LOG("window disabled, continuing headless: %s\n", why);
    if (s_vk.device && pvkDeviceWaitIdle) {
        vk_device_idle();
        for (u32 i = 0; i < 8; i++)
            if (s_vk.sc_done[i]) {
                pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
                s_vk.sc_done[i] = VK_NULL_HANDLE;
            }
        if (s_vk.sem_acquire) pvkDestroySemaphore(s_vk.device, s_vk.sem_acquire, NULL);
        if (s_vk.swapchain && pvkDestroySwapchainKHR)
            pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
    }
    if (s_vk.surface && s_vk.instance && pvkDestroySurfaceKHR)
        pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
    if (s_vk.window) {
#ifdef _WIN32
        DestroyWindow(s_vk.window);
#else
        SDL_DestroyWindow(s_vk.window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
#endif
    }
    s_vk.window = NULL;
    s_vk.surface = VK_NULL_HANDLE;
    s_vk.swapchain = VK_NULL_HANDLE;
    s_vk.sem_acquire = VK_NULL_HANDLE;
    s_vk.sc_count = 0;
    s_vk.windowed = 0;
}

#ifdef _WIN32
/* Borderless fullscreen on the window's monitor and back, Alt+Enter or F11 as
 * in RPCS3. The swapchain follows on its next acquire/present (out of date). */
static void vk_toggle_fullscreen(HWND hwnd)
{
    static WINDOWPLACEMENT windowed = { sizeof windowed };
    const DWORD style = (DWORD)GetWindowLongA(hwnd, GWL_STYLE);
    if (style & WS_OVERLAPPEDWINDOW) {
        MONITORINFO mi = { sizeof mi };
        if (!GetWindowPlacement(hwnd, &windowed) ||
            !GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) return;
        SetWindowLongA(hwnd, GWL_STYLE, (LONG)((style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP));
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongA(hwnd, GWL_STYLE, (LONG)((style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW));
        SetWindowPlacement(hwnd, &windowed);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

static LRESULT CALLBACK vk_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_DPICHANGED:         /* moved to a monitor of another scale */
        if (GetWindowLongA(hwnd, GWL_STYLE) & WS_OVERLAPPEDWINDOW) {
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    case WM_CLOSE:
        s_vk.quit_requested = 1;
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) s_vk.quit_requested = 1;
        else if (wp == VK_F11 && !(lp & (1 << 30))) vk_toggle_fullscreen(hwnd);
        /* F9: the draw engine's forced MSAA off -> 2x -> 4x -> 8x -> off, from the next frame; only
         * with RSX_ENGINE_FORCE_MSAA_KEY=1 (rsx_draw_engine_force_msaa_key does nothing else). */
        else if (wp == VK_F9 && !(lp & (1 << 30)) && s_vk.eng_active) rsx_draw_engine_force_msaa_key();
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29)) && !(lp & (1 << 30))) {
            vk_toggle_fullscreen(hwnd);
            return 0;
        }
        break;
    case WM_SYSCHAR:
        if (wp == VK_RETURN) return 0;   /* no "invalid key" beep for Alt+Enter */
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* Per-monitor DPI awareness, so the swapchain is the window's real pixels
 * (fullscreen on a 125% display is 1920x1080, not 1536x864 stretched by the
 * compositor). Looked up: without it (before Windows 10 1703) the window is
 * scaled as before. Returns the DPI to size the window with. */
static UINT vk_dpi_aware(void)
{
    typedef BOOL (WINAPI *set_ctx_fn)(HANDLE);
    typedef UINT (WINAPI *dpi_fn)(void);
    HMODULE u = GetModuleHandleA("user32.dll");
    set_ctx_fn set_ctx = u ? (set_ctx_fn)(void*)GetProcAddress(u, "SetProcessDpiAwarenessContext") : NULL;
    dpi_fn system_dpi = u ? (dpi_fn)(void*)GetProcAddress(u, "GetDpiForSystem") : NULL;
    if (!set_ctx || !system_dpi) return 96;
    set_ctx((HANDLE)-4);        /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
    return system_dpi();
}

/* The window belongs to the thread that calls init: the same one has to pump
 * its messages (rsx_vulkan_backend_pump_messages) and present. */
static void vk_window_open(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    HINSTANCE inst = GetModuleHandleA(NULL);
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc   = vk_wndproc;
    wc.hInstance     = inst;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon         = LoadIconA(inst, MAKEINTRESOURCEA(1));   /* the executable's icon, if it has one */
    wc.lpszClassName = "ps3recomp_vulkan";
    RegisterClassA(&wc);             /* fails harmlessly when already registered */

    /* The guest size at the display's scale: on screen as large as before, but no larger
     * than the work area less the frame (a 1920x1080 guest at 125% is 2400x1350):
     * rsx_window_fit.h. The display image keeps the guest's size either way. */
    const DWORD style = WS_OVERLAPPEDWINDOW;
    const UINT dpi = vk_dpi_aware();
    int cw = MulDiv((int)s_vk.width, (int)dpi, 96), ch = MulDiv((int)s_vk.height, (int)dpi, 96);
    int px = CW_USEDEFAULT, py = CW_USEDEFAULT;   /* a shrunk window goes to the work area's top */
    {
        RECT wa, fr = { 0, 0, 0, 0 };
        AdjustWindowRect(&fr, style, FALSE);
        const int want_w = cw;
        if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0)) {
            const int room_w = (int)(wa.right - wa.left) - (int)(fr.right - fr.left);
            rsx_window_fit(&cw, &ch, room_w, (int)(wa.bottom - wa.top) - (int)(fr.bottom - fr.top));
            if (cw != want_w) { px = (int)wa.left + (room_w - cw) / 2; py = (int)wa.top; }
        }
    }
    RECT r = { 0, 0, cw, ch };
    AdjustWindowRect(&r, style, FALSE);
    s_vk.windowed = 1;          /* so vk_window_drop also cleans up */
    s_vk.window = CreateWindowExA(0, wc.lpszClassName,
                                  title && title[0] ? title : "ps3recomp",
                                  style, px, py,
                                  r.right - r.left, r.bottom - r.top,
                                  NULL, NULL, inst, NULL);
    if (!s_vk.window) {
        char why[64];
        snprintf(why, sizeof why, "CreateWindowEx failed (error %lu)", GetLastError());
        vk_window_drop(why);
        return;
    }
    {   /* AdjustWindowRect's frame is not per-monitor: correct the client size. */
        RECT c, wr;
        GetClientRect(s_vk.window, &c);
        GetWindowRect(s_vk.window, &wr);
        const int dw = cw - (c.right - c.left);
        const int dh = ch - (c.bottom - c.top);
        if (dw || dh)
            SetWindowPos(s_vk.window, NULL, 0, 0, wr.right - wr.left + dw, wr.bottom - wr.top + dh,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    /* PS3RECOMP_VK_FULLSCREEN starts fullscreen; leaving it restores this size. */
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN")) vk_toggle_fullscreen(s_vk.window);
    ShowWindow(s_vk.window, SW_SHOW);
    s_vk.inst_exts[0] = VK_KHR_SURFACE_EXTENSION_NAME;
    s_vk.inst_exts[1] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
    s_vk.inst_ext_count = 2;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: Win32\n");
}

static int vk_create_surface(void)
{
    PFN_vkCreateWin32SurfaceKHR create = (PFN_vkCreateWin32SurfaceKHR)
        pvkGetInstanceProcAddr(s_vk.instance, "vkCreateWin32SurfaceKHR");
    if (!create) return -1;
    VkWin32SurfaceCreateInfoKHR ci = { .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                                       .hinstance = GetModuleHandleA(NULL),
                                       .hwnd = s_vk.window };
    return create(s_vk.instance, &ci, NULL, &s_vk.surface) == VK_SUCCESS ? 0 : -1;
}

static void vk_drawable_size(int* w, int* h)
{
    RECT r;
    GetClientRect(s_vk.window, &r);
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}

static unsigned long long vk_ticks_ms(void) { return GetTickCount64(); }
static unsigned long long vk_ticks_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (unsigned long long)(t.QuadPart / freq.QuadPart * 1000000 +
                                t.QuadPart % freq.QuadPart * 1000000 / freq.QuadPart);
}
#else
static void vk_window_open(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        VK_LOG("window disabled, continuing headless: SDL video init failed: %s\n", SDL_GetError());
        return;
    }
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN;
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    s_vk.window = SDL_CreateWindow(title && title[0] ? title : "ps3recomp",
                                   SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   (int)s_vk.width, (int)s_vk.height, flags);
    s_vk.windowed = 1;          /* so vk_window_drop also shuts SDL video down */
    if (!s_vk.window) {
        char why[256];
        snprintf(why, sizeof why, "SDL_CreateWindow failed: %s", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    unsigned n = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, NULL) || n == 0 || n > 16 ||
        !SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, s_vk.inst_exts)) {
        char why[256];
        snprintf(why, sizeof why, "no Vulkan surface extensions (%s)", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    s_vk.inst_ext_count = n;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: SDL video driver '%s', %u surface extension(s)\n",
           SDL_GetCurrentVideoDriver(), n);
}

static int vk_create_surface(void)
{
    return SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, &s_vk.surface) ? 0 : -1;
}

static void vk_drawable_size(int* w, int* h)
{
    SDL_Vulkan_GetDrawableSize(s_vk.window, w, h);
}

static unsigned long long vk_ticks_ms(void) { return SDL_GetTicks(); }
static unsigned long long vk_ticks_us(void)
{
    const Uint64 f = SDL_GetPerformanceFrequency(), t = SDL_GetPerformanceCounter();
    return (unsigned long long)(t / f * 1000000u + t % f * 1000000u / f);
}
#endif

static int vk_create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_vk.phys, s_vk.surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VK_LOG("swapchain images cannot be blit destinations\n"); return -1;
    }

    u32 nf = 0;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, NULL),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
    if (nf > 64) nf = 64;
    VkSurfaceFormatKHR fmts[64];
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, fmts),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    /* UNORM, not SRGB: the offscreen target holds the guest's values as-is. */
    VkSurfaceFormatKHR fmt = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
    } else {
        static const VkFormat pref[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        int found = 0;
        for (size_t k = 0; k < 2 && !found; k++)
            for (u32 i = 0; i < nf; i++)
                if (fmts[i].format == pref[k]) { fmt = fmts[i]; found = 1; break; }
    }
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, fmt.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VK_LOG("swapchain format %d cannot be a blit destination\n", (int)fmt.format); return -1;
    }

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w = 0, hh = 0;
        vk_drawable_size(&w, &hh);
        ext.width = (u32)w; ext.height = (u32)hh;
        if (ext.width  < caps.minImageExtent.width)  ext.width  = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width  > caps.maxImageExtent.width)  ext.width  = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    /* Minimized: Windows reports a 0x0 surface. Not an error -- the caller
     * keeps the window and tries again on a later present. */
    if (!ext.width || !ext.height) return 1;

    u32 count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

    static const VkCompositeAlphaFlagBitsKHR alphas[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (size_t k = 0; k < 4; k++)
        if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }

    /* PS3RECOMP_VK_PRESENT_MODE=immediate|mailbox|fifo (default fifo, the one
     * mode every driver has): RPCS3's VSync setting (off = immediate, else
     * mailbox; full = fifo). A mode the surface lacks falls back to fifo. */
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    {
        const char* e = getenv("PS3RECOMP_VK_PRESENT_MODE");
        VkPresentModeKHR want = !e ? mode
                              : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
                              : !strcmp(e, "mailbox")   ? VK_PRESENT_MODE_MAILBOX_KHR : mode;
        VkPresentModeKHR modes[8];
        u32 nm = 8;
        if (want != mode && pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &nm, modes) >= 0)
            for (u32 k = 0; k < nm; k++)
                if (modes[k] == want) mode = want;
        if (mode != want) VK_LOG("present mode %s not supported, using fifo\n", e);
    }

    VkSwapchainKHR old = s_vk.swapchain;
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = s_vk.surface, .minImageCount = count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = mode,
        .clipped = VK_TRUE, .oldSwapchain = old,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = pvkCreateSwapchainKHR(s_vk.device, &sci, NULL, &sc);
    if (old) pvkDestroySwapchainKHR(s_vk.device, old, NULL);
    s_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateSwapchainKHR failed (VkResult %d)\n", (int)r); return -1; }
    s_vk.swapchain = sc;

    u32 n = 0;
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, NULL), "vkGetSwapchainImagesKHR");
    if (n == 0 || n > 8) { VK_LOG("unsupported swapchain image count %u\n", n); return -1; }
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, s_vk.sc_images), "vkGetSwapchainImagesKHR");

    for (u32 i = 0; i < 8; i++)
        if (s_vk.sc_done[i]) {
            pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
            s_vk.sc_done[i] = VK_NULL_HANDLE;
        }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sc_done[i]), "vkCreateSemaphore");

    s_vk.sc_extent = ext;
    s_vk.sc_count = n;
    VK_LOG("window swapchain %ux%u, %u images, format %d\n", ext.width, ext.height, n, (int)fmt.format);
    return 0;
}

static void vk_swapchain_lost(void)
{
    vk_device_idle();
    int r = vk_create_swapchain();
    if (r < 0) vk_window_drop("the swapchain could not be recreated");
    s_vk.sc_stale = r > 0;
}

/* Blit the offscreen target into the next swapchain image and present it. */
static void vk_present_window(void)
{
    if (!s_vk.windowed || !s_vk.swapchain) return;
    if (s_vk.sc_stale) {
        vk_swapchain_lost();
        if (s_vk.sc_stale || !s_vk.windowed) return;
    }

    u32 idx = 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, UINT64_MAX,
                                        s_vk.sem_acquire, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }

    /* The present's own command buffer: free, since every caller has waited
     * for its copy (present_fence) first. */
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) { VK_LOG("vkResetCommandBuffer (window) failed\n"); return; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { VK_LOG("vkBeginCommandBuffer (window) failed\n"); return; }
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)s_vk.width, (int32_t)s_vk.height, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, 0, 0 },
                        { (int32_t)s_vk.sc_extent.width, (int32_t)s_vk.sc_extent.height, 1 } },
    };
    pvkCmdBlitImage(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, VK_FILTER_LINEAR);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer failed\n"); return; }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sem_acquire,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx],
    };
    pvkResetFences(s_vk.device, 1, &s_vk.window_fence);
    if (vk_queue_submit(&si, s_vk.window_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window) failed\n"); return;
    }
    vk_wait_fence(s_vk.window_fence, RSX_BE_CAUSE_PRESENT);

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    r = vk_queue_present(&pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
    else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
}

/* PS3RECOMP_VK_RECORD=<file>: every presented frame, as read back for the
 * dump, piped into ffmpeg at 60 fps (frame-counted, so a slow frame does not
 * shift the video's timeline). PS3RECOMP_VK_RECORD_FRAMES ends it after that
 * many frames so the file is finalized; PS3RECOMP_VK_RECORD_ARGS replaces the
 * encoder options. The pipe write blocks the present when ffmpeg falls
 * behind. */
static void vk_record_open(void)
{
    const char* path = getenv("PS3RECOMP_VK_RECORD");
    if (!path || !*path) return;
    const char* args = getenv("PS3RECOMP_VK_RECORD_ARGS");
    if (!args) args = "-c:v libx264 -preset veryfast -crf 10 -pix_fmt yuv420p";
    const char* n = getenv("PS3RECOMP_VK_RECORD_FRAMES");
    s_vk.record_left = (n && atoi(n) > 0) ? (u32)atoi(n) : 0xFFFFFFFFu;
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "ffmpeg -hide_banner -loglevel error -y -f rawvideo -pix_fmt rgba "
             "-s %ux%u -r 60 -i - %s \"%s\"", s_vk.width, s_vk.height, args, path);
#ifdef _WIN32
    s_vk.record = _popen(cmd, "wb");
#else
    s_vk.record = popen(cmd, "w");
#endif
    if (!s_vk.record) VK_LOG("cannot start ffmpeg for the recording: %s\n", cmd);
    else              VK_LOG("recording to %s\n", path);
}

static void vk_record_close(void)
{
    if (!s_vk.record) return;
#ifdef _WIN32
    _pclose(s_vk.record);
#else
    pclose(s_vk.record);
#endif
    s_vk.record = NULL;
    VK_LOG("recording finished\n");
}

static void vk_record_frame(const unsigned char* rgba)
{
    if (!s_vk.record) return;
    if (fwrite(rgba, 4, (size_t)s_vk.width * s_vk.height, s_vk.record) != (size_t)s_vk.width * s_vk.height
        || --s_vk.record_left == 0)
        vk_record_close();
}

static void vk_dump_ppm(const unsigned char* rgba)
{
    FILE* f = fopen(s_vk.dump_path, "wb");
    if (!f) { VK_LOG("cannot open %s for the frame dump\n", s_vk.dump_path); return; }
    fprintf(f, "P6\n%u %u\n255\n", s_vk.width, s_vk.height);
    for (size_t i = 0; i < (size_t)s_vk.width * s_vk.height; i++)
        fwrite(rgba + i * 4, 1, 3, f);
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Present
 *
 * In two halves. The first records, on the present's own command buffer,
 * whatever puts the frame into the offscreen target (the engine's blit of
 * the flipped surface) and the copy of that target into `readback`, and
 * submits it without waiting. The second waits for it, reads the centre
 * pixel and the frame dump back, and blits the target into the window.
 *
 * The first half reads the frame, so it must not run while the walker is
 * recording; the second touches only the target, `readback` and the
 * present's own objects, none of which the engine path draws into, so a host
 * can run it on a thread of its own beside the walker
 * (rsx_vulkan_backend_present_begin / _finish). On the fixed-function path
 * the walker draws into the target itself, so there the second half always
 * follows the first at once.
 * -------------------------------------------------------------------------*/

/* Wait until the GPU is done with a present's copy. Safe from any thread:
 * present_fence is reset only when a present starts, which never runs
 * alongside the walker. */
static void vk_present_wait_gpu(void)
{
    if (__atomic_load_n(&s_vk.present_inflight, __ATOMIC_ACQUIRE) && s_vk.present_fence)
        vk_wait_fence(s_vk.present_fence, RSX_BE_CAUSE_PRESENT);
}

/* present_mu held. */
static void vk_present_complete_locked(void)
{
    if (!s_vk.present_inflight) return;
    vk_wait_fence(s_vk.present_fence, RSX_BE_CAUSE_PRESENT);
    __atomic_store_n(&s_vk.present_inflight, 0, __ATOMIC_RELEASE);

    vk_invalidate(&s_vk.readback);
    const unsigned char* px = (const unsigned char*)s_vk.readback.ptr;
    size_t c = ((size_t)(s_vk.height / 2) * s_vk.width + s_vk.width / 2) * 4;
    s_vk.last_center = ((u32)px[c] << 16) | ((u32)px[c + 1] << 8) | (u32)px[c + 2];
    s_vk.presented++;
    if (s_vk.dump_path && (s_vk.presented % s_vk.dump_every) == 0) vk_dump_ppm(px);
    vk_record_frame(px);
    vk_present_window();
}

/* present_mu held: a previous present finished, the present's command
 * buffer begun and ordered after everything submitted so far. */
static VkCommandBuffer vk_present_record_begin(void)
{
    vk_present_complete_locked();
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk_cmd_after_everything(cb);
    return cb;
}

/* present_mu held: copy the target out, submit, and finish at once unless a
 * host asked for the halves separately on the engine path. */
static void vk_present_record_end(VkCommandBuffer cb)
{
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { s_vk.width, s_vk.height, 1 },
    };
    pvkCmdCopyImageToBuffer(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.readback.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_vk.readback.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer (present) failed\n"); return; }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &cb };
    pvkResetFences(s_vk.device, 1, &s_vk.present_fence);
    if (vk_queue_submit(&si, s_vk.present_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (present) failed\n"); return;
    }
    __atomic_store_n(&s_vk.present_inflight, 1, __ATOMIC_RELEASE);
    s_vk.present_order = 1;
    if (!(s_vk.present_split && s_vk.eng_active)) vk_present_complete_locked();
}

static void vk_cb_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    if (!s_vk.device) return;
    vk_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) vk_present_record_end(cb);
    vk_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* ---------------------------------------------------------------------------
 * Register-file draw engine backend (rsx_draw_engine.h)
 *
 * The path the Metal backend takes: the shared engine walks the register
 * file, owns surfaces, texture caching, vertex compaction and pipeline keys,
 * and drives this backend through rsx_draw_backend. Selected with
 * PS3RECOMP_RSX_ENGINE=dispatch; only one of the two paths is registered at a
 * time, since the FIFO walker feeds both and would record every draw twice.
 *
 * Every operation is still one synchronous submission, so submit_and_wait has
 * nothing left to do by the time the engine calls it -- which is exactly the
 * contract it asks for (staging is free to reuse on return).
 *
 * Stage E1: colour and depth targets, clears, present and readback.
 * Pipelines, draws and textures are the next stages; until then
 * pipeline_create reports 0, which the engine caches as "cannot build".
 * -------------------------------------------------------------------------*/
#define VK_ENG_MAX_OBJ 2048          /* the engine's texture cache is 1024 */

enum { VK_ENG_FREE = 0, VK_ENG_COLOR, VK_ENG_DEPTH, VK_ENG_TEXTURE, VK_ENG_VIEW };

typedef struct vk_eng_obj {
    u8       kind;
    VkFormat fmt;
    u32      bpp;                    /* bytes per texel, 0 for depth     */
    u32      w, h;
    vk_image im;                     /* a VIEW owns only im.view            */
    u32      block;                  /* bytes per 4x4 block, 0 = not BC     */
    u32      surface, remap, rsx_fmt;/* VIEW: what it is a view of          */
    u8       cube;                   /* TEXTURE: six layers, a CUBE view    */
    u8       snapshot;               /* COLOR: a feedback copy, never a target */
    u32      mips;                   /* TEXTURE: levels the image was created with */
    VkComponentMapping map;          /* TEXTURE: its view's swizzle (vk_eng_srgb_view) */
    /* COLOR/DEPTH of an antialiased surface (vk_ms_*): the multisampled twin
     * at pixel resolution, which copy holds the latest contents, and the
     * framebuffers its conversions render through. DEPTH also keeps
     * depth-only views of both images, for sampling. */
    vk_image      ms;
    u8            ms_sx, ms_sy, ms_state;
    u8            ms_n;              /* the twin's samples: sx * sy, or the forced 2, 4 or 8 (sx = sy = 1) */
    /* DEPTH: since its last clear of depth and stencil nothing has written it
     * (zclean), and that clear's values: a forced twin made then is cleared
     * to them instead of filled, which carries the stencil (vk_ms_twin). */
    u8            zclean, zclear_s;
    float         zclear_d;
    VkImageView   ms_zview, zview;
    VkFramebuffer ms_fb_res, ms_fb_unres;
    /* DEPTH: its depth-as-colour images by kind (vk_eng_depth_as_color);
     * such an image (COLOR, snapshot 2) names its depth in dac_parent and
     * keeps its pass's framebuffer in ms_fb_res. */
    u32           dac[2], dac_parent;
    /* COLOR/DEPTH: s_vk.frames + 1 at its last clear (depth: of the depth
     * aspect); draws into it may be skipped (async pipelines). */
    u32           cleared;
} vk_eng_obj;

static vk_eng_obj s_eobj[VK_ENG_MAX_OBJ];

/* Antialiased surfaces drawn multisampled; defined before vk_eng_draw. */
enum { VK_MS_GRID = 0, VK_MS_TWIN, VK_MS_SYNC };    /* which of a target's images is current */
static void vk_ms_to_grid(vk_eng_obj* o);
static void vk_ms_drop(vk_eng_obj* o);
static void vk_ms_shutdown(void);
static void vk_ms_sync_hold_frame(void);
static void vk_dac_release(vk_eng_obj* o, u32 handle);

/* Defined with the E2 pipeline state further down. */
static void vk_eng_drop_framebuffers(void);
static void vk_eng2_shutdown(void* user);

static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
} s_eng_bound;

static VkFormat vk_eng_format(rsx_be_format f, u32* bpp)
{
    switch (f) {
    case RSX_BE_FMT_R8:            *bpp = 1;  return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:          *bpp = 2;  return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:      *bpp = 4;  return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16:           *bpp = 2;  return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:        *bpp = 4;  return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:       *bpp = 4;  return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:          *bpp = 4;  return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1:           *bpp = 8;  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  /* per block */
    case RSX_BE_FMT_BC2:           *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:           *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default:                       *bpp = 0;  return VK_FORMAT_UNDEFINED;
    }
}

/* Colour formats the E2 passes render into: RGBA8 for ordinary and display
 * targets, RGBA16F for SET_SURFACE_FORMAT 0xB HDR targets. Both are required
 * colour attachment formats with blending in Vulkan 1.0. */
#define VK_ENG_RT_FORMATS 2
static int vk_eng_rt_index(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:      return 0;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 1;
    default:                            return -1;
    }
}

/* The largest image side the engine creates: the device's own limit once a
 * device is picked, the 4096 Vulkan guarantees before. */
static u32 vk_max_dim(void) { return s_vk.max_dim ? s_vk.max_dim : 4096u; }

static u32 vk_eng_alloc(void)
{
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_FREE) return i;
    VK_LOG("engine: object table full (%d)\n", VK_ENG_MAX_OBJ);
    return 0;
}

static vk_eng_obj* vk_eng_get(u32 handle, int kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return NULL;
    vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == kind) ? o : NULL;
}

/* Host staging kept across readbacks and uploads. One buffer allocated,
 * mapped and freed per call is three driver round trips, and on Windows
 * those took from tens of milliseconds to seconds each under load. Each
 * grows to the largest request and is reused after its submission
 * completes; every user waits for that before returning. */
static vk_buffer s_rb_stage, s_up_stage;
static vk_buffer* vk_stage_get(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return b;
    if (b->buf) vk_destroy_buffer(b);
    VkDeviceSize cap = (VkDeviceSize)1 << 20;
    while (cap < size) cap *= 2u;
    if (vk_create_host_buffer(b, cap, usage)) { vk_destroy_buffer(b); return NULL; }
    return b;
}

/* Copy `rows` rows of `w` texels from host memory into a w x h rectangle at
 * (x, y) of one level / layer of an image that is in GENERAL. */
static int vk_eng_upload_region(VkImage img, u32 layer, u32 mip, u32 x, u32 y,
                                u32 w, u32 h, size_t tight, u32 rows,
                                const void* src, u32 row_bytes)
{
    if (tight > row_bytes) tight = row_bytes;
    {   /* VK_DRAW_BATCH: staged in a ring and recorded into the open batch. */
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        const int b = vk_eb_upload(img, &region, src, tight, rows, row_bytes);
        if (b != -2) return b;
    }
    /* Unbatched: #552's reused upload staging rather than a buffer created and
     * destroyed per region. */
    vk_buffer* const st = vk_stage_get(&s_up_stage, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!st || !st->coherent) return -1;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st->ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, st->buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        rc = vk_submit_and_wait();
    }
    return rc;
}

/* The same into the whole of a level, from its origin. */
static int vk_eng_upload_rows(VkImage img, u32 layer, u32 mip, u32 w, u32 h,
                              size_t tight, u32 rows, const void* src, u32 row_bytes)
{
    return vk_eng_upload_region(img, layer, mip, 0, 0, w, h, tight, rows, src, row_bytes);
}

static int vk_eng_upload(VkImage img, u32 layer, u32 mip, u32 w, u32 h, u32 bpp,
                         const void* src, u32 row_bytes)
{
    return vk_eng_upload_rows(img, layer, mip, w, h, (size_t)w * bpp, h, src, row_bytes);
}

/* NV4097 TEXTURE_CONTROL1 crossbar as a Vulkan component mapping: the shared
 * rsx_texture_component_remap() gives, in A,R,G,B order, which uploaded
 * channel (0..3 = R,G,B,A) or constant each output takes -- the table the
 * Metal backend's swizzle_sel reads. */
static VkComponentSwizzle vk_remap_sel(u8 sel)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}
static VkComponentMapping vk_remap(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { vk_remap_sel(sel[1]), vk_remap_sel(sel[2]),
                             vk_remap_sel(sel[3]), vk_remap_sel(sel[0]) };
    return m;
}
static int vk_eng_make_view(VkImage img, VkFormat fmt, u32 levels, VkComponentMapping map,
                            int cube, VkImageView* out)
{
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels ? levels : 1, 0, cube ? 6u : 1u },
    };
    return pvkCreateImageView(s_vk.device, &vci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

static int vk_eng_init(void* user, u32 width, u32 height)
{
    VK_FS_CAUSE(OTHER);
    (void)user; (void)width; (void)height;
    memset(s_eobj, 0, sizeof s_eobj);
    memset(&s_eng_bound, 0, sizeof s_eng_bound);
    return s_vk.device ? 0 : -1;
}

static void vk_eng_snapshot_recycle(vk_eng_obj* o);

static void vk_eng_release(void* user, u32 handle)
{
    VK_FS_CAUSE(RELEASE);
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ || s_eobj[handle].kind == VK_ENG_FREE) return;
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_TEXTURE)
        for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
            if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == handle) {
                if (s_eb_pending && !s_eobj[i].im.img && s_eobj[i].im.view &&
                    s_eb_dead_n[s_eb_slot] < VK_EB_DEAD_VIEWS)
                    s_eb_dead_views[s_eb_slot][s_eb_dead_n[s_eb_slot]++] = s_eobj[i].im.view;
                else
                    vk_destroy_image(&s_eobj[i].im);
                memset(&s_eobj[i], 0, sizeof s_eobj[i]);
            }
    if (s_eobj[handle].kind == VK_ENG_DEPTH)
        for (u32 k = 0; k < 2; k++) {
            const u32 c = s_eobj[handle].dac[k];
            if (c && vk_eng_get(c, VK_ENG_COLOR) && s_eobj[c].snapshot == 2 && s_eobj[c].dac_parent == handle)
                vk_eng_release(user, c);
            s_eobj[handle].dac[k] = 0;
        }
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].snapshot == 2) {
        vk_dac_release(&s_eobj[handle], handle);
        vk_destroy_image(&s_eobj[handle].im);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_DEPTH && s_eobj[handle].surface) {
        const u32 snap = s_eobj[handle].surface;
        s_eobj[handle].surface = 0;
        if (vk_eng_get(snap, VK_ENG_TEXTURE)) vk_eng_release(user, snap);
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].snapshot) {
        /* Never an attachment, so no framebuffer names it; the image goes
         * back to the pool for the next feedback draw. */
        vk_eng_snapshot_recycle(&s_eobj[handle]);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH) {
        vk_eng_drop_framebuffers();
        vk_ms_drop(&s_eobj[handle]);
        if (s_eobj[handle].zview) {
            vk_eng_idle();
            pvkDestroyImageView(s_vk.device, s_eobj[handle].zview, NULL);
        }
    }
    vk_destroy_image(&s_eobj[handle].im);      /* idle: submissions are waited on */
    memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
}

static void vk_eng_snapshot_pool_drain(void);
static void vk_rba_release(void);

static void vk_geo_release(void);
static void vk_eng_shutdown(void* user)
{
    VK_FS_CAUSE(OTHER);
    vk_eng2_shutdown(user);
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) vk_eng_release(user, i);
    vk_eng_snapshot_pool_drain();
    vk_rba_release();
    vk_eb_release();
    vk_geo_release();
    vk_destroy_buffer(&s_rb_stage);
    vk_destroy_buffer(&s_up_stage);
}

static void vk_eng_submit_and_wait(void* user, u32 reason)
{
    VK_FS_CAUSE(SYNC);
    (void)user; (void)reason;      /* every other submission has already completed */
    vk_eng_idle();
}

/* The one-time init of a new target: recorded into the open batch when
 * batching is on (as the clears are), else a synchronous submit. Whatever
 * runs synchronously next flushes the batch first (vk_begin), so it still
 * sees the init done. PS3RECOMP_VK_SYNC_TARGET_INIT=1: always synchronous. */
static int vk_eng_init_batched(void)
{
    static int sync = -1;
    if (sync < 0) { const char* e = getenv("PS3RECOMP_VK_SYNC_TARGET_INIT"); sync = e && e[0] == '1'; }
    return !sync && vk_eb_active();
}
static int vk_eng_init_begin(void)
{
    return vk_eng_init_batched() ? (!s_eb_pending && vk_begin_batch()) : vk_begin();
}
static int vk_eng_init_end(void)
{
    if (!vk_eng_init_batched()) return vk_submit_and_wait();
    vk_eb_recorded();
    return 0;
}

static u32 vk_eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                      const void* seed, u32 seed_row_bytes)
{
    VK_FS_CAUSE(TARGET);
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    /* Only formats the E2 passes are built for (vk_eng_rt_index). */
    if (vk_eng_rt_index(vf) < 0 || !w || !h || w > vk_max_dim() || h > vk_max_dim()) {
        VK_LOG("engine: colour target format %d %ux%u not supported yet\n", (int)fmt, w, h);
        return 0;
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, vf, w, h,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_COLOR; o->fmt = vf; o->bpp = bpp; o->w = w; o->h = h;
    /* UNDEFINED -> GENERAL, then the guest's own bytes when the engine could
     * resolve them, else transparent black so the contents are defined. A
     * new image has no other user: batched, the init goes into the open
     * batch (vk_eng_init_begin) instead of waiting for the GPU to idle. */
    if (vk_eng_init_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue zero = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    if (vk_eng_init_end()) { vk_eng_release(user, hd); return 0; }
    if (seed && seed_row_bytes)
        vk_eng_upload(o->im.img, 0, 0, w, h, bpp, seed, seed_row_bytes);
    return hd;
}

static u32 vk_eng_depth_target_create(void* user, u32 w, u32 h)
{
    VK_FS_CAUSE(TARGET);
    (void)user;
    if (!w || !h || w > vk_max_dim() || h > vk_max_dim()) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    /* Sampled by the conversion into a multisampled twin (vk_ms_*), where
     * the format allows it. */
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
    if (vk_create_image(&o->im, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
                             ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u),
                        s_vk.depth_aspect)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_DEPTH; o->fmt = s_vk.depth_format; o->w = w; o->h = h;
    /* Far plane, for the reason the display depth starts there. */
    if (vk_eng_init_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_eng_init_end()) { vk_eng_release(user, hd); return 0; }
    o->zclean = 1; o->zclear_d = 1.0f; o->zclear_s = 0;
    return hd;
}

static void vk_eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    VK_FS_CAUSE(OTHER);
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_bound.rt[i] = (i < count && surfaces) ? surfaces[i] : 0;
    s_eng_bound.nrt = count;
    s_eng_bound.depth = depth;
}

static void vk_eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    VK_FS_CAUSE(TARGET);
    (void)user;
    /* The debug hook reports the last colour asked for, as Metal's does. */
    s_vk.clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                      ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                      ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                       (u32)(rgba[2] * 255.0f + 0.5f);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o) return;
    o->cleared = s_vk.frames + 1u;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin_batch()) : vk_begin()) return;
    VkClearColorValue v;
    memcpy(v.float32, rgba, sizeof v.float32);
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    if (o->ms.img) {                       /* a multisampled twin: both cleared */
        vk_barrier_image(o->ms.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, o->ms.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
        o->ms_state = VK_MS_SYNC;
    }
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static void vk_eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                       float depth_value, u8 stencil)
{
    VK_FS_CAUSE(TARGET);
    (void)user;
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!o || !aspect) return;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) o->cleared = s_vk.frames + 1u;
    /* Stencil alone leaves depth as it is: from the twin, if that is newer. */
    if (!(aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) vk_ms_to_grid(o);
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin_batch()) : vk_begin()) return;
    VkClearDepthStencilValue d = { depth_value, stencil };
    VkImageSubresourceRange r = { aspect, 0, 1, 0, 1 };
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    if (o->ms.img) {
        vk_barrier_image(o->ms.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, o->ms.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
        o->ms_state = VK_MS_SYNC;
    }
    /* Both aspects the format has: what a forced twin made before the next write starts from. */
    o->zclean = aspect == s_vk.depth_aspect;
    o->zclear_d = depth_value; o->zclear_s = stencil;
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

/* The named surface becomes the frame: blit it onto the display image, then
 * the existing present does the readback, the PPM dump and the window. */
static void vk_eng_present(void* user, u32 surface)
{
    VK_FS_CAUSE(PRESENT);
    (void)user;
    if (!s_vk.device) return;
    if (vk_vsd_check() && s_vk.frames % 600u == 0u)
        VK_LOG("engine: VS constants check: %llu updates, %llu differ; %llu draws' slices (%llu kept), %llu differ\n",
               s_vsck.updates, s_vsck.update_diff, s_vsck.slices, s_vsck.kept, s_vsck.slice_diff);
    if (vk_ds_on() && s_vk.frames % 300u == 0u && s_ds.draws) {
        const double d = (double)s_ds.draws, f = 300.0;
        VK_LOG("draw stats: %.0f draws/frame, us/draw pre %.2f desc %.2f copy %.2f rec %.2f flush %.2f;"
               " (pass %.2f over %.1f passes/frame, pipeline+state %.2f, bind %.2f, same pipeline %.0f%%; switch first %.2f us x%.1f, again %.2f us x%.1f per frame)"
               " walker GPU wait %.2f ms/frame\n", d / f, s_ds.pre / d, s_ds.desc / d, s_ds.copy / d,
               s_ds.rec / d, s_ds.flush / d,
               s_ds.pass / d, s_ds.npass / f, s_ds.state / d, s_ds.bind / d, 100.0 * s_ds.same_pipe / d,
               s_ds.n_first ? (double)s_ds.b_first / s_ds.n_first : 0.0, s_ds.n_first / f,
               s_ds.n_again ? (double)s_ds.b_again / s_ds.n_again : 0.0, s_ds.n_again / f, s_ds.wait / 1000.0 / f);
        VK_LOG("draw stats: bytes/draw vs %.0f ps %.0f vb %.0f ib %.0f; same as previous draw: vs %.0f%% ps %.0f%% textures %.0f%%; vs copy kept %.0f%%, vs blocks read %.1f of 32; descriptor contents seen earlier in the batch %.0f%%, set allocate %.2f us/draw, sets reused %.0f%%\n",
               s_ds.vsb / d, s_ds.psb / d, s_ds.vb / d, s_ds.ib / d,
               100.0 * s_ds.vs_same / d, 100.0 * s_ds.ps_same / d, 100.0 * s_ds.tex_same / d, 100.0 * s_ds.vs_kept / d, s_ds.vc_blocks / d,
               100.0 * s_ds.set_rep / d, s_ds.alloc / d, 100.0 * s_ds.set_kept / d);
        if (s_ds.vsr) {
            const double r = (double)s_ds.vsr;
            VK_LOG("draw stats: vs rebinds %.1f/frame: blocks changed %.2f, tail changed %.1f%%, nothing changed %.1f%%;"
                   " slice kept at the rebind %.1f%%, of those no changed block read by it %.1f%%\n",
                   r / f, s_ds.vsr_blocks / r, 100.0 * s_ds.vsr_tail / r, 100.0 * s_ds.vsr_same / r,
                   100.0 * s_ds.vsr_kept / r, s_ds.vsr_kept ? 100.0 * s_ds.vsr_keep_ok / s_ds.vsr_kept : 0.0);
        }
        const int on = s_ds.on; const unsigned long tid = s_ds.tid;
        memset(&s_ds, 0, sizeof s_ds); s_ds.on = on; s_ds.tid = tid;
    }
    /* The previous frame's present first: its window copy then queues ahead
     * of this frame's last batch instead of waiting behind it. */
    vk_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    vk_mutex_unlock(&s_vk.present_mu);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    vk_ms_to_grid(o);
    if (s_eb_pending) vk_eng_flush();   /* the present records on its own buffer */
    vk_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) {
        if (o) {
            vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkImageBlit blit = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)o->w, (int32_t)o->h, 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)s_vk.width, (int32_t)s_vk.height, 1 } },
            };
            pvkCmdBlitImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                            (o->w == s_vk.width && o->h == s_vk.height) ? VK_FILTER_NEAREST
                                                                        : VK_FILTER_LINEAR);
        }
        vk_present_record_end(cb);
    }
    vk_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
    vk_ms_sync_hold_frame();
}

/* Pixels a 2D transfer put into guest memory, pushed into the colour target
 * that rectangle belongs to. */
static void vk_eng_color_target_write(void* user, u32 surface, u32 x, u32 y,
                                      u32 w, u32 h, const void* rows, u32 row_bytes)
{
    VK_FS_CAUSE(TARGET);
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;   /* rows are R,G,B,A */
    if (!rows || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_ms_to_grid(o);                      /* the rest of the grid must be current */
    vk_eng_upload_region(o->im.img, 0, 0, x, y, w, h, (size_t)w * o->bpp, h, rows, row_bytes);
    if (o->ms.img) o->ms_state = VK_MS_GRID;
}

static void vk_eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                            void* out, u32 out_pitch)
{
    VK_FS_CAUSE(SYNC);
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !out_pitch || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_ms_to_grid(o);
    const size_t tight = (size_t)w * o->bpp;
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)tight * h, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return;
    if (!vk_begin()) {
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        if (!vk_submit_and_wait()) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)st->ptr + (size_t)row * tight, tight);
        }
    }
}

/* readback_begin / readback_wait: the copy joins the open batch, which is
 * submitted at once; an empty submission behind it signals the ticket's own
 * fence (a fence signal covers everything submitted before it), so the
 * waiter never touches the batch slots' fences, which the walker resets.
 * Tickets are taken under the engine's lock and given back by the waiter. */
#define VK_RBA_N 4
typedef struct {
    vk_buffer      buf;
    VkFence        fence;
    u32            w, h, bpp;
    volatile long  busy;
} vk_rba;
static vk_rba s_rba[VK_RBA_N];

static u32 vk_eng_readback_begin(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h)
{
    VK_FS_CAUSE(SYNC);
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !w || !h || x + w > o->w || y + h > o->h || !vk_eb_active()) return 0;
    u32 t = 0;
    for (u32 i = 0; i < VK_RBA_N && !t; i++)
        if (!__atomic_load_n(&s_rba[i].busy, __ATOMIC_ACQUIRE)) t = i + 1u;
    if (!t) return 0;
    vk_rba* r = &s_rba[t - 1u];
    const VkDeviceSize bytes = (VkDeviceSize)w * h * o->bpp;
    if (r->buf.size < bytes) {
        vk_destroy_buffer(&r->buf);
        if (vk_create_host_buffer(&r->buf, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&r->buf);
            return 0;
        }
    }
    if (!r->fence) {
        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (pvkCreateFence(s_vk.device, &fci, NULL, &r->fence) != VK_SUCCESS) { r->fence = VK_NULL_HANDLE; return 0; }
    } else if (pvkResetFences(s_vk.device, 1, &r->fence) != VK_SUCCESS) {
        return 0;
    }
    vk_ms_to_grid(o);
    if (!s_eb_pending && vk_begin_batch()) return 0;
    vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
    };
    pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, r->buf.buf, 1, &region);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = r->buf.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &hb, 0, NULL);
    vk_eb_recorded();
    vk_eng_flush();
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    if (vk_queue_submit(&si, r->fence) != VK_SUCCESS) {
        vk_eng_idle();                  /* the copy went; nothing signals the fence */
        return 0;
    }
    r->w = w; r->h = h; r->bpp = o->bpp;
    __atomic_store_n(&r->busy, 1, __ATOMIC_RELEASE);
    return t;
}

/* Shader-side vertex fetch (rsx_draw_backend.shader_fetch): the bytes go
 * through the vertex ring, bound as a storage buffer at RSX_VFETCH_BINDING. */
static int vk_eng_shader_fetch(void* user)
{
    (void)user;
    return s_g.on && s_g.max_sb_range != 0;
}

static int vk_eng_readback_wait(void* user, u32 ticket, void* out, u32 out_pitch)
{
    (void)user;
    if (!ticket || ticket > VK_RBA_N) return -1;
    vk_rba* r = &s_rba[ticket - 1u];
    if (!__atomic_load_n(&r->busy, __ATOMIC_ACQUIRE)) return -1;
    pvkWaitForFences(s_vk.device, 1, &r->fence, VK_TRUE, UINT64_MAX);
    if (out) {
        vk_invalidate(&r->buf);
        const size_t tight = (size_t)r->w * r->bpp;
        for (u32 row = 0; row < r->h; row++)
            memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)r->buf.ptr + (size_t)row * tight, tight);
    }
    __atomic_store_n(&r->busy, 0, __ATOMIC_RELEASE);
    return 0;
}

static void vk_rba_release(void)
{
    for (u32 i = 0; i < VK_RBA_N; i++) {
        if (s_rba[i].fence) {
            if (s_rba[i].busy) pvkWaitForFences(s_vk.device, 1, &s_rba[i].fence, VK_TRUE, UINT64_MAX);
            pvkDestroyFence(s_vk.device, s_rba[i].fence, NULL);
        }
        vk_destroy_buffer(&s_rba[i].buf);
        memset(&s_rba[i], 0, sizeof s_rba[i]);
    }
}

/* ---- E3: textures ---------------------------------------------------------
 * The engine decodes every level to host rows (rsx_texture_decode) and hands
 * them over one upload each; the crossbar is a property of the view, so it
 * becomes the image view's component mapping. A cube map (faces == 6) is a
 * six-layer cube-compatible image, each face uploaded into its layer, sampled
 * through a CUBE view; the pipelines that sample one use the split set layout
 * (vk_eng_split_layout). */
static u32 vk_eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    VK_FS_CAUSE(TEXTURE);
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || w > vk_max_dim() || h > vk_max_dim() ||
        (bc && !s_vk.bc_ok))
        return 0;
    const int cube = (faces == 6);
    if ((faces != 1 && !cube) || (cube && w != h)) return 0;   /* cube faces are square */
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = (cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) |
                 (vk_srgb_twin(vf) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0),
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vf, .extent = { w, h, 1 }, .mipLevels = mips, .arrayLayers = cube ? 6u : 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &o->im.mem) != VK_SUCCESS ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, 0) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, vk_remap(remap, rsx_fmt), cube, &o->im.view))
        goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->cube = (u8)cube; o->mips = mips;
    o->map = vk_remap(remap, rsx_fmt);
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    /* UNDEFINED -> GENERAL for every level and face before the uploads arrive. */
    if (vk_begin()) goto fail;
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (vk_submit_and_wait()) goto fail;
    return hd;
fail:
    vk_destroy_image(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static void vk_eng_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes, u32 rows)
{
    VK_FS_CAUSE(TEXTURE);
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || !rows || face >= (o->cube ? 6u : 1u) || mip >= o->mips) return;
    /* A BC row is a row of 4x4 blocks; the engine's `rows` already counts them. */
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    vk_eng_upload_rows(o->im.img, face, mip, w, h, tight, rows, src, row_bytes);
}

/* The VIEW of (owner, remap, rsx_fmt), or 0. Views are asked for on most
 * draws and a scan of the object table was ~1 us each, so the slot where
 * each key was last found is remembered; it is used only while its object
 * still matches. Keys are unique, so the answer is the scan's. */
static u16 s_view_memo[4096];
static u32 vk_view_memo_key(u32 owner, u32 remap, u32 rsx_fmt)
{
    return (owner * 0x9E3779B1u ^ remap * 0x85EBCA6Bu ^ rsx_fmt * 0xC2B2AE35u) >> 20;
}
static int vk_view_is(u32 i, u32 owner, u32 remap, u32 rsx_fmt)
{
    return s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == owner &&
           s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_fmt;
}
static u32 vk_view_find(u32 owner, u32 remap, u32 rsx_fmt)
{
    const u32 k = vk_view_memo_key(owner, remap, rsx_fmt);
    if (s_view_memo[k] && vk_view_is(s_view_memo[k], owner, remap, rsx_fmt))
        return s_view_memo[k];
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (vk_view_is(i, owner, remap, rsx_fmt)) { s_view_memo[k] = (u16)i; return i; }
    return 0;
}

/* A colour target sampled with a unit's crossbar: an extra view of the same
 * image, cached by (surface, crossbar, format) and released with the target. */
static u32 vk_eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    VK_FS_CAUSE(SNAPSHOT);
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t) return 0;
    const u32 known = vk_view_find(surface, remap, rsx_format);
    if (known) return known;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_eng_make_view(t->im.img, t->fmt, 1, vk_remap(remap, rsx_format), 0, &o->im.view)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_VIEW; o->fmt = t->fmt; o->w = t->w; o->h = t->h;
    o->surface = surface; o->remap = remap; o->rsx_fmt = rsx_format;
    s_view_memo[vk_view_memo_key(surface, remap, rsx_format)] = (u16)hd;
    return hd;
}

/* rsx_draw_backend.srgb_view: the same image read through its sRGB format,
 * so the sampler decodes gamma per texel before filtering, as RPCS3 does
 * (VKDraw.cpp, hw_SRGB_possible). Takes a texture, a colour target or one
 * of its crossbar views, keeps that swizzle, and is cached as a VIEW of the
 * texture or target (rsx_fmt carries bit 31 so surface_view never matches
 * it), released with it. */
#define VK_SRGB_VIEW_TAG 0x80000000u
static u32 vk_eng_srgb_view(void* user, u32 handle)
{
    VK_FS_CAUSE(SNAPSHOT);
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ) return 0;
    const vk_eng_obj* o = &s_eobj[handle];
    u32 owner = handle, remap = 0, rsx_fmt = 0, levels = 1;
    int cube = 0;
    VkComponentMapping map = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                               VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
    if (o->kind == VK_ENG_VIEW) {
        owner = o->surface; remap = o->remap; rsx_fmt = o->rsx_fmt;
        if (rsx_fmt & VK_SRGB_VIEW_TAG) return handle;
        map = vk_remap(remap, rsx_fmt);
    } else if (o->kind == VK_ENG_TEXTURE) {
        map = o->map; levels = o->mips; cube = o->cube;
    } else if (o->kind != VK_ENG_COLOR) {
        return 0;
    }
    const vk_eng_obj* base = &s_eobj[owner];
    const VkFormat sf = vk_srgb_twin(base->fmt);
    if (sf == VK_FORMAT_UNDEFINED || !base->im.img) return 0;
    const u32 known = vk_view_find(owner, remap, rsx_fmt | VK_SRGB_VIEW_TAG);
    if (known) return known;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* v = &s_eobj[hd];
    if (vk_eng_make_view(base->im.img, sf, levels, map, cube, &v->im.view)) {
        memset(v, 0, sizeof *v); return 0;
    }
    v->kind = VK_ENG_VIEW; v->fmt = sf; v->w = base->w; v->h = base->h;
    v->cube = (u8)cube;     /* or a cube unit refuses it and samples the dummy */
    v->surface = owner; v->remap = remap; v->rsx_fmt = rsx_fmt | VK_SRGB_VIEW_TAG;
    s_view_memo[vk_view_memo_key(owner, remap, rsx_fmt | VK_SRGB_VIEW_TAG)] = (u16)hd;
    return hd;
}
/* ---- colour feedback snapshots ---------------------------------------------
 * A draw that samples a colour target it is also writing (in-place deferred
 * lighting: read the albedo, write the lit colour over it) gets a copy of
 * that target taken just before it. The engine asks for one per such draw
 * (rsx_draw_backend.color_snapshot) and releases the previous one; without
 * this hook it falls back to the guest-memory bytes at the target's address,
 * which hold whatever was last stored there -- for Twisted Metal the previous
 * frame's UI, lit and composited into the next frame.
 *
 * The copy is in command order: after the draws before it, before the draw
 * that samples it. With draw batching it joins the open batch behind a full
 * barrier, as the depth snapshot does, instead of a submission and a wait of
 * its own (which cut every batch at each feedback draw); a pooled image an
 * earlier draw of the batch sampled is overwritten only after that draw. The
 * copy is a COLOR object marked `snapshot` so the engine can take a
 * crossbar view of it (vk_eng_surface_view); it is never an attachment.
 * Released copies keep their images in a small pool, since a lit frame asks
 * for one per light. */
#define VK_SNAP_POOL 8
static struct { vk_image im; VkFormat fmt; u32 w, h; } s_snap_pool[VK_SNAP_POOL];
static u32 s_snap_pool_n;
static vk_buffer s_snap_st;         /* depth snapshot bounce buffer (vk_eng_depth_snapshot) */

static void vk_eng_snapshot_recycle(vk_eng_obj* o)
{
    if (s_snap_pool_n < VK_SNAP_POOL && o->im.img) {
        s_snap_pool[s_snap_pool_n].im = o->im;
        s_snap_pool[s_snap_pool_n].fmt = o->fmt;
        s_snap_pool[s_snap_pool_n].w = o->w;
        s_snap_pool[s_snap_pool_n].h = o->h;
        s_snap_pool_n++;
    } else {
        vk_destroy_image(&o->im);
    }
}

static void vk_eng_snapshot_pool_drain(void)
{
    for (u32 i = 0; i < s_snap_pool_n; i++) vk_destroy_image(&s_snap_pool[i].im);
    s_snap_pool_n = 0;
    vk_destroy_buffer(&s_snap_st);
}

static u32 vk_eng_color_snapshot(void* user, u32 surface)
{
    VK_FS_CAUSE(SNAPSHOT);
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot) return 0;
    vk_ms_to_grid(t);
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int reused = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++)
        if (s_snap_pool[i].fmt == t->fmt && s_snap_pool[i].w == t->w && s_snap_pool[i].h == t->h) {
            o->im = s_snap_pool[i].im;
            s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, t->fmt, t->w, t->h,
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im);
        memset(o, 0, sizeof *o);
        return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 1;
    o->fmt = t->fmt; o->bpp = t->bpp; o->w = t->w; o->h = t->h;
    const int batch = vk_eb_active();
    if (!(batch && s_eb_pending) && (batch ? vk_begin_batch() : vk_begin())) {
        vk_eng_release(user, hd); return 0;
    }
    if (batch) vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = { t->w, t->h, 1 },
    };
    pvkCmdCopyImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    /* The copy, made visible to whatever samples it next. */
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) { vk_eb_recorded(); return hd; }
    if (vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    return hd;
}

/* One level of a texture filled from a colour target on the GPU, in command
 * order like the snapshot above (rsx_draw_backend.texture_copy_target). */
static int vk_eng_texture_copy_target(void* user, u32 texture, u32 mip, u32 surface,
                                      u32 w, u32 h)
{
    VK_FS_CAUSE(SNAPSHOT);
    (void)user;
    const vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !t || o->cube || mip >= o->mips || o->fmt != t->fmt ||
        !w || !h || w > t->w || h > t->h)
        return 0;
    vk_ms_to_grid(t);
    const int batch = vk_eb_active();
    if (!(batch && s_eb_pending) && (batch ? vk_begin_batch() : vk_begin())) return 0;
    if (batch) vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1 },
        .extent = { w, h, 1 },
    };
    pvkCmdCopyImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (batch) { vk_eb_recorded(); return 1; }
    return vk_submit_and_wait() ? 0 : 1;
}

/* ---- E4: depth snapshots --------------------------------------------------
 * A depth target read as a texture, which the engine asks for only after a
 * depth-writing draw. Metal resolves it with a fullscreen pass into R32Float;
 * Vulkan can do it with two copies on the GPU, since a D32_SFLOAT depth
 * aspect copies out as 32-bit floats: depth -> buffer -> an R32_SFLOAT
 * texture. Other depth formats would need a conversion pass: they report 0.
 *
 * Each depth target keeps ONE snapshot texture (its handle in `surface`),
 * refilled on every request, so nothing accumulates however often the engine
 * invalidates and asks again; it goes when the depth target goes. */
static u32 vk_eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    VK_FS_CAUSE(SNAPSHOT);
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z) return 0;
    vk_ms_to_grid(z);
    if (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        static int warned_fmt;
        if (!warned_fmt) { VK_LOG("engine: depth snapshots need D32_SFLOAT, this device uses %d\n",
                                  (int)s_vk.depth_format); warned_fmt = 1; }
        return 0;
    }
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!w || !h) return 0;

    u32 snap = z->surface;
    vk_eng_obj* t = vk_eng_get(snap, VK_ENG_TEXTURE);
    if (!t || t->w != w || t->h != h) {
        if (t) vk_eng_release(user, snap);
        z->surface = 0;
        snap = vk_eng_alloc();
        if (!snap) return 0;
        t = &s_eobj[snap];
        if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, w, h,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
        }
        t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h;
        z = vk_eng_get(depth, VK_ENG_DEPTH);          /* same slot; reload for clarity */
        z->surface = snap;
        if (vk_begin()) return 0;
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_submit_and_wait()) return 0;
    }

    /* The bounce buffer stays (device-local when the device has it, grown as
     * needed): a fresh host buffer per snapshot cost ~4.8 ms each, 375 times
     * in 20 s of God of War: Ascension's first level. With draw batching the
     * copies join the open batch instead of a submission of their own; the
     * draws that sample the snapshot come after them in the same buffer, and
     * each batched draw starts with a full memory barrier. */
    const VkDeviceSize need = (VkDeviceSize)w * h * 4u;
    if (s_snap_st.size < need) {
        vk_destroy_buffer(&s_snap_st);                   /* flushes a pending batch first */
        if (vk_create_device_buffer(&s_snap_st, need,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_snap_st); return 0;
        }
    }
    vk_buffer st = s_snap_st;
    const int batch = vk_eb_active();
    int rc = (batch && s_eb_pending) ? 0 : (batch ? vk_begin_batch() : vk_begin());
    if (!rc && batch) vk_cmd_after_everything(s_vk.cmd);
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { w, h, 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &out);
        VkBufferMemoryBarrier bb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 1, &bb, 0, NULL);
        VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { w, h, 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, st.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        if (batch) {
            vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (++s_eb_pending >= vk_eb_max()) vk_eng_flush();
        } else
            rc = vk_submit_and_wait();
    }
    return rc ? 0 : snap;
}
/* The depth aspect of a D32_SFLOAT target copies out as 32-bit floats, which
 * is what the engine asks for; other depth formats report failure. */
static int vk_eng_depth_readback(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                                 float* out, u32 out_pitch)
{
    VK_FS_CAUSE(SYNC);
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !out || !w || !h || x + w > z->w || y + h > z->h ||
        out_pitch < w * 4u || (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
                                  s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT))
        return -1;
    vk_ms_to_grid(z);
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)w * h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return -1;
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        rc = vk_submit_and_wait();
        if (!rc) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch,
                       (const u8*)st->ptr + (size_t)row * w * 4u, (size_t)w * 4u);
        }
    }
    return rc ? -1 : 0;
}
/* ---- E2: pipelines and draws ---------------------------------------------
 * A pipeline handle carries the two translated modules and the render state
 * the engine keyed it on. Topology is not part of that key (Metal sets it on
 * the encoder), but Vulkan 1.0 bakes it into the pipeline, so each handle
 * builds its VkPipeline per topology on first use.
 *
 * Bindings are the translator's contract (rsx_shader_spirv.h), and the set
 * layout, pipeline layout, descriptor set and constant UBO are the ones the
 * vtable guest path already creates. Vertex inputs are the engine's compact
 * layout: slot n is a float4 at n*16, at location n, as Metal reads it.
 * Known gaps, stated rather than guessed: vertex-texture units (their
 * samplers s0..s3 would alias the pixel samplers' binding), colour targets
 * other than RGBA8 and RGBA16F, depth-only passes, and stencil (the depth format
 * has no stencil aspect yet, so the test is inert). */
/* As many as the engine keeps (ENG_MAX_PIPELINES in rsx_draw_engine.c). God of
 * War: Ascension selects ~740 distinct fragment programs in its first level on
 * top of the menu's; with 512 slots every later pipeline failed silently and the
 * level drew nothing but its clears. */
#define VK_ENG_MAX_PIPE   8192
#define VK_ENG_TOPOLOGIES 5
#define VK_ENG_FB_CACHE   64

typedef struct vk_eng_pipe {
    int                 used;
    VkShaderModule      vs, fs;
    rsx_be_render_state rs;
    u32                 nslots, stride, rt_count;
    VkFormat            rt_fmt;          /* picks the render pass it is built against */
    u32                 cube_mask;       /* TextureCube units: the split set layout */
    int                 fetch;           /* shader-side vertex fetch: no vertex inputs */
    u64                 vs_hash, fs_hash; /* of their SPIR-V */
    u32                 vc_mask;         /* vk_vs_const_mask of its vertex shader */
    /* Async builds (PS3RECOMP_VK_ASYNC_PIPELINES), one bit per slot:
     * variant[t] is bit t, msv[t][k] bit 5 + 4t + k, a2c[t] bit 25 + t;
     * VK_AP_MODULES the shader modules, translated from vs_src/ps_src on a
     * worker. */
    u32                 pend, fail;
    char*               vs_src;
    char*               ps_src;
    VkPipeline          variant[VK_ENG_TOPOLOGIES];
    /* Multisampled variants (vk_ms_*), keyed on vk_eng_variant's ms key. */
    struct { u32 key; VkPipeline p; } msv[VK_ENG_TOPOLOGIES][4];
    /* Single-sampled with alpha to coverage (ms key RSX_VK_MS_A2C_1SPP): a
     * slot of its own, so it neither evicts a multisampled variant nor is
     * evicted by one. */
    VkPipeline          a2c[VK_ENG_TOPOLOGIES];
} vk_eng_pipe;

static vk_eng_pipe s_epipe[VK_ENG_MAX_PIPE];

static struct {
    VkRenderPass rp[VK_ENG_RT_FORMATS][RSX_BE_MAX_COLOR_TARGETS + 1][4]; /* by format, colour count, 1/2/4/8 samples */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_ENG_FB_CACHE];
    u32          fb_count;
    vk_image     scratch_depth;                          /* when no zeta is bound */
    u32          scratch_w, scratch_h;
    u32          pipeline;
    u32          vs_bytes, ps_bytes;
    u8*          ucpu;                /* the constants, in the shared UBO's layout */
    u32          tex[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32          tex_mask;
    float        vp[4];
    u32          sc[4];
    int          have_vp, have_sc;
    u32          stencil_ref;
    float        depth_bounds[2];     /* min, max for the next draw */
    float        blend_const[4];      /* CONSTANT_COLOR for the next draw */
    float        depth_bias[2];       /* constant, slope for the next draw */
    /* The VS constants' copy in the open batch's uniform ring, reused while
     * no bind_vs_constants changed them and the ring has not restarted. */
    int          vs_kept;
    u32          vs_epoch;
    u32          vs_mask;              /* the blocks that copy holds */
    VkDeviceSize vs_at;
    vk_buffer    indices;
    VkBuffer     fbuf;                /* the draw's shader-fetch bytes */
    VkDeviceSize foff, flen;
    u32          warned;
    /* The split set layout (vk_eng_split_layout) and its one set, made the
     * first time a pipeline samples a cube map; the 1x1 cube a cube unit
     * with nothing bound samples. */
    VkDescriptorSetLayout split_layout;
    VkDescriptorPool      split_pool;
    VkDescriptorSet       split_set;
    VkPipelineLayout      split_pipe_layout;
    u32                   dummy_cube;
} s_e2;

#define VK_ENG_SAMP_CACHE 64
static struct { rsx_sampler_key key; VkSampler s; } s_esamp[VK_ENG_SAMP_CACHE];
static u32 s_esamp_count;

static void vk_eng_drop_framebuffers(void)
{
    if (s_eb_pending) vk_eng_flush();
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (s_e2.fb[i].fb) pvkDestroyFramebuffer(s_vk.device, s_e2.fb[i].fb, NULL);
    s_e2.fb_count = 0;
}

/* `n` colour attachments of format `cf` and a depth one when `depth`, all
 * with `samples`, LOAD/STORE in GENERAL. */
static VkRenderPass vk_rp_make(VkFormat cf, u32 n, int depth, VkSampleCountFlagBits samples)
{
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference   cref[RSX_BE_MAX_COLOR_TARGETS];
    const u32 total = n + (depth ? 1u : 0u);
    for (u32 i = 0; i < total; i++) {
        att[i] = (VkAttachmentDescription){
            .format = (i < n) ? cf : s_vk.depth_format,
            .samples = samples,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            /* Stencil lives across draws like depth does (a title writes it in
             * one pass and tests it in the next); ignored for colour and for
             * depth formats without stencil. */
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        if (i < n) cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dref = { n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = n ? cref : NULL,
                                 .pDepthStencilAttachment = depth ? &dref : NULL };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = total, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VkRenderPass rp = VK_NULL_HANDLE;
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &rp) != VK_SUCCESS) rp = VK_NULL_HANDLE;
    return rp;
}

/* The render pass for `n` colour attachments of format `cf` plus depth,
 * LOAD/STORE in GENERAL like the vtable path's: clears are separate
 * operations. An MRT set shares target A's format (engine contract).
 * `si` 0/1/2/3: 1, 2, 4 or 8 samples (vk_ms_*; 8 only for forced samples). */
static VkSampleCountFlagBits vk_ms_sc(u32 si)
{
    static const VkSampleCountFlagBits sc[4] = { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_2_BIT,
                                                 VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_8_BIT };
    return sc[si & 3u];
}
static VkRenderPass vk_eng_render_pass(VkFormat cf, u32 n, u32 si)
{
    const int fi = vk_eng_rt_index(cf);
    if (fi < 0 || n < 1 || n > RSX_BE_MAX_COLOR_TARGETS || si > 3) return VK_NULL_HANDLE;
    if (!s_e2.rp[fi][n][si]) s_e2.rp[fi][n][si] = vk_rp_make(cf, n, 1, vk_ms_sc(si));
    return s_e2.rp[fi][n][si];
}

/* Tables carried from the Metal backend, itself copied from the D3D12 live
 * draw engine a title has shipped on. */
static VkBlendFactor vk_gcm_blend_factor(u32 f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp vk_gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;                  /* FUNC_ADD 0x8006 */
    }
}
static VkCompareOp vk_gcm_compare(u32 f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp vk_gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;               /* GL_KEEP 0x1E00 */
    }
}
static VkStencilOpState vk_gcm_stencil_face(u32 func, u32 fail, u32 zfail, u32 zpass,
                                            u32 cmp_mask, u32 write_mask)
{
    VkStencilOpState s = { .failOp = vk_gcm_stencil_op(fail), .passOp = vk_gcm_stencil_op(zpass),
                           .depthFailOp = vk_gcm_stencil_op(zfail),
                           .compareOp = vk_gcm_compare(func),
                           .compareMask = cmp_mask & 0xFFu, .writeMask = write_mask & 0xFFu,
                           .reference = 0 };                /* dynamic */
    return s;
}

/* ---- pipeline list ---------------------------------------------------------
 * PS3RECOMP_VK_PIPELINE_LIST=<existing directory>: every engine pipeline the
 * driver builds is recorded there (pipelines.bin, one vk_pl_rec each; its
 * SPIR-V as spv/<hash>.spv), so rsx_vulkan_backend_precompile can build the
 * same pipelines into the driver cache before the game asks for one. Unlike
 * the driver cache, the list is tied to no GPU or driver. */
#define VK_PL_MAGIC 0x314C5056u   /* "VPL1" */
typedef struct vk_pl_rec {
    u32 magic, size;              /* size: a layout change reads as foreign */
    u64 vs_hash, fs_hash;
    rsx_be_render_state rs;       /* only what vk_eng_variant reads */
    u32 topo, ms_key, rt_fmt, rt_count, nslots, stride, cube_mask, fetch;
} vk_pl_rec;

static struct {
    int  init, quiet;             /* quiet: precompiling, nothing new to record */
    vk_mutex mu;                  /* async pipeline workers record too */
    char dir[900];
    u64* set;                     /* record hashes, and ~hash of each SPIR-V */
    u32  cap, n;
} s_pl;

static u64 vk_pl_fnv(const void* p, size_t n, u64 h)
{
    const u8* b = (const u8*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

/* 1 when `k` was not in the set. */
static int vk_pl_add(u64 k)
{
    if (!k) k = 1;
    if ((s_pl.n + 1u) * 2u > s_pl.cap) {
        const u32 cap = s_pl.cap ? s_pl.cap * 2u : 4096u;
        u64* t = (u64*)calloc(cap, sizeof *t);
        if (!t) return 0;
        for (u32 i = 0; i < s_pl.cap; i++)
            if (s_pl.set[i]) {
                u32 j = (u32)(s_pl.set[i] >> 7) & (cap - 1u);
                while (t[j]) j = (j + 1u) & (cap - 1u);
                t[j] = s_pl.set[i];
            }
        free(s_pl.set);
        s_pl.set = t;
        s_pl.cap = cap;
    }
    u32 j = (u32)(k >> 7) & (s_pl.cap - 1u);
    for (; s_pl.set[j]; j = (j + 1u) & (s_pl.cap - 1u))
        if (s_pl.set[j] == k) return 0;
    s_pl.set[j] = k;
    s_pl.n++;
    return 1;
}

static int vk_pl_rec_ok(const vk_pl_rec* r)
{
    return r->magic == VK_PL_MAGIC && r->size == sizeof *r && r->topo < VK_ENG_TOPOLOGIES &&
           r->rt_count >= 1u && r->rt_count <= RSX_BE_MAX_COLOR_TARGETS;
}

/* Every record in pipelines.bin; *n of them, malloc'd. */
static vk_pl_rec* vk_pl_read(u32* n)
{
    *n = 0;
    char path[1024];
    snprintf(path, sizeof path, "%s/pipelines.bin", s_pl.dir);
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    vk_pl_rec* v = NULL;
    u32 cap = 0;
    vk_pl_rec r;
    while (fread(&r, sizeof r, 1, f) == 1) {
        if (!vk_pl_rec_ok(&r)) break;          /* a torn tail or a foreign file */
        if (*n == cap) {
            cap = cap ? cap * 2u : 1024u;
            vk_pl_rec* t = (vk_pl_rec*)realloc(v, (size_t)cap * sizeof *v);
            if (!t) break;
            v = t;
        }
        v[(*n)++] = r;
    }
    fclose(f);
    return v;
}

static void vk_pl_init(void)
{
    if (s_pl.init) return;
    s_pl.init = 1;
    vk_mutex_init(&s_pl.mu);
    const char* d = getenv("PS3RECOMP_VK_PIPELINE_LIST");
    if (!d || !*d) return;
    snprintf(s_pl.dir, sizeof s_pl.dir, "%s", d);
    char spv[1024];
    snprintf(spv, sizeof spv, "%s/spv", s_pl.dir);
#ifdef _WIN32
    CreateDirectoryA(spv, NULL);
#else
    mkdir(spv, 0755);
#endif
    u32 n = 0;
    vk_pl_rec* v = vk_pl_read(&n);
    for (u32 i = 0; i < n; i++) vk_pl_add(vk_pl_fnv(&v[i], sizeof v[i], 1469598103934665603ull));
    free(v);
    VK_LOG("pipeline list: %s (%u pipelines)\n", s_pl.dir, n);
}

static void vk_pl_spirv(u64 hash, const u32* words, u32 nwords)
{
    vk_pl_init();
    if (!s_pl.dir[0] || s_pl.quiet) return;
    vk_mutex_lock(&s_pl.mu);
    const int fresh = vk_pl_add(~hash);
    vk_mutex_unlock(&s_pl.mu);
    if (!fresh) return;
    char path[1024], tmp[1040];
    snprintf(path, sizeof path, "%s/spv/%016llx.spv", s_pl.dir, (unsigned long long)hash);
    FILE* f = fopen(path, "rb");
    if (f) { fclose(f); return; }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb"))) return;
    const int ok = fwrite(words, 4, nwords, f) == nwords;
    fclose(f);
#ifdef _WIN32
    if (ok) MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
#else
    if (ok) rename(tmp, path);
#endif
}

static void vk_pl_record(const vk_eng_pipe* P, u32 topo, u32 ms_key)
{
    vk_pl_init();
    if (!s_pl.dir[0] || s_pl.quiet) return;
    vk_pl_rec r;
    memset(&r, 0, sizeof r);
    r.magic = VK_PL_MAGIC;
    r.size = sizeof r;
    r.vs_hash = P->vs_hash;
    r.fs_hash = P->fs_hash;
    r.rs = P->rs;
    /* Alpha test is in the program; the rest is not pipeline state. */
    r.rs.alpha_test_enable = r.rs.alpha_func = r.rs.alpha_ref_raw = r.rs.alpha_ref_format = 0;
    r.rs.rt_fp16 = 0;
    r.topo = topo;
    r.ms_key = ms_key;
    r.rt_fmt = (u32)P->rt_fmt;
    r.rt_count = P->rt_count;
    r.nslots = P->nslots;
    r.stride = P->stride;
    r.cube_mask = P->cube_mask;
    r.fetch = (u32)P->fetch;
    vk_mutex_lock(&s_pl.mu);
    if (vk_pl_add(vk_pl_fnv(&r, sizeof r, 1469598103934665603ull))) {
        char path[1024];
        snprintf(path, sizeof path, "%s/pipelines.bin", s_pl.dir);
        FILE* f = fopen(path, "ab");
        if (f) { fwrite(&r, sizeof r, 1, f); fclose(f); }
    }
    vk_mutex_unlock(&s_pl.mu);
}

/* `spv` holds VK_SPV_WORDS, `log` 4096 bytes: s_g's on the FIFO thread,
 * a worker's own on an async one. */
static int vk_eng_translate_to(const char* hlsl, int stage, VkShaderModule* out, u64* hash,
                               u32* spv, char* log)
{
    u32 words = 0;
    const unsigned long long t0 = vk_ticks_us();
    if (rsx_hlsl_to_spirv(hlsl, stage, spv, VK_SPV_WORDS, &words, log, 4096) || !words) {
        VK_LOG("engine: %s translation failed: %s\n",
               stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", log);
        return -1;
    }
    u64 h = 1469598103934665603ull;
    const u8* b = (const u8*)spv;
    for (size_t i = 0; i < (size_t)words * 4u; i++) h = (h ^ b[i]) * 1099511628211ull;
    if (hash) { *hash = h; vk_pl_spirv(h, spv, words); }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)words * 4u, .pCode = spv };
    const unsigned long long t1 = vk_ticks_us();
    const int r = pvkCreateShaderModule(s_vk.device, &ci, NULL, out) == VK_SUCCESS ? 0 : -1;
    if (hash && vk_env_on("PS3RECOMP_VK_PIPE_LOG"))
        VK_LOG("module %016llx: translate %.2f ms, create %.2f ms\n", (unsigned long long)h,
               (double)(t1 - t0) / 1000.0, (double)(vk_ticks_us() - t1) / 1000.0);
    return r;
}

static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out, u64* hash)
{
    return vk_eng_translate_to(hlsl, stage, out, hash, s_g.spv, s_g.log);
}

static int vk_ap_on(void);
static void vk_ap_modules(vk_eng_pipe* P);

/* A pixel program with a cube unit declares all sixteen units one by one
 * (TextureCube or Texture2D rsx_texN : register(tN)) instead of the
 * Texture2D array, and register(tN) is binding RSX_SPIRV_TEXTURE_BINDING + N
 * (rsx_shader_spirv.h): sixteen single bindings, where the shared layout has
 * one binding of sixteen. Those pipelines use this layout, made on first use
 * so a title without cube maps never builds it. */
static VkPipelineLayout vk_eng_split_layout(void)
{
    if (s_e2.split_pipe_layout) return s_e2.split_pipe_layout;
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[4 + RSX_MAX_TEXTURES];
    b[3 + RSX_MAX_TEXTURES] = (VkDescriptorSetLayoutBinding){ RSX_VFETCH_BINDING, VK_G_SBO_TYPE, 1,
                                                              VK_SHADER_STAGE_VERTEX_BIT, NULL };
    b[0] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VPCONST_BINDING, VK_G_UBO_TYPE, 1, both, NULL };
    b[1] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_PSCONST_BINDING, VK_G_UBO_TYPE, 1, both, NULL };
    b[2] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER,
                                           RSX_MAX_TEXTURES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        b[3 + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + u,
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 4 + RSX_MAX_TEXTURES, .pBindings = b };
    VkDescriptorPoolSize ps[4] = {
        { VK_G_UBO_TYPE, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
        { VK_G_SBO_TYPE, 1 },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 4, .pPoolSizes = ps };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_e2.split_layout) != VK_SUCCESS ||
        pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_e2.split_pool) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_e2.split_pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_e2.split_layout };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_e2.split_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_e2.split_set) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_e2.split_pipe_layout) != VK_SUCCESS) {
        s_e2.split_pipe_layout = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    return s_e2.split_pipe_layout;
}

/* Which units a pixel program declares as TextureCube. */
static u32 vk_eng_cube_units(const char* ps_hlsl)
{
    u32 mask = 0;
    char decl[40];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "TextureCube rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 1u << u;
    }
    return mask;
}

/* VK_VS_CONST_MASK=0: a draw writes every block of the VS constants
 * (rsx_vs_const_blocks.h), not just those its shader reads. */
static u32 vk_vs_const_mask(const char* hlsl)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_VS_CONST_MASK"); on = !e || *e != '0'; }
    return on ? rsx_vs_const_mask(hlsl) : 0xFFFFFFFFu;
}

static u32 vk_eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                  const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                  u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    VK_FS_CAUSE(OTHER);
    (void)user;
    /* Same gate as Metal: no guest programs, no engine pipelines. */
    if (!s_g.on || !vs_hlsl || !ps_hlsl || !rs || !layout) return 0;
    u32 rt_bpp;
    const VkFormat cf = vk_eng_format(rt_fmt, &rt_bpp);
    if (vk_eng_rt_index(cf) < 0) {
        if (!(s_e2.warned & 1u)) { VK_LOG("engine: colour format %d not supported yet\n", (int)rt_fmt); s_e2.warned |= 1u; }
        return 0;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    u32 slot = VK_ENG_MAX_PIPE;
    for (u32 i = 0; i < VK_ENG_MAX_PIPE; i++) if (!s_epipe[i].used) { slot = i; break; }
    if (slot == VK_ENG_MAX_PIPE) {
        if (!(s_e2.warned & 128u)) {
            VK_LOG("engine: pipeline table full (%u), draws will drop\n", (unsigned)VK_ENG_MAX_PIPE);
            s_e2.warned |= 128u;
        }
        return 0;
    }
    vk_eng_pipe* P = &s_epipe[slot];
    memset(P, 0, sizeof *P);
    if (vk_ap_on()) {
        /* Translated on a worker (glslang, 20-150 ms a shader on a miss);
         * draws are skipped until then, like a pending variant. */
        P->vs_src = strdup(vs_hlsl);
        P->ps_src = strdup(ps_hlsl);
        if (!P->vs_src || !P->ps_src) { free(P->vs_src); free(P->ps_src); memset(P, 0, sizeof *P); return 0; }
    } else {
        if (vk_eng_translate(vs_hlsl, RSX_SHADER_STAGE_VERTEX, &P->vs, &P->vs_hash)) return 0;
        if (vk_eng_translate(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, &P->fs, &P->fs_hash)) {
            pvkDestroyShaderModule(s_vk.device, P->vs, NULL); memset(P, 0, sizeof *P); return 0;
        }
    }
    P->rs = *rs;
    P->nslots = layout->count;
    P->stride = vertex_stride;
    P->rt_count = rt_count;
    P->rt_fmt = cf;
    P->cube_mask = vk_eng_cube_units(ps_hlsl);
    P->vc_mask = vk_vs_const_mask(vs_hlsl);
    P->fetch = vertex_stride == 0;
    P->used = 1;
    if (P->vs_src) vk_ap_modules(P);
    return slot + 1u;
}

static void vk_eng_pipeline_release(void* user, u32 pipeline)
{
    VK_FS_CAUSE(RELEASE);
    (void)user;
    if (s_eb_pending) vk_eng_flush();
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used) return;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    while (__atomic_load_n(&P->pend, __ATOMIC_ACQUIRE)) {   /* async builds in flight */
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
    }
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++) {
        if (P->variant[t]) pvkDestroyPipeline(s_vk.device, P->variant[t], NULL);
        if (P->a2c[t]) pvkDestroyPipeline(s_vk.device, P->a2c[t], NULL);
        for (u32 k = 0; k < 4; k++)
            if (P->msv[t][k].p) pvkDestroyPipeline(s_vk.device, P->msv[t][k].p, NULL);
    }
    if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
    if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
    free(P->vs_src);
    free(P->ps_src);
    memset(P, 0, sizeof *P);
    if (s_e2.pipeline == pipeline) s_e2.pipeline = 0;
}

/* `ms_key` (rsx_vk_ms_key.h) 0: the single-sampled pipeline;
 * RSX_VK_MS_A2C_1SPP: single-sampled with alpha to coverage; otherwise a
 * multisampled one (vk_ms_*) or a single-sampled one with alpha to one:
 * sample count index 0-3 (1, 2, 4 or 8 samples) in bits 0-1, alpha to
 * coverage (bit 4), alpha to one (bit 8) and the guest's sample mask (bits
 * 16-31, multisampled only). */
static int s_pcc_ok;   /* VK_EXT_pipeline_creation_cache_control enabled */

/* The slot of variant (topology, ms_key), and its bit (vk_eng_pipe.pend).
 * NULL: the four multisampled slots are taken and the last is still being
 * built, so none can go. */
static VkPipeline* vk_eng_slot(vk_eng_pipe* P, u32 topo_idx, u32 ms_key, u32* bit)
{
    *bit = topo_idx;
    const int kind = rsx_vk_ms_slot_kind(ms_key);
    if (kind == 0) return &P->variant[topo_idx];
    if (kind == 1) { *bit = 25u + topo_idx; return &P->a2c[topo_idx]; }
    const u32 pend = __atomic_load_n(&P->pend, __ATOMIC_ACQUIRE);
    const u32 b0 = 5u + 4u * topo_idx;
    u32 k = 0;
    for (; k < 4; k++) {
        if (!P->msv[topo_idx][k].p && !((pend >> (b0 + k)) & 1u)) break;
        if (P->msv[topo_idx][k].key == ms_key) { *bit = b0 + k; return &P->msv[topo_idx][k].p; }
    }
    if (k == 4) {        /* full: one of another sample count goes (a forced count switched
                          * away from), else the last one */
        u32 v = 3u;
        for (u32 j = 0; j < 4; j++)
            if ((P->msv[topo_idx][j].key & 3u) != (ms_key & 3u) && !((pend >> (b0 + j)) & 1u)) { v = j; break; }
        if ((pend >> (b0 + v)) & 1u) return NULL;
        vk_eng_idle();
        pvkDestroyPipeline(s_vk.device, P->msv[topo_idx][v].p, NULL);
        k = v;
    }
    P->msv[topo_idx][k].key = ms_key;
    P->msv[topo_idx][k].p = VK_NULL_HANDLE;
    __atomic_and_fetch(&P->fail, ~(1u << (b0 + k)), __ATOMIC_RELAXED);
    *bit = b0 + k;
    return &P->msv[topo_idx][k].p;
}

/* Driver pipelines vk_eng_build_ex has created (a sync hold after a forced-samples switch
 * ends after a frame that adds none: vk_ms_sync_hold_frame). */
static long s_vk_pipe_builds;

/* Build variant (topology, ms_key) into *out. Any thread, once its render
 * pass and (for cube units) the split layout exist. `cached_only`: only if
 * the pipeline cache holds it; *compile is set when it does not. */
static VkPipeline vk_eng_build_ex(vk_eng_pipe* P, u32 topo_idx, u32 ms_key, VkPipeline* out,
                                  int cached_only, int* compile)
{
    static const VkPrimitiveTopology topo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    const u32 si = ms_key & 3u;
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, P->rt_count, si);
    if (!rp || P->nslots > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    const VkPipelineLayout layout = P->cube_mask ? vk_eng_split_layout() : s_g.pipe_layout;
    if (!layout) return VK_NULL_HANDLE;
    const rsx_be_render_state* rs = &P->rs;

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = P->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = P->fs, .pName = "main" } };
    VkVertexInputBindingDescription vb = { 0, P->stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 s = 0; s < P->nslots; s++)
        va[s] = (VkVertexInputAttributeDescription){ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = P->fetch ? 0u : 1u, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = P->fetch ? 0u : P->nslots, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo[topo_idx] };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* CULL_FACE FRONT 0x0404 / BACK 0x0405 / FRONT_AND_BACK 0x0408 (front, as
     * in D3D12 and Metal); FRONT_FACE CCW 0x0901 maps directly: both APIs
     * judge winding on screen, and the Y flip in the vertex stage makes this
     * screen the same one D3D's viewport produces. */
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = !rs->cull_enable ? VK_CULL_MODE_NONE
                  : (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                           : VK_CULL_MODE_BACK_BIT,
        .frontFace = (rs->front_face == 0x0901u) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                 : VK_FRONT_FACE_CLOCKWISE,
        .depthBiasEnable = VK_TRUE,   /* the values are dynamic (vk_eng_set_depth_bias) */
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    /* RSX multisampling: one shade per pixel at its centre, coverage and
     * blending per sample (what RPCS3's captures hold, sample pairs equal
     * inside a primitive), with the register's sample mask and alpha to
     * coverage. Single-sampled, alpha to coverage and alpha to one
     * (rsx_vk_ms_key.h). Alpha to one needs the device's alphaToOne. */
    const rsx_vk_ms_state mst = rsx_vk_ms_state_of(ms_key);
    const VkSampleMask mask = mst.mask;
    ms.rasterizationSamples = mst.samples == 8u ? VK_SAMPLE_COUNT_8_BIT
                            : mst.samples == 4u ? VK_SAMPLE_COUNT_4_BIT
                            : mst.samples == 2u ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
    if (mst.use_mask) ms.pSampleMask = &mask;
    ms.alphaToCoverageEnable = mst.a2c ? VK_TRUE : VK_FALSE;
    ms.alphaToOneEnable = (mst.a2one && s_vk.a2one_ok) ? VK_TRUE : VK_FALSE;
    if (mst.a2one && !s_vk.a2one_ok && !(s_e2.warned & 128u)) {
        VK_LOG("engine: the device has no alphaToOne; alpha to one is ignored\n");
        s_e2.warned |= 128u;
    }
    VkStencilOpState front = vk_gcm_stencil_face(rs->s_func, rs->s_fail, rs->s_zfail, rs->s_zpass,
                                                 rs->s_func_mask, rs->s_write_mask);
    VkStencilOpState back = rs->stencil_two_sided
        ? vk_gcm_stencil_face(rs->bs_func, rs->bs_fail, rs->bs_zfail, rs->bs_zpass,
                              rs->s_func_mask, rs->s_write_mask)
        : front;
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk_gcm_compare(rs->depth_func),
        .stencilTestEnable = rs->stencil_enable ? VK_TRUE : VK_FALSE,
        .front = front, .back = back,
        /* The bounds themselves are dynamic (vk_eng_set_depth_bounds). */
        .depthBoundsTestEnable = (rs->depth_bounds_test && s_vk.depth_bounds_ok) ? VK_TRUE : VK_FALSE,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f };
    if (rs->depth_bounds_test && !s_vk.depth_bounds_ok && !(s_e2.warned & 64u)) {
        VK_LOG("engine: the device has no depthBounds; the depth bounds test is ignored\n");
        s_e2.warned |= 64u;
    }
    /* nv40 COLOR_MASK: B [0:7], G [8:15], R [16:23], A [24:31], any bit set.
     * Target A takes COLOR_MASK and BLEND_ENABLE; targets B..D their own
     * nibble of COLOR_MASK_MRT (A,R,G,B at bits 0..3) and bit of
     * BLEND_ENABLE_MRT, the hardware rule the Metal backend follows. With A's
     * state on every target, a light pass that adds into A with B and C
     * masked off added every light into the G-buffer, and a material pass
     * that writes B and C's alpha with A's alpha masked left them stale.
     * PS3RECOMP_VK_MRT_MASK takes the same values as PS3RECOMP_METAL_MRT_MASK:
     * 1 (default) the hardware rule; 0 target A's state everywhere, the old
     * behaviour; 2 only a target masked off entirely is off, with per-target
     * blend. A device without independentBlend keeps A's state everywhere. */
    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >> 16) & 0xFFu) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >>  8) & 0xFFu) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >>  0) & 0xFFu) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >> 24) & 0xFFu) wm |= VK_COLOR_COMPONENT_A_BIT;
    static int mrt_mode = -1;
    if (mrt_mode < 0) { const char* e = getenv("PS3RECOMP_VK_MRT_MASK"); mrt_mode = e ? atoi(e) : 1; }
    VkPipelineColorBlendAttachmentState cba[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 r = 0; r < P->rt_count; r++) {
        VkColorComponentFlags twm = wm;
        int tblend = rs->blend_enable != 0;
        if (r > 0 && mrt_mode != 0 && s_vk.indep_blend_ok) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4u)) & 0xFu;
            if (mrt_mode == 1 || nib == 0) {
                twm = 0;
                if (nib & 1u) twm |= VK_COLOR_COMPONENT_A_BIT;
                if (nib & 2u) twm |= VK_COLOR_COMPONENT_R_BIT;
                if (nib & 4u) twm |= VK_COLOR_COMPONENT_G_BIT;
                if (nib & 8u) twm |= VK_COLOR_COMPONENT_B_BIT;
            }
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        cba[r] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = tblend ? VK_TRUE : VK_FALSE,
            .srcColorBlendFactor = vk_gcm_blend_factor(rs->sf_rgb),
            .dstColorBlendFactor = vk_gcm_blend_factor(rs->df_rgb),
            .colorBlendOp = vk_gcm_blend_op(rs->eq_rgb),
            .srcAlphaBlendFactor = vk_gcm_blend_factor(rs->sf_a),
            .dstAlphaBlendFactor = vk_gcm_blend_factor(rs->df_a),
            .alphaBlendOp = vk_gcm_blend_op(rs->eq_a),
            .colorWriteMask = twm };
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = P->rt_count, .pAttachments = cba };
    VkDynamicState dyn[6] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                              VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BOUNDS };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = s_vk.depth_bounds_ok ? 6u : 5u, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = layout, .renderPass = rp, .subpass = 0 };
    s_vk.pipe_cache_dirty = 1;
    const unsigned long long t0 = vk_ticks_us();
    VkPipeline built = VK_NULL_HANDLE;
    if (cached_only) gci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
    const VkResult cr = pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL, &built);
    if (cached_only && cr == VK_PIPELINE_COMPILE_REQUIRED_EXT) {
        if (built) pvkDestroyPipeline(s_vk.device, built, NULL);
        *compile = 1;
        return VK_NULL_HANDLE;
    }
    if (cr != VK_SUCCESS) {
        VK_LOG("engine: vkCreateGraphicsPipelines failed\n");
        built = VK_NULL_HANDLE;
    }
    __atomic_store_n(out, built, __ATOMIC_RELEASE);
    if (built) __atomic_add_fetch(&s_vk_pipe_builds, 1, __ATOMIC_SEQ_CST);
    /* PS3RECOMP_VK_PIPE_LOG=1: each driver pipeline's build time and identity. */
    static int plog = -1;
    if (plog < 0) plog = vk_env_on("PS3RECOMP_VK_PIPE_LOG");
    if (plog)
        VK_LOG("pipe %.2f ms vs %016llx fs %016llx rs %016llx topo %u ms %08x rt %d/%u slots %u stride %u\n",
               (double)(vk_ticks_us() - t0) / 1000.0, (unsigned long long)P->vs_hash,
               (unsigned long long)P->fs_hash,
               (unsigned long long)rsx_draw_engine_hash_render_state(rs, 0),
               topo_idx, ms_key, (int)P->rt_fmt, P->rt_count, P->nslots, P->stride);
    if (built) vk_pl_record(P, topo_idx, ms_key);
    return built;
}

static VkPipeline vk_eng_build(vk_eng_pipe* P, u32 topo_idx, u32 ms_key, VkPipeline* out)
{
    int compile = 0;
    return vk_eng_build_ex(P, topo_idx, ms_key, out, 0, &compile);
}

static VkPipeline vk_eng_variant(vk_eng_pipe* P, u32 topo_idx, u32 ms_key)
{
    u32 bit;
    VkPipeline* out = vk_eng_slot(P, topo_idx, ms_key, &bit);
    if (!out) return VK_NULL_HANDLE;
    return *out ? *out : vk_eng_build(P, topo_idx, ms_key, out);
}

/* ---- async pipelines ------------------------------------------------------
 * PS3RECOMP_VK_ASYNC_PIPELINES=<n> (default 0, off): a pipeline the driver
 * must still build is built on one of n workers, and its draws are skipped
 * until it is ready -- the image differs for those frames, the frame does not
 * stall for the compile (tens of ms each, cold). */
#define VK_AP_JOBS 4096u
#define VK_AP_MODULES   (1u << 31)   /* vk_eng_pipe.pend/fail: the shader modules */
#define VK_AP_MODULE_JOB 0xFFFFFFFFu  /* job topo: translate, not a variant */
static struct {
    int  on;                      /* -1: not read yet */
    u32  head, tail;              /* jobs [tail, head) */
    struct { vk_eng_pipe* P; VkPipeline* out; u32 topo, ms_key, bit; unsigned long long t; } job[VK_AP_JOBS];
    unsigned long long skipped, waited;
    /* The job each worker is running (P NULL: none), for vk_ap_wait. */
    struct { vk_eng_pipe* P; u32 m; } cur[8];
#ifdef _WIN32
    HANDLE th[8];
#endif
#ifdef _WIN32
    SRWLOCK mu;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
#endif
} s_ap = { .on = -1 };

/* One job: P's modules (VK_AP_MODULE_JOB) or one variant. Clears its pend bit. */
static void vk_ap_run(vk_eng_pipe* P, VkPipeline* out, u32 topo, u32 ms_key, u32 m, unsigned long long queued)
{
    if (topo == VK_AP_MODULE_JOB) {
        static _Thread_local u32* spv;
        static _Thread_local char log[4096];
        if (!spv) spv = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
        int bad = !spv || vk_eng_translate_to(P->vs_src, RSX_SHADER_STAGE_VERTEX, &P->vs, &P->vs_hash, spv, log);
        if (!bad && vk_eng_translate_to(P->ps_src, RSX_SHADER_STAGE_FRAGMENT, &P->fs, &P->fs_hash, spv, log)) {
            pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
            P->vs = VK_NULL_HANDLE;
            bad = 1;
        }
        free(P->vs_src); P->vs_src = NULL;
        free(P->ps_src); P->ps_src = NULL;
        if (bad) __atomic_or_fetch(&P->fail, VK_AP_MODULES, __ATOMIC_RELAXED);
        __atomic_and_fetch(&P->pend, ~VK_AP_MODULES, __ATOMIC_RELEASE);
        return;
    }
    if (!vk_eng_build(P, topo, ms_key, out)) __atomic_or_fetch(&P->fail, m, __ATOMIC_RELAXED);
    __atomic_and_fetch(&P->pend, ~m, __ATOMIC_RELEASE);
    if (vk_env_on("PS3RECOMP_VK_PIPE_LOG"))
        VK_LOG("async ready %.1f ms after the first draw that wanted it\n",
               (double)(vk_ticks_us() - queued) / 1000.0);
}

static void vk_ap_lock(void)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_ap.mu);
#else
    pthread_mutex_lock(&s_ap.mu);
#endif
}

static void vk_ap_unlock(void)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_ap.mu);
#else
    pthread_mutex_unlock(&s_ap.mu);
#endif
}

static void vk_ap_work(u32 w)
{
    for (;;) {
        vk_ap_lock();
        for (;;) {
            while (s_ap.tail == s_ap.head) {
#ifdef _WIN32
                SleepConditionVariableSRW(&s_ap.cv, &s_ap.mu, INFINITE, 0);
#else
                pthread_cond_wait(&s_ap.cv, &s_ap.mu);
#endif
            }
            if (s_ap.job[s_ap.tail % VK_AP_JOBS].P) break;
            s_ap.tail++;                                /* taken by vk_ap_wait */
        }
        const u32 i = s_ap.tail++ % VK_AP_JOBS;
        vk_eng_pipe* P = s_ap.job[i].P;
        VkPipeline* out = s_ap.job[i].out;
        const u32 topo = s_ap.job[i].topo, ms_key = s_ap.job[i].ms_key;
        const u32 m = topo == VK_AP_MODULE_JOB ? VK_AP_MODULES : 1u << s_ap.job[i].bit;
        const unsigned long long queued = s_ap.job[i].t;
        s_ap.cur[w].P = P;
        s_ap.cur[w].m = m;
        vk_ap_unlock();
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        vk_ap_run(P, out, topo, ms_key, m, queued);
        vk_ap_lock();
        s_ap.cur[w].P = NULL;
        vk_ap_unlock();
    }
}

/* A draw that may not be skipped needs P's job `m` now: still queued, it is
 * taken and run here; already running, its worker is raised to normal
 * priority (below the guest's threads it could wait seconds) and waited for. */
static void vk_ap_wait(vk_eng_pipe* P, u32 m)
{
    s_ap.waited++;
    vk_ap_lock();
    for (u32 j = s_ap.tail; j != s_ap.head; j++) {
        const u32 i = j % VK_AP_JOBS;
        if (s_ap.job[i].P != P) continue;
        const u32 jm = s_ap.job[i].topo == VK_AP_MODULE_JOB ? VK_AP_MODULES : 1u << s_ap.job[i].bit;
        if (jm != m) continue;
        VkPipeline* out = s_ap.job[i].out;
        const u32 topo = s_ap.job[i].topo, ms_key = s_ap.job[i].ms_key;
        const unsigned long long queued = s_ap.job[i].t;
        s_ap.job[i].P = NULL;
        vk_ap_unlock();
        vk_ap_run(P, out, topo, ms_key, m, queued);
        return;
    }
#ifdef _WIN32
    for (u32 w = 0; w < 8; w++)
        if (s_ap.cur[w].P == P && (s_ap.cur[w].m & m) && s_ap.th[w])
            SetThreadPriority(s_ap.th[w], THREAD_PRIORITY_NORMAL);
#endif
    vk_ap_unlock();
    while (__atomic_load_n(&P->pend, __ATOMIC_ACQUIRE) & m) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

#ifdef _WIN32
static DWORD WINAPI vk_ap_thread(LPVOID a)
{
    SetThreadDescription(GetCurrentThread(), L"vk pipeline build");
    /* Below the guest's threads: at normal priority four builds starved
     * them on a 4-core machine (frozen frames, the game catching up). */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    vk_ap_work((u32)(uintptr_t)a);
    return 0;
}
#else
static void* vk_ap_thread(void* a) { vk_ap_work((u32)(uintptr_t)a); return NULL; }
#endif

static int vk_ap_on(void)
{
    if (s_ap.on >= 0) return s_ap.on;
    const char* e = getenv("PS3RECOMP_VK_ASYNC_PIPELINES");
    int n = e ? atoi(e) : 0;
    if (n > 8) n = 8;
    s_ap.on = 0;
    if (n <= 0) return 0;
#ifdef _WIN32
    InitializeSRWLock(&s_ap.mu);
    InitializeConditionVariable(&s_ap.cv);
    for (int t = 0; t < n; t++) {
        HANDLE h = CreateThread(NULL, 0, vk_ap_thread, (LPVOID)(uintptr_t)s_ap.on, 0, NULL);
        if (h) s_ap.th[s_ap.on++] = h;
    }
#else
    pthread_mutex_init(&s_ap.mu, NULL);
    pthread_cond_init(&s_ap.cv, NULL);
    for (int t = 0; t < n; t++) {
        pthread_t th;
        if (pthread_create(&th, NULL, vk_ap_thread, (void*)(uintptr_t)s_ap.on) == 0) { pthread_detach(th); s_ap.on++; }
    }
#endif
    s_ap.on = s_ap.on > 0;
    VK_LOG("async pipelines: %s (%d workers)\n", s_ap.on ? "on" : "off", n);
    return s_ap.on;
}

/* Queue a job; 0 when the queue is full. `m` goes into P->pend first. */
static int vk_ap_push(vk_eng_pipe* P, VkPipeline* out, u32 topo, u32 ms_key, u32 bit, u32 m)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_ap.mu);
#else
    pthread_mutex_lock(&s_ap.mu);
#endif
    const int room = s_ap.head - s_ap.tail < VK_AP_JOBS;
    if (room) {
        const u32 i = s_ap.head++ % VK_AP_JOBS;
        s_ap.job[i].P = P; s_ap.job[i].out = out;
        s_ap.job[i].topo = topo; s_ap.job[i].ms_key = ms_key; s_ap.job[i].bit = bit;
        s_ap.job[i].t = vk_ticks_us();
        __atomic_or_fetch(&P->pend, m, __ATOMIC_RELEASE);
    }
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_ap.mu);
    if (room) WakeConditionVariable(&s_ap.cv);
#else
    pthread_mutex_unlock(&s_ap.mu);
    if (room) pthread_cond_signal(&s_ap.cv);
#endif
    return room;
}

/* P's shader modules, from vs_src/ps_src, on a worker (here when the queue
 * is full). */
static void vk_ap_modules(vk_eng_pipe* P)
{
    if (vk_ap_push(P, NULL, VK_AP_MODULE_JOB, 0, 31, VK_AP_MODULES)) return;
    if (vk_eng_translate(P->vs_src, RSX_SHADER_STAGE_VERTEX, &P->vs, &P->vs_hash) ||
        vk_eng_translate(P->ps_src, RSX_SHADER_STAGE_FRAGMENT, &P->fs, &P->fs_hash))
        P->fail |= VK_AP_MODULES;
    free(P->vs_src); P->vs_src = NULL;
    free(P->ps_src); P->ps_src = NULL;
}

/* The draw path's vk_eng_variant: NULL while the variant is being built and
 * the draw may be skipped (its targets were cleared this frame); otherwise it waits. */
static VkPipeline vk_eng_variant_async(vk_eng_pipe* P, u32 topo_idx, u32 ms_key, int may_skip)
{
    if (!vk_ap_on()) return vk_eng_variant(P, topo_idx, ms_key);
    if (__atomic_load_n(&P->pend, __ATOMIC_ACQUIRE) & VK_AP_MODULES) {
        if (may_skip) { s_ap.skipped++; return VK_NULL_HANDLE; }
        vk_ap_wait(P, VK_AP_MODULES);
    }
    if (__atomic_load_n(&P->fail, __ATOMIC_RELAXED) & VK_AP_MODULES) return VK_NULL_HANDLE;
    u32 bit;
    VkPipeline* out = vk_eng_slot(P, topo_idx, ms_key, &bit);
    if (!out) { s_ap.skipped++; return VK_NULL_HANDLE; }
    const VkPipeline have = __atomic_load_n(out, __ATOMIC_ACQUIRE);
    if (have) return have;
    const u32 m = 1u << bit;
    if (__atomic_load_n(&P->pend, __ATOMIC_ACQUIRE) & m) {
        if (may_skip) { s_ap.skipped++; return VK_NULL_HANDLE; }
        vk_ap_wait(P, m);
        return __atomic_load_n(out, __ATOMIC_ACQUIRE);
    }
    if (__atomic_load_n(&P->fail, __ATOMIC_RELAXED) & m) return VK_NULL_HANDLE;
    /* Made on first use, unguarded: here, before a worker reads them. */
    if (!vk_eng_render_pass(P->rt_fmt, P->rt_count, ms_key & 3u)) return VK_NULL_HANDLE;
    if (P->cube_mask && !vk_eng_split_layout()) return VK_NULL_HANDLE;
    if (s_pcc_ok) {   /* in the cache: built here, ~0.2 ms, nothing skipped */
        int compile = 0;
        const VkPipeline p = vk_eng_build_ex(P, topo_idx, ms_key, out, 1, &compile);
        if (!compile) return p;
    }
    if (!may_skip) return vk_eng_build(P, topo_idx, ms_key, out);
    if (!vk_ap_push(P, out, topo_idx, ms_key, bit, m)) return vk_eng_build(P, topo_idx, ms_key, out);
    s_ap.skipped++;
    return VK_NULL_HANDLE;
}

/* ---- precompile -------------------------------------------------------------
 * Builds every pipeline the list holds into the driver cache on `threads`
 * threads, this one included (0: one per core), and writes the cache. The
 * pipelines themselves are dropped: what the game later asks for is a hit. */
static void vk_pipe_cache_save(void);

static struct {
    vk_pl_rec*      r;
    VkShaderModule* vs;
    VkShaderModule* fs;
    u32             n;
    long            next, built, failed;
} s_pc;

static void vk_pc_work(void)
{
    for (;;) {
        const long i = __atomic_fetch_add(&s_pc.next, 1, __ATOMIC_RELAXED);
        if (i >= (long)s_pc.n) return;
        const vk_pl_rec* r = &s_pc.r[i];
        VkPipeline p = VK_NULL_HANDLE;
        if (s_pc.vs[i] && s_pc.fs[i]) {
            vk_eng_pipe P;
            memset(&P, 0, sizeof P);
            P.used = 1;
            P.vs = s_pc.vs[i];
            P.fs = s_pc.fs[i];
            P.vs_hash = r->vs_hash;
            P.fs_hash = r->fs_hash;
            P.rs = r->rs;
            P.nslots = r->nslots;
            P.stride = r->stride;
            P.rt_count = r->rt_count;
            P.rt_fmt = (VkFormat)r->rt_fmt;
            P.cube_mask = r->cube_mask;
            P.fetch = (int)r->fetch;
            p = vk_eng_variant(&P, r->topo, r->ms_key);
        }
        if (p) { pvkDestroyPipeline(s_vk.device, p, NULL); __atomic_fetch_add(&s_pc.built, 1, __ATOMIC_RELAXED); }
        else __atomic_fetch_add(&s_pc.failed, 1, __ATOMIC_RELAXED);
    }
}

#ifdef _WIN32
static DWORD WINAPI vk_pc_thread(LPVOID a) { (void)a; vk_pc_work(); return 0; }
#else
static void* vk_pc_thread(void* a) { (void)a; vk_pc_work(); return NULL; }
#endif

/* The module for SPIR-V `hash`, from spv/<hash>.spv; NULL when missing or
 * not what its name says. `mods` caches them by hash. */
static VkShaderModule vk_pc_module(u64 hash, u64* keys, VkShaderModule* mods, u32* nmods)
{
    for (u32 i = 0; i < *nmods; i++) if (keys[i] == hash) return mods[i];
    VkShaderModule m = VK_NULL_HANDLE;
    char path[1024];
    snprintf(path, sizeof path, "%s/spv/%016llx.spv", s_pl.dir, (unsigned long long)hash);
    FILE* f = fopen(path, "rb");
    if (f) {
        u32* w = NULL;
        long n = 0;
        if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && !(n & 3) && fseek(f, 0, SEEK_SET) == 0 &&
            (w = (u32*)malloc((size_t)n)) && fread(w, 1, (size_t)n, f) == (size_t)n &&
            vk_pl_fnv(w, (size_t)n, 1469598103934665603ull) == hash) {
            VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                            .codeSize = (size_t)n, .pCode = w };
            if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
        }
        free(w);
        fclose(f);
    }
    keys[*nmods] = hash;
    mods[(*nmods)++] = m;
    return m;
}

int rsx_vulkan_backend_precompile(u32 threads)
{
    vk_pl_init();
    if (!s_g.on || !s_vk.device || !s_pl.dir[0]) {
        VK_LOG("precompile: needs guest programs and PS3RECOMP_VK_PIPELINE_LIST\n");
        return -1;
    }
    const unsigned long long t0 = vk_ticks_us();
    memset(&s_pc, 0, sizeof s_pc);
    s_pc.r = vk_pl_read(&s_pc.n);
    if (!s_pc.n) { VK_LOG("precompile: the list is empty\n"); free(s_pc.r); return 0; }
    s_pc.vs = (VkShaderModule*)calloc(s_pc.n, sizeof *s_pc.vs);
    s_pc.fs = (VkShaderModule*)calloc(s_pc.n, sizeof *s_pc.fs);
    u64* keys = (u64*)malloc((size_t)s_pc.n * 2u * sizeof *keys);
    VkShaderModule* mods = (VkShaderModule*)malloc((size_t)s_pc.n * 2u * sizeof *mods);
    if (!s_pc.vs || !s_pc.fs || !keys || !mods) {
        free(s_pc.r); free(s_pc.vs); free(s_pc.fs); free(keys); free(mods);
        return -1;
    }
    u32 nmods = 0;
    int split = 0;
    /* Render passes and the split layout are made on first use, unguarded:
     * all of them now, before any worker. */
    for (u32 i = 0; i < s_pc.n; i++) {
        const vk_pl_rec* r = &s_pc.r[i];
        s_pc.vs[i] = vk_pc_module(r->vs_hash, keys, mods, &nmods);
        s_pc.fs[i] = vk_pc_module(r->fs_hash, keys, mods, &nmods);
        vk_eng_render_pass((VkFormat)r->rt_fmt, r->rt_count, r->ms_key & 3u);
        split |= r->cube_mask != 0;
    }
    if (split) vk_eng_split_layout();
    const unsigned long long t1 = vk_ticks_us();

    if (!threads) {
#ifdef _WIN32
        SYSTEM_INFO si; GetSystemInfo(&si);
        threads = si.dwNumberOfProcessors;
#else
        const long c = sysconf(_SC_NPROCESSORS_ONLN);
        threads = c > 0 ? (u32)c : 1u;
#endif
    }
    if (threads > 64) threads = 64;
    s_pl.quiet = 1;
#ifdef _WIN32
    HANDLE th[64];
    u32 nt = 0;
    for (u32 t = 0; t + 1u < threads; t++)
        if ((th[nt] = CreateThread(NULL, 0, vk_pc_thread, NULL, 0, NULL))) nt++;
    vk_pc_work();
    for (u32 t = 0; t < nt; t++) { WaitForSingleObject(th[t], INFINITE); CloseHandle(th[t]); }
#else
    pthread_t th[64];
    u32 nt = 0;
    for (u32 t = 0; t + 1u < threads; t++)
        if (pthread_create(&th[nt], NULL, vk_pc_thread, NULL) == 0) nt++;
    vk_pc_work();
    for (u32 t = 0; t < nt; t++) pthread_join(th[t], NULL);
#endif
    s_pl.quiet = 0;
    const unsigned long long t2 = vk_ticks_us();
    vk_pipe_cache_save();
    VK_LOG("precompile: %ld pipelines built, %ld failed, from %u shaders on %u threads:"
           " shaders %.0f ms, pipelines %.0f ms, cache write %.0f ms\n",
           s_pc.built, s_pc.failed, nmods, nt + 1u, (double)(t1 - t0) / 1000.0,
           (double)(t2 - t1) / 1000.0, (double)(vk_ticks_us() - t2) / 1000.0);
    for (u32 i = 0; i < nmods; i++) if (mods[i]) pvkDestroyShaderModule(s_vk.device, mods[i], NULL);
    free(s_pc.r); free(s_pc.vs); free(s_pc.fs); free(keys); free(mods);
    const int built = (int)s_pc.built;
    memset(&s_pc, 0, sizeof s_pc);
    return built;
}

static void vk_eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_e2.pipeline = pipeline; }

static void vk_eng2_shutdown(void* user)
{
    for (u32 i = 1; i <= VK_ENG_MAX_PIPE; i++) vk_eng_pipeline_release(user, i);
    vk_eng_drop_framebuffers();
    for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
        for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
            for (u32 si = 0; si < 4; si++)
                if (s_e2.rp[f][n][si]) pvkDestroyRenderPass(s_vk.device, s_e2.rp[f][n][si], NULL);
    vk_ms_shutdown();
    vk_destroy_image(&s_e2.scratch_depth);
    vk_destroy_buffer(&s_e2.indices);
    if (s_e2.split_pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_e2.split_pipe_layout, NULL);
    if (s_e2.split_pool)        pvkDestroyDescriptorPool(s_vk.device, s_e2.split_pool, NULL);
    if (s_e2.split_layout)      pvkDestroyDescriptorSetLayout(s_vk.device, s_e2.split_layout, NULL);
    free(s_e2.ucpu);
    memset(&s_e2, 0, sizeof s_e2);
    for (u32 i = 0; i < s_esamp_count; i++) pvkDestroySampler(s_vk.device, s_esamp[i].s, NULL);
    s_esamp_count = 0;
}

/* Constants are kept in ordinary memory laid out like the shared UBO (vertex
 * at 0, pixel at ps_off) and copied to the GPU per draw: into the draw's ring
 * slice when batched, into the shared UBO otherwise (every such draw is waited
 * on, so overwriting it is safe). Writing them straight into the UBO meant a
 * batched draw read them back out of it, and that memory is host-coherent,
 * i.e. write-combined and uncached on most drivers. */
static u8* vk_eng_ucpu(void)
{
    if (!s_e2.ucpu && s_g.ubo.size) s_e2.ucpu = (u8*)calloc(1, (size_t)s_g.ubo.size);
    return s_e2.ucpu;
}
static void vk_eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    const int was_kept = s_e2.vs_kept;
    s_e2.vs_kept = 0;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.vs_bytes = 0; return; }
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 2u)) { VK_LOG("engine: VS constants truncated\n"); s_e2.warned |= 2u; } }
    if (vk_ds_on() && bytes == s_e2.vs_bytes && bytes > RSX_VC_BYTES) {
        /* PS3RECOMP_VK_DRAW_STATS: what this rebind changed, and whether the kept
         * slice's blocks are among it */
        u32 chg = 0;
        for (u32 b = 0; b < 32u; b++)
            if (memcmp(s_e2.ucpu + b * RSX_VC_BLOCK_BYTES, (const u8*)data + b * RSX_VC_BLOCK_BYTES, RSX_VC_BLOCK_BYTES)) chg |= 1u << b;
        const int tail = !!memcmp(s_e2.ucpu + RSX_VC_BYTES, (const u8*)data + RSX_VC_BYTES, bytes - RSX_VC_BYTES);
        s_ds.vsr++;
        s_ds.vsr_blocks += (u32)__builtin_popcount(chg);
        if (tail) s_ds.vsr_tail++;
        if (!chg && !tail) s_ds.vsr_same++;
        if (was_kept && s_e2.vs_epoch == s_eb_epoch) {
            s_ds.vsr_kept++;
            if (!(chg & s_e2.vs_mask) && !tail) s_ds.vsr_keep_ok++;
        }
    }
    memcpy(s_e2.ucpu, data, bytes);
    s_e2.vs_bytes = bytes;
}

static void vk_vsd_check_slice(const u8* slice, u32 vsb, u32 read, int kept)
{
    const u8* cpu = vk_eng_ucpu();
    int bad = 0;
    for (u32 b = 0; b < 32u && !bad; b++)
        if (((read >> b) & 1u) && (b + 1u) * RSX_VC_BLOCK_BYTES <= vsb)
            bad = !!memcmp(slice + b * RSX_VC_BLOCK_BYTES, cpu + b * RSX_VC_BLOCK_BYTES, RSX_VC_BLOCK_BYTES);
    if (!bad && vsb > RSX_VC_BYTES) bad = !!memcmp(slice + RSX_VC_BYTES, cpu + RSX_VC_BYTES, vsb - RSX_VC_BYTES);
    s_vsck.slices++;
    s_vsck.kept += kept ? 1u : 0u;
    if (bad && s_vsck.slice_diff++ < 16) VK_LOG("engine: VS constants check: a draw's slice differs (kept %d)\n", kept);
}

/* The blocks an upload changed (and the tail when it changed): copied into
 * ucpu, and the open batch's slice stays for the next draw unless one of the
 * blocks its draws read changed (rsx_vs_const_update). A file of another size
 * than the last, or none bound yet, goes whole. */
static void vk_eng_update_vs_constants(void* user, const void* data, u32 bytes, u32 blocks, int tail)
{
    const u32 in_bytes = bytes;
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) bytes = cap;
    if (!s_g.on || !data || !vk_eng_ucpu() || !s_e2.vs_bytes || bytes != s_e2.vs_bytes) {
        vk_eng_bind_vs_constants(user, data, in_bytes);
        return;
    }
    if (vk_ds_on()) {
        s_ds.vsr++;
        s_ds.vsr_blocks += (u32)__builtin_popcount(blocks);
        if (tail) s_ds.vsr_tail++;
        if (s_e2.vs_kept && s_e2.vs_epoch == s_eb_epoch) {
            s_ds.vsr_kept++;
            if (!(blocks & s_e2.vs_mask) && !tail) s_ds.vsr_keep_ok++;
        }
    }
    rsx_vs_const_update(s_e2.ucpu, (const u8*)data, bytes, blocks, tail, s_e2.vs_mask, &s_e2.vs_kept);
    if (vk_vsd_check()) {
        s_vsck.updates++;
        if (memcmp(s_e2.ucpu, data, bytes) && s_vsck.update_diff++ < 16)
            VK_LOG("engine: VS constants check: the file after an update differs (blocks 0x%08X, tail %d)\n", blocks, tail);
    }
}
static void vk_eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.ps_bytes = 0; return; }
    const u32 cap = (u32)(s_g.ubo.size - s_g.ps_off);
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 4u)) { VK_LOG("engine: PS constants truncated\n"); s_e2.warned |= 4u; } }
    memcpy(s_e2.ucpu + s_g.ps_off, data, bytes);
    s_e2.ps_bytes = bytes;
}
static void vk_eng_bind_textures(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask)
{
    VK_FS_CAUSE(OTHER);
    (void)user;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.tex[u] = on ? textures[u] : 0;
        if (on && samplers) s_e2.samp[u] = samplers[u];
    }
    s_e2.tex_mask = mask;
}
static void vk_eng_bind_vertex_textures(void* user, const u32* textures,
                                        const rsx_be_sampler_desc* samplers, u32 mask)
{
    VK_FS_CAUSE(OTHER);
    (void)user; (void)textures; (void)samplers;
    if (mask && !(s_e2.warned & 8u)) { VK_LOG("engine: vertex textures not supported yet\n"); s_e2.warned |= 8u; }
}
static void vk_eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    s_e2.vp[0] = x; s_e2.vp[1] = y; s_e2.vp[2] = w; s_e2.vp[3] = h; s_e2.have_vp = 1;
}
static void vk_eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    s_e2.sc[0] = x; s_e2.sc[1] = y; s_e2.sc[2] = w; s_e2.sc[3] = h; s_e2.have_sc = 1;
}
static void vk_eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_e2.stencil_ref = ref; }

/* Vulkan wants the bounds inside [0, 1] without VK_EXT_depth_range_unrestricted;
 * a NaN clamps to the open end so a garbage register cannot reject a draw. */
static float vk_depth_bound(float v, float open)
{
    if (!(v == v)) return open;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static void vk_eng_set_depth_bounds(void* user, float min, float max)
{
    (void)user;
    s_e2.depth_bounds[0] = vk_depth_bound(min, 0.0f);
    s_e2.depth_bounds[1] = vk_depth_bound(max, 1.0f);
}

/* Polygon offset (from upstream PR #702). Guest units are steps of its depth
 * buffer, 2^-16 for Z16 and 2^-24 for Z24S8. A D24 target's unit is 2^-24; a
 * D32F unit is 2^(e-23) for a primitive whose largest depth has exponent e,
 * 2^-24 over [0.5, 1) where a perspective scene's depth sits. So Z24 units
 * carry over and a Z16 unit is 256 of them. */
static void vk_eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    s_e2.depth_bias[0] = depth_bits == 16u ? units * 256.0f : units;
    s_e2.depth_bias[1] = slope;
    static u32 n_seen;
    if ((slope != 0.0f || units != 0.0f) && n_seen < 4u) {
        n_seen++;
        VK_LOG("polygon offset: factor %g units %g (Z%u)\n", slope, units, depth_bits);
    }
}

static void vk_eng_set_blend_constants(void* user, const float rgba[4])
{
    (void)user;
    memcpy(s_e2.blend_const, rgba, sizeof s_e2.blend_const);
}

/* `ms`: the targets' multisampled twins (vk_ms_*); `dkey` then names the
 * twin's depth too. */
static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n, VkImageView dview,
                                        u32 dkey, u32 w, u32 h, int ms)
{
    u32 key[RSX_BE_MAX_COLOR_TARGETS + 1] = { 0 };
    for (u32 i = 0; i < n; i++) key[i] = rt[i] | (ms ? 0x80000000u : 0u);
    key[RSX_BE_MAX_COLOR_TARGETS] = dkey;
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (!memcmp(s_e2.fb[i].key, key, sizeof key)) return s_e2.fb[i].fb;
    if (s_e2.fb_count >= VK_ENG_FB_CACHE) vk_eng_drop_framebuffers();
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    for (u32 i = 0; i < n; i++) views[i] = ms ? s_eobj[rt[i]].ms.view : s_eobj[rt[i]].im.view;
    views[n] = dview;
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n + 1, .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    memcpy(s_e2.fb[s_e2.fb_count].key, key, sizeof key);
    s_e2.fb[s_e2.fb_count++].fb = fb;
    return fb;
}

/* Depth when the draw names no zeta: one scratch image, grown as needed and
 * cleared to the far plane when (re)created. Key 0xFFFFFFFF in the cache. */
static VkImageView vk_eng_scratch_depth(u32 w, u32 h)
{
    if (s_e2.scratch_depth.view && s_e2.scratch_w >= w && s_e2.scratch_h >= h)
        return s_e2.scratch_depth.view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_e2.scratch_depth);
    if (vk_create_image(&s_e2.scratch_depth, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        s_vk.depth_aspect) || vk_begin())
        return VK_NULL_HANDLE;
    vk_barrier_image(s_e2.scratch_depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_e2.scratch_depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_submit_and_wait()) return VK_NULL_HANDLE;
    s_e2.scratch_w = w; s_e2.scratch_h = h;
    return s_e2.scratch_depth.view;
}

static int vk_eng_ensure_indices(VkDeviceSize bytes)
{
    if (s_e2.indices.buf && s_e2.indices.size >= bytes) return 0;
    VkDeviceSize size = s_e2.indices.size ? s_e2.indices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_e2.indices);
    if (vk_create_host_buffer(&s_e2.indices, size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return -1;
    return s_e2.indices.coherent ? 0 : -1;
}

/* rsx_be_sampler_desc is the registers decoded the D3D12 way; the wrap codes
 * stay the guest's 1..8, which vk_gcm_wrap already translates. Looked up by
 * rsx_sampler_key_of, which keeps the LOD bias exact, so two units that
 * differ only in bias get samplers of their own; the bias is clamped to the
 * device's maxSamplerLodBias. */
static VkSampler vk_eng_sampler(const rsx_be_sampler_desc* d)
{
    const rsx_sampler_key key = rsx_sampler_key_of(d);
    for (u32 i = 0; i < s_esamp_count; i++) if (rsx_sampler_key_eq(s_esamp[i].key, key)) return s_esamp[i].s;
    if (s_esamp_count >= VK_ENG_SAMP_CACHE) {
        static int said;
        if (!said) { said = 1; VK_LOG("engine: sampler cache full (%u); further samplers use the default one\n",
                                      (unsigned)VK_ENG_SAMP_CACHE); }
        return s_vk.sampler;
    }
    float min_lod = d->min_lod, max_lod = d->mip_present ? d->max_lod : d->min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = d->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(d->wrap_s), .addressModeV = vk_gcm_wrap(d->wrap_t),
        .addressModeW = vk_gcm_wrap(d->wrap_r),
        .mipLodBias = rsx_sampler_bias_clamp(d->lod_bias, s_vk.max_lod_bias),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    VkSampler smp;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return s_vk.sampler;
    s_esamp[s_esamp_count].key = key;
    s_esamp[s_esamp_count++].s = smp;
    if (sci.mipLodBias != 0.0f) {
        static int said;
        if (!said) { said = 1; VK_LOG("engine: first sampler with LOD bias %g (device limit %g)\n",
                                      (double)sci.mipLodBias, (double)s_vk.max_lod_bias); }
    }
    return smp;
}

/* The view a bound engine handle samples through: an uploaded texture, a
 * colour target (bound directly when surface_view was not asked), or a view.
 * A unit gets a view of its own kind only -- a cube for a TextureCube unit, a
 * 2D one otherwise -- and NULL for anything else, which then samples the
 * dummy of the unit's kind. */
static VkImageView vk_eng_sample_view(u32 handle, int want_cube)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return VK_NULL_HANDLE;
    const vk_eng_obj* o = &s_eobj[handle];
    if (o->kind != VK_ENG_TEXTURE && o->kind != VK_ENG_COLOR && o->kind != VK_ENG_VIEW)
        return VK_NULL_HANDLE;
    return ((int)o->cube == want_cube) ? o->im.view : VK_NULL_HANDLE;
}

/* What a cube unit with nothing bound samples: a 1x1 cube, magenta on every
 * face like the 2D dummy, made on first use. */
static VkImageView vk_eng_dummy_cube_view(void)
{
    if (!vk_eng_get(s_e2.dummy_cube, VK_ENG_TEXTURE)) {
        static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
        s_e2.dummy_cube = vk_eng_texture_create(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 6,
                                                0xAAE4u, 0x85u);
        if (!s_e2.dummy_cube) return VK_NULL_HANDLE;
        for (u32 f = 0; f < 6; f++)
            vk_eng_texture_upload(NULL, s_e2.dummy_cube, f, 0, 1, 1, magenta, 4, 1);
    }
    return s_eobj[s_e2.dummy_cube].im.view;
}

/* ---------------------------------------------------------------------------
 * Draw batching (VK_DRAW_BATCH=1)
 *
 * Every vk_eng_draw used to submit its own command buffer and wait on a
 * fence, because the vertex, index and uniform buffers and the descriptor set
 * are single objects rewritten per draw. In God of War: Ascension's first level
 * that was 54,759 draws in 20 s at ~168 us each: the FIFO walker spent 46% of
 * its time blocked on the GPU, the RSX ring drained one draw at a time and the
 * SPU geometry jobs waited for ring space. Batched, a draw takes slices of
 * three ring buffers and a descriptor set from a pool, records into the open
 * command buffer, and only s_eb_pending grows. vk_eng_flush() submits, waits
 * once, and resets the rings and the pool; vk_begin, every object destroy, the
 * present and the engine's own submit point call it first, so all other work
 * keeps seeing everything before it complete. Between batched draws a full
 * memory barrier keeps render-to-texture ordering without tracking.
 * VK_DRAW_BATCH_MAX (default 512) caps the draws per submission.
 *
 * Two batches in flight (VK_FRAMES_IN_FLIGHT, default 2; 1 = wait at every
 * flush as above): each slot has its own command buffer, fence, descriptor
 * pool and half of every ring. A flush submits without waiting and makes the
 * other slot current, waiting only for that slot's previous batch. Object
 * destruction and the synchronous operations (vk_begin) wait for both
 * (vk_eng_idle), and the engine's present completes when the next present
 * starts, so the GPU renders a frame while the walker records the next.
 * -------------------------------------------------------------------------*/
#define VK_EB_VB_BYTES   (64u << 20)
#define VK_EB_IB_BYTES   (16u << 20)
#define VK_EB_UB_BYTES   (32u << 20)
#define VK_EB_SB_BYTES   (64u << 20)   /* texture upload staging */
#define VK_EB_MAX_SETS   1024u

static struct {
    int              on;            /* -1 undecided, 0 off, 1 on */
    int              async;         /* two slots in flight */
    VkCommandBuffer  cmd[2];
    VkFence          fence[2];
    VkDescriptorPool pools[2];
    int              busy[2];
    u32              max_draws;
    vk_buffer        vb, ib, ub, sb;
    VkDeviceSize     vb_head, ib_head, ub_head, sb_head, ub_align;
    VkDescriptorPool pool;
    u32              sets;
    unsigned long long draws, flushes, passes;
} s_eb = { .on = -1 };

/* A slot's share of a ring: all of it, or its half with two in flight. */
static VkDeviceSize vk_eb_room(VkDeviceSize cap) { return s_eb.async ? cap / 2 : cap; }
static VkDeviceSize vk_eb_base(VkDeviceSize cap) { return s_eb.async ? s_eb_slot * (cap / 2) : 0; }
static VkDeviceSize vk_eb_cap(VkDeviceSize cap)  { return vk_eb_base(cap) + vk_eb_room(cap); }

static int vk_eb_on(void)
{
    if (s_eb.on >= 0) return s_eb.on;
    const char* e = getenv("VK_DRAW_BATCH");
    s_eb.on = 0;
    if (!e || *e != '1' || !s_g.on) return 0;
    const char* m = getenv("VK_DRAW_BATCH_MAX");
    s_eb.max_draws = m && atoi(m) > 0 ? (u32)atoi(m) : 512u;
    if (s_eb.max_draws > VK_EB_MAX_SETS) s_eb.max_draws = VK_EB_MAX_SETS;
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_eb.ub_align = p.limits.minUniformBufferOffsetAlignment ? p.limits.minUniformBufferOffsetAlignment : 256;
    VkDescriptorPoolSize ps[4] = {
        { VK_G_UBO_TYPE, 2 * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES * VK_EB_MAX_SETS },
        { VK_G_SBO_TYPE, VK_EB_MAX_SETS },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_EB_MAX_SETS, .poolSizeCount = 4, .pPoolSizes = ps };
    if (vk_create_host_buffer(&s_eb.vb, VK_EB_VB_BYTES + (vk_dyn_on() ? VK_SET_FETCH_RANGE : 0u),
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !s_eb.vb.coherent ||
        vk_create_host_buffer(&s_eb.ib, VK_EB_IB_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !s_eb.ib.coherent ||
        vk_create_host_buffer(&s_eb.ub, VK_EB_UB_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_eb.ub.coherent ||
        vk_create_host_buffer(&s_eb.sb, VK_EB_SB_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !s_eb.sb.coherent ||
        pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_eb.pool) != VK_SUCCESS) {
        VK_LOG("draw batching: no host-coherent ring memory, staying off\n");
        return 0;
    }
    s_eb.cmd[0] = s_vk.cmd; s_eb.fence[0] = s_vk.fence; s_eb.pools[0] = s_eb.pool;
    s_eb_slot = 0;
    const char* fl = getenv("VK_FRAMES_IN_FLIGHT");
    if (!(fl && atoi(fl) == 1)) {
        VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = s_vk.pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = 1 };
        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        s_eb.async = pvkAllocateCommandBuffers(s_vk.device, &cai, &s_eb.cmd[1]) == VK_SUCCESS &&
                     pvkCreateFence(s_vk.device, &fci, NULL, &s_eb.fence[1]) == VK_SUCCESS &&
                     pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_eb.pools[1]) == VK_SUCCESS;
    }
    VK_LOG("draw batching: on (up to %u draws per submission, %d in flight)\n",
           s_eb.max_draws, s_eb.async ? 2 : 1);
    s_eb.on = 1;
    return 1;
}

/* The rings and the pool live until the engine shuts down; a later vk_eb_on
 * decides again. Also frees what a failed vk_eb_on had already created. */
static void vk_eb_release(void)
{
    vk_eng_idle();
    vk_destroy_buffer(&s_eb.vb);
    vk_destroy_buffer(&s_eb.ib);
    vk_destroy_buffer(&s_eb.ub);
    vk_destroy_buffer(&s_eb.sb);
    if (s_eb.cmd[0]) { s_vk.cmd = s_eb.cmd[0]; s_vk.fence = s_eb.fence[0]; s_eb.pool = s_eb.pools[0]; }
    if (s_eb.pool) pvkDestroyDescriptorPool(s_vk.device, s_eb.pool, NULL);
    if (s_eb.pools[1]) pvkDestroyDescriptorPool(s_vk.device, s_eb.pools[1], NULL);
    if (s_eb.fence[1]) pvkDestroyFence(s_vk.device, s_eb.fence[1], NULL);
    memset(&s_eb, 0, sizeof s_eb);
    s_eb_slot = 0;
    s_eb_epoch++;
    s_eb.on = -1;
}

static int vk_eb_active(void) { return s_eb.on == 1; }
static u32 vk_eb_max(void) { return s_eb.max_draws; }
static void vk_eb_recorded(void) { if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush(); }

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align);

/* A texture upload as one more batched operation: rows staged in the ring, the
 * copy recorded behind a full memory barrier (earlier draws of the batch may
 * still sample the old texels) and followed by one on the image (later draws
 * sample the new ones). Each used to allocate a host buffer and wait on its own
 * submission, ~3000 times in 20 s of God of War: Ascension's first level. */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes)
{
    if (!vk_eb_active()) return -2;
    const VkDeviceSize bytes = (VkDeviceSize)tight * rows;
    if (!bytes || bytes > vk_eb_room(VK_EB_SB_BYTES)) return -2;
    VkDeviceSize off = vk_eb_take(&s_eb.sb_head, vk_eb_cap(VK_EB_SB_BYTES), bytes, 16u);
    if (off == (VkDeviceSize)-1) {
        vk_eng_flush();
        off = vk_eb_take(&s_eb.sb_head, vk_eb_cap(VK_EB_SB_BYTES), bytes, 16u);
        if (off == (VkDeviceSize)-1) return -2;
    }
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)s_eb.sb.ptr + off + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    if (!s_eb_pending && vk_begin_batch()) return -1;
    vk_cmd_after_everything(s_vk.cmd);
    region->bufferOffset = off;
    pvkCmdCopyBufferToImage(s_vk.cmd, s_eb.sb.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, region);
    vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
    return 0;
}

/* A slot whose batch has completed: what it may have read goes. */
static void vk_eb_dead_free(u32 slot)
{
    for (u32 i = 0; i < s_eb_dead_n[slot]; i++)
        pvkDestroyImageView(s_vk.device, s_eb_dead_views[slot][i], NULL);
    s_eb_dead_n[slot] = 0;
    for (u32 i = 0; i < s_eb_dead_bn[slot]; i++) {
        vk_buffer* b = &s_eb_dead_bufs[slot][i];
        if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
        pvkDestroyBuffer(s_vk.device, b->buf, NULL);
        pvkFreeMemory(s_vk.device, b->mem, NULL);
        memset(b, 0, sizeof *b);
    }
    s_eb_dead_bn[slot] = 0;
}

/* The current slot's batch has completed: its views go, its pool and its
 * share of the rings start again. */
static void vk_eb_slot_reset(void)
{
    vk_eb_dead_free(s_eb_slot);
    s_eb.vb_head = vk_eb_base(VK_EB_VB_BYTES);
    s_eb.ib_head = vk_eb_base(VK_EB_IB_BYTES);
    s_eb.ub_head = vk_eb_base(VK_EB_UB_BYTES);
    s_eb.sb_head = vk_eb_base(VK_EB_SB_BYTES);
    if (s_eb.pool) pvkResetDescriptorPool(s_vk.device, s_eb.pool, 0);
    s_eb.sets = 0;
    s_eb_epoch++;
}

static void vk_eb_slot_wait(u32 slot)
{
    if (!s_eb.busy[slot]) return;
    vk_wait_fence(s_eb.fence[slot], s_vk_fs.cause);
    s_eb.busy[slot] = 0;
}

static void vk_eng_idle(void)
{
    if (s_eb_pending) vk_eng_flush();
    if (!s_eb.async) return;
    const u32 other = s_eb_slot ^ 1u;
    if (s_eb.busy[other]) {
        vk_eb_slot_wait(other);
        vk_eb_dead_free(other);
    }
}

static void vk_eng_flush(void)
{
    if (!s_eb_pending) return;
    s_eb_pending = 0;               /* first: the submit below must not re-enter */
    if (!s_eb.async) {
        vk_submit_and_wait();
    } else {
        vk_pass_close();
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                            .commandBufferCount = 1, .pCommandBuffers = &s_vk.cmd };
        if (pvkEndCommandBuffer(s_vk.cmd) != VK_SUCCESS ||
            pvkResetFences(s_vk.device, 1, &s_vk.fence) != VK_SUCCESS ||
            vk_queue_submit(&si, s_vk.fence) != VK_SUCCESS)
            VK_LOG("draw batching: submission failed\n");
        else
            s_eb.busy[s_eb_slot] = 1;
        s_eb_slot ^= 1u;
        s_vk.cmd = s_eb.cmd[s_eb_slot];
        s_vk.fence = s_eb.fence[s_eb_slot];
        s_eb.pool = s_eb.pools[s_eb_slot];
        vk_eb_slot_wait(s_eb_slot);
    }
    vk_eb_slot_reset();
    if ((++s_eb.flushes & 0x3FFFu) == 0)
        VK_LOG("draw batching: %llu draws in %llu render passes, %llu submissions\n",
               s_eb.draws, s_eb.passes, s_eb.flushes);
}

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align)
{
    const VkDeviceSize at = (*head + align - 1u) / align * align;
    if (at + bytes > cap) return (VkDeviceSize)-1;
    *head = at + bytes;
    return at;
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set,
                                                   VkBuffer ubo, VkDeviceSize vs_off, VkDeviceSize ps_off);

/* Fill the set the bound pipeline uses: the shared one (sixteen textures in
 * one binding), or for a pipeline with cube units the split one (one binding
 * per unit). Returns the set, or VK_NULL_HANDLE. */
static VkDescriptorSet vk_eng_write_descriptors(const vk_eng_pipe* P)
{
    const VkDescriptorSet set = P->cube_mask ? s_e2.split_set : s_g.set;
    return vk_eng_write_descriptors_to(P, set, s_g.ubo.buf, 0, s_g.ps_off);
}

/* What each texture unit of the bound state samples through `P`: the image
 * (`ii`) and the sampler (`si`). 0 when the pipeline's cube dummy is missing. */
static int vk_eng_units(const vk_eng_pipe* P, VkDescriptorImageInfo* ii, VkDescriptorImageInfo* si)
{
    const int split = P->cube_mask != 0;
    const VkImageView dummy_cube = split ? vk_eng_dummy_cube_view() : VK_NULL_HANDLE;
    if (split && !dummy_cube) return 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const int cube = (P->cube_mask >> u) & 1u;
        VkImageView v = ((s_e2.tex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.tex[u], cube)
                                                     : VK_NULL_HANDLE;
        /* A bound handle replaced by the dummy (magenta) because its kind is
         * not the unit's: say so, it looks like a texture bug otherwise. */
        if (!v && ((s_e2.tex_mask >> u) & 1u) && s_e2.tex[u] && s_e2.tex[u] < VK_ENG_MAX_OBJ) {
            static u32 logs;
            const vk_eng_obj* o = &s_eobj[s_e2.tex[u]];
            if (logs++ < 16)
                VK_LOG("unit %u: handle %u (kind %d, cube %d) on a %s unit: dummy sampled\n",
                       u, s_e2.tex[u], (int)o->kind, (int)o->cube, cube ? "cube" : "2D");
        }
        VkSampler smp = v ? vk_eng_sampler(&s_e2.samp[u]) : s_vk.sampler;
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         v ? v : (cube ? dummy_cube : s_vk.dummy.view),
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    return 1;
}

/* Write `set` for `P`: the units, the two constant buffers `bi`, and for a
 * shader-fetch pipeline its bytes `fbi`. */
static VkDescriptorSet vk_eng_write_set(const vk_eng_pipe* P, VkDescriptorSet set,
                                        const VkDescriptorImageInfo* ii, const VkDescriptorImageInfo* si,
                                        const VkDescriptorBufferInfo* bi, const VkDescriptorBufferInfo* fbi_in)
{
    const int split = P->cube_mask != 0;
    if (vk_ds_on()) {   /* how often a batch has already seen this draw's images, samplers and ranges */
        static u64 seen[2048]; static u32 nseen, epoch;
        if (epoch != s_eb_epoch) { epoch = s_eb_epoch; nseen = 0; }
        u64 h = 1469598103934665603ull;
        const u64 parts[4] = { (u64)split, bi[0].range, bi[1].range, (u64)(P->fetch != 0) };
        const u8* src[3] = { (const u8*)ii, (const u8*)si, (const u8*)parts };
        const size_t len[3] = { RSX_MAX_TEXTURES * sizeof *ii, RSX_MAX_TEXTURES * sizeof *si, sizeof parts };
        for (u32 k = 0; k < 3; k++) for (size_t i = 0; i < len[k]; i++) h = (h ^ src[k][i]) * 1099511628211ull;
        u32 i = 0;
        for (; i < nseen; i++) if (seen[i] == h) break;
        if (i < nseen) s_ds.set_rep++; else if (nseen < 2048) seen[nseen++] = h;
    }
    VkWriteDescriptorSet w[4 + RSX_MAX_TEXTURES];
    u32 n = 0;
    const VkDescriptorBufferInfo fbi = *fbi_in;
    if (P->fetch) {
        if (!fbi.buffer) return VK_NULL_HANDLE;
        w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
              .dstBinding = RSX_VFETCH_BINDING, .descriptorCount = 1,
              .descriptorType = VK_G_SBO_TYPE, .pBufferInfo = &fbi };
    }
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_G_UBO_TYPE, .pBufferInfo = &bi[0] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_G_UBO_TYPE, .pBufferInfo = &bi[1] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si };
    if (split) {
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[u] };
    } else {
        w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
              .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
              .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii };
    }
    pvkUpdateDescriptorSets(s_vk.device, n, w, 0, NULL);
    return set;
}

/* The bound state written whole into `set`, each buffer at its own offset
 * (bind-time offsets, where the layout has them, are then zero). */
static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set,
                                                   VkBuffer ubo, VkDeviceSize vs_off, VkDeviceSize ps_off)
{
    if (!set) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    if (!vk_eng_units(P, ii, si)) return VK_NULL_HANDLE;
    const VkDescriptorBufferInfo bi[2] = {
        { ubo, vs_off, s_e2.vs_bytes ? s_e2.vs_bytes : 16u },
        { ubo, ps_off, s_e2.ps_bytes ? s_e2.ps_bytes : 16u },
    };
    const VkDescriptorBufferInfo fbi = { s_e2.fbuf, s_e2.foff, s_e2.flen };
    return vk_eng_write_set(P, set, ii, si, bi, &fbi);
}

/* VK_SET_CACHE: the batch's sets by what they hold. They live in the batch's
 * pool, so the table empties whenever the rings restart (s_eb_epoch). */
static rsx_set_cache s_setc;
static u32 s_setc_epoch;

/* Geometry the engine tagged (geometry_tag): a cached vertex fetch drawn
 * every frame from device-local buffers, uploaded once per tag through a
 * staging copy instead of into the draw rings each time. VK_GEO_RESIDENT=0
 * turns it off. */
#define VK_GEO_SLOTS 4u
typedef struct { u64 tag; u32 last; vk_buffer vb, ib; VkDeviceSize vbytes, ibytes; } vk_geo;
static vk_geo s_geo[VK_GEO_SLOTS];
static u64 s_geo_tag;           /* the tag of the coming draw */
static int s_geo_hit = -1;      /* its slot, when already resident */
static u32 s_geo_clock;
/* Batched uploads stage through one buffer per batch slot: the slot being
 * recorded has completed its previous batch, so its staging is free. */
static vk_buffer s_geo_stage[2];

static int vk_eng_geometry_tag(void* user, u64 tag)
{
    (void)user;
    static int on = -1;
    if (on < 0) { const char* e = getenv("VK_GEO_RESIDENT"); on = !e || *e != '0'; }
    s_geo_tag = on ? tag : 0;
    s_geo_hit = -1;
    if (!s_geo_tag) return 0;
    for (u32 i = 0; i < VK_GEO_SLOTS; i++)
        if (s_geo[i].tag == s_geo_tag) {
            s_geo[i].last = ++s_geo_clock;
            s_geo_hit = (int)i;
            return 1;
        }
    return 0;
}

static void vk_geo_free(u32 i)
{
    vk_destroy_buffer(&s_geo[i].vb);
    vk_destroy_buffer(&s_geo[i].ib);
    memset(&s_geo[i], 0, sizeof s_geo[i]);
}

static void vk_geo_release(void)
{
    for (u32 i = 0; i < VK_GEO_SLOTS; i++) vk_geo_free(i);
    vk_destroy_buffer(&s_geo_stage[0]);
    vk_destroy_buffer(&s_geo_stage[1]);
    s_geo_tag = 0;
    s_geo_hit = -1;
}

/* After the open batch completes; at once (after a wait) when none is open. */
static void vk_geo_retire(vk_buffer* b)
{
    if (!b->buf) return;
    if (s_eb_pending && s_eb_dead_bn[s_eb_slot] < VK_EB_DEAD_BUFS) {
        s_eb_dead_bufs[s_eb_slot][s_eb_dead_bn[s_eb_slot]++] = *b;
        memset(b, 0, sizeof *b);
    } else {
        vk_destroy_buffer(b);
    }
}

/* The slot now holding `tag`'s bytes, or -1 (the draw then goes through the
 * rings). With batching on, the copy is one more command of the open batch,
 * after a full barrier (batches before it may still draw from the slot it
 * reuses), staged through the batch slot's own buffer: nothing waits, nothing
 * is allocated once the buffers are big enough. Without, one synchronous copy
 * through a buffer of its own. */
static int vk_geo_upload(u64 tag, const void* v, VkDeviceSize vbytes, const u32* idx, VkDeviceSize ibytes)
{
    if (!v || !vbytes || (ibytes && !idx)) return -1;
    u32 slot = 0;
    for (u32 i = 0; i < VK_GEO_SLOTS; i++) {
        if (!s_geo[i].tag) { slot = i; break; }
        if (s_geo[i].last < s_geo[slot].last) slot = i;
    }
    const int batch = vk_eb_active();
    if (batch && !s_eb_pending && vk_begin_batch()) return -1;
    if (batch) s_eb_pending++;          /* the copy: retirements below wait for it */
    vk_geo* g = &s_geo[slot];
    g->tag = 0;
    if (g->vb.size < vbytes) vk_geo_retire(&g->vb);
    if (g->ib.size < ibytes) vk_geo_retire(&g->ib);
    vk_buffer tmp = { 0 };
    vk_buffer* stp = batch ? &s_geo_stage[s_eb_slot] : &tmp;
    if (stp->size < vbytes + ibytes) vk_geo_retire(stp);
    const VkDeviceSize want = batch ? vbytes + ibytes + (vbytes + ibytes) / 4u : vbytes + ibytes;
    int ok = (stp->buf || (vk_create_host_buffer(stp, want, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) == 0 &&
                           stp->coherent)) &&
             (g->vb.buf || vk_create_device_buffer(&g->vb, vbytes + vbytes / 4u,
                                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0) &&
             (!ibytes || g->ib.buf ||
              vk_create_device_buffer(&g->ib, ibytes + ibytes / 4u,
                                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT) == 0) &&
             (batch || vk_begin() == 0);
    vk_buffer st = *stp;
    if (ok) {
        memcpy(st.ptr, v, (size_t)vbytes);
        if (ibytes) memcpy((u8*)st.ptr + vbytes, idx, (size_t)ibytes);
        if (batch) vk_cmd_after_everything(s_vk.cmd);
        VkBufferCopy c = { 0, 0, vbytes };
        pvkCmdCopyBuffer(s_vk.cmd, st.buf, g->vb.buf, 1, &c);
        if (ibytes) {
            c = (VkBufferCopy){ vbytes, 0, ibytes };
            pvkCmdCopyBuffer(s_vk.cmd, st.buf, g->ib.buf, 1, &c);
        }
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                              0, 1, &mb, 0, NULL, 0, NULL);
        if (!batch) ok = vk_submit_and_wait() == 0;
    }
    if (!batch) vk_destroy_buffer(&tmp);
    if (!ok) { vk_geo_retire(&g->vb); vk_geo_retire(&g->ib); return -1; }
    g->tag = tag;
    g->last = ++s_geo_clock;
    g->vbytes = vbytes;
    g->ibytes = ibytes;
    return (int)slot;
}

/* ---------------------------------------------------------------------------
 * Antialiased surfaces, multisampled
 *
 * SURFACE_FORMAT antialias 3 (DIAGONAL_CENTERED_2) and 4/5 (SQUARE_*_4) keep
 * 2x1 or 2x2 samples per pixel; the engine holds such a surface as one image
 * at that sample grid, which is what guest memory and every reader see. RSX
 * rasterizes it multisampled: coverage per sample, the program run for each
 * sample at its own position, derivatives across pixels. Drawn as a plain
 * image at the grid, small additive sprites come out fuller and brighter
 * (WipEout HD's menu particles; RPCS3 with MSAA off does the same).
 *
 * So, as RPCS3 does (VKResolveHelper.cpp, MSAA/Color*ResolvePass.glsl), each
 * such target gets a twin at pixel resolution with sx*sy samples, drawn with
 * sample shading at rate 1, the guest's sample mask and alpha to coverage,
 * and Vulkan's standard sample positions. Sample i of a pixel is grid texel
 * (x*sx + i%sx, y*sy + i/sx), both ways. Whichever image was written last is
 * copied into the other by a fullscreen pass the first time the other is
 * needed: into the grid before anything reads it (a texture unit, readback,
 * copy, snapshot, present, a partial write), into the twin before the next
 * multisampled draw. Clears clear both. Depth goes the same way; stencil is
 * not carried across (RPCS3 needs shader stencil export for it).
 *
 * The passes record into the open batch, so this needs draw batching; it
 * also needs sampleRateShading and a sampleable depth format.
 * PS3RECOMP_VK_MSAA=0 keeps drawing at the sample grid.
 *
 * Forced samples (set_forced_samples, the engine's RSX_ENGINE_FORCE_MSAA):
 * a set the guest declared single-sampled gets twins of 2, 4 or 8 samples
 * at the targets' own size (ms_sx = ms_sy = 1, ms_n the count), at the same
 * positions as a 2x1 or 2x2 grid's twin, and for 8 the standard 8-sample
 * ones: Vulkan's standard positions (with standardSampleLocations; no
 * sample-locations extension is used). 8 needs the colour formats and the
 * depth format to take 8 samples with the twins' usage (vk_ms_8x_ok).
 * "The grid" is then the target as declared: into it a twin is resolved, the
 * average of a pixel's samples (depth: sample 0), and from it a twin is
 * filled with the pixel in every sample -- or, made while the depth target
 * holds nothing but its last clear, cleared to that (stencil included). A
 * draw at one sample into such a target leaves the target newer than its
 * twin. The count changes only between frames (forced_samples_switch): the
 * twins of another count are resolved into their targets and dropped after
 * the GPU is idle; the next forced draw makes new ones.
 * -------------------------------------------------------------------------*/
enum { VK_MS_CRES = 0, VK_MS_CUNRES, VK_MS_DRES, VK_MS_DUNRES, VK_MS_OPS };
/* Conversion families (vk_ms_ci): 2x1 grid, 2x2 grid, forced 2, 4 and 8 samples. */
enum { VK_MS_CI_2X1 = 0, VK_MS_CI_2X2, VK_MS_CI_FORCED2, VK_MS_CI_FORCED4, VK_MS_CI_FORCED8, VK_MS_CIS };

static struct {
    int on;                               /* -1 undecided */
    u32 sx, sy, aa_ctl;                   /* the next draw's (set_sample_grid) */
    u32 force;                            /* the next draw's (set_forced_samples): 0, 1, 2, 4 or 8 */
    int forced_twins;                     /* a forced twin was made */
    u32 mode;                             /* the forced count since the last switch (forced_samples_switch) */
    /* After a switch with async pipelines: draws wait for their pipeline instead of being
     * skipped, until a frame builds none (vk_ms_sync_hold_frame). */
    int sync_hold;
    long builds_seen;                     /* s_vk_pipe_builds at the last present */
    u32 hold_frames;
    u32 twins_cleared, twins_filled;      /* forced depth twins made from a clear / filled (stencil lost) */
    VkDescriptorSetLayout set_layout;     /* one sampled image at binding t0 */
    VkPipelineLayout layout;
    VkShaderModule vs, fs[VK_MS_CIS][VK_MS_OPS];  /* [family][op] */
    VkRenderPass crp[VK_ENG_RT_FORMATS][4], drp[4];   /* one attachment, 1/2/4/8 samples */
    VkPipeline pipe[VK_ENG_RT_FORMATS + 1][VK_MS_CIS][VK_MS_OPS]; /* [format, or depth last] */
    vk_image scratch[3];                  /* depth for a draw with no zeta, 2x / 4x / 8x */
    u32 scratch_w[3], scratch_h[3];
} s_ms = { .on = -1 };

static int vk_ms_on(void)
{
    if (s_ms.on >= 0) return s_ms.on;
    if (!s_vk.device) return 0;
    const char* e = getenv("PS3RECOMP_VK_MSAA");
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
    s_ms.on = !(e && *e == '0') && s_vk.sample_shading_ok && vk_eb_on() &&
              rsx_hlsl_to_spirv_available() && (s_vk.ms_counts & VK_SAMPLE_COUNT_2_BIT) &&
              (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    VK_LOG("antialiased surfaces: %s\n", s_ms.on ? "multisampled" : "drawn at the sample grid");
    return s_ms.on;
}

/* 1 for 2 samples, 2 for 4, 0 when the device cannot. */
static u32 vk_ms_si(u32 sx, u32 sy)
{
    const u32 n = sx * sy;
    if (n == 2 && (s_vk.ms_counts & VK_SAMPLE_COUNT_2_BIT)) return 1;
    if (n == 4 && (s_vk.ms_counts & VK_SAMPLE_COUNT_4_BIT)) return 2;
    return 0;
}

/* 1 when the twins' colour formats (RGBA8, RGBA16F) and the depth format take 8 samples with
 * the twins' usage and flags, asked once. */
static int vk_ms_8x_ok(void)
{
    static int ok = -1;
    if (ok >= 0) return ok;
    ok = 0;
    if (!s_vk.device || !(s_vk.ms_counts & VK_SAMPLE_COUNT_8_BIT)) return ok;
    const VkFormat f[3] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, s_vk.depth_format };
    for (u32 i = 0; i < 3; i++) {
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            (i == 2 ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        VkImageFormatProperties fp;
        if (pvkGetPhysicalDeviceImageFormatProperties(s_vk.phys, f[i], VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                usage, vk_srgb_twin(f[i]) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, &fp) != VK_SUCCESS ||
            !(fp.sampleCounts & VK_SAMPLE_COUNT_8_BIT)) {
            VK_LOG("antialiased surfaces: format %d takes no 8 samples\n", (int)f[i]);
            return ok;
        }
    }
    return ok = 1;
}

/* The sample index of a forced count (2, 4, 8 -> 1, 2, 3), 0 when the device cannot. */
static u32 vk_ms_forced_si(u32 n)
{
    return n == 2u ? vk_ms_si(2u, 1u) : n == 4u ? vk_ms_si(2u, 2u) : (n == 8u && vk_ms_8x_ok()) ? 3u : 0u;
}

static int  vk_ms_multisample_targets(void* user) { (void)user; return vk_ms_on(); }
static void vk_ms_set_sample_grid(void* user, u32 sx, u32 sy, u32 aa_control)
{
    (void)user;
    s_ms.sx = sx ? sx : 1u; s_ms.sy = sy ? sy : 1u; s_ms.aa_ctl = aa_control;
}
static void vk_ms_set_forced_samples(void* user, u32 samples)
{
    (void)user;
    s_ms.force = samples;
}

/* rsx_draw_backend.forced_samples_ok */
static int vk_ms_forced_ok(void* user, u32 samples)
{
    (void)user;
    return vk_ms_on() && vk_ms_forced_si(samples) != 0u;
}

/* The conversion family of target `o`'s twin. */
static u32 vk_ms_ci(const vk_eng_obj* o)
{
    if (o->ms_sx * o->ms_sy == 1u)
        return o->ms_n == 8u ? VK_MS_CI_FORCED8 : o->ms_n == 4u ? VK_MS_CI_FORCED4 : VK_MS_CI_FORCED2;
    return vk_ms_si(o->ms_sx, o->ms_sy) - 1u;
}

/* The conversion programs. Samples per pixel come in as SX x SY. */
static const char* const s_ms_hlsl[VK_MS_OPS] = {
    /* CRES: twin -> grid */
    "Texture2DMS<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    int2 g = int2(pos.xy);\n"
    "    return src.Load(int2(g.x / SX, g.y / SY), (g.x % SX) + (g.y % SY) * SX);\n"
    "}\n",
    /* CUNRES: grid -> twin, one invocation per sample */
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return src.Load(int3(p.x * SX + int(s % SX), p.y * SY + int(s / SX), 0));\n"
    "}\n",
    /* DRES */
    "Texture2DMS<float> src : register(t0);\n"
    "float main(float4 pos : SV_Position) : SV_Depth {\n"
    "    int2 g = int2(pos.xy);\n"
    "    return src.Load(int2(g.x / SX, g.y / SY), (g.x % SX) + (g.y % SY) * SX);\n"
    "}\n",
    /* DUNRES */
    "Texture2D<float> src : register(t0);\n"
    "float main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Depth {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return src.Load(int3(p.x * SX + int(s % SX), p.y * SY + int(s / SX), 0));\n"
    "}\n",
};

/* The same four for forced samples: the twin at the target's own size. */
static const char* const s_ms_forced_hlsl[VK_MS_OPS] = {
    /* CRES: twin -> target, the samples' average */
    "Texture2DMS<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return (src.Load(p, 0) + src.Load(p, 1)) * 0.5;\n"
    "}\n",
    /* CUNRES: target -> twin, the pixel in every sample */
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    return src.Load(int3(int2(pos.xy), 0));\n"
    "}\n",
    /* DRES: sample 0 */
    "Texture2DMS<float> src : register(t0);\n"
    "float main(float4 pos : SV_Position) : SV_Depth {\n"
    "    return src.Load(int2(pos.xy), 0);\n"
    "}\n",
    /* DUNRES */
    "Texture2D<float> src : register(t0);\n"
    "float main(float4 pos : SV_Position) : SV_Depth {\n"
    "    return src.Load(int3(int2(pos.xy), 0));\n"
    "}\n",
};

/* Forced 4 samples: CRES the average of the four; the other three as for 2 (sample 0, the
 * pixel into every sample). */
static const char* const s_ms_forced4_cres =
    "Texture2DMS<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return (src.Load(p, 0) + src.Load(p, 1) + src.Load(p, 2) + src.Load(p, 3)) * 0.25;\n"
    "}\n";

/* Forced 8 samples: CRES the mean of the eight. */
static const char* const s_ms_forced8_cres =
    "Texture2DMS<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    int2 p = int2(pos.xy);\n"
    "    return (src.Load(p, 0) + src.Load(p, 1) + src.Load(p, 2) + src.Load(p, 3) +\n"
    "            src.Load(p, 4) + src.Load(p, 5) + src.Load(p, 6) + src.Load(p, 7)) * 0.125;\n"
    "}\n";

static int vk_ms_layout(void)
{
    if (s_ms.layout) return 0;
    VkDescriptorSetLayoutBinding b = { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                       VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 1, .pBindings = &b };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_ms.set_layout) != VK_SUCCESS) return -1;
    VkPipelineLayoutCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_ms.set_layout };
    if (pvkCreatePipelineLayout(s_vk.device, &pci, NULL, &s_ms.layout) != VK_SUCCESS) return -1;
    return 0;
}

/* The layout and vertex shader every fullscreen pass shares. */
static int vk_fullscreen_prepare(void)
{
    if (vk_ms_layout()) return -1;
    if (!s_ms.vs && vk_eng_translate(
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "    return float4(float((id << 1) & 2u) * 2.0 - 1.0, float(id & 2u) * 2.0 - 1.0, 0.0, 1.0);\n"
            "}\n", RSX_SHADER_STAGE_VERTEX, &s_ms.vs, NULL))
        return -1;
    return 0;
}

/* A pipeline drawing one fullscreen triangle (s_ms.vs) with fragment shader
 * `fs`, reading one sampled image through s_ms.layout: the passes that
 * convert one image into another (vk_ms_*, vk_eng_depth_as_color). */
static int vk_fullscreen_pipe(VkRenderPass rp, VkShaderModule fs, VkSampleCountFlagBits samples,
                              int sample_shading, int depth, VkPipeline* out)
{
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_ms.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = samples, .sampleShadingEnable = sample_shading ? VK_TRUE : VK_FALSE,
        .minSampleShading = 1.0f };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = depth ? VK_TRUE : VK_FALSE, .depthWriteEnable = depth ? VK_TRUE : VK_FALSE,
        .depthCompareOp = VK_COMPARE_OP_ALWAYS, .maxDepthBounds = 1.0f };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xFu };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = depth ? 0u : 1u, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = s_ms.layout, .renderPass = rp, .subpass = 0 };
    return pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

/* The pipeline of conversion `op` for colour format index `fi` (-1: depth)
 * and family ci (VK_MS_CI_*: a 2x1 grid, a 2x2 grid, forced 2, 4 or 8 samples). */
static VkPipeline vk_ms_pipe(int fi, u32 ci, u32 op, VkRenderPass* rp_out)
{
    if (ci >= VK_MS_CIS) return VK_NULL_HANDLE;
    const int depth = fi < 0;
    const int forced = ci >= VK_MS_CI_FORCED2;
    const int to_twin = (op == VK_MS_CUNRES || op == VK_MS_DUNRES);
    const u32 si = !to_twin ? 0u : ci == VK_MS_CI_FORCED8 ? 3u
                 : (ci == VK_MS_CI_2X2 || ci == VK_MS_CI_FORCED4) ? 2u : 1u;
    VkRenderPass* rp = depth ? &s_ms.drp[si] : &s_ms.crp[fi][si];
    if (!*rp) {
        VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
        if (!depth) for (u32 f = 0; f < 2; f++) {
            const VkFormat c = f ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
            if (vk_eng_rt_index(c) == fi) cf = c;
        }
        *rp = vk_rp_make(cf, depth ? 0u : 1u, depth, vk_ms_sc(si));
        if (!*rp) return VK_NULL_HANDLE;
    }
    *rp_out = *rp;
    VkPipeline* out = &s_ms.pipe[depth ? VK_ENG_RT_FORMATS : fi][ci][op];
    if (*out) return *out;
    if (vk_fullscreen_prepare()) return VK_NULL_HANDLE;
    if (!s_ms.fs[ci][op]) {
        char src[1024];
        if (forced) snprintf(src, sizeof src, "%s", op != VK_MS_CRES ? s_ms_forced_hlsl[op]
                                                    : ci == VK_MS_CI_FORCED8 ? s_ms_forced8_cres
                                                    : ci == VK_MS_CI_FORCED4 ? s_ms_forced4_cres
                                                    : s_ms_forced_hlsl[op]);
        else snprintf(src, sizeof src, "#define SX %u\n#define SY %u\n%s", 2u, ci ? 2u : 1u, s_ms_hlsl[op]);
        if (vk_eng_translate(src, RSX_SHADER_STAGE_FRAGMENT, &s_ms.fs[ci][op], NULL)) return VK_NULL_HANDLE;
    }
    /* Into a forced twin every sample takes the pixel: no per-sample shading. */
    if (vk_fullscreen_pipe(*rp, s_ms.fs[ci][op], vk_ms_sc(si), to_twin && !forced, depth, out)) {
        VK_LOG("antialiased surfaces: conversion pipeline %u failed\n", op);
        *out = VK_NULL_HANDLE;
    }
    return *out;
}

/* One conversion, recorded into the open batch: a fullscreen pass of `op`
 * into `dst` (w x h, through the framebuffer cached in *fb) reading `src`. */
static int vk_fullscreen_run(VkPipeline pipe, VkRenderPass rp, VkFramebuffer* fb, VkImageView dst,
                             VkImageView src, u32 w, u32 h);
static int vk_ms_run(int fi, u32 ci, u32 op, VkFramebuffer* fb, VkImageView dst, VkImageView src,
                     u32 w, u32 h)
{
    VkRenderPass rp = VK_NULL_HANDLE;
    const VkPipeline pipe = vk_ms_pipe(fi, ci, op, &rp);
    if (!pipe) return -1;
    return vk_fullscreen_run(pipe, rp, fb, dst, src, w, h);
}

/* One fullscreen pass recorded into the open batch, ordered after and
 * before everything else in it: `pipe` into `dst` (w x h, through the
 * framebuffer cached in *fb) reading `src`. */
static int vk_fullscreen_run(VkPipeline pipe, VkRenderPass rp, VkFramebuffer* fb, VkImageView dst,
                             VkImageView src, u32 w, u32 h)
{
    if (!*fb) {
        VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                        .renderPass = rp, .attachmentCount = 1, .pAttachments = &dst,
                                        .width = w, .height = h, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, fb) != VK_SUCCESS) { *fb = VK_NULL_HANDLE; return -1; }
    }
    if (s_eb.sets >= VK_EB_MAX_SETS) vk_eng_flush();
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_eb.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_ms.set_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) {
        if (!s_eb_pending) return -1;
        vk_eng_flush();
        if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) return -1;
    }
    s_eb.sets++;
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, src, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &wr, 0, NULL);
    if (!s_eb_pending && vk_begin_batch()) return -1;
    vk_cmd_after_everything(s_vk.cmd);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = rp, .framebuffer = *fb, .renderArea = { { 0, 0 }, { w, h } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vk_cs_forget();
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_ms.layout, 0, 1, &set, 0, NULL);
    pvkCmdDraw(s_vk.cmd, 3, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_cmd_after_everything(s_vk.cmd);
    vk_eb_recorded();
    return 0;
}

/* The twin of a target and what goes with it; the target itself stays. */
static void vk_ms_drop(vk_eng_obj* o)
{
    if (!o->ms.img) return;
    vk_eng_drop_framebuffers();             /* the engine's framebuffers name the twin */
    vk_eng_idle();
    if (o->ms_fb_res)   pvkDestroyFramebuffer(s_vk.device, o->ms_fb_res, NULL);
    if (o->ms_fb_unres) pvkDestroyFramebuffer(s_vk.device, o->ms_fb_unres, NULL);
    if (o->ms_zview)    pvkDestroyImageView(s_vk.device, o->ms_zview, NULL);
    vk_destroy_image(&o->ms);
    o->ms_fb_res = o->ms_fb_unres = VK_NULL_HANDLE;
    o->ms_zview = VK_NULL_HANDLE;
    o->ms_sx = o->ms_sy = 0;
    o->ms_n = 0;
    o->ms_state = VK_MS_GRID;
}

static VkImageView vk_ms_depth_view(VkImage img)
{
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
                                  .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
                                  .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
    VkImageView v = VK_NULL_HANDLE;
    if (pvkCreateImageView(s_vk.device, &vci, NULL, &v) != VK_SUCCESS) v = VK_NULL_HANDLE;
    return v;
}

/* Give COLOR or DEPTH target `o` (sized at its sample grid) a twin of
 * sx x sy samples (n = sx * sy); on creation the grid holds the contents.
 * sx = sy = 1: a forced twin of n (2, 4 or 8) samples at the target's own size;
 * a forced twin of another count is resolved into the target first. */
static int vk_ms_twin(vk_eng_obj* o, u32 sx, u32 sy, u32 n)
{
    const int forced = sx * sy == 1u;
    if (o->ms.img && o->ms_sx == sx && o->ms_sy == sy && (!forced || o->ms_n == n)) return 0;
    const u32 si = forced ? vk_ms_forced_si(n) : vk_ms_si(sx, sy);
    if (!si || o->w % sx || o->h % sy) return -1;
    if (o->ms.img && o->ms_sx * o->ms_sy == 1u) { vk_ms_to_grid(o); vk_eng_idle(); }   /* a forced twin's picture kept */
    vk_ms_drop(o);
    const int depth = o->kind == VK_ENG_DEPTH;
    const VkImageAspectFlags aspect = depth ? s_vk.depth_aspect : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (vk_create_image_samples(&o->ms, o->fmt, o->w / sx, o->h / sy, 1,
                                vk_ms_sc(si), usage, aspect)) {
        vk_destroy_image(&o->ms);
        return -1;
    }
    if (depth) {
        o->ms_zview = vk_ms_depth_view(o->ms.img);
        if (!o->zview) o->zview = vk_ms_depth_view(o->im.img);
        if (!o->ms_zview || !o->zview) { vk_ms_drop(o); return -1; }
    }
    if (!s_eb_pending && vk_begin_batch()) { vk_ms_drop(o); return -1; }
    vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(o->ms.img, aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    o->ms_sx = (u8)sx; o->ms_sy = (u8)sy; o->ms_n = (u8)(forced ? n : sx * sy);
    o->ms_state = VK_MS_GRID;
    if (forced && depth) {
        /* The fill (DUNRES) carries depth only. A depth target that holds nothing but its last
         * clear of both aspects gets the twin cleared to the same values: then the stencil too
         * is what the target has, and both are current. */
        if (o->zclean) {
            const VkClearDepthStencilValue v = { o->zclear_d, o->zclear_s };
            const VkImageSubresourceRange r = { aspect, 0, 1, 0, 1 };
            pvkCmdClearDepthStencilImage(s_vk.cmd, o->ms.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
            o->ms_state = VK_MS_SYNC;
            s_ms.twins_cleared++;
        } else {
            s_ms.twins_filled++;
        }
    }
    vk_eb_recorded();
    return 0;
}

/* Make the grid current: before anything but a multisampled draw reads it. */
static void vk_ms_to_grid(vk_eng_obj* o)
{
    if (!o || !o->ms.img || o->ms_state != VK_MS_TWIN) return;
    const u32 ci = vk_ms_ci(o);
    const int rc = (o->kind == VK_ENG_DEPTH)
        ? vk_ms_run(-1, ci, VK_MS_DRES, &o->ms_fb_res, o->im.view, o->ms_zview, o->w, o->h)
        : vk_ms_run(vk_eng_rt_index(o->fmt), ci, VK_MS_CRES, &o->ms_fb_res, o->im.view, o->ms.view, o->w, o->h);
    if (!rc) o->ms_state = VK_MS_SYNC;
    o->zclean = 0;
}

/* Make the twin current: before a multisampled draw into it. */
static void vk_ms_to_twin(vk_eng_obj* o)
{
    if (!o || !o->ms.img || o->ms_state != VK_MS_GRID) return;
    const u32 ci = vk_ms_ci(o);
    const u32 pw = o->w / o->ms_sx, ph = o->h / o->ms_sy;
    const int rc = (o->kind == VK_ENG_DEPTH)
        ? vk_ms_run(-1, ci, VK_MS_DUNRES, &o->ms_fb_unres, o->ms.view, o->zview, pw, ph)
        : vk_ms_run(vk_eng_rt_index(o->fmt), ci, VK_MS_CUNRES, &o->ms_fb_unres, o->ms.view, o->im.view, pw, ph);
    if (!rc) o->ms_state = VK_MS_SYNC;
}

/* An engine handle about to be read as a texture or copied: the target it
 * shows (a crossbar or sRGB view shows its COLOR target) gets its grid
 * current. */
static void vk_ms_read(u32 handle)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return;
    vk_eng_obj* o = &s_eobj[handle];
    if (o->kind == VK_ENG_VIEW && o->surface && o->surface < VK_ENG_MAX_OBJ) o = &s_eobj[o->surface];
    if (o->kind == VK_ENG_COLOR || o->kind == VK_ENG_DEPTH) vk_ms_to_grid(o);
}

/* rsx_draw_backend.forced_samples_switch: from the next draw on the forced count is `samples`
 * (0, 2, 4). Called between frames. Each forced twin of another count is resolved into its
 * target, so whatever reads the target later finds the last picture, then dropped: vk_ms_drop
 * flushes the batch and waits for every batch in flight and the present's copy before it
 * destroys anything. With async pipelines, draws wait for their pipeline until a frame builds
 * none, instead of being skipped (the new count's variants are all new). */
static void vk_ms_forced_switch(void* user, u32 samples)
{
    (void)user;
    s_ms.mode = samples;
    u32 dropped = 0;
    for (int pass = 0; pass < 2 && s_ms.forced_twins; pass++) {
        /* All resolves recorded first; then one wait, so nothing in flight names a twin, its
         * views or the engine's framebuffers when they go. */
        if (pass) vk_eng_idle();
        for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) {
            vk_eng_obj* o = &s_eobj[i];
            if ((o->kind != VK_ENG_COLOR && o->kind != VK_ENG_DEPTH) || !o->ms.img ||
                o->ms_sx * o->ms_sy != 1u || o->ms_n == samples)
                continue;
            if (!pass) vk_ms_to_grid(o);
            else { vk_ms_drop(o); dropped++; }
        }
    }
    if (!samples) s_ms.forced_twins = 0;
    if (vk_ap_on()) {
        s_ms.sync_hold = 1;
        s_ms.hold_frames = 0;
        s_ms.builds_seen = __atomic_load_n(&s_vk_pipe_builds, __ATOMIC_SEQ_CST);
    }
    VK_LOG("engine: forced samples now %u: %u twins of another count resolved and dropped (forced depth twins"
           " made so far: %u from a clear, %u filled)%s%s\n", samples, dropped, s_ms.twins_cleared, s_ms.twins_filled,
           samples == 4u ? (s_vk.std_sample_loc ? "; 4 samples at the standard positions"
                                                : "; 4 samples (the device reports no standard positions)")
           : samples == 8u ? (s_vk.std_sample_loc ? "; 8 samples at the standard positions"
                                                  : "; 8 samples (the device reports no standard positions)") : "",
           s_ms.sync_hold ? "; async pipelines: draws wait for theirs until a frame builds none" : "");
    if (s_ms.sync_hold) VK_LOG("engine: async pipelines: %llu draws skipped before the switch\n", s_ap.skipped);
}

/* At each present: a sync hold ends after a frame that built no pipeline. */
static void vk_ms_sync_hold_frame(void)
{
    if (!s_ms.sync_hold) return;
    const long b = __atomic_load_n(&s_vk_pipe_builds, __ATOMIC_SEQ_CST);
    s_ms.hold_frames++;
    if (b != s_ms.builds_seen) { s_ms.builds_seen = b; return; }
    s_ms.sync_hold = 0;
    VK_LOG("engine: forced samples switched: async pipelines skip draws again (%u frames waited for"
           " theirs, %llu draws skipped so far; depth twins so far %u from a clear, %u filled)\n",
           s_ms.hold_frames, s_ap.skipped, s_ms.twins_cleared, s_ms.twins_filled);
}

/* Depth for a multisampled draw that names no zeta, cleared to the far plane. */
static VkImageView vk_ms_scratch_depth(u32 si, u32 w, u32 h)
{
    const u32 k = si - 1u;
    if (s_ms.scratch[k].view && s_ms.scratch_w[k] >= w && s_ms.scratch_h[k] >= h) return s_ms.scratch[k].view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_ms.scratch[k]);
    if (vk_create_image_samples(&s_ms.scratch[k], s_vk.depth_format, w, h, 1,
                                vk_ms_sc(si),
                                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                s_vk.depth_aspect) ||
        (!s_eb_pending && vk_begin_batch())) {
        vk_destroy_image(&s_ms.scratch[k]);
        return VK_NULL_HANDLE;
    }
    vk_cmd_after_everything(s_vk.cmd);
    vk_barrier_image(s_ms.scratch[k].img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_ms.scratch[k].img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    vk_eb_recorded();
    s_ms.scratch_w[k] = w; s_ms.scratch_h[k] = h;
    return s_ms.scratch[k].view;
}

/* ---- depth read as colour (rsx_draw_backend.depth_as_color) --------------
 * A fullscreen pass over the depth-only view writes the texels the guest
 * bytes would decode to: RGBA8 for A8R8G8B8 of a Z24S8 zeta, R16 unorm for
 * DEPTH16 of a Z16 one. The value is round(d * (2^bits - 1)) taken exactly,
 * as eng_depth_row_to_guest takes it in double: d = m * 2^-s with a 24-bit m,
 * so it is (m * 2^bits - m + 2^(s-1)) >> s, done in two 32-bit words (no
 * 64-bit shader integers needed). Each depth target keeps one image per kind,
 * refilled in command order, so a read creates and waits on nothing; the
 * engine releases a handle only when another replaces it. */
static const char* const s_dac_hlsl =
    "Texture2D<float> src : register(t0);\n"
    "uint dac_round(float d, uint bits) {\n"
    "    if (d >= 1.0) return (1u << bits) - 1u;\n"
    "    if (!(d > 0.0)) return 0u;\n"
    "    uint b = asuint(d), e = (b >> 23) & 0xFFu;\n"
    "    uint m = (b & 0x7FFFFFu) | (e != 0u ? 0x800000u : 0u);\n"
    "    uint s = 150u - max(e, 1u);\n"
    "    if (s >= 64u) return 0u;\n"
    "    uint lo = m << bits, hi = m >> (32u - bits);\n"
    "    hi -= lo < m ? 1u : 0u; lo -= m;\n"
    "    uint a = s - 1u;\n"
    "    uint alo = a < 32u ? (1u << a) : 0u, ahi = a >= 32u ? (1u << (a - 32u)) : 0u;\n"
    "    uint l2 = lo + alo; hi += ahi + (l2 < lo ? 1u : 0u); lo = l2;\n"
    "    return s >= 32u ? hi >> (s - 32u) : (lo >> s) | (hi << (32u - s));\n"
    "}\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "    float d = src.Load(int3(int2(pos.xy), 0));\n"
    "#if DAC_D16\n"
    "    return float4(float(dac_round(d, 16u)) / 65535.0, 0.0, 0.0, 1.0);\n"
    "#else\n"
    "    uint v = dac_round(d, 24u);\n"
    "    return float4(float((v >> 8) & 0xFFu), float(v & 0xFFu), 0.0, float(v >> 16)) / 255.0;\n"
    "#endif\n"
    "}\n";

static struct {
    VkRenderPass   rp[2];
    VkShaderModule fs[2];
    VkPipeline     pipe[2];
    int            failed[2];
} s_dac;

static const VkFormat s_dac_fmt[2] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16_UNORM };

static int vk_dac_pipe(int k)
{
    if (s_dac.pipe[k]) return 0;
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    VkFormatProperties fp, zp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_dac_fmt[k], &fp);
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &zp);
    if ((fp.optimalTilingFeatures & need) != need ||
        !(zp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) || vk_fullscreen_prepare())
        return -1;
    if (!s_dac.rp[k] && !(s_dac.rp[k] = vk_rp_make(s_dac_fmt[k], 1u, 0, VK_SAMPLE_COUNT_1_BIT))) return -1;
    if (!s_dac.fs[k]) {
        char src[2048];
        snprintf(src, sizeof src, "#define DAC_D16 %d\n%s", k, s_dac_hlsl);
        if (vk_eng_translate(src, RSX_SHADER_STAGE_FRAGMENT, &s_dac.fs[k], NULL)) return -1;
    }
    if (vk_fullscreen_pipe(s_dac.rp[k], s_dac.fs[k], VK_SAMPLE_COUNT_1_BIT, 0, 0, &s_dac.pipe[k])) {
        s_dac.pipe[k] = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static u32 vk_eng_depth_as_color(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt)
{
    VK_FS_CAUSE(SNAPSHOT);
    const int k = rsx_fmt == 0x85u ? 0 : rsx_fmt == 0x92u ? 1 : -1;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (k < 0 || !z || !w || !h || w > z->w || h > z->h || !vk_eb_active() || s_dac.failed[k]) return 0;
    if (vk_dac_pipe(k)) {
        VK_LOG("engine: depth as colour (%s) unavailable, reads go through guest memory\n",
               k ? "DEPTH16" : "A8R8G8B8");
        s_dac.failed[k] = 1;
        return 0;
    }
    vk_ms_to_grid(z);
    if (!z->zview && !(z->zview = vk_ms_depth_view(z->im.img))) return 0;
    u32 hd = z->dac[k];
    vk_eng_obj* o = hd ? vk_eng_get(hd, VK_ENG_COLOR) : NULL;
    if (o && (o->snapshot != 2 || o->dac_parent != depth)) o = NULL;      /* slot reused */
    if (o && (o->w != w || o->h != h)) { vk_eng_release(user, hd); o = NULL; }
    if (!o) {
        z->dac[k] = 0;
        if (!(hd = vk_eng_alloc())) return 0;
        o = &s_eobj[hd];
        if (vk_create_image(&o->im, s_dac_fmt[k], w, h,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&o->im); memset(o, 0, sizeof *o); return 0;
        }
        o->kind = VK_ENG_COLOR; o->snapshot = 2;
        o->fmt = s_dac_fmt[k]; o->bpp = k ? 2u : 4u; o->w = w; o->h = h;
        o->dac_parent = depth;
        z->dac[k] = hd;
        if (!s_eb_pending && vk_begin_batch()) { vk_eng_release(user, hd); return 0; }
        vk_cmd_after_everything(s_vk.cmd);
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        vk_eb_recorded();
    }
    if (vk_fullscreen_run(s_dac.pipe[k], s_dac.rp[k], &o->ms_fb_res, o->im.view, z->zview, w, h))
        return 0;
    return hd;
}

/* A depth-as-colour image going: its framebuffer, and its parent's link. */
static void vk_dac_release(vk_eng_obj* o, u32 handle)
{
    vk_eng_obj* z = vk_eng_get(o->dac_parent, VK_ENG_DEPTH);
    if (z) for (u32 k = 0; k < 2; k++) if (z->dac[k] == handle) z->dac[k] = 0;
    if (o->ms_fb_res) {
        vk_eng_idle();
        pvkDestroyFramebuffer(s_vk.device, o->ms_fb_res, NULL);
        o->ms_fb_res = VK_NULL_HANDLE;
    }
}

static void vk_dac_shutdown(void)
{
    for (u32 k = 0; k < 2; k++) {
        if (s_dac.pipe[k]) pvkDestroyPipeline(s_vk.device, s_dac.pipe[k], NULL);
        if (s_dac.fs[k]) pvkDestroyShaderModule(s_vk.device, s_dac.fs[k], NULL);
        if (s_dac.rp[k]) pvkDestroyRenderPass(s_vk.device, s_dac.rp[k], NULL);
    }
    memset(&s_dac, 0, sizeof s_dac);
}

static void vk_ms_shutdown(void)
{
    vk_dac_shutdown();
    for (u32 k = 0; k < 3; k++) vk_destroy_image(&s_ms.scratch[k]);
    for (u32 f = 0; f <= VK_ENG_RT_FORMATS; f++)
        for (u32 c = 0; c < VK_MS_CIS; c++)
            for (u32 op = 0; op < VK_MS_OPS; op++)
                if (s_ms.pipe[f][c][op]) pvkDestroyPipeline(s_vk.device, s_ms.pipe[f][c][op], NULL);
    for (u32 c = 0; c < VK_MS_CIS; c++)
        for (u32 op = 0; op < VK_MS_OPS; op++)
            if (s_ms.fs[c][op]) pvkDestroyShaderModule(s_vk.device, s_ms.fs[c][op], NULL);
    if (s_ms.vs) pvkDestroyShaderModule(s_vk.device, s_ms.vs, NULL);
    for (u32 si = 0; si < 4; si++) {
        for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
            if (s_ms.crp[f][si]) pvkDestroyRenderPass(s_vk.device, s_ms.crp[f][si], NULL);
        if (s_ms.drp[si]) pvkDestroyRenderPass(s_vk.device, s_ms.drp[si], NULL);
    }
    if (s_ms.layout) pvkDestroyPipelineLayout(s_vk.device, s_ms.layout, NULL);
    if (s_ms.set_layout) pvkDestroyDescriptorSetLayout(s_vk.device, s_ms.set_layout, NULL);
    memset(&s_ms, 0, sizeof s_ms);
    s_ms.on = -1;
}

/* rsx_draw_backend.vertex_stage: a slice of the batch's vertex ring for the
 * next shader-fetch draw's bytes. vk_eng_draw uses it in place while the ring
 * has not restarted since (a flush between the two), else copies from it. */
static struct { const void* ptr; VkDeviceSize off; u32 bytes, epoch; } s_stage;
static void* vk_eng_vertex_stage(void* user, u32 bytes)
{
    (void)user;
    s_stage.ptr = NULL;
    if (!vk_eb_on() || !bytes || bytes > vk_eb_room(VK_EB_VB_BYTES) || bytes > s_g.max_sb_range) return NULL;
    const VkDeviceSize off = vk_eb_take(&s_eb.vb_head, vk_eb_cap(VK_EB_VB_BYTES), bytes, s_g.sb_align);
    if (off == (VkDeviceSize)-1) return NULL;
    s_stage.ptr = (u8*)s_eb.vb.ptr + off; s_stage.off = off; s_stage.bytes = bytes; s_stage.epoch = s_eb_epoch;
    return (void*)s_stage.ptr;
}

static void vk_eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                        u32 stride, const u32* indices, u32 index_count)
{
    const void* const staged_ptr = s_stage.ptr;
    s_stage.ptr = NULL;
    int staged = 0;
    const u64 geo_tag = s_geo_tag;
    const int geo_hit = s_geo_hit;
    s_geo_tag = 0;
    s_geo_hit = -1;
    VK_FS_CAUSE(DRAW);
    (void)user;
    const int ds = vk_ds_on();
    unsigned long long dt0 = 0, dt1 = 0, dtd = 0;
    if (ds) { dt0 = vk_ticks_us(); s_ds.tid = vk_thread_id(); }
    if (!s_e2.pipeline || !vertices || !vertex_count) return;
    if (topology < RSX_TOPOLOGY_POINTS || topology > RSX_TOPOLOGY_TRIANGLE_STRIP) return;
    vk_eng_pipe* P = &s_epipe[s_e2.pipeline - 1];
    if (!P->used || stride != P->stride || (P->fetch && (!indices || !index_count))) return;
    if (P->fetch && vertex_count > s_g.max_sb_range) {
        if (!(s_e2.warned & 512u)) { VK_LOG("engine: %u shader-fetch bytes over maxStorageBufferRange, draw skipped\n", vertex_count); s_e2.warned |= 512u; }
        return;
    }

    /* Targets: every member of a set is target A's size (engine contract). */
    const u32 n = s_eng_bound.nrt;
    if (n < 1 || n != P->rt_count) {
        if (!(s_e2.warned & 16u)) { VK_LOG("engine: draw with %u colour targets for a %u-target pipeline skipped\n", n, P->rt_count); s_e2.warned |= 16u; }
        return;
    }
    vk_eng_obj* rt0 = vk_eng_get(s_eng_bound.rt[0], VK_ENG_COLOR);
    if (!rt0) return;
    for (u32 i = 1; i < n; i++)
        if (!vk_eng_get(s_eng_bound.rt[i], VK_ENG_COLOR)) return;
    if (rt0->fmt != P->rt_fmt) {
        if (!(s_e2.warned & 32u)) { VK_LOG("engine: draw into colour format %d with a pipeline built for %d skipped\n", (int)rt0->fmt, (int)P->rt_fmt); s_e2.warned |= 32u; }
        return;
    }
    vk_eng_obj* zo = vk_eng_get(s_eng_bound.depth, VK_ENG_DEPTH);
    if (zo && (zo->w < rt0->w || zo->h < rt0->h)) zo = NULL;

    /* An antialiased target (vk_ms_*): drawn into its multisampled twin at
     * pixel resolution, its depth too. The engine's viewport and scissor are
     * at the sample grid. Everything this draw samples, and targets drawn
     * the other way last time, get the right image current first. */
    u32 sx = 1, sy = 1, si = 0;
    if (vk_ms_on()) {
        if (s_ms.sx * s_ms.sy > 1) {
            si = vk_ms_si(s_ms.sx, s_ms.sy);
            for (u32 i = 0; si && i < n; i++)
                if (vk_ms_twin(&s_eobj[s_eng_bound.rt[i]], s_ms.sx, s_ms.sy, s_ms.sx * s_ms.sy)) si = 0;
            if (si && zo && vk_ms_twin(zo, s_ms.sx, s_ms.sy, s_ms.sx * s_ms.sy)) si = 0;
            if (si) { sx = s_ms.sx; sy = s_ms.sy; }
            else if (!(s_e2.warned & 256u)) {
                VK_LOG("engine: a %ux%u antialiased target drawn at its sample grid\n", s_ms.sx, s_ms.sy);
                s_e2.warned |= 256u;
            }
        } else if (s_ms.force > 1u) {
            /* Forced samples (set_forced_samples): twins of 2, 4 or 8 samples at the
             * targets' own size; a member with a grid twin, or a format the
             * conversions lack, is drawn as declared. */
            const u32 fn = s_ms.force;
            si = vk_ms_forced_si(fn);
            for (u32 i = 0; si && i < n; i++) {
                const vk_eng_obj* o = &s_eobj[s_eng_bound.rt[i]];
                if ((o->ms.img && o->ms_sx * o->ms_sy != 1u) || vk_eng_rt_index(o->fmt) < 0) si = 0;
            }
            if (si && zo && zo->ms.img && zo->ms_sx * zo->ms_sy != 1u) si = 0;
            for (u32 i = 0; si && i < n; i++)
                if (vk_ms_twin(&s_eobj[s_eng_bound.rt[i]], 1u, 1u, fn)) si = 0;
            if (si && zo && vk_ms_twin(zo, 1u, 1u, fn)) si = 0;
            if (si) s_ms.forced_twins = 1;
            if (!si && !(s_e2.warned & 2048u)) {
                VK_LOG("engine: %u samples asked for a single-sampled target, drawn with one\n", s_ms.force);
                s_e2.warned |= 2048u;
            }
        }
        for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++)
            if ((s_e2.tex_mask >> u) & 1u) vk_ms_read(s_e2.tex[u]);
        for (u32 i = 0; i < n; i++) {
            if (si) vk_ms_to_twin(&s_eobj[s_eng_bound.rt[i]]);
            else    vk_ms_to_grid(&s_eobj[s_eng_bound.rt[i]]);
        }
        if (zo) { if (si) vk_ms_to_twin(zo); else vk_ms_to_grid(zo); }
    }
    const u32 w = rt0->w / sx, h = rt0->h / sy;
    VkImageView dview = si ? (zo ? zo->ms.view : vk_ms_scratch_depth(si, w, h))
                           : (zo ? zo->im.view : vk_eng_scratch_depth(w, h));
    if (!dview) return;
    const u32 dkey = zo ? (s_eng_bound.depth | (si ? 0x80000000u : 0u))
                        : (si ? 0xFFFFFFFEu - si : 0xFFFFFFFFu);

    /* The variant (rsx_vk_ms_key.h): alpha to coverage when the guest's
     * control has its enable and alpha-to-coverage bits, alpha to one when it
     * has bit 8, single-sampled draws included. PS3RECOMP_VK_A2C_1SPP=0: no
     * alpha to coverage at one sample, as before 2026-11-24 (the multisampled
     * rule stays the new one). */
    static int a2c_1spp = -1;
    if (a2c_1spp < 0) { const char* e = getenv("PS3RECOMP_VK_A2C_1SPP"); a2c_1spp = !(e && *e == '0'); }
    u32 ms_key = rsx_vk_ms_key(si, s_ms.aa_ctl);
    if (!si && !a2c_1spp) ms_key &= ~RSX_VK_MS_A2C_1SPP;
    if (!si && (ms_key & RSX_VK_MS_A2C_1SPP) && !(s_e2.warned & 1024u)) {
        VK_LOG("engine: alpha to coverage on a single-sampled target (ANTI_ALIASING_CONTROL 0x%08X)\n",
               s_ms.aa_ctl);
        s_e2.warned |= 1024u;
    }
    if (!si && (ms_key & RSX_VK_MS_A2ONE) && !(s_e2.warned & 4096u)) {
        VK_LOG("engine: alpha to one on a single-sampled target (ANTI_ALIASING_CONTROL 0x%08X)\n",
               s_ms.aa_ctl);
        s_e2.warned |= 4096u;
    }
    /* A skipped draw is only a missing object when what it draws into is
     * rebuilt this frame: every colour target cleared, or a depth buffer
     * cleared (a scene redrawn over its sky). A target the game resets with
     * draws or keeps across frames (bloom, render-to-texture) would hold
     * stale or accumulating contents, so its draws wait for their pipeline. */
    int may_skip = 1;
    for (u32 i = 0; i < n && may_skip; i++)
        may_skip = s_eobj[s_eng_bound.rt[i]].cleared == s_vk.frames + 1u;
    if (!may_skip && zo && zo->cleared == s_vk.frames + 1u) may_skip = 1;
    if (s_ms.sync_hold) may_skip = 0;          /* just after a forced-samples switch */
    VkPipeline pipe = vk_eng_variant_async(P, (u32)topology - 1u, ms_key, may_skip);
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, n, si);
    VkFramebuffer fb = vk_eng_framebuffer(rp, s_eng_bound.rt, n, dview, dkey, w, h, si != 0);
    if (!pipe || !rp || !fb) return;
    if (ds) dt1 = vk_ticks_us();

    const VkDeviceSize vbytes = P->fetch ? (VkDeviceSize)vertex_count : (VkDeviceSize)vertex_count * stride;
    /* A resident hit has no index array behind it: the engine skipped it. */
    const VkDeviceSize ibytes = ((indices || geo_hit >= 0) && index_count) ? (VkDeviceSize)index_count * 4u : 0;
    int geo = -1;
    if (geo_hit >= 0) {
        if (s_geo[geo_hit].tag != geo_tag || s_geo[geo_hit].vbytes != vbytes ||
            s_geo[geo_hit].ibytes != ibytes) return;   /* the tag covers both sizes */
        geo = geo_hit;
    } else if (geo_tag) {
        geo = vk_geo_upload(geo_tag, vertices, vbytes, indices, ibytes);
    }
    const VkDeviceSize vring = geo >= 0 ? 0 : vbytes, iring = geo >= 0 ? 0 : ibytes;
    VkBuffer vbuf = s_vk.vertices.buf, ibuf = s_e2.indices.buf;
    VkDeviceSize voff = 0, ioff = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
    const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    if (ds && vk_eng_ucpu()) {
        s_ds.vc_blocks += (u32)__builtin_popcount(P->vc_mask);
        s_ds.vsb += vsb; s_ds.psb += psb; s_ds.vb += vring; s_ds.ib += iring;
        if (vsb <= 65536 && !memcmp(s_ds.lvs, vk_eng_ucpu(), vsb)) s_ds.vs_same++;
        if (psb <= 65536 && !memcmp(s_ds.lps, vk_eng_ucpu() + s_g.ps_off, psb)) s_ds.ps_same++;
        if (vsb <= 65536) memcpy(s_ds.lvs, vk_eng_ucpu(), vsb);
        if (psb <= 65536) memcpy(s_ds.lps, vk_eng_ucpu() + s_g.ps_off, psb);
        if (s_ds.lmask == s_e2.tex_mask && !memcmp(s_ds.ltex, s_e2.tex, sizeof s_ds.ltex)) s_ds.tex_same++;
        s_ds.lmask = s_e2.tex_mask; memcpy(s_ds.ltex, s_e2.tex, sizeof s_ds.ltex);
    }
    int batched = vk_eb_on() && vring <= vk_eb_room(VK_EB_VB_BYTES) &&
                  iring <= vk_eb_room(VK_EB_IB_BYTES);
    const int dyn_on = vk_dyn_on();
    const u32 psr = dyn_on ? (psb + 255u) & ~255u : psb;
    u32 dyn[3] = { 0, 0, 0 };
    int set_kept = 0;
    if (batched && P->cube_mask && !vk_eng_dummy_cube_view()) return;   /* may flush: before any slice */
    if (batched) {
        /* Slices of the rings and a set from the pool; a full one flushes the
         * batch (which empties them all) and the draw takes its slices again. */
        for (int tries = 0; tries < 2; tries++) {
            VkDeviceSize vh = s_eb.vb_head, ih = s_eb.ib_head, uh = s_eb.ub_head;
            staged = vring && P->fetch && vertices == staged_ptr && s_stage.epoch == s_eb_epoch &&
                     s_stage.bytes == vring;
            voff = !vring ? 0 : staged ? s_stage.off
                 : vk_eb_take(&vh, vk_eb_cap(VK_EB_VB_BYTES), vring, P->fetch ? s_g.sb_align : 16u);
            s_e2.fbuf = s_eb.vb.buf; s_e2.foff = voff; s_e2.flen = vring;
            ioff = iring ? vk_eb_take(&ih, vk_eb_cap(VK_EB_IB_BYTES), iring, 16u) : 0;
            const int vs_keep = s_e2.vs_kept && s_e2.vs_epoch == s_eb_epoch;
            const VkDeviceSize uvs = vs_keep ? s_e2.vs_at
                                             : vk_eb_take(&uh, vk_eb_cap(VK_EB_UB_BYTES), vsb, s_eb.ub_align);
            /* A kept set spans the fragment constants rounded up, so the slice is that long. */
            const VkDeviceSize ups = uvs == (VkDeviceSize)-1 ? uvs : vk_eb_take(&uh, vk_eb_cap(VK_EB_UB_BYTES), psr, s_eb.ub_align);
            if (voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1 && ups != (VkDeviceSize)-1 &&
                s_eb.sets < VK_EB_MAX_SETS) {
                VkDescriptorSetLayout lay = P->cube_mask ? s_e2.split_layout : s_g.set_layout;
                VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                    .descriptorPool = s_eb.pool, .descriptorSetCount = 1,
                                                    .pSetLayouts = &lay };
                /* VK_SET_CACHE: the set this batch already wrote for these
                 * images, samplers and ranges; only the offsets are new. */
                const int keyed = dyn_on && (!P->fetch || vring <= VK_SET_FETCH_RANGE);
                VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
                rsx_set_key key;
                VkResult ar = VK_ERROR_UNKNOWN;
                if (keyed) {
                    if (!vk_eng_units(P, ii, si)) return;
                    if (s_setc_epoch != s_eb_epoch) { rsx_set_cache_reset(&s_setc); s_setc_epoch = s_eb_epoch; }
                    rsx_set_key_init(&key);
                    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
                        key.image[u] = (u64)(uintptr_t)ii[u].imageView;
                        key.sampler[u] = (u64)(uintptr_t)si[u].sampler;
                    }
                    key.buffer[0] = key.buffer[1] = (u64)(uintptr_t)s_eb.ub.buf;
                    key.buffer[2] = P->fetch ? (u64)(uintptr_t)s_eb.vb.buf : 0;
                    key.range[0] = vsb; key.range[1] = psr; key.range[2] = P->fetch ? VK_SET_FETCH_RANGE : 0u;
                    key.layout = P->cube_mask ? 1u : 0u;
                    set = (VkDescriptorSet)(uintptr_t)rsx_set_cache_find(&s_setc, &key);
                    set_kept = set != VK_NULL_HANDLE;
                    if (set_kept) ar = VK_SUCCESS;
                }
                const unsigned long long a0 = ds ? vk_ticks_us() : 0;
                if (!set_kept) ar = pvkAllocateDescriptorSets(s_vk.device, &dai, &set);
                if (ds) s_ds.alloc += vk_ticks_us() - a0;
                if (ar == VK_SUCCESS) {
                    if (!set_kept) s_eb.sets++;
                    s_eb.vb_head = vh; s_eb.ib_head = ih; s_eb.ub_head = uh;
                    /* A kept copy lacks the blocks only this pipeline reads:
                     * the open batch has not been submitted, and no earlier
                     * draw of it reads them. */
                    rsx_vs_slice_fill((u8*)s_eb.ub.ptr + uvs, vk_eng_ucpu(), vsb, P->vc_mask, vs_keep, &s_e2.vs_mask);
                    if (ds && vs_keep) s_ds.vs_kept++;
                    if (vk_vsd_check()) vk_vsd_check_slice((const u8*)s_eb.ub.ptr + uvs, vsb, P->vc_mask, vs_keep);
                    s_e2.vs_kept = 1; s_e2.vs_epoch = s_eb_epoch; s_e2.vs_at = uvs;
                    memcpy((u8*)s_eb.ub.ptr + ups, vk_eng_ucpu() + s_g.ps_off, psb);
                    const unsigned long long w0 = ds ? vk_ticks_us() : 0;
                    if (keyed) {
                        if (!set_kept) {
                            const VkDescriptorBufferInfo bi[2] = { { s_eb.ub.buf, 0, vsb }, { s_eb.ub.buf, 0, psr } };
                            const VkDescriptorBufferInfo fbi = { s_eb.vb.buf, 0, VK_SET_FETCH_RANGE };
                            if (!vk_eng_write_set(P, set, ii, si, bi, &fbi)) return;
                            rsx_set_cache_add(&s_setc, &key, (u64)(uintptr_t)set);
                        }
                        dyn[0] = (u32)uvs; dyn[1] = (u32)ups; dyn[2] = P->fetch ? (u32)voff : 0u;
                        if (ds && set_kept) s_ds.set_kept++;
                    } else if (!vk_eng_write_descriptors_to(P, set, s_eb.ub.buf, uvs, ups)) return;
                    if (ds) dtd += vk_ticks_us() - w0;
                    break;
                }
                set = VK_NULL_HANDLE;
            }
            if (tries || !s_eb_pending) { batched = 0; break; }
            vk_eng_flush();
        }
        if (batched && !set) batched = 0;
    }
    if (batched) {
        /* memmove: stale staged bytes are in this ring too */
        if (vring && !staged) memmove((u8*)s_eb.vb.ptr + voff, vertices, (size_t)vring);
        if (iring) memcpy((u8*)s_eb.ib.ptr + ioff, indices, (size_t)iring);
        vbuf = s_eb.vb.buf; ibuf = s_eb.ib.buf;
        if (!s_eb_pending && vk_begin_batch()) return;
    } else {
        if (s_eb_pending) vk_eng_flush();
        if (vring) {
            if (vk_ensure_vertex_buffer(vring)) return;
            memcpy(s_vk.vertices.ptr, vertices, (size_t)vring);
        }
        s_e2.fbuf = s_vk.vertices.buf; s_e2.foff = 0; s_e2.flen = vring;
        if (iring) {
            if (vk_eng_ensure_indices(iring)) return;
            memcpy(s_e2.indices.ptr, indices, (size_t)iring);
        }
        vbuf = s_vk.vertices.buf; ibuf = s_e2.indices.buf; voff = ioff = 0;
        if (!vk_eng_ucpu()) return;
        memcpy(s_g.ubo.ptr, s_e2.ucpu, vsb);
        memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, s_e2.ucpu + s_g.ps_off, psb);
        set = vk_eng_write_descriptors(P);
        if (!set) return;
        if (vk_begin()) return;
    }
    unsigned long long dt2 = ds ? vk_ticks_us() : 0;
    /* A draw to the targets of the pass still open joins it: draws within a
     * pass are ordered by the rasteriser, and nothing else has been recorded
     * since. Otherwise a new pass, after a full barrier: earlier draws of the
     * batch may have rendered what this one samples or blends over. */
    static int merge = -1;           /* VK_PASS_MERGE=0: a pass per draw, as before */
    if (merge < 0) { const char* e = getenv("VK_PASS_MERGE"); merge = !e || *e != '0'; }
    const int same = merge && batched && s_pass.open && s_pass.rp == rp && s_pass.fb == fb &&
                     s_pass.w == w && s_pass.h == h;
    if (!same) {
        if (batched) vk_cmd_after_everything(s_vk.cmd);
        for (u32 i = 0; i < n; i++)
            vk_barrier_image(si ? s_eobj[s_eng_bound.rt[i]].ms.img : s_eobj[s_eng_bound.rt[i]].im.img,
                             VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = { { 0, 0 }, { w, h } } };
        pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        s_pass.rp = rp; s_pass.fb = fb; s_pass.w = w; s_pass.h = h; s_pass.open = 1;
        s_eb.passes++;
        s_vk_fs.st.passes++;
    }
    const unsigned long long dtp = ds ? vk_ticks_us() : 0;
    if (ds && !same) s_ds.npass++;
    if (ds) {
        if (s_ds.last_cmd == s_vk.cmd && s_ds.last_pipe == pipe) s_ds.same_pipe++;
        s_ds.last_cmd = s_vk.cmd; s_ds.last_pipe = pipe;
    }
    if (s_cs.on < 0) { const char* e = getenv("VK_STATE_FILTER"); s_cs.on = !e || *e != '0'; }
    const int cs = s_cs.on && s_cs.valid;
    if (!cs || s_cs.pipe != pipe) {
        int first = 1;
        if (ds) {
            if (!cs) s_ds.nseen = 0;
            for (u32 i = 0; i < s_ds.nseen; i++) if (s_ds.seen[i] == pipe) { first = 0; break; }
            if (first && s_ds.nseen < 256) s_ds.seen[s_ds.nseen++] = pipe;
        }
        const unsigned long long b0 = ds ? vk_ticks_us() : 0;
        pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        if (ds) {
            const unsigned long long bd = vk_ticks_us() - b0;
            if (first) { s_ds.b_first += bd; s_ds.n_first++; } else { s_ds.b_again += bd; s_ds.n_again++; }
        }
    }
    if (ds) s_ds.bind += vk_ticks_us() - dtp;
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    if (s_e2.have_vp && s_e2.vp[2] > 0.0f && s_e2.vp[3] > 0.0f) {
        vp.x = s_e2.vp[0] / (float)sx; vp.y = s_e2.vp[1] / (float)sy;
        vp.width = s_e2.vp[2] / (float)sx; vp.height = s_e2.vp[3] / (float)sy;
    }
    VkRect2D sc = { { 0, 0 }, { w, h } };
    if (s_e2.have_sc) {                       /* clamped: Vulkan rejects negative or over-size */
        const u32 gx0 = s_e2.sc[0] / sx, gy0 = s_e2.sc[1] / sy;
        u32 x0 = gx0 < w ? gx0 : w, y0 = gy0 < h ? gy0 : h;
        u32 x1 = (s_e2.sc[0] + s_e2.sc[2] + sx - 1u) / sx, y1 = (s_e2.sc[1] + s_e2.sc[3] + sy - 1u) / sy;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 > x0 ? x1 - x0 : 0; sc.extent.height = y1 > y0 ? y1 - y0 : 0;
    }
    /* VK_DRAW_NULL (diagnostic): 1 = every draw recorded with zero instances (the CPU path
     * whole, no GPU work), 2 = with an empty scissor (vertex work kept, no fragments). */
    static int s_null = -1;
    if (s_null < 0) { const char* e = getenv("VK_DRAW_NULL"); s_null = e ? atoi(e) : 0; }
    if (s_null == 2) sc.extent.width = sc.extent.height = 0;
    const u32 sref = s_e2.stencil_ref & 0xFFu;
    if (!cs || memcmp(&s_cs.vp, &vp, sizeof vp)) pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    if (!cs || memcmp(&s_cs.sc, &sc, sizeof sc)) pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    if (!cs || s_cs.sref != sref) pvkCmdSetStencilReference(s_vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, sref);
    if (s_vk.depth_bounds_ok && (!cs || memcmp(s_cs.db, s_e2.depth_bounds, sizeof s_cs.db)))
        pvkCmdSetDepthBounds(s_vk.cmd, s_e2.depth_bounds[0], s_e2.depth_bounds[1]);
    if (!cs || memcmp(s_cs.bc, s_e2.blend_const, sizeof s_cs.bc))
        pvkCmdSetBlendConstants(s_vk.cmd, s_e2.blend_const);
    if (!cs || memcmp(s_cs.dbias, s_e2.depth_bias, sizeof s_cs.dbias))
        pvkCmdSetDepthBias(s_vk.cmd, s_e2.depth_bias[0], 0.0f, s_e2.depth_bias[1]);
    if (s_cs.on) {
        s_cs.valid = 1; s_cs.pipe = pipe; s_cs.vp = vp; s_cs.sc = sc; s_cs.sref = sref;
        memcpy(s_cs.db, s_e2.depth_bounds, sizeof s_cs.db);
        memcpy(s_cs.bc, s_e2.blend_const, sizeof s_cs.bc);
        memcpy(s_cs.dbias, s_e2.depth_bias, sizeof s_cs.dbias);
    }
    const unsigned long long dts = ds ? vk_ticks_us() : 0;
    if (ds) { s_ds.pass += dtp - dt2; s_ds.state += dts - dtp; }
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             P->cube_mask ? s_e2.split_pipe_layout : s_g.pipe_layout,
                             0, 1, &set, VK_G_DYN_COUNT, dyn);
    if (geo >= 0) { vbuf = s_geo[geo].vb.buf; ibuf = s_geo[geo].ib.buf; voff = ioff = 0; }
    if (!P->fetch) pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &vbuf, &voff);
    if (ibytes) {
        pvkCmdBindIndexBuffer(s_vk.cmd, ibuf, ioff, VK_INDEX_TYPE_UINT32);
        pvkCmdDrawIndexed(s_vk.cmd, index_count, s_null != 1, 0, 0, 0);
    } else {
        pvkCmdDraw(s_vk.cmd, vertex_count, s_null != 1, 0, 0);
    }
    if (zo) zo->zclean = 0;                    /* written, or may have been */
    if (si) {                                  /* the twins now hold the latest */
        for (u32 i = 0; i < n; i++) s_eobj[s_eng_bound.rt[i]].ms_state = VK_MS_TWIN;
        if (zo) zo->ms_state = VK_MS_TWIN;
    } else if (s_ms.forced_twins) {
        /* One sample into a target with a forced twin (a draw the engine did not
         * force): the target is now newer. Only once a forced twin exists. */
        const rsx_be_render_state* rs = &P->rs;
        for (u32 i = 0; i < n; i++) {
            vk_eng_obj* o = &s_eobj[s_eng_bound.rt[i]];
            if (o->ms.img && o->ms_sx * o->ms_sy == 1u && rs->color_mask) o->ms_state = VK_MS_GRID;
        }
        if (zo && zo->ms.img && zo->ms_sx * zo->ms_sy == 1u &&
            ((rs->depth_test && rs->depth_write) || rs->stencil_enable))
            zo->ms_state = VK_MS_GRID;
    }
    if (!batched) { vk_submit_and_wait(); return; }   /* closes the pass */
    s_eb.draws++;
    const unsigned long long dt3 = ds ? vk_ticks_us() : 0;
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
    if (ds) {
        const unsigned long long dt4 = vk_ticks_us();
        s_ds.draws++;
        s_ds.pre += dt1 - dt0; s_ds.desc += dtd; s_ds.copy += dt2 - dt1 - dtd;
        s_ds.rec += dt3 - dt2; s_ds.flush += dt4 - dt3;
    }
}

static void vk_eng_frame_stats(void* user, rsx_be_frame_stats* out)
{
    (void)user;
    *out = s_vk_fs.st;
    memset(&s_vk_fs.st, 0, sizeof s_vk_fs.st);
}

static const rsx_draw_backend s_vk_engine_backend = {
    .user                 = NULL,
    .init                 = vk_eng_init,
    .shutdown             = vk_eng_shutdown,
    .submit_and_wait      = vk_eng_submit_and_wait,
    .texture_create       = vk_eng_texture_create,
    .texture_upload       = vk_eng_texture_upload,
    .texture_release      = vk_eng_release,
    .color_target_create  = vk_eng_color_target_create,
    .color_target_release = vk_eng_release,
    .surface_view         = vk_eng_surface_view,
    .depth_as_color       = vk_eng_depth_as_color,
    .depth_target_create  = vk_eng_depth_target_create,
    .depth_target_release = vk_eng_release,
    .depth_snapshot       = vk_eng_depth_snapshot,
    .color_snapshot       = vk_eng_color_snapshot,
    .texture_copy_target  = vk_eng_texture_copy_target,
    .srgb_view            = vk_eng_srgb_view,
    .pipeline_create      = vk_eng_pipeline_create,
    .pipeline_release     = vk_eng_pipeline_release,
    .bind_targets         = vk_eng_bind_targets,
    .bind_pipeline        = vk_eng_bind_pipeline,
    .bind_vs_constants    = vk_eng_bind_vs_constants,
    .bind_ps_constants    = vk_eng_bind_ps_constants,
    .bind_textures        = vk_eng_bind_textures,
    .bind_vertex_textures = vk_eng_bind_vertex_textures,
    .set_viewport         = vk_eng_set_viewport,
    .set_scissor          = vk_eng_set_scissor,
    .set_stencil_ref      = vk_eng_set_stencil_ref,
    .set_depth_bounds     = vk_eng_set_depth_bounds,
    .set_depth_bias       = vk_eng_set_depth_bias,
    .set_blend_constants  = vk_eng_set_blend_constants,
    .draw                 = vk_eng_draw,
    .geometry_tag         = vk_eng_geometry_tag,
    .clear_color          = vk_eng_clear_color,
    .clear_depth_stencil  = vk_eng_clear_depth_stencil,
    .present              = vk_eng_present,
    .frame_stats          = vk_eng_frame_stats,
    .multisample_targets  = vk_ms_multisample_targets,
    .set_sample_grid      = vk_ms_set_sample_grid,
    .set_forced_samples   = vk_ms_set_forced_samples,
    .forced_samples_switch = vk_ms_forced_switch,
    .forced_samples_ok    = vk_ms_forced_ok,
    .readback             = vk_eng_readback,
    .readback_begin       = vk_eng_readback_begin,
    .readback_wait        = vk_eng_readback_wait,
    .shader_fetch         = vk_eng_shader_fetch,
    .vertex_stage         = vk_eng_vertex_stage,
    .update_vs_constants  = vk_eng_update_vs_constants,
    .depth_readback       = vk_eng_depth_readback,
    .color_target_write   = vk_eng_color_target_write,
    /* Every draw and every upload submits and waits, so an upload runs after
     * each earlier draw that sampled the old bytes has completed. */
    .texture_upload_ordered = 1,
};

static rsx_backend s_vulkan_backend = {
    .userdata           = &s_vk,
    .set_render_target  = vk_cb_track_state,
    .set_vertex_attribs = vk_cb_track_state,
    .set_depth_stencil  = vk_cb_track_state,
    .clear              = vk_cb_clear,
    .draw_arrays        = vk_cb_draw_arrays,
    .draw_indexed       = vk_cb_draw_indexed,
    .bind_texture       = vk_cb_bind_texture,
    .present            = vk_cb_present,
};

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
/* ---- pipeline cache ---------------------------------------------------- */
/* PS3RECOMP_VK_PIPELINE_CACHE=<file>: the driver's pipeline cache, loaded at
 * start and written back as it grows. Building a pipeline is the driver
 * compiling SPIR-V to the GPU's code -- tens of milliseconds, the stutter a
 * title shows on the first sight of each effect -- and a warm cache turns that
 * into a lookup. Without the variable the cache still lives for the run. The
 * driver checks the header (vendor, device, cache UUID) itself and ignores
 * data from another GPU or driver version. */
static size_t s_pcs_size;   /* of the file: a cache hit marks the cache dirty, adds nothing */

static void vk_pipe_cache_open(void)
{
    s_vk.pipe_cache_path = getenv("PS3RECOMP_VK_PIPELINE_CACHE");
    if (s_vk.pipe_cache_path && !*s_vk.pipe_cache_path) s_vk.pipe_cache_path = NULL;
    void* data = NULL;
    size_t size = 0;
    if (s_vk.pipe_cache_path) {
        FILE* f = fopen(s_vk.pipe_cache_path, "rb");
        if (f) {
            if (fseek(f, 0, SEEK_END) == 0) {
                long n = ftell(f);
                if (n > 0 && fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)n)) &&
                    fread(data, 1, (size_t)n, f) == (size_t)n)
                    size = (size_t)n;
            }
            fclose(f);
        }
    }
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                     .initialDataSize = size, .pInitialData = size ? data : NULL };
    if (pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_vk.pipe_cache) != VK_SUCCESS && size) {
        ci.initialDataSize = 0;  ci.pInitialData = NULL;   /* unreadable data: start empty */
        pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_vk.pipe_cache);
    }
    free(data);
    s_pcs_size = size;
    if (s_vk.pipe_cache_path)
        VK_LOG("pipeline cache: %s (%zu bytes loaded)\n", s_vk.pipe_cache_path, size);
    s_vk.pipe_cache_saved_ms = vk_ticks_ms();
}

/* Written to <file>.tmp and renamed over <file>, so a kill mid-write leaves
 * the previous cache rather than a truncated one. Reading a 40 MB cache back
 * from the driver takes ~0.4 s: the periodic save runs on a thread of its
 * own (the pump's thread also drains the FIFO, and a save there was a 0.4 s
 * frame every 10 s after new pipelines). The cache is internally
 * synchronized, so pipelines keep being built meanwhile. */
static long s_pcs_busy;

static void vk_pipe_cache_write(void)
{
    if (!s_vk.pipe_cache || !s_vk.pipe_cache_path) return;
    const unsigned long long t0 = vk_ticks_us();
    void* data = NULL;
    size_t size = 0;
    VkResult r = VK_INCOMPLETE;
    for (int tries = 0; tries < 3 && r == VK_INCOMPLETE; tries++) {   /* it can grow between calls */
        if (pvkGetPipelineCacheData(s_vk.device, s_vk.pipe_cache, &size, NULL) != VK_SUCCESS || !size)
            return;
        if (!tries && size == s_pcs_size) return;
        size += size / 16u;
        free(data);
        if (!(data = malloc(size))) return;
        r = pvkGetPipelineCacheData(s_vk.device, s_vk.pipe_cache, &size, data);
    }
    if (r == VK_SUCCESS) {
        char tmp[1024];
        snprintf(tmp, sizeof tmp, "%s.tmp", s_vk.pipe_cache_path);
        FILE* f = fopen(tmp, "wb");
        if (f) {
            const int ok = fwrite(data, 1, size, f) == size;
            fclose(f);
#ifdef _WIN32
            if (ok) MoveFileExA(tmp, s_vk.pipe_cache_path, MOVEFILE_REPLACE_EXISTING);
#else
            if (ok) rename(tmp, s_vk.pipe_cache_path);
#endif
            if (ok) s_pcs_size = size;
            VK_LOG("pipeline cache: %zu bytes written in %.0f ms\n", size,
                   (double)(vk_ticks_us() - t0) / 1000.0);
        }
    }
    free(data);
}

#ifdef _WIN32
static DWORD WINAPI vk_pipe_cache_thread(LPVOID a)
{
    (void)a; vk_pipe_cache_write(); __atomic_store_n(&s_pcs_busy, 0, __ATOMIC_RELEASE); return 0;
}
#else
static void* vk_pipe_cache_thread(void* a)
{
    (void)a; vk_pipe_cache_write(); __atomic_store_n(&s_pcs_busy, 0, __ATOMIC_RELEASE); return NULL;
}
#endif

/* Now, on this thread, after any save in flight. */
static void vk_pipe_cache_save(void)
{
    while (__atomic_load_n(&s_pcs_busy, __ATOMIC_ACQUIRE)) {
#ifdef _WIN32
        Sleep(1);
#else
        usleep(1000);
#endif
    }
    s_vk.pipe_cache_dirty = 0;
    s_vk.pipe_cache_saved_ms = vk_ticks_ms();
    vk_pipe_cache_write();
}

static void vk_pipe_cache_save_async(void)
{
    if (__atomic_load_n(&s_pcs_busy, __ATOMIC_ACQUIRE)) return;
    s_vk.pipe_cache_dirty = 0;
    s_vk.pipe_cache_saved_ms = vk_ticks_ms();
    if (!s_vk.pipe_cache || !s_vk.pipe_cache_path) return;
    __atomic_store_n(&s_pcs_busy, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 0, vk_pipe_cache_thread, NULL, 0, NULL);
    if (h) { CloseHandle(h); return; }
#else
    pthread_t t;
    if (pthread_create(&t, NULL, vk_pipe_cache_thread, NULL) == 0) { pthread_detach(t); return; }
#endif
    vk_pipe_cache_write();
    __atomic_store_n(&s_pcs_busy, 0, __ATOMIC_RELEASE);
}

static int vk_init_all(u32 width, u32 height, const char* title)
{
    vk_mutex_init(&s_vk.queue_mu);
    vk_mutex_init(&s_vk.present_mu);
    s_vk.width  = width  ? width  : 1280;
    s_vk.height = height ? height : 720;
    s_vk.dump_path = getenv("PS3RECOMP_VK_DUMP");
    /* Writing a full frame to disk on every present costs more than the
     * present itself and slows a title enough to change what it does; a
     * live title wants one now and then, not all of them. */
    { const char* e = getenv("PS3RECOMP_VK_DUMP_EVERY");
      s_vk.dump_every = (e && atoi(e) > 0) ? (u32)atoi(e) : 1; }
    vk_record_open();

    snprintf(s_vk.title, sizeof s_vk.title, "%s", title && title[0] ? title : "ps3recomp");
    vk_window_open(title);           /* no-op unless PS3RECOMP_VK_WINDOW is set */
    if (vk_load_library()) return -1;

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "ps3recomp", .pEngineName = "ps3recomp RSX",
                              .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app };
    if (s_vk.windowed) {
        ci.enabledExtensionCount   = s_vk.inst_ext_count;
        ci.ppEnabledExtensionNames = s_vk.inst_exts;
    }
    VkResult ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    if (ir != VK_SUCCESS && s_vk.windowed) {
        vk_window_drop("vkCreateInstance with the surface extensions failed");
        ci.enabledExtensionCount = 0;
        ci.ppEnabledExtensionNames = NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS) { VK_LOG("vkCreateInstance failed (VkResult %d)\n", (int)ir); return -1; }
    if (vk_load_instance_functions()) return -1;
    if (s_vk.windowed) {
        if (vk_load_wsi_instance_functions()) {
            vk_window_drop("the driver has no surface functions");
        } else if (vk_create_surface()) {
#ifdef _WIN32
            vk_window_drop("vkCreateWin32SurfaceKHR failed");
#else
            char why[256];
            snprintf(why, sizeof why, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            vk_window_drop(why);
#endif
        }
    }
    if (vk_pick_device()) {
        if (!s_vk.windowed) return -1;
        vk_window_drop("no device can present to the window");
        if (vk_pick_device()) return -1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = s_vk.queue_family,
                                    .queueCount = 1, .pQueuePriorities = &prio };
    const char* dev_exts[2];
    u32 n_dev_exts = 0;
    if (s_vk.windowed) dev_exts[n_dev_exts++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    /* Build-only-if-cached (vk_eng_variant_async): a cache hit draws at once,
     * only a real compile goes to the async workers. */
    VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT pcc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT,
        .pipelineCreationCacheControl = VK_TRUE };
    s_pcc_ok = vk_has_device_extension(s_vk.phys, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
    if (s_pcc_ok) dev_exts[n_dev_exts++] = VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME;
    /* DXT (BC1-3) is how PS3 titles ship most textures; Vulkan gates it
     * behind a feature, enabled only when the device reports it. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof want);
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &have);
    want.textureCompressionBC = have.textureCompressionBC;
    /* User clip planes (rsx_vp_apply_user_clip) write ClipDistance. */
    want.shaderClipDistance = have.shaderClipDistance;
    s_vk.bc_ok = have.textureCompressionBC ? 1 : 0;
    /* The depth bounds test: a deferred renderer bounds its light pass to
     * the geometry and its sky to the far plane with it. Optional in
     * Vulkan; without it the test stays off, as before. */
    want.depthBounds = have.depthBounds;
    s_vk.depth_bounds_ok = have.depthBounds ? 1 : 0;
    /* Per-target colour mask and blend enable (an MRT set's targets B..D
     * have their own); without it every target takes target A's. */
    want.independentBlend = have.independentBlend;
    s_vk.indep_blend_ok = have.independentBlend ? 1 : 0;
    /* Antialiased surfaces are drawn multisampled with every sample shaded
     * (vk_ms_*), which needs sample-rate shading. */
    want.sampleRateShading = have.sampleRateShading;
    s_vk.sample_shading_ok = have.sampleRateShading ? 1 : 0;
    /* ANTI_ALIASING_CONTROL's alpha to one (rsx_vk_ms_key.h), single-sampled draws included;
     * without the feature it is reported and ignored. */
    want.alphaToOne = have.alphaToOne;
    s_vk.a2one_ok = have.alphaToOne ? 1 : 0;
    {
        VkPhysicalDeviceProperties dp;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &dp);
        s_vk.ms_counts = dp.limits.framebufferColorSampleCounts & dp.limits.framebufferDepthSampleCounts &
                         dp.limits.sampledImageColorSampleCounts & dp.limits.sampledImageDepthSampleCounts;
        s_vk.std_sample_loc = dp.limits.standardSampleLocations ? 1 : 0;
    }
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .pNext = s_pcc_ok ? &pcc : NULL,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = n_dev_exts,
                               .ppEnabledExtensionNames = n_dev_exts ? dev_exts : NULL,
                               .pEnabledFeatures = &want };
    VK_CHECK(pvkCreateDevice(s_vk.phys, &dci, NULL, &s_vk.device), "vkCreateDevice");
    if (vk_load_device_functions()) return -1;
    vk_pipe_cache_open();
    if (s_vk.windowed && vk_load_wsi_device_functions())
        vk_window_drop("the driver has no swapchain functions");
    pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 0, &s_vk.queue);

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.fence), "vkCreateFence");
    /* The present's own (see vk_state). */
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.present_pool), "vkCreateCommandPool");
    cai.commandPool = s_vk.present_pool;
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.present_cmd), "vkAllocateCommandBuffers");
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.present_fence), "vkCreateFence");
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.window_fence), "vkCreateFence");

    if (vk_pick_depth_format()) return -1;
    if (vk_create_image(&s_vk.color, VK_FORMAT_R8G8B8A8_UNORM, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    if (vk_create_image(&s_vk.depth, s_vk.depth_format, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, s_vk.depth_aspect)) return -1;
    if (vk_create_host_buffer(&s_vk.readback, (VkDeviceSize)s_vk.width * s_vk.height * 4u,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return -1;
    if (vk_create_render_pass()) return -1;
    if (vk_create_pipeline_objects()) return -1;
    if (vk_guest_init()) {
        VK_LOG("guest programs: setup failed, fixed-function path only\n");
        vk_guest_shutdown();
    }

    /* Both targets UNDEFINED -> GENERAL once. Colour starts opaque black so a
     * present before the first clear reads defined memory; depth starts at
     * the FAR plane, not zero -- zero is the near plane, and a guest that
     * enables LESS before its first depth clear would draw nothing (the
     * null backend makes the same choice). */
    if (vk_begin()) return -1;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageSubresourceRange dr = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &dr);
    if (vk_submit_and_wait()) return -1;

    if (s_vk.windowed) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sem_acquire) != VK_SUCCESS ||
            vk_create_swapchain() != 0)
            vk_window_drop("the swapchain could not be created");
    }
    return 0;
}

int rsx_vulkan_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_vk, 0, sizeof s_vk);
    if (vk_init_all(width, height, title)) {
        rsx_vulkan_backend_shutdown();
        return -1;
    }
    /* One path at a time: the FIFO walker feeds both the rsx_state vtable
     * and the register-file engine, so registering both would record every
     * draw twice (the rule the Metal backend's init follows).
     *
     * With guest programs on, the engine is the default -- as it became
     * Metal's once every host mode passed through it. It builds every
     * pipeline from the guest's programs, so without them it has nothing to
     * draw with, and the vtable's fixed-function path stays the default.
     * Either way PS3RECOMP_RSX_ENGINE=dispatch|vtable overrides. */
    rsx_draw_engine_set_backend(rsx_backend_queue_wrap(&s_vk_engine_backend));   /* RSX_BE_QUEUE */
    rsx_draw_engine_set_default(s_g.on ? 1 : 0);
    if (rsx_draw_engine_enabled() && rsx_draw_engine_init(s_vk.width, s_vk.height) == 0)
        s_vk.eng_active = 1;
    else
        rsx_set_backend(&s_vulkan_backend);
    VK_LOG("%s path\n", s_vk.eng_active ? "register-file draw engine" : "vtable");
    VK_LOG("offscreen target %ux%u ready, depth format %d (%s)\n",
           s_vk.width, s_vk.height, (int)s_vk.depth_format, title ? title : "");
    return 0;
}

/* The present thread: the second half of each present (waiting for the
 * frame's GPU work, the readback, the window's acquire, blit and present)
 * on a thread of its own, started as soon as the first half has submitted.
 * Run on the walker's thread it held the walker 1.2-1.7 ms a frame, at the
 * start of the next frame's present, and the guest's fences with it.
 * present_mu keeps it to one present at a time: a frame that comes before the
 * thread has finished the last completes it first, as without the thread.
 * PS3RECOMP_VK_PRESENT_THREAD=0 finishes on the walker's thread again. */
static struct {
    int on, quit;
#ifdef _WIN32
    HANDLE thread, ev;
#else
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int pending;
#endif
} s_pt;

#ifdef _WIN32
static DWORD WINAPI vk_present_thread(LPVOID arg)
#else
static void* vk_present_thread(void* arg)
#endif
{
    (void)arg;
    for (;;) {
#ifdef _WIN32
        WaitForSingleObject(s_pt.ev, INFINITE);
#else
        pthread_mutex_lock(&s_pt.mu);
        while (!s_pt.pending && !s_pt.quit) pthread_cond_wait(&s_pt.cv, &s_pt.mu);
        s_pt.pending = 0;
        pthread_mutex_unlock(&s_pt.mu);
#endif
        if (__atomic_load_n(&s_pt.quit, __ATOMIC_ACQUIRE)) break;
        rsx_vulkan_backend_present_finish();
    }
    return 0;
}

static void vk_present_thread_kick(void)
{
#ifdef _WIN32
    SetEvent(s_pt.ev);
#else
    pthread_mutex_lock(&s_pt.mu);
    s_pt.pending = 1;
    pthread_cond_signal(&s_pt.cv);
    pthread_mutex_unlock(&s_pt.mu);
#endif
}

/* Started on the first present that has a second half to hand over. */
static int vk_present_thread_on(void)
{
    if (s_pt.on) return s_pt.on > 0;
    const char* e = getenv("PS3RECOMP_VK_PRESENT_THREAD");
    s_pt.on = -1;
    if (e && *e == '0') return 0;
#ifdef _WIN32
    s_pt.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_pt.thread = s_pt.ev ? CreateThread(NULL, 0, vk_present_thread, NULL, 0, NULL) : NULL;
    if (s_pt.thread) s_pt.on = 1;
#else
    pthread_mutex_init(&s_pt.mu, NULL);
    pthread_cond_init(&s_pt.cv, NULL);
    if (pthread_create(&s_pt.thread, NULL, vk_present_thread, NULL) == 0) s_pt.on = 1;
#endif
    if (s_pt.on < 0) VK_LOG("present thread could not start: presents finish on the walker's thread\n");
    return s_pt.on > 0;
}

static void vk_present_thread_stop(void)
{
    if (s_pt.on <= 0) return;
    __atomic_store_n(&s_pt.quit, 1, __ATOMIC_RELEASE);
    vk_present_thread_kick();
#ifdef _WIN32
    WaitForSingleObject(s_pt.thread, INFINITE);
    CloseHandle(s_pt.thread);
    CloseHandle(s_pt.ev);
#else
    pthread_join(s_pt.thread, NULL);
#endif
    s_pt.on = 0;
    s_pt.quit = 0;
}

void rsx_vulkan_backend_shutdown(void)
{
    vk_present_thread_stop();
    rsx_vulkan_backend_present_finish();   /* a host that began one and quit */
    vk_record_close();
    if (rsx_get_backend() == &s_vulkan_backend) rsx_set_backend(NULL);
    if (s_vk.eng_active) { rsx_draw_engine_shutdown(); s_vk.eng_active = 0; }
    rsx_draw_engine_set_backend(NULL);
    rsx_backend_queue_wrap(NULL);
    if (s_vk.windowed && s_vk.swapchain && s_vk.presented && s_vk.hold_seconds > 0.0) {
        VK_LOG("holding the last frame on screen for %.1f s "
               "(Esc or closing the window ends it early)\n", s_vk.hold_seconds);
        const unsigned long long end = vk_ticks_ms() + (unsigned long long)(s_vk.hold_seconds * 1000.0);
        while (s_vk.windowed && vk_ticks_ms() < end) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();         /* FIFO: paced by the display */
        }
    }
    if (s_vk.windowed || s_vk.window) vk_window_drop(NULL);
    if (s_vk.device) {
        vk_device_idle();
        vk_guest_shutdown();
        for (int i = 0; i < VK_PIPELINE_SLOTS; i++)
            if (s_vk.pipelines[i]) pvkDestroyPipeline(s_vk.device, s_vk.pipelines[i], NULL);
        if (s_vk.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_vk.pipe_layout, NULL);
        if (s_vk.pipe_cache) {
            vk_pipe_cache_save();
            pvkDestroyPipelineCache(s_vk.device, s_vk.pipe_cache, NULL);
        }
        if (s_vk.desc_pool)   pvkDestroyDescriptorPool(s_vk.device, s_vk.desc_pool, NULL);
        if (s_vk.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_vk.set_layout, NULL);
        if (s_vk.sampler)     pvkDestroySampler(s_vk.device, s_vk.sampler, NULL);
        for (u32 i = 0; i < s_vk.samp_count; i++)
            pvkDestroySampler(s_vk.device, s_vk.samp_cache[i].s, NULL);
        if (s_vk.vs)          pvkDestroyShaderModule(s_vk.device, s_vk.vs, NULL);
        if (s_vk.fs)          pvkDestroyShaderModule(s_vk.device, s_vk.fs, NULL);
        if (s_vk.framebuffer) pvkDestroyFramebuffer(s_vk.device, s_vk.framebuffer, NULL);
        if (s_vk.render_pass) pvkDestroyRenderPass(s_vk.device, s_vk.render_pass, NULL);
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) vk_destroy_image(&s_vk.tex[u]);
        vk_destroy_image(&s_vk.dummy);
        vk_destroy_image(&s_vk.depth);
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.vertices);
        vk_destroy_buffer(&s_vk.readback);
        if (s_vk.fence) pvkDestroyFence(s_vk.device, s_vk.fence, NULL);
        if (s_vk.pool)  pvkDestroyCommandPool(s_vk.device, s_vk.pool, NULL);
        if (s_vk.present_fence) pvkDestroyFence(s_vk.device, s_vk.present_fence, NULL);
        if (s_vk.window_fence)  pvkDestroyFence(s_vk.device, s_vk.window_fence, NULL);
        if (s_vk.present_pool)  pvkDestroyCommandPool(s_vk.device, s_vk.present_pool, NULL);
        pvkDestroyDevice(s_vk.device, NULL);
    }
    if (s_vk.instance && pvkDestroyInstance) pvkDestroyInstance(s_vk.instance, NULL);
#ifdef _WIN32
    if (s_vk.lib) FreeLibrary(s_vk.lib);
#else
    if (s_vk.lib) dlclose(s_vk.lib);
#endif
    free(s_vk.cpu_verts);
    vk_mutex_destroy(&s_vk.queue_mu);
    vk_mutex_destroy(&s_vk.present_mu);
    memset(&s_vk, 0, sizeof s_vk);
}

/* The process's resident memory and its video memory on the device, in MB;
 * -1 where the host cannot say. The VRAM figure is the one Task Manager
 * shows (the adapter's local segment, this process only), so it includes
 * the swapchain and the driver's own allocations. */
static long vk_caption_ram_mb(void)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) return -1;
    return (long)(pmc.WorkingSetSize >> 20);
#else
    long pages = 0, resident = 0;
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    int ok = fscanf(f, "%ld %ld", &pages, &resident) == 2;
    fclose(f);
    return ok ? resident * (sysconf(_SC_PAGESIZE) >> 10) >> 10 : -1;
#endif
}

static long vk_caption_vram_mb(void)
{
#ifdef _WIN32
    /* Spelled out so the backend needs no dxguid.lib. */
    static const GUID iid_factory1 = { 0x770aae78, 0xf26f, 0x4dba,
                                       { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
    static const GUID iid_adapter3 = { 0x645967a4, 0x1392, 0x4310,
                                       { 0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd } };
    static IDXGIAdapter3* ad;
    static int tried;
    if (!tried) {
        tried = 1;
        typedef HRESULT (WINAPI *create_fn)(REFIID, void**);
        HMODULE dxgi = LoadLibraryA("dxgi.dll");
        create_fn create = dxgi ? (create_fn)(void*)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
        IDXGIFactory1* fac = NULL;
        if (create && SUCCEEDED(create(&iid_factory1, (void**)&fac))) {
            IDXGIAdapter1* a;
            for (UINT i = 0; !ad && IDXGIFactory1_EnumAdapters1(fac, i, &a) == S_OK; i++) {
                DXGI_ADAPTER_DESC1 d;
                if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &d)) &&
                    d.VendorId == s_vk.vendor_id && d.DeviceId == s_vk.device_id)
                    IDXGIAdapter1_QueryInterface(a, &iid_adapter3, (void**)&ad);
                IDXGIAdapter1_Release(a);
            }
            IDXGIFactory1_Release(fac);
        }
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO mi;
    if (!ad || FAILED(IDXGIAdapter3_QueryVideoMemoryInfo(ad, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)))
        return -1;
    return (long)(mi.CurrentUsage >> 20);
#else
    return -1;
#endif
}

/* Every 0.5 s (rsx_caption_fps.h): presented frames per second, memory in
 * use, the draws of the last frame and the guest resolution, after the title
 * -- the caption RPCS3 and the null backend show. Called on the window's own
 * thread. */
static void vk_caption_tick(void)
{
    if (!rsx_caption_fps_tick(&s_vk.caption_fps, vk_ticks_us(), s_vk.frames)) return;
    const double fps = s_vk.caption_fps.fps;
    char mem[64], vram[32];
    const long ram_mb = vk_caption_ram_mb(), vram_mb = vk_caption_vram_mb();
    if (vram_mb >= 0) snprintf(vram, sizeof vram, " | VRAM: %ld MB", vram_mb);
    else vram[0] = '\0';
    if (ram_mb >= 0) snprintf(mem, sizeof mem, " | RAM: %ld MB%s", ram_mb, vram);
    else snprintf(mem, sizeof mem, "%s", vram);
    char tb[320];
    /* After the resolution: the antialiasing of the frames since the last update
     * (rsx_caption_msaa.h): the draw engine's forced mode, or the game's own. */
    const char* msaa = s_vk.eng_active ? rsx_draw_engine_msaa_caption() : "MSAA off";
    snprintf(tb, sizeof tb, "%s | FPS: %.2f%s | draws: %u | %ux%u | %s", s_vk.title, fps, mem,
             s_vk.eng_active ? rsx_draw_engine_last_draws() : 0u, s_vk.width, s_vk.height, msaa);
#ifdef _WIN32
    SetWindowTextA(s_vk.window, tb);
#else
    SDL_SetWindowTitle(s_vk.window, tb);
#endif
    /* PS3RECOMP_VK_CAPTION_LOG=1: the same line on stderr every 5 s, for runs
     * nobody watches, and at once when its antialiasing part changes. */
    { static int on = -1; static u32 n; static const char* last;
      if (on < 0) on = vk_env_on("PS3RECOMP_VK_CAPTION_LOG");
      const int changed = last && strcmp(last, msaa) != 0;
      last = msaa;
      if (on && (n++ % 10 == 0 || changed)) fprintf(stderr, "[caption] %s\n", tb); }
}

int rsx_vulkan_backend_pump_messages(void)
{
    /* New pipelines reach the disk within 10 s: a title is often closed by
     * killing it, and the shutdown save never runs then. */
    if (s_vk.pipe_cache_dirty && vk_ticks_ms() - s_vk.pipe_cache_saved_ms >= 10000)
        vk_pipe_cache_save_async();
    if (!s_vk.windowed) return 0;
    vk_caption_tick();
#ifdef _WIN32
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    return s_vk.quit_requested ? -1 : 0;
#else
    int quit = 0;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) quit = 1;
        else if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE) quit = 1;
        else if (e.type == SDL_KEYDOWN && !e.key.repeat &&
                 (e.key.keysym.sym == SDLK_F11 ||
                  (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
            const int full = (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN) != 0;
            SDL_SetWindowFullscreen(s_vk.window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
        }
    }
    return quit ? -1 : 0;
#endif
}

void rsx_vulkan_backend_present(void)
{
    rsx_vulkan_backend_present_begin();
    /* With batches in flight the engine's frame completes (and reaches the
     * window) on the present thread, or else when the next present starts
     * (vk_present_record_begin); the GPU renders it while the walker records
     * the next frame either way. */
    if (!(s_vk.eng_active && s_eb.async)) rsx_vulkan_backend_present_finish();
    else if (vk_present_thread_on()) vk_present_thread_kick();
}

void rsx_vulkan_backend_present_begin(void)
{
    if (!s_vk.device) return;
    VK_FS_CAUSE(PRESENT);
    rsx_backend_queue_drain();   /* queued draws read s_vk.frames */
    s_vk.frames++;
    s_vk.present_split = 1;
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    s_vk.present_split = 0;
}

void rsx_vulkan_backend_present_finish(void)
{
    if (!s_vk.device) return;
    vk_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    vk_mutex_unlock(&s_vk.present_mu);
}

u32 rsx_vulkan_backend_presented_center(void)
{
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_debug_color(void) { return s_vk.clear_argb; }

u32 rsx_vulkan_backend_readback_center(void)
{
    if (s_vk.eng_active) return rsx_draw_engine_readback_center();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_guest_draws(void)
{
    return s_vk.eng_active ? rsx_draw_engine_guest_draws() : s_g.last_draws;
}

int rsx_vulkan_backend_depth_bounds(void)
{
    return s_vk.eng_active && s_vk.depth_bounds_ok;
}

