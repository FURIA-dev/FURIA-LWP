#include "player.h"
#include "expo_compute_spv.h"

#include "../tools/recorder/fury_rec.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <thread>
#include <cstring>
#include <cmath>
#include <map>
#include <tuple>

#ifdef _WIN32
#include <psapi.h>
#endif

// ---- FURY_MEM_LOG -----------------------------------------------------------

#ifdef __ANDROID__
void (*fury_prof_mark)(VkCommandBuffer cmd, uint32_t draw) = nullptr;
bool fury_prof_pipeline_stats = false;
#endif

FILE* fury_mem_log()
{
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) { tried = true; if (const char* p = getenv("FURY_MEM_LOG")) f = fopen(p, "a"); }
    return f;
}

#ifndef _WIN32
// Elsewhere (Android): the process's private memory as /proc reads it
// (Private_Clean + Private_Dirty of smaps_rollup, kB), 0 when unreadable; no
// per-process GPU counter (-1).
size_t fury_private_bytes()
{
    FILE* f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) return 0;
    char line[256];
    size_t kb = 0, v = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "Private_Clean: %zu kB", &v) == 1 || sscanf(line, "Private_Dirty: %zu kB", &v) == 1) kb += v;
    fclose(f);
    return kb * 1024;
}

double fury_dedicated_bytes() { return -1; }
#else
size_t fury_private_bytes()
{
    PROCESS_MEMORY_COUNTERS_EX c{};
    c.cb = sizeof c;
    return K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&c, sizeof c) ? c.PrivateUsage : 0;
}

// This process's dedicated GPU memory as Task Manager and Get-Counter show it
// ("\GPU Process Memory(pid_<pid>*)\Dedicated Usage", summed over adapters),
// through pdh.dll loaded on first use; -1 when it cannot be read.
double fury_dedicated_bytes()
{
    typedef LONG(WINAPI * OpenQ)(LPCWSTR, DWORD_PTR, HANDLE*);
    typedef LONG(WINAPI * AddC)(HANDLE, LPCWSTR, DWORD_PTR, HANDLE*);
    typedef LONG(WINAPI * Collect)(HANDLE);
    typedef LONG(WINAPI * GetArr)(HANDLE, DWORD, LPDWORD, LPDWORD, void*);
    static GetArr get = nullptr;
    static Collect collect = nullptr;
    static HANDLE q = nullptr, c = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE m = LoadLibraryW(L"pdh.dll");
        OpenQ open = m ? (OpenQ)(void*)GetProcAddress(m, "PdhOpenQueryW") : nullptr;
        AddC add = m ? (AddC)(void*)GetProcAddress(m, "PdhAddEnglishCounterW") : nullptr;
        collect = m ? (Collect)(void*)GetProcAddress(m, "PdhCollectQueryData") : nullptr;
        get = m ? (GetArr)(void*)GetProcAddress(m, "PdhGetFormattedCounterArrayW") : nullptr;
        wchar_t path[96];
        swprintf(path, 96, L"\\GPU Process Memory(pid_%lu*)\\Dedicated Usage", GetCurrentProcessId());
        if (!open || !add || !collect || !get || open(nullptr, 0, &q) || add(q, path, 0, &c)) get = nullptr;
    }
    if (!get || collect(q)) return -1;
    struct Item { wchar_t* name; DWORD status; DWORD pad; union { LONG l; double d; LONGLONG ll; } v; };   // PDH_FMT_COUNTERVALUE_ITEM_W
    DWORD bytes = 0, n = 0;
    get(c, 0x00000200 /* PDH_FMT_DOUBLE */, &bytes, &n, nullptr);
    if (!bytes) return -1;
    std::vector<uint8_t> buf(bytes);
    if (get(c, 0x00000200, &bytes, &n, buf.data())) return -1;
    double sum = 0;
    for (DWORD i = 0; i < n; i++) sum += ((const Item*)buf.data())[i].v.d;
    return sum;
}
#endif

void fury_mem_stage(const char* what)
{
    FILE* f = fury_mem_log();
    if (!f) return;
    static size_t last = 0;
    static double last_v = 0;
    const size_t now = fury_private_bytes();
    const double v = fury_dedicated_bytes();
    fprintf(f, "stage %-52s private %8.1f MB (%+7.1f)   dedicated VRAM %8.1f MB (%+7.1f)\n", what, now / 1048576.0,
            ((double)now - (double)last) / 1048576.0, v / 1048576.0, (v - last_v) / 1048576.0);
    fflush(f);
    last = now;
    last_v = v;
}

// ---- FURY_TIME_LOG / fury_time_mark ------------------------------------------

void (*fury_time_mark)(const char* what, bool step) = nullptr;

static FILE* fury_time_log()
{
    static FILE* f = nullptr;
    static bool tried = false;
    if (!tried) { tried = true; if (const char* p = getenv("FURY_TIME_LOG")) f = fopen(p, "a"); }
    return f;
}

bool fury_time_on() { return fury_time_mark || fury_time_log(); }

// The time of a scope added to `ms` (and one to `n`) when `on`.
namespace {
struct TimeAdd {
    bool on; double& ms; uint32_t* n; std::chrono::steady_clock::time_point t0;
    TimeAdd(bool on_, double& ms_, uint32_t* n_) : on(on_), ms(ms_), n(n_)
    { if (on) t0 = std::chrono::steady_clock::now(); }
    ~TimeAdd()
    {
        if (!on) return;
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (n) (*n)++;
    }
};
}

void Player::time_stage(const char* what)
{
    char b[320];
    snprintf(b, sizeof b, "%s (within: %u pipelines made %.1f ms, %u images %.1f ms, %u sets %.1f ms)",
             what, time_pipes_, time_pipe_ms_, time_images_, time_image_ms_, time_sets_, time_set_ms_);
    fury_time_stage(b);
    if (!time_pipe_list_.empty()) fury_time_note(("player: the step's pipelines (id:ms, in order):" + time_pipe_list_).c_str());
    time_pipe_list_.clear();
    time_pipe_ms_ = time_image_ms_ = time_set_ms_ = 0;
    time_pipes_ = time_images_ = time_sets_ = 0;
}

static std::chrono::steady_clock::time_point fury_time_last = std::chrono::steady_clock::now();

void fury_time_stage(const char* what)
{
    if (fury_time_mark) { fury_time_mark(what, true); return; }
    FILE* f = fury_time_log();
    if (!f) return;
    const auto now = std::chrono::steady_clock::now();
    fprintf(f, "time %8.2f ms  %s\n", std::chrono::duration<double, std::milli>(now - fury_time_last).count(), what);
    fflush(f);
    fury_time_last = std::chrono::steady_clock::now();
}

void fury_time_note(const char* what)
{
    if (fury_time_mark) { fury_time_mark(what, false); return; }
    FILE* f = fury_time_log();
    if (!f) return;
    const auto t0 = std::chrono::steady_clock::now();
    fprintf(f, "              %s\n", what);
    fflush(f);
    fury_time_last += std::chrono::steady_clock::now() - t0;   // the note's own time is no step's
}

// ---- Gpu ------------------------------------------------------------------

bool Gpu::init(bool want_surface, std::string& err)
{
#ifdef __ANDROID__
    if (!vk_load_global()) { err = "no libvulkan.so"; return false; }
    const char* iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME };
#elif defined(_WIN32)
    if (!vk_load_global()) { err = "no vulkan-1.dll"; return false; }
    const char* iext[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
#else
    if (!vk_load_global()) { err = "no Vulkan loader"; return false; }
    const char* iext[] = { VK_KHR_SURFACE_EXTENSION_NAME };
#endif
    VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "FURIA-LWP";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = want_surface ? 2 : 0;
    ici.ppEnabledExtensionNames = iext;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) { err = "vkCreateInstance failed (needs Vulkan 1.3)"; return false; }
    vk_load_instance(instance);

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(instance, &n, devs.data());
    int best = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
        if (best < 0 || score > 1) { phys = devs[i]; best = score; props = p; if (score == 2) break; }
    }
    if (!phys) { err = "no Vulkan 1.3 device"; return false; }
    vkGetPhysicalDeviceMemoryProperties(phys, &mem);

    vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qf(n);
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, qf.data());
    family = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++)
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { family = i; break; }
    if (family == UINT32_MAX)
        for (uint32_t i = 0; i < n; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    if (family == UINT32_MAX) { err = "no graphics queue"; return false; }
    has_compute = (qf[family].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;

    // As the port's backend picks it: with stencil first, D32 first.
    const VkFormat cand[] = { VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT };
    for (VkFormat f : cand) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(phys, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) { depth_format = f; break; }
    }
    depth_has_stencil = depth_format != VK_FORMAT_D32_SFLOAT;
    // D32 alone, the same 32-bit float depth: for a depth target no drawn
    // draw tests stencil on (Player::build), half the bytes of D32S8.
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_D32_SFLOAT, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((fp.optimalTilingFeatures & need) == need && depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT)
            depth_only_format = VK_FORMAT_D32_SFLOAT;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = family; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    f13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    f2.pNext = &f13;
    f2.features.independentBlend = VK_TRUE;
    VkPhysicalDeviceFeatures2 have2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    vkGetPhysicalDeviceFeatures2(phys, &have2);
    const VkPhysicalDeviceFeatures& have = have2.features;
    sample_shading = have.sampleRateShading == VK_TRUE;
    f2.features.sampleRateShading = have.sampleRateShading;
    // ANTI_ALIASING_CONTROL's alpha to one, where the device has it; without
    // it the port reports and ignores it (rsx_vulkan_backend.c), as here.
    alpha_to_one = have.alphaToOne == VK_TRUE;
    f2.features.alphaToOne = have.alphaToOne;
#ifdef __ANDROID__
    if (fury_prof_pipeline_stats) {   // the profile build's experiments (android/jni/furia_prof.h)
        f2.features.pipelineStatisticsQuery = have.pipelineStatisticsQuery;
        f2.features.depthClamp = have.depthClamp;
    }
#endif
    const char* dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = want_surface ? 1 : 0; dci.ppEnabledExtensionNames = dext;
    if (vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) { err = "vkCreateDevice failed"; return false; }
    vk_load_device(device);
    vkGetDeviceQueue(device, family, 0, &queue);

    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = family;
    vkCreateCommandPool(device, &pci, nullptr, &pool);
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device, &cai, &cmd);
    VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    vkCreateFence(device, &fci, nullptr, &fence);
    return true;
}

void Gpu::destroy()
{
    if (device) {
        vkDeviceWaitIdle(device);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
    device = VK_NULL_HANDLE; instance = VK_NULL_HANDLE;
}

uint32_t Gpu::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const
{
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++)
        if ((bits >> i & 1u) && (mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

void Gpu::begin()
{
    vkResetCommandPool(device, pool, 0);
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
}

void Gpu::submit_wait()
{
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
    vkResetFences(device, 1, &fence);
    vkQueueSubmit(queue, 1, &si, fence);
    vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
}

// ---- RSX state as Vulkan (ps3recomp rsx_vulkan_backend.c) -----------------

static VkBlendFactor gcm_blend_factor(uint32_t f)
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
static VkBlendOp gcm_blend_op(uint32_t e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;
    }
}
static VkCompareOp gcm_compare(uint32_t f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp gcm_stencil_op(uint32_t op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}
static VkSamplerAddressMode gcm_wrap(uint32_t w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;   // 3, 5..8
    }
}
static VkFormat be_format(uint32_t f)   // rsx_be_format
{
    switch (f) {
    case 1:  return VK_FORMAT_R8_UNORM;
    case 2:  return VK_FORMAT_R8G8_UNORM;
    case 3:  return VK_FORMAT_R8G8B8A8_UNORM;
    case 4:  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;   // DXT1..5: blocks as stored
    case 5:  return VK_FORMAT_BC2_UNORM_BLOCK;
    case 6:  return VK_FORMAT_BC3_UNORM_BLOCK;
    case 7:  return VK_FORMAT_R16_UNORM;
    case 8:  return VK_FORMAT_R16G16_UNORM;
    case 9:  return VK_FORMAT_R16G16_SFLOAT;
    case 10: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 11: return VK_FORMAT_R32_SFLOAT;
    case 12: return VK_FORMAT_R32G32B32A32_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}
// Bytes per texel, or per 4x4 block for the BC formats (format_block).
static bool format_block(VkFormat f)
{
    return f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || f == VK_FORMAT_BC2_UNORM_BLOCK || f == VK_FORMAT_BC3_UNORM_BLOCK;
}
static uint32_t format_bytes(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return 8;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC3_UNORM_BLOCK: return 16;
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_UNORM: return 2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 4;
    }
}
static VkComponentSwizzle sel_swizzle(uint32_t s)
{
    switch (s) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case REC_SEL_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}

// The sRGB format reading the same bytes (the backend's vk_srgb_twin).
static VkFormat srgb_twin(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:       return VK_FORMAT_R8G8B8A8_SRGB;
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK:      return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK:      return VK_FORMAT_BC3_SRGB_BLOCK;
    default:                             return VK_FORMAT_UNDEFINED;
    }
}

// rsx_be_render_state field indices (rec_pipeline.rs)
enum { RS_ALPHA_TEST, RS_ALPHA_FUNC, RS_ALPHA_REF, RS_ALPHA_REF_FMT, RS_BLEND, RS_SF_RGB, RS_DF_RGB,
       RS_SF_A, RS_DF_A, RS_EQ_RGB, RS_EQ_A, RS_DEPTH_TEST, RS_DEPTH_WRITE, RS_DEPTH_FUNC, RS_CULL,
       RS_CULL_FACE, RS_FRONT_FACE, RS_COLOR_MASK, RS_COLOR_MASK_MRT, RS_BLEND_MRT, RS_RT_FP16,
       RS_STENCIL, RS_STENCIL2, RS_DEPTH_BOUNDS, RS_S_FUNC, RS_S_FUNC_MASK, RS_S_WRITE_MASK, RS_S_FAIL,
       RS_S_ZFAIL, RS_S_ZPASS, RS_BS_FUNC, RS_BS_FAIL, RS_BS_ZFAIL, RS_BS_ZPASS };

// ---- Player ---------------------------------------------------------------

static bool has_stencil(VkFormat f)
{
    return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT ||
           f == VK_FORMAT_S8_UINT;
}

static const uint32_t kTextureBinding = 16, kSamplerBinding = 48;   // rsx_shader_spirv.h

static void img_barrier(VkCommandBuffer c, VkImage img, VkImageAspectFlags aspect,
                        uint32_t base_mip, uint32_t mip_cnt,
                        VkImageLayout old_l, VkImageLayout new_l,
                        VkPipelineStageFlags src_st, VkAccessFlags src_ac,
                        VkPipelineStageFlags dst_st, VkAccessFlags dst_ac)
{
    VkImageMemoryBarrier ib{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.oldLayout = old_l;
    ib.newLayout = new_l;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = { aspect, base_mip, mip_cnt, 0, 1 };
    ib.srcAccessMask = src_ac;
    ib.dstAccessMask = dst_ac;
    vkCmdPipelineBarrier(c, src_st, dst_st, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

static VkImageLayout rest_layout_of(VkImageAspectFlags aspect)
{
    return (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
               ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
               : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

static void begin_render_barriers(VkCommandBuffer c,
                                  uint32_t nca, const VkImage* ca_img, const uint32_t* ca_mip,
                                  const VkRenderingAttachmentInfo* ca,
                                  bool with_depth, VkImage da_img, VkImageAspectFlags da_aspect,
                                  const VkRenderingAttachmentInfo& da)
{
    VkImageMemoryBarrier bs[5];
    uint32_t nb = 0;
    for (uint32_t i = 0; i < nca; i++) {
        VkImageMemoryBarrier& b = bs[nb++];
        b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD
                          ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                          : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ca_img[i];
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, ca_mip[i], 1, 0, 1 };
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (with_depth && da_img) {
        VkImageMemoryBarrier& b = bs[nb++];
        b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = da.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD
                          ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                          : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = da_img;
        b.subresourceRange = { da_aspect, 0, 1, 0, 1 };
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (!nb) return;
    const VkPipelineStageFlags src_st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        (with_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : 0u);
    const VkPipelineStageFlags dst_st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        (with_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : 0u);
    vkCmdPipelineBarrier(c, src_st, dst_st, 0, 0, nullptr, 0, nullptr, nb, bs);
}

static void end_render_barriers(VkCommandBuffer c,
                                uint32_t nca, const VkImage* ca_img, const uint32_t* ca_mip,
                                bool with_depth, VkImage da_img, VkImageAspectFlags da_aspect)
{
    VkImageMemoryBarrier bs[5];
    uint32_t nb = 0;
    for (uint32_t i = 0; i < nca; i++) {
        VkImageMemoryBarrier& b = bs[nb++];
        b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ca_img[i];
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, ca_mip[i], 1, 0, 1 };
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                          VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (with_depth && da_img) {
        VkImageMemoryBarrier& b = bs[nb++];
        b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = da_img;
        b.subresourceRange = { da_aspect, 0, 1, 0, 1 };
        b.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (!nb) return;
    const VkPipelineStageFlags src_st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        (with_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : 0u);
    const VkPipelineStageFlags dst_st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        (with_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : 0u);
    vkCmdPipelineBarrier(c, src_st, dst_st, 0, 0, nullptr, 0, nullptr, nb, bs);
}

Player::~Player()
{
    premake_join();   // its pipelines into the maps, destroyed below
    if (!g.device) return;
    vkDeviceWaitIdle(g.device);
    auto free_image = [&](Image& im) {
        if (im.zview) vkDestroyImageView(g.device, im.zview, nullptr);
        if (im.view) vkDestroyImageView(g.device, im.view, nullptr);
        if (im.img) vkDestroyImage(g.device, im.img, nullptr);
        if (im.mem) vkFreeMemory(g.device, im.mem, nullptr);
    };
    for (auto& kv : objs_) {
        if (kv.second.kind == 3 || kv.second.alias_parent != 0) {
            if (kv.second.im.view) vkDestroyImageView(g.device, kv.second.im.view, nullptr);
        } else {
            free_image(kv.second.im);
        }
        free_image(kv.second.ms);
    }
    free_image(dummy_);
    for (auto& kv : pipes_) for (auto& pv : kv.second.p) if (pv.second) vkDestroyPipeline(g.device, pv.second, nullptr);
    for (auto& kv : ms_pipes_) if (kv.second) vkDestroyPipeline(g.device, kv.second, nullptr);
    for (auto& kv : samplers_) vkDestroySampler(g.device, kv.second, nullptr);
    for (VkPipeline p : { expo_p0_, expo_p1_, expo_pt_ }) if (p) vkDestroyPipeline(g.device, p, nullptr);
    if (expo_smp_) vkDestroySampler(g.device, expo_smp_, nullptr);
    if (expo_dpool_) vkDestroyDescriptorPool(g.device, expo_dpool_, nullptr);
    if (expo_layout_) vkDestroyPipelineLayout(g.device, expo_layout_, nullptr);
    if (expo_dsl_) vkDestroyDescriptorSetLayout(g.device, expo_dsl_, nullptr);
    if (dpool_) vkDestroyDescriptorPool(g.device, dpool_, nullptr);
    if (layout_) vkDestroyPipelineLayout(g.device, layout_, nullptr);
    if (dsl_) vkDestroyDescriptorSetLayout(g.device, dsl_, nullptr);
    for (Buffer* b : { &ring_, &static_, &stage_, &dyn_, &inst_buf_, &read_buf_, &expo_ubo_, &expo_buf_a_, &expo_buf_b_ })
        if (b->buf) { vkDestroyBuffer(g.device, b->buf, nullptr); vkFreeMemory(g.device, b->mem, nullptr); }
    if (frame_pool_) vkDestroyCommandPool(g.device, frame_pool_, nullptr);
    if (inst_pool_) vkDestroyCommandPool(g.device, inst_pool_, nullptr);
}

static bool read_file(const std::string& path, std::vector<uint8_t>& out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); out.resize((size_t)ftell(f)); fseek(f, 0, SEEK_SET);
    const bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

bool Player::load(const std::string& rec_path, const std::string& spv_path, std::string& err, VkDeviceSize ring_bytes)
{
    std::vector<uint8_t> spv;
    mem_on_ = fury_mem_log() != nullptr;
    time_on_ = fury_time_on();
    if (mem_on_) fury_mem_stage("player: load");
    if (time_on_) fury_time_stage("player: load");
    if (!read_file(rec_path, rec_) || rec_.size() < 8 || memcmp(rec_.data(), "FREC", 4)) { err = "cannot read " + rec_path; return false; }
    uint32_t ver; memcpy(&ver, &rec_[4], 4);
    if (ver != FREC_VERSION) { err = rec_path + ": frame.rec version " + std::to_string(ver); return false; }
    if (!read_file(spv_path, spv) || spv.size() < 8 || memcmp(spv.data(), "FSPV", 4)) { err = "cannot read " + spv_path; return false; }
    const uint32_t* w = (const uint32_t*)(spv.data() + 4);
    uint32_t n = *w++;
    for (uint32_t i = 0; i < n; i++) {
        Pipe& p = pipes_[w[0]];
        p.vs.assign(w + 3, w + 3 + w[1]);
        p.ps.assign(w + 3 + w[1], w + 3 + w[1] + w[2]);
        w += 3 + w[1] + w[2];
    }
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        if (op == REC_PIPELINE) {
            uint32_t id; memcpy(&id, &rec_[o + 8], 4);
            if (!pipes_.count(id)) { err = "pipeline " + std::to_string(id) + " has no SPIR-V"; return false; }
            pipes_[id].rec = &rec_[o + 8];
        }
        o += 8 + bytes;
    }
    if (mem_on_) {
        mem_rec_bytes_ = rec_.capacity(); mem_spv_file_ = spv.capacity(); mem_spv_entries_ = n;
        for (auto& kv : pipes_) mem_spirv_ += 4 * (kv.second.vs.capacity() + kv.second.ps.capacity());
        fury_mem_stage("player: record and SPIR-V read");
    }
    if (time_on_) fury_time_stage("player: record and SPIR-V read");

    // set 0: VPConst b0, PSConstants b1, rsx_tex[16] t0, rsx_samp[16] s0 (rsx_shader_spirv.h)
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[4] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr },
        { kTextureBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
        { kSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr } };
    VkDescriptorSetLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 4; lci.pBindings = b;
    vkCreateDescriptorSetLayout(g.device, &lci, nullptr, &dsl_);
    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1; plci.pSetLayouts = &dsl_;
    vkCreatePipelineLayout(g.device, &plci, nullptr, &layout_);
    // One set per draw: the layout with OnEnable's start effect has ~1070
    // draws (two strip alternatives of 501).
    VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * 2048 },
                                   { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16 * 2048 },
                                   { VK_DESCRIPTOR_TYPE_SAMPLER, 16 * 2048 } };
    VkDescriptorPoolCreateInfo dpci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = 2048; dpci.poolSizeCount = 3; dpci.pPoolSizes = ps;
    vkCreateDescriptorPool(g.device, &dpci, nullptr, &dpool_);
    if (mem_on_) fury_mem_stage("player: layouts and descriptor pool (2048 sets)");

    mem_what_ = "ring: uploads (host)"; mem_obj_ = 0;
    if (!make_buffer(ring_, ring_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT)) { err = "ring buffer"; return false; }
    g.begin();
    cmd_ = g.cmd;
    // What an unbound unit samples: 1x1 magenta, as the port's backend.
    mem_what_ = "dummy: unbound units";
    make_image(dummy_, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, false);
    const uint8_t magenta[4] = { 255, 0, 255, 255 };
    upload(dummy_, 0, 0, 0, 1, 1, magenta, 4);
    g.submit_wait();
    if (mem_on_) fury_mem_stage("player: ring and dummy");
    if (time_on_) fury_time_stage("player: layouts, pool, ring, dummy");
    return true;
}

bool Player::make_buffer(Buffer& bf, VkDeviceSize size, VkBufferUsageFlags usage, bool device_local)
{
    VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = size; bci.usage = usage;
    if (vkCreateBuffer(g.device, &bci, nullptr, &bf.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g.device, bf.buf, &mr);
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = g.memory_type(mr.memoryTypeBits, device_local ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
                                        : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const size_t p0 = mem_on_ ? fury_private_bytes() : 0;
    if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(g.device, &mai, nullptr, &bf.mem) != VK_SUCCESS) return false;
    vkBindBufferMemory(g.device, bf.buf, bf.mem, 0);
    if (!device_local) vkMapMemory(g.device, bf.mem, 0, VK_WHOLE_SIZE, 0, (void**)&bf.map);
    if (mem_on_) {
        const long long dp = (long long)fury_private_bytes() - (long long)p0;
        mem_priv_alloc_ += dp;
        MemRec r; r.what = mem_what_; r.obj = mem_obj_; r.bytes = mr.size; r.device = device_local; r.mem = bf.mem;
        r.priv = dp;
        mem_.push_back(r);
    }
    bf.size = size; bf.used = 0;
    return true;
}

bool Player::make_image(Image& im, VkFormat fmt, uint32_t w, uint32_t h, uint32_t mips, bool target,
                        VkSampleCountFlagBits samples, bool allow_mutable)
{
    const TimeAdd timed(time_on_, time_image_ms_, &time_images_);
    const bool depth = fmt == g.depth_format || (fmt == g.depth_only_format && fmt != VK_FORMAT_UNDEFINED);
    VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D; ici.format = fmt; ici.extent = { w, h, 1 };
    ici.mipLevels = mips; ici.arrayLayers = 1; ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    // Only set MUTABLE_FORMAT when an sRGB view actually aliases this image; omitting
    // it preserves hardware lossless compression (NVIDIA/AMD DCC, Qualcomm Adreno UBWC).
    if (allow_mutable && srgb_twin(fmt) != VK_FORMAT_UNDEFINED && samples == VK_SAMPLE_COUNT_1_BIT)
        ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   // REC_SRGB_VIEW
    ici.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT
              : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                (target ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    if (vkCreateImage(g.device, &ici, nullptr, &im.img) != VK_SUCCESS) return false;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(g.device, im.img, &mr);
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = g.memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    const size_t p0 = mem_on_ ? fury_private_bytes() : 0;
    if (vkAllocateMemory(g.device, &mai, nullptr, &im.mem) != VK_SUCCESS) return false;
    vkBindImageMemory(g.device, im.img, im.mem, 0);
    if (mem_on_) {
        const long long dp = (long long)fury_private_bytes() - (long long)p0;
        mem_priv_alloc_ += dp;
        MemRec r; r.what = mem_what_; r.obj = mem_obj_; r.bytes = mr.size; r.device = true; r.mem = im.mem;
        r.priv = dp;
        r.fmt = fmt; r.w = w; r.h = h; r.mips = mips; r.samples = (uint32_t)samples;
        mem_.push_back(r);
    }
    im.fmt = fmt; im.w = w; im.h = h; im.rec_w = w; im.rec_h = h; im.mips = mips; im.base_mip = 0; im.samples = samples;
    im.aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)
                      : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vci.image = im.img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = fmt;
    vci.subresourceRange = { im.aspect, 0, mips, 0, 1 };
    vkCreateImageView(g.device, &vci, nullptr, &im.view);
    if (depth) {   // what the antialiasing conversions sample
        VkImageViewCreateInfo zci = vci;
        zci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCreateImageView(g.device, &zci, nullptr, &im.zview);
    }
    // Canonical resting layout: SHADER_READ_ONLY_OPTIMAL (color) or DEPTH_STENCIL_READ_ONLY_OPTIMAL (depth).
    img_barrier(g.cmd, im.img, im.aspect, 0, mips,
                VK_IMAGE_LAYOUT_UNDEFINED, rest_layout_of(im.aspect),
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT);
    return true;
}

VkDeviceSize Player::ring_alloc(VkDeviceSize bytes, VkDeviceSize align)
{
    VkDeviceSize at = (ring_.used + align - 1) / align * align;
    if (at + bytes > ring_.size) {   // full: let the GPU catch up, then reuse it all
        g.submit_wait(); g.begin();
        at = 0;
    }
    ring_.used = at + bytes;
    return at;
}

void Player::copy_image(VkCommandBuffer c, const Image& from, const Image& to)
{
    if (from.img == to.img && from.base_mip == to.base_mip) return;
    const VkPipelineStageFlags pre_st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkImageMemoryBarrier pre[2]{};
    pre[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[0].oldLayout = rest_layout_of(from.aspect);
    pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre[0].srcQueueFamilyIndex = pre[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[0].image = from.img;
    pre[0].subresourceRange = { from.aspect, from.base_mip, 1, 0, 1 };
    pre[0].srcAccessMask = 0;
    pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    pre[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    pre[1].srcQueueFamilyIndex = pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre[1].image = to.img;
    pre[1].subresourceRange = { to.aspect, to.base_mip, 1, 0, 1 };
    pre[1].srcAccessMask = 0;
    pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(c, pre_st, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);

    VkImageCopy r{};
    r.srcSubresource = { from.aspect, from.base_mip, 0, 1 };
    r.dstSubresource = { to.aspect, to.base_mip, 0, 1 };
    r.extent = { from.w, from.h, 1 };
    vkCmdCopyImage(c, from.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);

    VkImageMemoryBarrier post[2]{};
    post[0] = pre[0];
    post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post[0].newLayout = rest_layout_of(from.aspect);
    post[0].srcAccessMask = 0;
    post[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    post[1] = pre[1];
    post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    post[1].newLayout = rest_layout_of(to.aspect);
    post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    post[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, pre_st, 0, 0, nullptr, 0, nullptr, 2, post);
}

bool Player::adopt_targets(const Player& old, std::string& err)
{
    if (!frame_cmd_ || !old.frame_cmd_) { err = "adopt_targets: both players must be prepared"; return false; }
    if (old.read_at_ != read_at_ || old.read_buf_.size != read_buf_.size) { err = "adopt_targets: the reads differ"; return false; }
    std::vector<uint32_t> ids = written_;
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    g.begin();
    for (uint32_t id : ids) {
        auto a = objs_.find(id);
        auto b = old.objs_.find(id);
        if (a == objs_.end() || a->second.kind != 2 || a->second.alias_parent != 0) continue;
        if (b == old.objs_.end() || b->second.kind != 2 || b->second.alias_parent != 0) continue;   // never made there: as created
        Obj& to = a->second;
        const Obj& from = b->second;
        if (from.im.w != to.im.w || from.im.h != to.im.h || from.im.fmt != to.im.fmt || !!from.ms.img != !!to.ms.img ||
            (to.ms.img && (from.ms.samples != to.ms.samples || from.sx != to.sx || from.sy != to.sy))) {
            err = "adopt_targets: target " + std::to_string(id) + " differs between the players";
            g.submit_wait();
            return false;
        }
        copy_image(g.cmd, from.im, to.im);
        if (to.ms.img) copy_image(g.cmd, from.ms, to.ms);
    }
    g.submit_wait();
    if (read_buf_.map && read_buf_.size) memcpy(read_buf_.map, old.read_buf_.map, (size_t)read_buf_.size);
    return true;
}

void Player::barrier(VkCommandBuffer c)
{
    if (!c) c = cmd_;
    VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(c,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                         VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
}

void Player::flush_clear(Obj& ob, VkCommandBuffer c)
{
    if (!ob.pending_clear) return;
    ob.pending_clear = false;
    const VkImageSubresourceRange r{ VK_IMAGE_ASPECT_COLOR_BIT, ob.im.base_mip, 1, 0, 1 };
    const VkPipelineStageFlags st = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    img_barrier(c, ob.im.img, VK_IMAGE_ASPECT_COLOR_BIT, ob.im.base_mip, 1,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                st, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdClearColorImage(c, ob.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &ob.clear_val, 1, &r);
    img_barrier(c, ob.im.img, VK_IMAGE_ASPECT_COLOR_BIT, ob.im.base_mip, 1,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                st, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    if (ob.ms.img) {
        const VkImageSubresourceRange rm{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        img_barrier(c, ob.ms.img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    st, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdClearColorImage(c, ob.ms.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &ob.clear_val, 1, &rm);
        img_barrier(c, ob.ms.img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    st, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        ob.ms_state = MS_SYNC;
    }
}

void Player::upload(Image& im, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    const uint8_t* rows, uint32_t row_bytes)
{
    const bool block = format_block(im.fmt);
    const uint32_t bpp = format_bytes(im.fmt), units = block ? (w + 3) / 4 : w, nrows = block ? (h + 3) / 4 : h;
    const uint32_t tight = units * bpp;
    const VkDeviceSize at = ring_alloc((VkDeviceSize)tight * nrows, 16);
    for (uint32_t r = 0; r < nrows; r++) memcpy(ring_.map + at + (size_t)r * tight, rows + (size_t)r * row_bytes, tight);
    const uint32_t amip = im.base_mip + mip;
    const bool full = (x == 0 && y == 0 && w == std::max(1u, im.w >> mip) && h == std::max(1u, im.h >> mip));
    const VkImageLayout rl = rest_layout_of(im.aspect);
    img_barrier(g.cmd, im.img, im.aspect, amip, 1,
                full ? VK_IMAGE_LAYOUT_UNDEFINED : rl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy c{};
    c.bufferOffset = at;
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, amip, 0, 1 };
    c.imageOffset = { (int32_t)x, (int32_t)y, 0 };
    c.imageExtent = { w, h, 1 };
    vkCmdCopyBufferToImage(g.cmd, ring_.buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    img_barrier(g.cmd, im.img, im.aspect, amip, 1,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rl,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
}

// A bias as a host sampler can take it, within the device's maxSamplerLodBias
// (rsx_sampler_key.h, rsx_sampler_bias_clamp).
static float sampler_bias_clamp(float bias, float max_bias)
{
    if (!(max_bias > 0.0f)) return 0.0f;
    if (bias > max_bias) return max_bias;
    if (bias < -max_bias) return -max_bias;
    return bias;
}

// Keyed as rsx_sampler_key.h's rsx_sampler_key_of: the filter, mip and wrap
// fields, each LOD's top 16 bits, and the LOD bias exact (+0 for either zero).
VkSampler Player::sampler(const rec_unit& u)
{
    uint32_t lo, hi, bias = 0; memcpy(&lo, &u.min_lod, 4); memcpy(&hi, &u.max_lod, 4);
    if (u.lod_bias != 0.0f) memcpy(&bias, &u.lod_bias, 4);
    const uint64_t klo = (uint64_t)u.min_linear | ((uint64_t)u.mag_linear << 1) | ((uint64_t)u.mip_linear << 2) |
                         ((uint64_t)u.mip_present << 3) | ((uint64_t)(u.wrap_s & 0xF) << 4) |
                         ((uint64_t)(u.wrap_t & 0xF) << 8) | ((uint64_t)(u.wrap_r & 0xF) << 12) |
                         ((uint64_t)(lo >> 16) << 16) | ((uint64_t)(hi >> 16) << 32);
    const SamplerKey key{ klo, bias };
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    float min_lod = u.min_lod, max_lod = u.mip_present ? u.max_lod : u.min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = u.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.minFilter = u.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = u.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = gcm_wrap(u.wrap_s); sci.addressModeV = gcm_wrap(u.wrap_t); sci.addressModeW = gcm_wrap(u.wrap_r);
    sci.mipLodBias = sampler_bias_clamp(u.lod_bias, g.props.limits.maxSamplerLodBias);
    sci.minLod = min_lod; sci.maxLod = max_lod;
    sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(g.device, &sci, nullptr, &s);
    samplers_[key] = s;
    return s;
}

// The pipeline variant of a draw at sample-count index si (0: one sample, 1:
// 2, 2: 4) under ANTI_ALIASING_CONTROL `aa` (enable bit 0, alpha to coverage
// bit 4, alpha to one bit 8, sample mask 16-31), as rsx_vk_ms_key.h's
// rsx_vk_ms_key: alpha to coverage when enable and A2C are both set, alpha to
// one on bit 8, both at any sample count; the mask only above one sample.
static uint32_t ms_key_of(uint32_t si, uint32_t aa)
{
    const uint32_t a2c = (aa & 0x11u) == 0x11u ? 0x10u : 0u;
    const uint32_t a2one = aa & 0x100u;
    return si ? (si | a2c | a2one | (aa & 0xFFFF0000u)) : (a2c | a2one);
}

uint64_t Player::pipe_key(bool with_depth, uint32_t ms_key, bool instanced, VkFormat depth_fmt) const
{
    return (uint64_t)ms_key << 1 | (with_depth ? 1u : 0u) | (instanced ? 1ull << 40 : 0u) |
           (depth_fmt != g.depth_format ? 1ull << 41 : 0u);
}

static uint64_t ms_pipe_key(uint32_t op, bool square, VkFormat fmt)
{
    return (uint64_t)op | (square ? 4u : 0u) | (uint64_t)fmt << 8;
}

// A pipeline premake() made, now asked for: kept (premade_ forgets it; the
// keys list it as this build's).
void Player::premade_taken(uint32_t kind, uint32_t id, uint64_t key)
{
    auto it = premade_.find({ kind, id, key });
    if (it == premade_.end()) return;
    keys_.push_back(it->second);
    premade_.erase(it);
}

VkPipeline Player::pipeline(uint32_t id, bool with_depth, uint32_t ms_key, bool instanced, VkFormat depth_fmt)
{
    Pipe& P = pipes_[id];
    if (depth_fmt == VK_FORMAT_UNDEFINED) depth_fmt = g.depth_format;
    const uint64_t pkey = pipe_key(with_depth, ms_key, instanced, depth_fmt);
    auto have = P.p.find(pkey);
    if (have != P.p.end()) { premade_taken(0, id, pkey); return have->second; }
    const size_t p0 = mem_on_ ? fury_private_bytes() : 0;
    const auto tp0 = time_on_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
    const VkPipeline p = make_pipeline(P, id, with_depth, ms_key, instanced, depth_fmt);
    if (time_on_) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp0).count();
        time_pipe_ms_ += ms; time_pipes_++;
        char b[48]; snprintf(b, sizeof b, " %u:%.1f", id, ms);
        time_pipe_list_ += b;
    }
    if (mem_on_) {
        mem_priv_pipes_ += (long long)fury_private_bytes() - (long long)p0;
        MemPipe m; m.id = id; m.draw = mem_draw_; m.key = pkey; m.spirv = 4 * (P.vs.size() + P.ps.size());
        mem_pipes_.push_back(m);
    }
    PipeKey k; k.kind = 0; k.id = id; k.ms_key = ms_key; k.with_depth = with_depth; k.instanced = instanced; k.fmt = depth_fmt;
    keys_.push_back(k);
    P.p[pkey] = p;
    return p;
}

// The pipeline itself (pipeline()'s, premake()'s): reads only P and g, so
// premake's threads may call it at once (the pipeline cache is internally
// synchronised; vkCreate* are free-threaded).
VkPipeline Player::make_pipeline(const Pipe& P, uint32_t id, bool with_depth, uint32_t ms_key, bool instanced,
                                 VkFormat depth_fmt) const
{
    const bool stencil = with_depth && has_stencil(depth_fmt);
    rec_pipeline r; memcpy(&r, P.rec, sizeof r);
    const uint32_t* rs = r.rs;

    VkShaderModule mod[2];
    for (int s = 0; s < 2; s++) {
        const std::vector<uint32_t>& code = s ? P.ps : P.vs;
        VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = code.size() * 4; ci.pCode = code.data();
        vkCreateShaderModule(g.device, &ci, nullptr, &mod[s]);
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, mod[0], "main", nullptr },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, mod[1], "main", nullptr } };
    // One float4 slot per attribute the layout carries, at location = slot.
    VkVertexInputBindingDescription vb{ 0, r.stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[16];
    for (uint32_t s = 0; s < r.layout_count; s++) va[s] = { s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = r.layout_count; vi.pVertexAttributeDescriptions = va;
    // Instanced (Player::instance): the same locations and float4 formats, fed
    // from binding 0 (the 4 corners, per vertex: attribute 3), binding 1
    // (source a, per instance: attributes 0, 1, 2 at 0, 16, 32) and binding 2
    // (source b, per instance: attribute 5, its position). The layouts
    // inst_recorded accepts have no other attribute.
    VkVertexInputBindingDescription ivb[3] = { { 0, 16, VK_VERTEX_INPUT_RATE_VERTEX },
                                               { 1, 48, VK_VERTEX_INPUT_RATE_INSTANCE },
                                               { 2, 48, VK_VERTEX_INPUT_RATE_INSTANCE } };
    if (instanced) {
        bool has_b = false;
        for (uint32_t s = 0; s < r.layout_count; s++) {
            const uint32_t a = r.layout_attrs[s];
            const uint32_t bind = a == 3 ? 0 : a == 5 ? 2 : 1, off = a <= 2 ? a * 16 : 0;
            va[s] = { s, bind, VK_FORMAT_R32G32B32A32_SFLOAT, off };
            has_b |= a == 5;
        }
        vi.vertexBindingDescriptionCount = has_b ? 3 : 2; vi.pVertexBindingDescriptions = ivb;
    }
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo ras{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    ras.polygonMode = VK_POLYGON_MODE_FILL;
    ras.cullMode = !rs[RS_CULL] ? VK_CULL_MODE_NONE
                 : (rs[RS_CULL_FACE] == 0x0404u || rs[RS_CULL_FACE] == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                                 : VK_CULL_MODE_BACK_BIT;
    ras.frontFace = rs[RS_FRONT_FACE] == 0x0901u ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    ras.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    // ms_key (ms_key_of): an antialiased target drawn multisampled, one shade
    // per pixel, coverage and blend per sample; alpha to coverage and alpha to
    // one at any sample count; the sample mask above one sample
    // (rsx_vk_ms_key.h, rsx_vk_ms_state_of; vk_eng_build_ex).
    const uint32_t si = ms_key & 3u;
    const VkSampleMask mask = si ? ms_key >> 16 : 0xFFFFFFFFu;
    ms.rasterizationSamples = si == 2u ? VK_SAMPLE_COUNT_4_BIT : si == 1u ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
    if (si) ms.pSampleMask = &mask;
    ms.alphaToCoverageEnable = (ms_key >> 4) & 1u ? VK_TRUE : VK_FALSE;
    ms.alphaToOneEnable = ((ms_key >> 8) & 1u) && g.alpha_to_one ? VK_TRUE : VK_FALSE;
    if (((ms_key >> 8) & 1u) && !g.alpha_to_one) {
        static std::atomic<bool> said{ false };   // premake's threads
        if (!said.exchange(true)) fprintf(stderr, "player: the device has no alphaToOne; alpha to one is ignored\n");
    }
    auto face = [&](uint32_t func, uint32_t fail, uint32_t zfail, uint32_t zpass) {
        VkStencilOpState s{};
        s.failOp = gcm_stencil_op(fail); s.passOp = gcm_stencil_op(zpass); s.depthFailOp = gcm_stencil_op(zfail);
        s.compareOp = gcm_compare(func); s.compareMask = rs[RS_S_FUNC_MASK] & 0xFF; s.writeMask = rs[RS_S_WRITE_MASK] & 0xFF;
        return s;
    };
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = with_depth && rs[RS_DEPTH_TEST];
    ds.depthWriteEnable = with_depth && rs[RS_DEPTH_TEST] && rs[RS_DEPTH_WRITE];
    ds.depthCompareOp = gcm_compare(rs[RS_DEPTH_FUNC]);
    ds.stencilTestEnable = stencil && rs[RS_STENCIL];
    ds.front = face(rs[RS_S_FUNC], rs[RS_S_FAIL], rs[RS_S_ZFAIL], rs[RS_S_ZPASS]);
    ds.back = rs[RS_STENCIL2] ? face(rs[RS_BS_FUNC], rs[RS_BS_FAIL], rs[RS_BS_ZFAIL], rs[RS_BS_ZPASS]) : ds.front;
    ds.maxDepthBounds = 1.0f;
    // COLOR_MASK: B [0:7], G [8:15], R [16:23], A [24:31]; targets 1..3 their
    // nibble of COLOR_MASK_MRT (A,R,G,B at bits 0..3) and bit of BLEND_ENABLE_MRT.
    VkColorComponentFlags wm = 0;
    if ((rs[RS_COLOR_MASK] >> 16) & 0xFF) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs[RS_COLOR_MASK] >> 8) & 0xFF) wm |= VK_COLOR_COMPONENT_G_BIT;
    if (rs[RS_COLOR_MASK] & 0xFF) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs[RS_COLOR_MASK] >> 24) & 0xFF) wm |= VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendAttachmentState cba[4]{};
    VkFormat cf[4];
    const uint32_t rt_count = r.rt_count ? (r.rt_count > 4 ? 4 : r.rt_count) : 1;
    for (uint32_t t = 0; t < rt_count; t++) {
        VkColorComponentFlags twm = wm;
        bool blend = rs[RS_BLEND] != 0;
        if (t > 0) {
            const uint32_t nib = (rs[RS_COLOR_MASK_MRT] >> (t * 4)) & 0xF;
            twm = 0;
            if (nib & 1) twm |= VK_COLOR_COMPONENT_A_BIT;
            if (nib & 2) twm |= VK_COLOR_COMPONENT_R_BIT;
            if (nib & 4) twm |= VK_COLOR_COMPONENT_G_BIT;
            if (nib & 8) twm |= VK_COLOR_COMPONENT_B_BIT;
            blend = (rs[RS_BLEND_MRT] >> t) & 1;
        }
        cba[t].blendEnable = blend;
        cba[t].srcColorBlendFactor = gcm_blend_factor(rs[RS_SF_RGB]);
        cba[t].dstColorBlendFactor = gcm_blend_factor(rs[RS_DF_RGB]);
        cba[t].colorBlendOp = gcm_blend_op(rs[RS_EQ_RGB]);
        cba[t].srcAlphaBlendFactor = gcm_blend_factor(rs[RS_SF_A]);
        cba[t].dstAlphaBlendFactor = gcm_blend_factor(rs[RS_DF_A]);
        cba[t].alphaBlendOp = gcm_blend_op(rs[RS_EQ_A]);
        cba[t].colorWriteMask = twm;
        cf[t] = be_format(r.rt_fmt);
    }
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = rt_count; cb.pAttachments = cba;
    VkDynamicState dyn[4] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 4; dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = rt_count; ri.pColorAttachmentFormats = cf;
    ri.depthAttachmentFormat = with_depth ? depth_fmt : VK_FORMAT_UNDEFINED;
    ri.stencilAttachmentFormat = stencil ? depth_fmt : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gp{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gp.pNext = &ri;
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &ras; gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb; gp.pDynamicState = &dy; gp.layout = layout_;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g.device, g.pipeline_cache, 1, &gp, nullptr, &p) != VK_SUCCESS)
        fprintf(stderr, "player: pipeline %u failed\n", id);
    vkDestroyShaderModule(g.device, mod[0], nullptr);
    vkDestroyShaderModule(g.device, mod[1], nullptr);
    return p;
}

// ---- antialiased targets (the backend's vk_ms_*) ---------------------------
// A target drawn multisampled has a twin at pixel size, sample i of a pixel
// being grid texel (x*sx + i%sx, y*sy + i/sx). Whichever was written last is
// copied into the other, by a fullscreen pass, the first time the other is
// needed.

VkPipeline Player::ms_pipeline(uint32_t op, bool square, VkFormat fmt)
{
    const uint64_t key = ms_pipe_key(op, square, fmt);
    auto have = ms_pipes_.find(key);
    if (have != ms_pipes_.end()) { premade_taken(1, 0, key); return have->second; }
    auto pit = pipes_.find(REC_MS_PROGRAM + op * 2u + (square ? 1u : 0u));
    if (pit == pipes_.end()) {
        fprintf(stderr, "player: frame.spv has no antialiasing programs\n");
        return ms_pipes_[key] = VK_NULL_HANDLE;
    }
    const size_t p0 = mem_on_ ? fury_private_bytes() : 0;
    const auto tp0 = time_on_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
    const VkPipeline p = make_ms_pipeline(pit->second, op, square, fmt);
    if (time_on_) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp0).count();
        time_pipe_ms_ += ms; time_pipes_++;
        char b[48]; snprintf(b, sizeof b, " ms%u:%.1f", op, ms);
        time_pipe_list_ += b;
    }
    if (mem_on_) {
        mem_priv_pipes_ += (long long)fury_private_bytes() - (long long)p0;
        MemPipe m; m.id = REC_MS_PROGRAM + op * 2u + (square ? 1u : 0u); m.draw = mem_draw_; m.key = key; m.ms = true;
        m.spirv = 4 * (pit->second.vs.size() + pit->second.ps.size());
        mem_pipes_.push_back(m);
    }
    PipeKey k; k.kind = 1; k.id = op; k.square = square; k.fmt = fmt;
    keys_.push_back(k);
    return ms_pipes_[key] = p;
}

// An antialiasing conversion's pipeline (ms_pipeline's, premake's; as make_pipeline).
VkPipeline Player::make_ms_pipeline(const Pipe& prog, uint32_t op, bool square, VkFormat fmt) const
{
    // prog: the program pair (REC_MS_PROGRAM + op * 2 + square)
    const bool to_twin = op == REC_MS_CUNRES || op == REC_MS_DUNRES;
    const bool depth = op == REC_MS_DRES || op == REC_MS_DUNRES;
    VkShaderModule mod[2];
    for (int s = 0; s < 2; s++) {
        const std::vector<uint32_t>& code = s ? prog.ps : prog.vs;
        VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        ci.codeSize = code.size() * 4; ci.pCode = code.data();
        vkCreateShaderModule(g.device, &ci, nullptr, &mod[s]);
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, mod[0], "main", nullptr },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, mod[1], "main", nullptr } };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo ras{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    ras.polygonMode = VK_POLYGON_MODE_FILL; ras.cullMode = VK_CULL_MODE_NONE; ras.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = !to_twin ? VK_SAMPLE_COUNT_1_BIT : square ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_2_BIT;
    ms.sampleShadingEnable = to_twin ? VK_TRUE : VK_FALSE;
    ms.minSampleShading = 1.0f;
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = ds.depthWriteEnable = depth ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = depth ? 0 : 1; cb.pAttachments = &cba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = depth ? 0 : 1; ri.pColorAttachmentFormats = &fmt;
    ri.depthAttachmentFormat = depth ? fmt : VK_FORMAT_UNDEFINED;   // stencil is not carried (as the backend)
    VkGraphicsPipelineCreateInfo gp{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gp.pNext = &ri;
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &ras; gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb; gp.pDynamicState = &dy; gp.layout = layout_;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g.device, g.pipeline_cache, 1, &gp, nullptr, &p) != VK_SUCCESS)
        fprintf(stderr, "player: antialiasing conversion %u failed\n", op);
    vkDestroyShaderModule(g.device, mod[0], nullptr);
    vkDestroyShaderModule(g.device, mod[1], nullptr);
    return p;
}

// ---- premake: pipelines made on several threads before build ----------------

// The jobs are filtered and ordered here; the threads start and premake
// returns: the caller goes on (the clouds, the scene's layout) while they run.
// They read only the Pipe entries named (made by load, not changed before
// prepare) and g, layout_; premake_join, at prepare's start (or the
// destructor), waits for them and enters the pipelines in the maps.
bool Player::premake(const std::vector<PipeKey>& keys, unsigned threads)
{
    premake_join();
    std::vector<PremakeJob>& jobs = pm_jobs_;
    jobs.clear();
    std::set<std::tuple<uint32_t, uint32_t, uint64_t>> seen;
    for (const PipeKey& k : keys) {
        if (k.kind == 0) {
            auto it = pipes_.find(k.id);
            if (it == pipes_.end() || !it->second.rec || it->second.vs.empty() || it->second.ps.empty()) continue;   // not this record's
            const uint64_t pk = pipe_key(k.with_depth, k.ms_key, k.instanced, (VkFormat)k.fmt);
            if (it->second.p.count(pk) || !seen.insert({ 0u, k.id, pk }).second) continue;
            jobs.push_back({ k, &it->second, pk, VK_NULL_HANDLE });
        } else {
            auto it = pipes_.find(REC_MS_PROGRAM + k.id * 2u + (k.square ? 1u : 0u));
            if (it == pipes_.end()) continue;
            const uint64_t mk = ms_pipe_key(k.id, k.square, (VkFormat)k.fmt);
            if (ms_pipes_.count(mk) || !seen.insert({ 1u, 0u, mk }).second) continue;
            jobs.push_back({ k, &it->second, mk, VK_NULL_HANDLE });
        }
    }
    if (jobs.empty()) return false;
    // The largest programs first (the instanced particle programs take the
    // longest to compile): the last thread to finish then holds the least.
    std::stable_sort(jobs.begin(), jobs.end(), [](const PremakeJob& a, const PremakeJob& b) {
        return a.prog->vs.size() + a.prog->ps.size() > b.prog->vs.size() + b.prog->ps.size();
    });
    pm_next_ = 0;
    auto work = [this]() {
        for (size_t i; (i = pm_next_.fetch_add(1)) < pm_jobs_.size();) {
            PremakeJob& j = pm_jobs_[i];
            j.p = j.k.kind == 0 ? make_pipeline(*j.prog, j.k.id, j.k.with_depth, j.k.ms_key, j.k.instanced, (VkFormat)j.k.fmt)
                                : make_ms_pipeline(*j.prog, j.k.id, j.k.square, (VkFormat)j.k.fmt);
        }
    };
    const size_t n = std::min<size_t>(jobs.size(), std::max(1u, threads));
    for (size_t t = 0; t < n; t++) pm_pool_.emplace_back(work);
    return true;
}

void Player::premake_join()
{
    if (pm_pool_.empty()) return;
    for (std::thread& t : pm_pool_) t.join();
    pm_pool_.clear();
    for (PremakeJob& j : pm_jobs_) {
        if (j.k.kind == 0) pipes_[j.k.id].p[j.key] = j.p;
        else ms_pipes_[j.key] = j.p;
        premade_[{ j.k.kind, j.k.kind == 0 ? j.k.id : 0u, j.key }] = j.k;
    }
    premade_n_ = (uint32_t)pm_jobs_.size();
    pm_jobs_.clear();
}

// After build: the premade pipelines it never asked for go (the keys were
// another build's), so that the player holds what build alone would make.
void Player::premade_drop()
{
    premade_left_ = (uint32_t)premade_.size();
    for (const auto& kv : premade_) {
        const uint32_t kind = std::get<0>(kv.first), id = std::get<1>(kv.first);
        const uint64_t key = std::get<2>(kv.first);
        if (kind == 0) {
            auto& m = pipes_[id].p;
            auto it = m.find(key);
            if (it != m.end()) { if (it->second) vkDestroyPipeline(g.device, it->second, nullptr); m.erase(it); }
        } else {
            auto it = ms_pipes_.find(key);
            if (it != ms_pipes_.end()) { if (it->second) vkDestroyPipeline(g.device, it->second, nullptr); ms_pipes_.erase(it); }
        }
    }
    premade_.clear();
}

void Player::ms_run(uint32_t op, Obj& o)
{
    const bool depth = o.kind == 4;
    if (depth) op += REC_MS_DRES;   // the depth form of CRES / CUNRES
    const bool to_twin = op == REC_MS_CUNRES || op == REC_MS_DUNRES;
    const Image& dst = to_twin ? o.ms : o.im;
    const Image& src = to_twin ? o.im : o.ms;
    VkPipeline pl = ms_pipeline(op, o.sy > 1, o.im.fmt);
    if (!pl) return;
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = dpool_; dai.descriptorSetCount = 1; dai.pSetLayouts = &dsl_;
    if (vkAllocateDescriptorSets(g.device, &dai, &set) != VK_SUCCESS) { fprintf(stderr, "player: descriptor pool\n"); return; }
    VkDescriptorImageInfo ii{ VK_NULL_HANDLE, depth ? src.zview : src.view,
                              depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wr{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wr.dstSet = set; wr.dstBinding = kTextureBinding; wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; wr.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.device, 1, &wr, 0, nullptr);
    VkRenderingAttachmentInfo ca{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    ca.imageView = dst.view;
    ca.imageLayout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = depth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea = { { 0, 0 }, { dst.w, dst.h } };
    ri.layerCount = 1; ri.colorAttachmentCount = depth ? 0 : 1; ri.pColorAttachments = &ca;
    ri.pDepthAttachment = depth ? &ca : nullptr;
    if (depth) {
        begin_render_barriers(cmd_, 0, nullptr, nullptr, nullptr, true, dst.img, dst.aspect, ca);
    } else {
        const VkImage cimg = dst.img;
        const uint32_t cmip = dst.base_mip;
        begin_render_barriers(cmd_, 1, &cimg, &cmip, &ca, false, VK_NULL_HANDLE, 0, ca);
    }
    vkCmdBeginRendering(cmd_, &ri);
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pl);
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    const VkViewport vp{ 0.0f, 0.0f, (float)dst.w, (float)dst.h, 0.0f, 1.0f };
    const VkRect2D sc{ { 0, 0 }, { dst.w, dst.h } };
    vkCmdSetViewport(cmd_, 0, 1, &vp);
    vkCmdSetScissor(cmd_, 0, 1, &sc);
    vkCmdDraw(cmd_, 3, 1, 0, 0);
    vkCmdEndRendering(cmd_);
    if (depth) {
        end_render_barriers(cmd_, 0, nullptr, nullptr, true, dst.img, dst.aspect);
    } else {
        const VkImage cimg = dst.img;
        const uint32_t cmip = dst.base_mip;
        end_render_barriers(cmd_, 1, &cimg, &cmip, false, VK_NULL_HANDLE, 0);
    }
    o.ms_state = MS_SYNC;
}

void Player::ms_to_grid(Obj* o) { if (o && o->ms.img && o->ms_state == MS_TWIN) ms_run(REC_MS_CRES, *o); }
void Player::ms_to_twin(Obj* o) { if (o && o->ms.img && o->ms_state == MS_GRID) ms_run(REC_MS_CUNRES, *o); }

// ---- dont_care_loads()' geometry ---------------------------------------------
// The position of a recorded vertex program (its HLSL, which rec_spirv compiles
// into the .spv): the straight-line statements the translator writes,
//   { float4 _v = (float4)(EXPR); DST[i].MASK = _v.SWZ; }
// up to "VSOutput Out;", of which those writing o[0] (the position) or r[]
// must have EXPR one of
//   (K[n]).ssss   ((K[n]).ssss)   vp_mul(A, B)+C   (A, B, C of those forms)
// K = v (the attribute), vp_c (a constant), r; then Out.pos = o[0].xyz *
// c[512].xyz + o[0].w * c[513].xyz, w = o[0].w. Anything else: not read.

namespace {
struct VpOperand { char kind = 0; int idx = 0; int sw[4] = {}; };
struct VpStmt { bool pos = false; int idx = 0; bool mul = false; VpOperand a, b, c; std::string mask, swz; };

int vp_comp(char c) { return c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : -1; }

bool vp_operand(std::string s, VpOperand& o)
{
    if (s.size() > 2 && s[0] == '(' && s[1] == '(' && s.back() == ')') s = s.substr(1, s.size() - 2);
    const size_t lb = s.find('['), rb = s.find(']');
    if (s.empty() || s[0] != '(' || lb == std::string::npos || rb == std::string::npos || rb < lb + 2) return false;
    const std::string k = s.substr(1, lb - 1);
    o.kind = k == "v" ? 'v' : k == "vp_c" ? 'c' : k == "r" ? 'r' : 0;
    if (!o.kind) return false;
    o.idx = 0;
    for (size_t i = lb + 1; i < rb; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        o.idx = o.idx * 10 + (s[i] - '0');
    }
    if (s.compare(rb, 3, "]).") != 0 || s.size() != rb + 7) return false;
    for (int i = 0; i < 4; i++)
        if ((o.sw[i] = vp_comp(s[rb + 3 + i])) < 0) return false;
    return (o.kind != 'v' || o.idx < 16) && (o.kind != 'c' || o.idx < 514) && (o.kind != 'r' || o.idx < 32);
}

// The matching ')' of the '(' at s[at], or npos.
size_t vp_close(const std::string& s, size_t at)
{
    int depth = 0;
    for (size_t i = at; i < s.size(); i++) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')' && --depth == 0) return i;
    }
    return std::string::npos;
}

bool vp_expr(const std::string& e, VpStmt& st)
{
    if (e.compare(0, 7, "vp_mul(") == 0) {
        const size_t close = vp_close(e, 6);
        if (close == std::string::npos || e.compare(close, 2, ")+") != 0) return false;
        size_t comma = std::string::npos;
        int depth = 0;
        for (size_t i = 7; i < close; i++) {
            if (e[i] == '(') depth++;
            else if (e[i] == ')') depth--;
            else if (e[i] == ',' && depth == 0) { comma = i; break; }
        }
        if (comma == std::string::npos) return false;
        st.mul = true;
        return vp_operand(e.substr(7, comma - 7), st.a) && vp_operand(e.substr(comma + 1, close - comma - 1), st.b) &&
               vp_operand(e.substr(close + 2), st.c);
    }
    st.mul = false;
    return vp_operand(e, st.a);
}

// The statements writing o[0] or r[] of `hlsl`, in order; false when the program
// is not of the form above.
bool vp_position_program(const std::string& hlsl, std::vector<VpStmt>& out, std::string& why)
{
    const std::string head = "cc[1] = (float4)0;", tail = "VSOutput Out;";
    size_t at = hlsl.find(head);
    const size_t end = at == std::string::npos ? at : hlsl.find(tail, at);
    if (end == std::string::npos) { why = "vertex program: no statement block"; return false; }
    if (hlsl.find("float4 _p = o[0];", end) == std::string::npos ||
        hlsl.find("Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);", end) == std::string::npos) {
        why = "vertex program: another position output";
        return false;
    }
    at += head.size();
    auto ws = [&] { while (at < end && (hlsl[at] == ' ' || hlsl[at] == '\n' || hlsl[at] == '\r' || hlsl[at] == '\t')) at++; };
    auto lit = [&](const char* s) { const size_t n = strlen(s); if (hlsl.compare(at, n, s) != 0) return false; at += n; return true; };
    for (;;) {
        ws();
        if (at >= end) break;
        const size_t open = at + strlen("{ float4 _v = (float4)");
        if (!lit("{ float4 _v = (float4)(")) { why = "vertex program: a statement of another form"; return false; }
        const size_t close = vp_close(hlsl, open);
        if (close == std::string::npos || close > end) { why = "vertex program: unbalanced"; return false; }
        const std::string expr = hlsl.substr(open + 1, close - open - 1);
        at = close + 1;
        if (!lit(";")) { why = "vertex program: a statement of another form"; return false; }
        ws();
        VpStmt st;
        const bool o = hlsl.compare(at, 2, "o[") == 0, r = hlsl.compare(at, 2, "r[") == 0;
        if (!o && !r) { why = "vertex program: a destination other than o[] or r[]"; return false; }
        at += 2;
        int idx = 0, digits = 0;
        while (at < end && hlsl[at] >= '0' && hlsl[at] <= '9') { idx = idx * 10 + (hlsl[at++] - '0'); digits++; }
        if (!digits || !lit("].")) { why = "vertex program: a destination of another form"; return false; }
        while (at < end && vp_comp(hlsl[at]) >= 0) st.mask += hlsl[at++];
        if (!lit(" = _v.")) { why = "vertex program: a destination of another form"; return false; }
        while (at < end && vp_comp(hlsl[at]) >= 0) st.swz += hlsl[at++];
        if (!lit(";")) { why = "vertex program: a destination of another form"; return false; }
        ws();
        if (!lit("}")) { why = "vertex program: a statement of another form"; return false; }
        if (st.mask.empty() || st.mask.size() != st.swz.size()) { why = "vertex program: a write mask of another form"; return false; }
        if (o && idx != 0) continue;   // an output other than the position
        if (r && idx >= 32) { why = "vertex program: r[" + std::to_string(idx) + "]"; return false; }
        st.pos = o; st.idx = idx;
        if (!vp_expr(expr, st)) { why = std::string("vertex program: ") + (o ? "o[0]" : "r[]") + " = " + expr.substr(0, 60) + ": not read"; return false; }
        out.push_back(st);
    }
    return true;
}
}   // namespace

bool Player::overwrite_full(uint32_t pipe, const uint8_t* verts, uint32_t nv, uint32_t stride, uint32_t ni,
                            const uint8_t* vs, uint32_t vs_n, const VkViewport& vp, uint32_t rw, uint32_t rh,
                            std::string& why) const
{
    auto P = pipes_.find(pipe);
    if (P == pipes_.end() || !P->second.rec) { why = "no pipeline record"; return false; }
    rec_pipeline r; memcpy(&r, P->second.rec, sizeof r);
    const std::string hlsl((const char*)P->second.rec + sizeof r, r.vs_bytes ? r.vs_bytes - 1 : 0);
    std::vector<VpStmt> prog;
    if (!vp_position_program(hlsl, prog, why)) return false;
    if (!vs || vs_n < 514 * 16) { why = "no viewport transform in the vertex constants"; return false; }
    if (ni != 6 || nv < 4 || stride < 16 || stride % 4) { why = std::to_string(nv) + " vertices, " + std::to_string(ni) + " indices: not one quad"; return false; }
    if (!(vp.width > 0.0f && vp.height > 0.0f)) { why = "a flipped or empty viewport"; return false; }
    // v[k] is attribute k where the program reads it (v[k]=input.ak;), else (0, 0, 0, 1).
    int slot_of[16];
    for (int k = 0; k < 16; k++) {
        slot_of[k] = -1;
        if (hlsl.find("v[" + std::to_string(k) + "]=input.a" + std::to_string(k) + ";") == std::string::npos) continue;
        for (uint32_t s = 0; s < r.layout_count && s < 16; s++) if (r.layout_attrs[s] == (uint8_t)k) slot_of[k] = (int)s;
        if (slot_of[k] < 0 || (uint32_t)slot_of[k] * 16 + 16 > stride) { why = "attribute " + std::to_string(k) + " not in the layout"; return false; }
    }
    const float(*c)[4] = (const float(*)[4])vs;
    const uint32_t* idx = (const uint32_t*)(verts + (size_t)nv * stride);
    double wx[6], wy[6];
    for (int i = 0; i < 6; i++) {
        const uint32_t k = idx[i];
        if (k >= nv) { why = "an index past the vertices"; return false; }
        float v[16][4], R[32][4] = {}, o0[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        for (int a = 0; a < 16; a++) {
            v[a][0] = v[a][1] = v[a][2] = 0.0f; v[a][3] = 1.0f;
            if (slot_of[a] >= 0) memcpy(v[a], verts + (size_t)k * stride + slot_of[a] * 16, 16);
        }
        auto get = [&](const VpOperand& op, float out[4]) {
            const float* src = op.kind == 'v' ? v[op.idx] : op.kind == 'c' ? c[op.idx] : R[op.idx];
            for (int j = 0; j < 4; j++) out[j] = src[op.sw[j]];
        };
        for (const VpStmt& st : prog) {
            float val[4], b[4], d[4];
            get(st.a, val);
            if (st.mul) {
                get(st.b, b); get(st.c, d);
                for (int j = 0; j < 4; j++) {
                    const float m = (val[j] == 0.0f || b[j] == 0.0f) ? 0.0f : val[j] * b[j];   // vp_mul1
                    val[j] = m + d[j];
                }
            }
            float* dst = st.pos ? o0 : R[st.idx];
            for (size_t j = 0; j < st.mask.size(); j++) dst[vp_comp(st.mask[j])] = val[vp_comp(st.swz[j])];
        }
        const float w = o0[3];
        float X[3];
        for (int j = 0; j < 3; j++) X[j] = o0[j] * c[512][j] + w * c[513][j];
        if (!(w > 0.0f) || !(X[2] >= 0.0f && X[2] <= w) || !std::isfinite(X[0]) || !std::isfinite(X[1])) {
            why = "vertex " + std::to_string(k) + " outside the depth range or w <= 0";
            return false;
        }
        wx[i] = vp.x + ((double)X[0] / w + 1.0) * vp.width * 0.5;
        wy[i] = vp.y + ((double)X[1] / w + 1.0) * vp.height * 0.5;
    }
    // Two triangles on one axis-aligned rectangle: four corners, each triangle
    // three of them, sharing a diagonal.
    double xs[2], ys[2];
    int nx = 0, ny = 0;
    for (int i = 0; i < 6; i++) {
        bool seen = false;
        for (int j = 0; j < nx; j++) seen |= xs[j] == wx[i];
        if (!seen) { if (nx == 2) { why = "not an axis-aligned rectangle"; return false; } xs[nx++] = wx[i]; }
        seen = false;
        for (int j = 0; j < ny; j++) seen |= ys[j] == wy[i];
        if (!seen) { if (ny == 2) { why = "not an axis-aligned rectangle"; return false; } ys[ny++] = wy[i]; }
    }
    if (nx != 2 || ny != 2) { why = "a degenerate quad"; return false; }
    auto corner = [&](int i) { return (wx[i] == xs[1] ? 1 : 0) | (wy[i] == ys[1] ? 2 : 0); };
    int t0 = 0, t1 = 0;
    for (int i = 0; i < 3; i++) { t0 |= 1 << corner(i); t1 |= 1 << corner(3 + i); }
    auto bits = [](int m) { int n = 0; for (; m; m &= m - 1) n++; return n; };
    const int shared = t0 & t1;
    if (bits(t0) != 3 || bits(t1) != 3 || (t0 | t1) != 0xF || !(shared == 0x9 || shared == 0x6)) {
        why = "the two triangles do not tile a rectangle";
        return false;
    }
    if (r.rs[RS_CULL]) {   // as pipeline() maps it: CULL_FACE 0x0404 / 0x0408 front, else back
        const bool cull_front = r.rs[RS_CULL_FACE] == 0x0404u || r.rs[RS_CULL_FACE] == 0x0408u;
        const bool ccw = r.rs[RS_FRONT_FACE] == 0x0901u;
        for (int t = 0; t < 2; t++) {
            const int a = 3 * t, b = a + 1, e = a + 2;
            // Vulkan's a = -1/2 sum(x_i y_i+1 - x_i+1 y_i), front-facing when positive under CCW
            const double area = -0.5 * ((wx[a] * wy[b] - wx[b] * wy[a]) + (wx[b] * wy[e] - wx[e] * wy[b]) + (wx[e] * wy[a] - wx[a] * wy[e]));
            const bool front = (area > 0.0) == ccw;
            if (front == cull_front) { why = "a triangle culled"; return false; }
        }
    }
    // Every sample lies at least 1/8 pixel inside the area (the 4x pattern's
    // nearest); 1/64 covers the vertex program's rounding and subpixel snapping.
    const double m = 1.0 / 64.0;
    const double x0 = std::min(xs[0], xs[1]), x1 = std::max(xs[0], xs[1]), y0 = std::min(ys[0], ys[1]), y1 = std::max(ys[0], ys[1]);
    if (x0 > m || y0 > m || x1 < rw - m || y1 < rh - m) {
        char b[160];
        snprintf(b, sizeof b, "the quad (%g, %g)-(%g, %g) does not cover %ux%u", x0, y0, x1, y1, rw, rh);
        why = b;
        return false;
    }
    return true;
}

// Colour or depth target `o` (at its sample grid) gets a twin of sx x sy
// samples; on creation the grid holds the contents.
bool Player::ms_twin(Obj& o, uint32_t sx, uint32_t sy)
{
    if (o.ms.img && o.sx == sx && o.sy == sy) return true;
    if (o.ms.img || o.im.w % sx || o.im.h % sy) return false;
    mem_what_ = o.kind == 4 ? "twin of depth" : "twin of target";
    if (!make_image(o.ms, o.im.fmt, o.im.w / sx, o.im.h / sy, 1, true,
                    sx * sy == 2 ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_4_BIT)) return false;
    o.sx = sx; o.sy = sy; o.ms_state = MS_GRID;
    return true;
}

Player::Obj* Player::target_of(uint32_t handle)
{
    auto it = objs_.find(handle);
    if (it == objs_.end()) return nullptr;
    if (it->second.kind == 3) it = objs_.find(it->second.owner);
    return it != objs_.end() && it->second.kind == 2 ? &it->second : nullptr;
}

const Image* Player::image_of(uint32_t handle) const
{
    auto it = objs_.find(handle);
    if (it == objs_.end()) return nullptr;
    if (it->second.kind == 3) {   // a view samples its target's image
        auto o = objs_.find(it->second.owner);
        return o == objs_.end() ? nullptr : &o->second.im;
    }
    return &it->second.im;
}

bool Player::readback(const Image& im, const std::string& path)
{
    const uint32_t bpp = format_bytes(im.fmt);
    Buffer b;
    mem_what_ = "readback (verification)"; mem_obj_ = 0;
    if (!make_buffer(b, (VkDeviceSize)im.w * im.h * bpp, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return false;
    g.begin();
    img_barrier(g.cmd, im.img, VK_IMAGE_ASPECT_COLOR_BIT, im.base_mip, 1,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy c{};
    c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, im.base_mip, 0, 1 };
    c.imageExtent = { im.w, im.h, 1 };
    vkCmdCopyImageToBuffer(g.cmd, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.buf, 1, &c);
    img_barrier(g.cmd, im.img, VK_IMAGE_ASPECT_COLOR_BIT, im.base_mip, 1,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    g.submit_wait();
    FILE* f = fopen(path.c_str(), "wb");
    if (f) {
        const uint32_t hd[2] = { im.w, im.h };
        fwrite(hd, 4, 2, f);
        fwrite(b.map, 1, (size_t)im.w * im.h * bpp, f);
        fclose(f);
    }
    mem_freed(b.mem);
    vkDestroyBuffer(g.device, b.buf, nullptr);
    vkFreeMemory(g.device, b.mem, nullptr);
    return f != nullptr;
}

bool Player::replay(uint32_t last_draw, const std::string& dump_inputs, const std::string& dump_final,
                    std::string& err)
{
    return build(last_draw, false, dump_inputs, dump_final, err);
}

// The first REC_BIND_TARGETS (unit < 0) or REC_BIND_TEXTURES under a draw's
// marker, wherever in the record. One walk answers every draw (bound_): a
// walk per call made the scene's layout checks quadratic in the record.
uint32_t Player::bound(uint32_t draw, int unit) const
{
    if (!bound_made_) {
        bound_made_ = true;
        bound_.clear();
        uint32_t at = 0;
        for (size_t o = 8; o + 8 <= rec_.size();) {
            uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
            const uint8_t* p = &rec_[o + 8];
            o += 8 + bytes;
            if (op == REC_MARK) { memcpy(&at, p, 4); continue; }
            if (op == REC_BIND_TARGETS) {
                Bound& b = bound_[at];
                if (!b.has_target) { uint32_t n, t; memcpy(&n, p, 4); memcpy(&t, p + 8, 4); b.target = n ? t : 0; b.has_target = true; }
            }
            if (op == REC_BIND_TEXTURES) {
                Bound& b = bound_[at];
                if (!b.has_tex) {
                    rec_textures tx; memcpy(&tx, p, sizeof tx);
                    b.mask = tx.mask;
                    for (int u = 0; u < 16; u++) b.handle[u] = tx.unit[u].handle;
                    b.has_tex = true;
                }
            }
        }
    }
    auto it = bound_.find(draw);
    if (it == bound_.end()) return 0;
    const Bound& b = it->second;
    if (unit < 0) return b.has_target ? b.target : 0;
    if (unit < 16 && b.has_tex) return (b.mask >> unit & 1) ? b.handle[unit] : 0;
    return 0;
}

// The first REC_DRAW under a draw's marker, with the state the walk has there.
// One walk answers every draw (info_): the walk per call it replaces made the
// scene's layout reading (~1000 calls) quadratic in the record.
Player::DrawInfo Player::draw_info(uint32_t draw) const
{
    if (!info_made_) {
        info_made_ = true;
        info_.clear();
        struct Size { uint32_t w, h, mips; };
        std::unordered_map<uint32_t, Size> size;
        std::unordered_map<uint32_t, uint32_t> owner;   // views, sRGB views, snapshots -> what they show
        auto image = [&](uint32_t h) { for (int i = 0; i < 8 && owner.count(h); i++) h = owner.at(h); return h; };
        uint32_t at = 0, target = 0, pipe = 0;
        rec_textures tx{};
        for (size_t o = 8; o + 8 <= rec_.size();) {
            uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
            const uint8_t* p = &rec_[o + 8];
            const uint32_t* w = (const uint32_t*)p;
            o += 8 + bytes;
            switch (op) {
            case REC_TEXTURE_CREATE: size[w[0]] = { w[2], w[3], w[4] ? w[4] : 1 }; break;
            case REC_TARGET_CREATE: size[w[0]] = { w[2], w[3], 1 }; break;
            case REC_SURFACE_VIEW: case REC_SRGB_VIEW: case REC_COLOR_SNAPSHOT: owner[w[0]] = w[1]; break;
            case REC_MARK: at = w[0]; break;
            case REC_BIND_TARGETS: target = w[0] ? w[2] : 0; break;
            case REC_BIND_PIPELINE: pipe = w[0]; break;
            case REC_BIND_TEXTURES: memcpy(&tx, p, sizeof tx); break;
            case REC_DRAW: {
                if (info_.count(at)) break;   // the first draw under the marker answers
                DrawInfo d;
                d.nverts = w[1]; d.stride = w[2];
                if (auto it = pipes_.find(pipe); it != pipes_.end() && it->second.rec) {
                    rec_pipeline r; memcpy(&r, it->second.rec, sizeof r);
                    d.blend = r.rs[RS_BLEND];
                }
                if (auto it = size.find(image(target)); it != size.end()) { d.target_w = it->second.w; d.target_h = it->second.h; }
                if (tx.mask & 1) {
                    d.tex = image(tx.unit[0].handle);
                    if (auto it = size.find(d.tex); it != size.end()) { d.tex_w = it->second.w; d.tex_h = it->second.h; d.tex_mips = it->second.mips; }
                }
                info_[at] = d;
                break;
            }
            default: break;
            }
        }
    }
    auto it = info_.find(draw);
    return it != info_.end() ? it->second : DrawInfo();
}

bool Player::recorded_ps(uint32_t draw, uint32_t reg, float out[4]) const
{
    uint32_t at = 0, ps_n = 0;
    const uint8_t* ps = nullptr;
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        const uint8_t* p = &rec_[o + 8];
        o += 8 + bytes;
        if (op == REC_MARK) memcpy(&at, p, 4);
        else if (op == REC_PS_CONST) { ps = p; ps_n = bytes; }
        else if (op == REC_DRAW && at == draw) {
            if (!ps || (size_t)(reg + 1) * 16 > ps_n) return false;
            memcpy(out, ps + (size_t)reg * 16, 16);
            return true;
        }
    }
    return false;
}

std::vector<uint32_t> Player::samplers_of(uint32_t obj, uint32_t last) const
{
    std::unordered_map<uint32_t, uint32_t> owner;   // views, sRGB views, snapshots -> what they show
    auto image = [&](uint32_t h) { for (int i = 0; i < 8 && owner.count(h); i++) h = owner.at(h); return h; };
    std::vector<uint32_t> out;
    uint32_t at = 0;
    rec_textures tx{};
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        const uint8_t* p = &rec_[o + 8];
        const uint32_t* w = (const uint32_t*)p;
        o += 8 + bytes;
        switch (op) {
        case REC_SURFACE_VIEW: case REC_SRGB_VIEW: case REC_COLOR_SNAPSHOT: owner[w[0]] = w[1]; break;
        case REC_MARK: at = w[0]; break;
        case REC_BIND_TEXTURES: memcpy(&tx, p, sizeof tx); break;
        case REC_DRAW:
            if (at > last || at >= REC_VARIANT_MARK) break;
            for (int u = 0; u < 16; u++)
                if ((tx.mask >> u & 1) && image(tx.unit[u].handle) == image(obj)) { out.push_back(at); break; }
            break;
        default: break;
        }
    }
    return out;
}

uint32_t Player::draws() const
{
    uint32_t n = 0, at = 0;
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        if (op == REC_MARK) memcpy(&at, &rec_[o + 8], 4);
        if (op == REC_DRAW && at < REC_VARIANT_MARK) n++;   // a variant is no draw of the frame
        o += 8 + bytes;
    }
    return n;
}

// ---- the instanced draw ----------------------------------------------------

// A REC_DRAW's vertices present in its payload (w: u32 topology, nv, stride,
// ni, then the data): nv when whole; 4 when stripped to the first quad (4
// vertices, then 6 indices: tools/make_data.py, the shipped records, whose
// instanced draw needs only the corner stream); 0 when it is neither.
static uint32_t rec_draw_kept(const uint32_t* w, uint32_t bytes)
{
    const uint64_t whole = 16 + (uint64_t)w[1] * w[2] + (uint64_t)w[3] * 4, quad = 16 + 4 * (uint64_t)w[2] + 24;
    return bytes == whole ? w[1] : bytes == quad && w[1] >= 4 && w[3] >= 6 ? 4 : 0;
}

bool Player::inst_recorded(InstRecorded& d, std::string& err) const
{
    uint32_t draw = 0, pipe = 0;
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        const uint32_t* w = (const uint32_t*)&rec_[o + 8];
        o += 8 + bytes;
        if (op == REC_MARK) draw = w[0];
        if (op == REC_BIND_PIPELINE) pipe = w[0];
        if (op != REC_DRAW || draw != inst_draw_) continue;
        auto P = pipes_.find(pipe);
        if (P == pipes_.end() || !P->second.rec) { err = "instanced draw: no pipeline"; return false; }
        rec_pipeline r; memcpy(&r, P->second.rec, sizeof r);
        d.nv = w[1]; d.stride = w[2]; d.ni = w[3];
        d.verts = (const float*)(w + 4);
        // A shipped record (tools/make_data.py) keeps of this draw only the
        // first quad (its corner stream; the points' attributes zeroed) and
        // its 6 indices: rec_draw_kept() says 4 vertices are present.
        const uint32_t kept = rec_draw_kept(w, bytes);
        if (!kept) { err = "draw " + std::to_string(inst_draw_) + ": its payload is neither whole nor stripped"; return false; }
        d.idx = (const uint32_t*)((const uint8_t*)(w + 4) + (size_t)kept * d.stride);
        for (int& s : d.slot) s = -1;
        bool odd = false;
        for (uint32_t s = 0; s < r.layout_count && s < 16; s++) {
            const uint32_t a = r.layout_attrs[s];
            if (a == 4 || a > 5 || d.slot[a] >= 0) odd = true;
            else d.slot[a] = (int)s;
        }
        if (w[0] != 4 || odd || d.slot[0] < 0 || d.slot[1] < 0 || d.slot[2] < 0 || d.slot[3] < 0 ||
            d.stride != r.layout_count * 16 || d.nv % 4 || d.ni != d.nv / 4 * 6) {
            err = "draw " + std::to_string(inst_draw_) + " is not a quad-per-point draw of attributes 0-3 (and 5)";
            return false;
        }
        return true;
    }
    err = "no draw " + std::to_string(inst_draw_);
    return false;
}

bool Player::instance(uint32_t draw, const std::vector<InstanceSource>& sources, uint32_t a, uint32_t b, std::string& err)
{
    inst_draw_ = draw;
    InstRecorded d;
    if (!inst_recorded(d, err)) { inst_draw_ = 0; return false; }
    if (a >= sources.size() || b >= sources.size()) { err = "instance: no such source"; inst_draw_ = 0; return false; }
    inst_src_ = sources;
    inst_a_ = a; inst_b_ = b;
    return true;
}

void Player::recorded_sources(int& a, int& b) const
{
    a = b = -1;
    InstRecorded d; std::string err;
    if (!inst_recorded(d, err)) return;
    if (d.nv > 4 && (const uint8_t*)d.idx == (const uint8_t*)d.verts + 4 * (size_t)d.stride) return;   // stripped: no points to match
    const uint32_t nq = d.nv / 4, sf = d.stride / 4;
    // Every quad's first vertex against point q (the rest: check_sources).
    auto matches = [&](const InstanceSource& s, int slot, int first, int n) {
        if (s.count < nq) return false;
        const float* p = (const float*)s.points;
        for (uint32_t q = 0; q < nq; q++)
            if (memcmp(d.verts + (size_t)q * 4 * sf + slot * 4, p + (size_t)q * 12 + first * 4, 16u * n)) return false;
        return true;
    };
    for (size_t i = 0; i < inst_src_.size() && a < 0; i++)
        if (matches(inst_src_[i], d.slot[0], 0, 1) && matches(inst_src_[i], d.slot[1], 1, 1) && matches(inst_src_[i], d.slot[2], 2, 1))
            a = (int)i;
    for (size_t i = 0; i < inst_src_.size() && b < 0 && d.slot[5] >= 0; i++)
        if (matches(inst_src_[i], d.slot[5], 0, 1)) b = (int)i;
}

bool Player::check_sources(uint32_t a, uint32_t b, std::string& report) const
{
    InstRecorded d;
    if (!inst_recorded(d, report)) return false;
    if (d.nv > 4 && (const uint8_t*)d.idx == (const uint8_t*)d.verts + 4 * (size_t)d.stride) {
        report = "the record's draw is stripped (its first quad only): nothing to check against";
        return false;
    }
    if (a >= inst_src_.size() || b >= inst_src_.size()) { report = "no such source"; return false; }
    const InstanceSource &A = inst_src_[a], &B = inst_src_[b];
    const uint32_t n = std::min(A.count, B.count), sf = d.stride / 4;
    char line[256];
    if (d.nv != 4 * n) {
        snprintf(line, sizeof line, "vertex count %u, sources give 4 x min(%u, %u) = %u", d.nv, A.count, B.count, 4 * n);
        report = line;
        return false;
    }
    // The record's draw rebuilt from the sources: point q's attributes on
    // its 4 vertices, the corner stream (quad 0's, as resident) on vertex k.
    const float* corner = d.verts + d.slot[3] * 4;
    const float *pa = (const float*)A.points, *pb = (const float*)B.points;
    uint64_t bad_v = 0, bad_i = 0;
    std::vector<float> v(sf);
    for (uint32_t q = 0; q < n; q++)
        for (uint32_t k = 0; k < 4; k++) {
            for (int attr : { 0, 1, 2, 3, 5 }) {
                const int s = d.slot[attr];
                if (s < 0) continue;
                const float* src = attr <= 2 ? pa + (size_t)q * 12 + attr * 4 : attr == 3 ? corner + (size_t)k * sf : pb + (size_t)q * 12;
                memcpy(&v[s * 4], src, 16);
            }
            if (memcmp(v.data(), d.verts + (size_t)(q * 4 + k) * sf, d.stride)) bad_v++;
        }
    static const uint32_t kQuad[6] = { 0, 1, 2, 2, 3, 0 };
    for (uint32_t i = 0; i < d.ni; i++)
        if (d.idx[i] != i / 6 * 4 + kQuad[i % 6]) bad_i++;
    snprintf(line, sizeof line, "%u points x 4 vertices x %u bytes: %llu of %u vertices differ; %llu of %u indices differ",
             n, d.stride, (unsigned long long)bad_v, d.nv, (unsigned long long)bad_i, d.ni);
    report = line;
    return !bad_v && !bad_i;
}

void Player::record_instanced()
{
    const InstState& s = inst_st_;
    vkResetCommandPool(g.device, inst_pool_, 0);   // keeps its memory: re-recorded into the same
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(inst_cmd_, &bi);
    begin_render_barriers(inst_cmd_, s.nca, s.ca_img, s.ca_mip, s.ca, s.depth, s.da_img, s.da_aspect, s.da);
    VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea = s.area; ri.layerCount = 1;
    ri.colorAttachmentCount = s.nca; ri.pColorAttachments = s.ca;
    ri.pDepthAttachment = s.depth ? &s.da : nullptr;
    ri.pStencilAttachment = s.stencil ? &s.da : nullptr;
    vkCmdBeginRendering(inst_cmd_, &ri);
    vkCmdBindPipeline(inst_cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
    vkCmdBindDescriptorSets(inst_cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &s.set, 0, nullptr);
    vkCmdSetViewport(inst_cmd_, 0, 1, &s.vp);
    vkCmdSetScissor(inst_cmd_, 0, 1, &s.sc);
    vkCmdSetStencilReference(inst_cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencil_ref & 0xFF);
    vkCmdSetBlendConstants(inst_cmd_, s.blend);
    const VkBuffer bufs[3] = { inst_buf_.buf, inst_buf_.buf, inst_buf_.buf };
    const VkDeviceSize offs[3] = { 0, inst_at_[inst_a_], inst_at_[inst_b_] };
    vkCmdBindVertexBuffers(inst_cmd_, 0, s.has_b ? 3 : 2, bufs, offs);
    vkCmdBindIndexBuffer(inst_cmd_, inst_buf_.buf, 64, VK_INDEX_TYPE_UINT32);
    inst_n_ = std::min(inst_count_[inst_a_], inst_count_[inst_b_]);
    vkCmdDrawIndexed(inst_cmd_, 6, inst_n_, 0, 0, 0);
    vkCmdEndRendering(inst_cmd_);
    end_render_barriers(inst_cmd_, s.nca, s.ca_img, s.ca_mip, s.depth, s.da_img, s.da_aspect);
    vkEndCommandBuffer(inst_cmd_);
}

void Player::select_sources(uint32_t a, uint32_t b)
{
    // Before prepare(): only the first selection.
    const bool live = inst_st_.pipe != VK_NULL_HANDLE;
    const size_t n = live ? inst_at_.size() : inst_src_.size();
    if (a >= n || b >= n || (a == inst_a_ && b == inst_b_)) return;
    inst_a_ = a; inst_b_ = b;
    if (live) record_instanced();
}

void Player::select_instanced(uint32_t variant, uint32_t a, uint32_t b)
{
    if (inst_st_.pipe == VK_NULL_HANDLE || variant >= inst_vars_.size() || a >= inst_at_.size() || b >= inst_at_.size()) return;
    if (variant == inst_var_ && a == inst_a_ && b == inst_b_) return;
    const InstVariant& v = inst_vars_[variant];
    inst_var_ = variant; inst_a_ = a; inst_b_ = b;
    inst_st_.pipe = v.pipe; inst_st_.set = v.set; inst_st_.has_b = v.has_b;
    record_instanced();
}

uint32_t Player::frame_commands(VkCommandBuffer* out, uint32_t segments) const
{
    uint32_t n = 0;
    out[n++] = frame_cmd_;
    if (inst_cmd_) { out[n++] = inst_cmd_; out[n++] = post_cmd_; }
    if (!blend_cmds_.empty()) { out[n++] = blend_cmds_[blend_sel_]; out[n++] = blend_post_cmd_; }
    for (size_t i = 0; i < seg_cmds_.size(); i++)
        if (segments >> i & 1) out[n++] = seg_cmds_[i];
    if (tail_cmd_) out[n++] = tail_cmd_;
    return n;
}

void Player::scaled_dims(uint32_t w, uint32_t h, uint32_t& ow, uint32_t& oh) const
{
    ow = w; oh = h;
    if (!scale_w_ || !scale_h_ || rec_init_w_ != 1920 || rec_init_h_ != 1080) return;
    if (w == 1920 && h == 1080) { ow = scale_w_; oh = scale_h_; }
    else if (w == 960 && h == 540) { ow = std::max(2u, (scale_w_ / 2u) & ~1u); oh = std::max(2u, (scale_h_ / 2u) & ~1u); }
}

bool Player::detect_compute_expo(uint32_t last_draw, const Read& rd, const std::vector<Carry>& carry, ExpoPlan& out) const
{
    out = ExpoPlan();
    if (!g.has_compute || !rd.w || !rd.h) return false;

    // Collect every recorded draw up to last_draw + object metadata in one pass over rec_.
    struct RecDraw {
        uint32_t draw = 0, pipe = 0, target = 0, ntargets = 0, tex0 = 0, tex_mask = 0;
        uint32_t nv = 0, stride = 0, ni = 0, sx = 1, sy = 1;
        bool srgb0 = false;
        const uint8_t *verts = nullptr, *vs = nullptr, *ps = nullptr;
        uint32_t vs_n = 0, ps_n = 0;
        std::vector<uint32_t> all_tex;
    };
    struct Size { uint32_t w = 0, h = 0, fmt = 0; };
    std::unordered_map<uint32_t, Size> sizes;
    std::unordered_map<uint32_t, uint32_t> views, snaps;
    std::unordered_map<uint32_t, bool> is_srgb;
    auto resolve_img = [&](uint32_t h) {
        for (int k = 0; k < 8 && views.count(h); k++) h = views[h];
        return h;
    };

    std::vector<RecDraw> draws;
    uint32_t cur_draw = 0, cur_pipe = 0, cur_t = 0, cur_nt = 0, cur_sx = 1, cur_sy = 1;
    const uint8_t *cur_vs = nullptr, *cur_ps = nullptr;
    uint32_t cur_vs_n = 0, cur_ps_n = 0;
    rec_textures cur_tx{};
    std::set<uint32_t> skip_set(skip_.begin(), skip_.end());

    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        const uint8_t* p = &rec_[o + 8];
        const uint32_t* w = (const uint32_t*)p;
        o += 8 + bytes;
        switch (op) {
        case REC_TEXTURE_CREATE: sizes[w[0]] = { w[2], w[3], w[1] }; break;
        case REC_TARGET_CREATE:  sizes[w[0]] = { w[2], w[3], w[1] }; break;
        case REC_SURFACE_VIEW:   views[w[0]] = w[1]; break;
        case REC_SRGB_VIEW:      views[w[0]] = w[1]; is_srgb[w[0]] = true; break;
        case REC_COLOR_SNAPSHOT: snaps[w[0]] = w[1]; sizes[w[0]] = sizes[w[1]]; break;
        case REC_MARK:           cur_draw = w[0]; break;
        case REC_BIND_PIPELINE:  cur_pipe = w[0]; break;
        case REC_BIND_TARGETS:   cur_nt = w[0] > 4 ? 4 : w[0]; cur_t = cur_nt ? w[2] : 0; break;
        case REC_SAMPLE_GRID:    cur_sx = w[0] ? w[0] : 1; cur_sy = w[1] ? w[1] : 1; break;
        case REC_VS_CONST:       cur_vs = p; cur_vs_n = bytes; break;
        case REC_PS_CONST:       cur_ps = p; cur_ps_n = bytes; break;
        case REC_BIND_TEXTURES:  memcpy(&cur_tx, p, sizeof cur_tx); break;
        case REC_DRAW: {
            if (cur_draw >= REC_VARIANT_MARK || cur_draw > last_draw || skip_set.count(cur_draw)) break;
            RecDraw d;
            d.draw = cur_draw; d.pipe = cur_pipe; d.target = cur_t; d.ntargets = cur_nt;
            d.tex_mask = cur_tx.mask; d.sx = cur_sx; d.sy = cur_sy;
            d.nv = w[1]; d.stride = w[2]; d.ni = w[3];
            d.verts = p + 16; d.vs = cur_vs; d.vs_n = cur_vs_n; d.ps = cur_ps; d.ps_n = cur_ps_n;
            if (cur_tx.mask & 1u) {
                d.tex0 = resolve_img(cur_tx.unit[0].handle);
                d.srgb0 = is_srgb.count(cur_tx.unit[0].handle) > 0;
            }
            for (uint32_t u = 0; u < 16; u++)
                if (cur_tx.mask >> u & 1u) d.all_tex.push_back(resolve_img(cur_tx.unit[u].handle));
            draws.push_back(std::move(d));
            break;
        }
        default: break;
        }
    }

    // Find the last draw writing rd.obj.
    int end_idx = -1;
    for (int i = (int)draws.size() - 1; i >= 0; i--) {
        if (draws[i].ntargets == 1 && draws[i].target == rd.obj) { end_idx = i; break; }
    }
    if (end_idx < 3) return false;

    const uint32_t lpipe = draws[end_idx].pipe;
    auto pit = pipes_.find(lpipe);
    if (pit == pipes_.end() || !pit->second.rec) return false;
    rec_pipeline r; memcpy(&r, pit->second.rec, sizeof r);
    const std::string vs_hlsl((const char*)pit->second.rec + sizeof r, r.vs_bytes ? r.vs_bytes - 1 : 0);
    const std::string ps_hlsl((const char*)pit->second.rec + sizeof r + r.vs_bytes, r.ps_bytes ? r.ps_bytes - 1 : 0);
    if (r.rs[RS_BLEND] || r.rs[RS_ALPHA_TEST] || r.stride != 32) return false;
    if (vs_hlsl.find("vp_mul(((v[0]).xyxx),((vp_c[467]).xyxx))+((vp_c[467]).zwzz)") == std::string::npos ||
        vs_hlsl.find("vp_mul(((v[8]).xyxx),((vp_c[466]).xyxx))+((vp_c[466]).zwzz)") == std::string::npos)
        return false;
    if (ps_hlsl.find("_rsx_gamma_input(rsx_tex[0].Sample(rsx_samp[0], ((r[0]).xyzw).xy), 7u)") == std::string::npos ||
        ps_hlsl.find("_rsx_srgb_output") == std::string::npos ||
        ps_hlsl.find("discard") != std::string::npos)
        return false;

    auto check_step = [&](const RecDraw& d, ExpoStep& st, float& x0_out, float& y0_out) -> bool {
        if (d.pipe != lpipe || d.ntargets != 1 || d.sx * d.sy > 1 || d.nv != 4 || d.ni != 6 ||
            d.stride != 32 || d.tex_mask != 1u || d.srgb0 || !d.vs || d.vs_n < 468 * 16 || !d.ps || d.ps_n < 32)
            return false;
        const float (*vc)[4] = (const float (*)[4])d.vs;
        const float (*fc)[4] = (const float (*)[4])d.ps;
        if (fc[0][0] != 0.0f || fc[0][2] != 1.0f || fc[1][1] != 1.0f || fc[1][3] != 0.0f) return false;
        const float (*vt)[8] = (const float (*)[8])d.verts;
        static const float kQuad[4][2] = { {0,0}, {1,0}, {0,1}, {1,1} };
        for (int k = 0; k < 4; k++)
            if (vt[k][0] != kQuad[k][0] || vt[k][1] != kQuad[k][1] ||
                vt[k][4] != kQuad[k][0] || vt[k][5] != kQuad[k][1])
                return false;
        auto di = sizes.find(d.target), si = sizes.find(d.tex0);
        if (di == sizes.end() || si == sizes.end() || di->second.fmt != 3 || si->second.fmt != 3) return false;
        uint32_t dsw = 0, dsh = 0, ssw = 0, ssh = 0;
        scaled_dims(di->second.w, di->second.h, dsw, dsh);
        scaled_dims(si->second.w, si->second.h, ssw, ssh);
        if (dsw != di->second.w || dsh != di->second.h) return false;   // ladder targets stay at recorded size
        const float x0 = (vc[467][2] + 1.0f) * 0.5f * (float)di->second.w;
        const float x1 = (vc[467][0] + vc[467][2] + 1.0f) * 0.5f * (float)di->second.w;
        const float y0 = (1.0f - vc[467][3]) * 0.5f * (float)di->second.h;
        const float y1 = (1.0f - (vc[467][1] + vc[467][3])) * 0.5f * (float)di->second.h;
        const int dw = (int)std::lround(x1 - x0), dh = (int)std::lround(y1 - y0);
        if (dw <= 0 || dh <= 0) return false;
        x0_out = x0; y0_out = y0;
        st.dst_w = (uint32_t)dw; st.dst_h = (uint32_t)dh;
        st.src_tex_w = ssw; st.src_tex_h = ssh;
        st.u0 = vc[466][2]; st.v0 = vc[466][3]; st.du = vc[466][0]; st.dv = vc[466][1];
        return true;
    };

    // Walk backwards from end_idx collecting contiguous ladder draws.
    int start_idx = end_idx;
    std::set<uint32_t> internal;
    while (start_idx >= 0) {
        ExpoStep tmp; float x0 = 0, y0 = 0;
        if (!check_step(draws[start_idx], tmp, x0, y0)) { start_idx++; break; }
        internal.insert(draws[start_idx].target);
        if (snaps.count(draws[start_idx].tex0)) internal.insert(draws[start_idx].tex0);
        if (start_idx == 0) break;
        start_idx--;
    }
    const int nsteps = end_idx - start_idx + 1;
    if (nsteps < 4 || nsteps > 16) return false;

    const uint32_t first_draw = draws[start_idx].draw;
    const uint32_t last_dr = draws[end_idx].draw;
    // Must not cross any segment boundary, inst_draw_, or blend_draw_.
    for (const Segment& s : segs_)
        if ((first_draw < s.first && last_dr >= s.first) || (first_draw <= s.last && last_dr > s.last)) return false;
    if ((inst_draw_ >= first_draw && inst_draw_ <= last_dr) ||
        (blend_draw_ && blend_draw_ >= first_draw && blend_draw_ <= last_dr))
        return false;

    const uint32_t in_obj = draws[start_idx].tex0;
    if (internal.count(in_obj) || snaps.count(in_obj)) return false;
    // Internal objects must never be touched by carry or by any draw outside [start_idx..end_idx].
    for (const Carry& c : carry)
        if (internal.count(c.from) || internal.count(c.to)) return false;
    for (int i = 0; i < (int)draws.size(); i++) {
        if (i >= start_idx && i <= end_idx) continue;
        if (internal.count(draws[i].target)) return false;
        for (uint32_t t : draws[i].all_tex)
            if (internal.count(t)) return false;
    }

    ExpoParams ep{};
    ep.num_steps = (uint32_t)nsteps;
    ep.read_w = rd.w; ep.read_h = rd.h;
    uint32_t prev_obj = in_obj;
    uint32_t prev_w = sizes[in_obj].w, prev_h = sizes[in_obj].h;
    scaled_dims(prev_w, prev_h, prev_w, prev_h);
    for (int k = 0; k < nsteps; k++) {
        const RecDraw& d = draws[start_idx + k];
        float x0 = 0, y0 = 0;
        if (!check_step(d, ep.steps[k], x0, y0)) return false;
        uint32_t actual_src = d.tex0;
        if (snaps.count(actual_src)) actual_src = snaps[actual_src];
        if (actual_src != prev_obj) return false;
        ep.steps[k].src_w = prev_w; ep.steps[k].src_h = prev_h;
        if (k + 1 < nsteps) {
            if (std::fabs(x0) > 0.05f || std::fabs(y0) > 0.05f) return false;
        } else {
            if (std::fabs(x0 - (float)rd.x) > 0.05f || std::fabs(y0 - (float)rd.y) > 0.05f ||
                ep.steps[k].dst_w != rd.w || ep.steps[k].dst_h != rd.h)
                return false;
        }
        const uint32_t npix = ep.steps[k].dst_w * ep.steps[k].dst_h;
        if (k == 0 && npix > 65536) return false;
        if (k == 1 && npix > 16384) return false;
        if (k == 2 && npix > 2048)  return false;
        if (k >= 3 && ((k & 1) == 1 ? npix > 1024 : npix > 2048)) return false;
        prev_obj = d.target;
        prev_w = ep.steps[k].dst_w; prev_h = ep.steps[k].dst_h;
    }

    out.valid = true;
    out.first_draw = first_draw;
    out.last_draw = last_dr;
    out.in_obj = in_obj;
    out.params = ep;
    for (int k = 0; k < nsteps; k++) out.skip_draws.push_back(draws[start_idx + k].draw);
    out.internal_objs.assign(internal.begin(), internal.end());
    return true;
}

bool Player::init_compute_expo(const Image& in_im, std::string& err)
{
    const ExpoParams& ep = expo_plan_.params;
    mem_what_ = "expo: compute ladder UBO + scratch"; mem_obj_ = 0;
    if (!make_buffer(expo_ubo_, sizeof ep, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
        !make_buffer(expo_buf_a_, (VkDeviceSize)ep.steps[0].dst_w * ep.steps[0].dst_h * 4,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true) ||
        !make_buffer(expo_buf_b_, (VkDeviceSize)ep.steps[1].dst_w * ep.steps[1].dst_h * 4,
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true)) {
        err = "compute exposure buffers";
        return false;
    }
    memcpy(expo_ubo_.map, &ep, sizeof ep);

    VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = VK_FILTER_LINEAR; sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g.device, &sci, nullptr, &expo_smp_) != VK_SUCCESS) { err = "expo sampler"; return false; }

    VkDescriptorSetLayoutBinding b[5] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
        { 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
        { 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
    };
    VkDescriptorSetLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 5; lci.pBindings = b;
    if (vkCreateDescriptorSetLayout(g.device, &lci, nullptr, &expo_dsl_) != VK_SUCCESS) { err = "expo dsl"; return false; }

    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1; plci.pSetLayouts = &expo_dsl_;
    if (vkCreatePipelineLayout(g.device, &plci, nullptr, &expo_layout_) != VK_SUCCESS) { err = "expo layout"; return false; }

    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
    };
    VkDescriptorPoolCreateInfo dpci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = 1; dpci.poolSizeCount = 3; dpci.pPoolSizes = ps;
    if (vkCreateDescriptorPool(g.device, &dpci, nullptr, &expo_dpool_) != VK_SUCCESS) { err = "expo pool"; return false; }

    VkDescriptorSetAllocateInfo dai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = expo_dpool_; dai.descriptorSetCount = 1; dai.pSetLayouts = &expo_dsl_;
    if (vkAllocateDescriptorSets(g.device, &dai, &expo_set_) != VK_SUCCESS) { err = "expo set"; return false; }

    VkDescriptorBufferInfo bi_ubo{ expo_ubo_.buf, 0, sizeof ep };
    VkDescriptorImageInfo ii_in{ expo_smp_, in_im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorBufferInfo bi_a{ expo_buf_a_.buf, 0, expo_buf_a_.size };
    VkDescriptorBufferInfo bi_b{ expo_buf_b_.buf, 0, expo_buf_b_.size };
    VkDescriptorBufferInfo bi_out{ read_buf_.buf, 0, read_buf_.size };
    VkWriteDescriptorSet wr[5]{};
    for (int k = 0; k < 5; k++) { wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstSet = expo_set_; wr[k].dstBinding = (uint32_t)k; wr[k].descriptorCount = 1; }
    wr[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;         wr[0].pBufferInfo = &bi_ubo;
    wr[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[1].pImageInfo = &ii_in;
    wr[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;         wr[2].pBufferInfo = &bi_a;
    wr[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;         wr[3].pBufferInfo = &bi_b;
    wr[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;         wr[4].pBufferInfo = &bi_out;
    vkUpdateDescriptorSets(g.device, 5, wr, 0, nullptr);

    auto make_cp = [&](const uint32_t* words, size_t nwords, VkPipeline& out_p) -> bool {
        VkShaderModuleCreateInfo sm{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        sm.codeSize = nwords * 4; sm.pCode = words;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(g.device, &sm, nullptr, &mod) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr };
        ci.layout = expo_layout_;
        const VkResult r = vkCreateComputePipelines(g.device, g.pipeline_cache, 1, &ci, nullptr, &out_p);
        vkDestroyShaderModule(g.device, mod, nullptr);
        return r == VK_SUCCESS;
    };
    if (!make_cp(kExpoStep0Spv, sizeof kExpoStep0Spv / 4, expo_p0_) ||
        !make_cp(kExpoStep1Spv, sizeof kExpoStep1Spv / 4, expo_p1_) ||
        !make_cp(kExpoTailSpv,  sizeof kExpoTailSpv  / 4, expo_pt_)) {
        err = "compute exposure pipelines";
        return false;
    }
    return true;
}

void Player::record_compute_expo(VkCommandBuffer c) const
{
    const ExpoParams& ep = expo_plan_.params;
    VkMemoryBarrier cb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    cb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    cb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, expo_layout_, 0, 1, &expo_set_, 0, nullptr);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, expo_p0_);
    vkCmdDispatch(c, (ep.steps[0].dst_w + 15u) / 16u, (ep.steps[0].dst_h + 15u) / 16u, 1);
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &cb, 0, nullptr, 0, nullptr);

    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, expo_p1_);
    vkCmdDispatch(c, (ep.steps[1].dst_w + 15u) / 16u, (ep.steps[1].dst_h + 15u) / 16u, 1);
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &cb, 0, nullptr, 0, nullptr);

    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, expo_pt_);
    vkCmdDispatch(c, 1, 1, 1);

    VkMemoryBarrier hb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    hb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &hb, 0, nullptr, 0, nullptr);
}

bool Player::prepare(uint32_t last_draw, std::string& err, const std::vector<uint32_t>& per_frame,
                     const std::vector<Carry>& carry, const std::vector<Segment>& segments,
                     const std::vector<Read>& reads)
{
    for (size_t i = 0; i < segments.size(); i++) {
        const Segment& s = segments[i];
        // The last segment may end on the last draw (tail_cmd_ then holds only
        // the frame's end: the conversions, carries and reads).
        if (s.first < 2 || s.last < s.first || s.last > last_draw || (i && s.first != segments[i - 1].last + 1) ||
            segments.size() > 32) {
            err = "segment " + std::to_string(i) + ": draws " + std::to_string(s.first) + ".." + std::to_string(s.last) +
                  " must lie inside 2.." + std::to_string(last_draw) + ", after the one before it";
            return false;
        }
    }
    segs_ = segments;
    prep_reads_ = reads;
    prep_carry_ = carry;
    has_compute_expo_ = false;
    expo_plan_ = ExpoPlan();

    // Pre-allocate read_buf_ (with STORAGE_BUFFER_BIT so compute exposure can write directly to it).
    read_at_.clear();
    if (!reads.empty()) {
        VkDeviceSize rsz = 0;
        for (const Read& r : reads) {
            if (!r.w || !r.h) { err = "read: empty rect"; return false; }
            read_at_.push_back(rsz);
            rsz += ((VkDeviceSize)r.w * r.h * 4 + 15) / 16 * 16;
        }
        mem_what_ = "reads: exposure rectangles (host)"; mem_obj_ = 0;
        if (!make_buffer(read_buf_, rsz, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
            err = "read buffer";
            return false;
        }
        memset(read_buf_.map, 0, (size_t)rsz);
    }
    // The instanced draw's variants (REC_VARIANT_MARK | k << 8 | draw): their
    // constants are per-frame data; variants of any other draw are ignored.
    std::vector<uint32_t> pf = per_frame;
    uint32_t draw = 0;
    if (inst_draw_)
        for (size_t o = 8; o + 8 <= rec_.size();) {
            uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
            if (op == REC_MARK) {
                memcpy(&draw, &rec_[o + 8], 4);
                if (draw >= REC_VARIANT_MARK && (draw & 0xFFu) == inst_draw_) pf.push_back(draw);
            }
            o += 8 + bytes;
        }
    // The data the drawn draws use (up to last_draw, and the instanced draw's
    // variants), kept for good: one pass to size it, as build() allocates it
    // (per draw: vertices at 16, indices at 4, the current constants at ua).
    VkDeviceSize need = 0, dyn_need = 0;
    const VkDeviceSize ua = g.props.limits.minUniformBufferOffsetAlignment;
    draw = 0;
    uint32_t vs_n = 0, ps_n = 0;
    std::vector<uint32_t> pf_sorted = pf;   // membership only (binary search; was a scan per record op)
    std::sort(pf_sorted.begin(), pf_sorted.end());
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        const uint32_t* w = (const uint32_t*)&rec_[o + 8];
        if (op == REC_MARK) draw = w[0];
        if (op == REC_VS_CONST) vs_n = bytes;
        if (op == REC_PS_CONST) ps_n = bytes;
        const bool variant = draw >= REC_VARIANT_MARK;
        const bool kept = op == REC_DRAW && std::binary_search(pf_sorted.begin(), pf_sorted.end(), draw);
        if (op == REC_DRAW && (variant ? kept : draw <= last_draw)) {
            VkDeviceSize n = vs_n + ps_n + 2 * ua;
            if (draw != inst_draw_ && !variant) n += (VkDeviceSize)w[1] * w[2] + 16 + (VkDeviceSize)w[3] * 4 + 4;   // instanced, variants: no vertices
            (kept ? dyn_need : need) += n;
        }
        o += 8 + bytes;
    }
    if (time_on_) time_stage("player: prepare: data sized");
    // The instanced draw's resident data: corners and indices (inst_head_,
    // written by build), then every source; copied in below, through ring_.
    if (inst_draw_) {
        if (!segments.empty() && inst_draw_ >= segments[0].first) { err = "the instanced draw must come before the segments"; return false; }
        VkDeviceSize size = kInstHead;
        inst_at_.clear(); inst_count_.clear();
        for (const InstanceSource& s : inst_src_) { inst_at_.push_back(size); inst_count_.push_back(s.count); size += (VkDeviceSize)s.count * 48; }
        mem_what_ = "instance: corners, indices, " + std::to_string(inst_src_.size()) + " clouds x 48 B a point"; mem_obj_ = 0;
        if (!make_buffer(inst_buf_, size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) { err = "instance buffer"; return false; }
        VkCommandPoolCreateInfo ipc{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        ipc.queueFamilyIndex = g.family;
        vkCreateCommandPool(g.device, &ipc, nullptr, &inst_pool_);
        VkCommandBufferAllocateInfo iai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        iai.commandPool = inst_pool_; iai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; iai.commandBufferCount = 1;
        vkAllocateCommandBuffers(g.device, &iai, &inst_cmd_);
    }
    // In GPU memory: the particle draw alone reads 17 MB of vertices a frame.
    const VkBufferUsageFlags use = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (mem_on_) { mem_last_ = last_draw; fury_mem_stage("player: prepare"); }
    mem_what_ = "static: every draw's vertices, indices, constants";
    const bool made = make_buffer(static_, need, use | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    mem_what_ = "stage: static's upload (host)";
    const bool made2 = made && make_buffer(stage_, need, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    mem_what_ = "dyn: per-frame draws' data (host)";
    if (!made2 || (dyn_need && !make_buffer(dyn_, dyn_need, use))) { err = "static buffer"; return false; }
    if (mem_on_) fury_mem_stage("player: instance, static, stage, dyn buffers");
    if (time_on_) time_stage("player: prepare: instance, static, stage, dyn buffers made");
    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = g.family;
    vkCreateCommandPool(g.device, &pci, nullptr, &frame_pool_);
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = frame_pool_; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    // frame_cmd_, the segments, tail_cmd_ (with segments), post_cmd_ (instanced).
    const uint32_t ninst = inst_draw_ ? 1 : 0;
    cai.commandBufferCount = (segs_.empty() ? 1 : 2 + (uint32_t)segs_.size()) + ninst;
    std::vector<VkCommandBuffer> cbs(cai.commandBufferCount);
    vkAllocateCommandBuffers(g.device, &cai, cbs.data());
    frame_cmd_ = cbs[0];
    seg_cmds_.assign(cbs.begin() + 1, cbs.end() - ninst - (segs_.empty() ? 0 : 1));
    tail_cmd_ = segs_.empty() ? VK_NULL_HANDLE : cbs[cbs.size() - 1 - ninst];
    post_cmd_ = ninst ? cbs.back() : VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    for (uint32_t i = 0; i < cai.commandBufferCount; i++) vkBeginCommandBuffer(cbs[i], &bi);
    // The blend choices' command buffers and the one after them.
    blend_cmds_.clear(); blend_post_cmd_ = VK_NULL_HANDLE; blend_sel_ = 0;
    std::vector<VkCommandBuffer> bcbs;
    if (blend_draw_ && !blend_k_.empty()) {
        if ((!segments.empty() && blend_draw_ >= segments[0].first) || (inst_draw_ && blend_draw_ <= inst_draw_) ||
            blend_draw_ < 2 || blend_draw_ > last_draw) {
            err = "the blend choices' draw " + std::to_string(blend_draw_) + " must come after the instanced draw and before the segments";
            return false;
        }
        cai.commandBufferCount = (uint32_t)blend_k_.size() + 1;
        bcbs.resize(cai.commandBufferCount);
        vkAllocateCommandBuffers(g.device, &cai, bcbs.data());
        for (VkCommandBuffer c : bcbs) vkBeginCommandBuffer(c, &bi);
        blend_cmds_.assign(bcbs.begin(), bcbs.end() - 1);
        blend_post_cmd_ = bcbs.back();
        blend_sel_ = UINT32_MAX;   // build(): the choice equal to the recorded constants
    }
    inst_vars_.clear(); inst_var_ = 0;
    if (mem_on_) mem_cmds_ = (uint32_t)(cbs.size() + bcbs.size());
    // premake()'s threads (if any) end here, before build asks for pipelines;
    // nothing above touches pipes_ or ms_pipes_.
    if (!pm_pool_.empty()) {
        premake_join();
        if (time_on_) time_stage("player: prepare: the pipelines made ahead joined");
    }
    bool ok = build(last_draw, true, std::string(), std::string(), err, pf);
    premade_drop();
    if (ok && (stage_.used > stage_.size || dyn_.used > dyn_.size)) { err = "the static or per-frame buffer was sized short"; ok = false; }
    if (mem_on_) fury_mem_stage("player: build (images, pipelines, sets, commands)");
    if (time_on_) time_stage("player: prepare: build (images, pipelines, sets, commands recorded)");
    if (ok && inst_draw_ && !inst_st_.pipe) { err = "the instanced draw was not recorded"; ok = false; }
    if (ok && !blend_cmds_.empty() && blend_sel_ >= blend_cmds_.size()) {
        err = "draw " + std::to_string(blend_draw_) + ": no blend choice equals its recorded constants";
        ok = false;
    }
    // The frame's end: the last command buffer.
    const VkCommandBuffer end = tail_cmd_ ? tail_cmd_ : blend_post_cmd_ ? blend_post_cmd_ : post_cmd_ ? post_cmd_ : frame_cmd_;
    for (const Carry& c : carry) {
        const Image *a = image_of(c.from), *b = image_of(c.to);
        if (!a || !b || a->w != b->w || a->h != b->h || a->fmt != b->fmt) { err = "carry: objects do not match"; ok = false; break; }
        copy_image(end, *a, *b);
        written_.push_back(c.to);
    }
    // The reads: when compute exposure already wrote directly into read_buf_,
    // skip the image-to-buffer copies; otherwise copy with optimal layouts.
    std::vector<VkBufferImageCopy> rcopy;
    std::vector<const Image*> rimg;
    if (ok && !reads.empty() && !has_compute_expo_) {
        for (size_t i = 0; i < reads.size(); i++) {
            const Read& r = reads[i];
            const Obj* o = target_of(r.obj);
            const Image* im = o ? &o->im : nullptr;
            if (!im || o->sx * o->sy > 1 || format_bytes(im->fmt) != 4 || !r.w || !r.h || r.x + r.w > im->w ||
                r.y + r.h > im->h) { err = "read: object " + std::to_string(r.obj) + " is no 4-byte target holding the rectangle"; ok = false; break; }
            VkBufferImageCopy c{};
            c.bufferOffset = read_at_[i];
            c.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, im->base_mip, 0, 1 };
            c.imageOffset = { (int32_t)r.x, (int32_t)r.y, 0 };
            c.imageExtent = { r.w, r.h, 1 };
            rcopy.push_back(c); rimg.push_back(im);
        }
        if (ok) {
            for (size_t i = 0; i < rcopy.size(); i++) {
                img_barrier(end, rimg[i]->img, VK_IMAGE_ASPECT_COLOR_BIT, rimg[i]->base_mip, 1,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                vkCmdCopyImageToBuffer(end, rimg[i]->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read_buf_.buf, 1, &rcopy[i]);
                img_barrier(end, rimg[i]->img, VK_IMAGE_ASPECT_COLOR_BIT, rimg[i]->base_mip, 1,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            }
            VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(end, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
    }
    for (VkCommandBuffer c : cbs) vkEndCommandBuffer(c);
    for (VkCommandBuffer c : bcbs) vkEndCommandBuffer(c);
    if (!ok || !output_) return false;
    // The staged data into GPU memory, the carried pairs' starting state,
    // the reads of the targets as seeded (what the first frame reads);
    // then nothing of the recording is needed.
    g.begin();
    const VkBufferCopy c{ 0, 0, stage_.used };
    vkCmdCopyBuffer(g.cmd, stage_.buf, static_.buf, 1, &c);
    for (const Carry& k : carry) copy_image(g.cmd, *image_of(k.to), *image_of(k.from));
    if (has_compute_expo_) {
        record_compute_expo(g.cmd);
    } else if (!rcopy.empty()) {
        for (size_t i = 0; i < rcopy.size(); i++) {
            img_barrier(g.cmd, rimg[i]->img, VK_IMAGE_ASPECT_COLOR_BIT, rimg[i]->base_mip, 1,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            vkCmdCopyImageToBuffer(g.cmd, rimg[i]->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read_buf_.buf, 1, &rcopy[i]);
            img_barrier(g.cmd, rimg[i]->img, VK_IMAGE_ASPECT_COLOR_BIT, rimg[i]->base_mip, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        }
    }
    g.submit_wait();
    if (time_on_) time_stage("player: prepare: carries, reads, static upload submitted and waited");
    if (inst_draw_) {
        // The instance data through ring_, a ring's worth at a time: no
        // staging buffer of its full size (the driver keeps freed host
        // memory, so it would stay in the process's private bytes).
        ring_.used = 0;
        g.begin();
        auto put = [&](VkDeviceSize dst, const uint8_t* src, VkDeviceSize n) {
            while (n) {
                if (ring_.used == ring_.size) { g.submit_wait(); g.begin(); ring_.used = 0; }
                const VkDeviceSize k = std::min(n, ring_.size - ring_.used);
                memcpy(ring_.map + ring_.used, src, (size_t)k);
                const VkBufferCopy ic{ ring_.used, dst, k };
                vkCmdCopyBuffer(g.cmd, ring_.buf, inst_buf_.buf, 1, &ic);
                ring_.used = std::min(ring_.size, ring_.used + (k + 15) / 16 * 16);
                dst += k; src += k; n -= k;
            }
        };
        put(0, inst_head_, kInstHead);
        for (size_t i = 0; i < inst_src_.size(); i++)
            put(inst_at_[i], (const uint8_t*)inst_src_[i].points, (VkDeviceSize)inst_src_[i].count * 48);
        g.submit_wait();
    }
    if (mem_on_) fury_mem_stage("player: uploads (static, instance)");
    if (time_on_) time_stage("player: prepare: instance data uploaded");
    inst_src_.clear();
    for (Buffer* b : { &stage_, &ring_ }) {
        if (!b->buf) continue;
        mem_freed(b->mem);
        vkDestroyBuffer(g.device, b->buf, nullptr); vkFreeMemory(g.device, b->mem, nullptr);
        *b = Buffer();
    }
    std::vector<uint8_t>().swap(rec_);
    info_.clear(); info_made_ = false;   // draw_info and bound answer from rec_ (now none)
    bound_.clear(); bound_made_ = false;
    for (auto& kv : pipes_) { kv.second.rec = nullptr; std::vector<uint32_t>().swap(kv.second.vs); std::vector<uint32_t>().swap(kv.second.ps); }
    if (mem_on_) fury_mem_stage("player: stage, ring, record, SPIR-V freed");
    if (time_on_) time_stage("player: prepare: stage, ring, record, SPIR-V freed");
    return true;
}

bool Player::make_set(VkBuffer buf, VkDeviceSize vsat, uint32_t vs_n, VkDeviceSize psat, uint32_t ps_n,
                      const rec_textures& tex, VkDescriptorSet& set)
{
    const TimeAdd timed(time_on_, time_set_ms_, &time_sets_);
    VkDescriptorSetAllocateInfo dai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dai.descriptorPool = dpool_; dai.descriptorSetCount = 1; dai.pSetLayouts = &dsl_;
    const size_t p0 = mem_on_ ? fury_private_bytes() : 0;
    if (vkAllocateDescriptorSets(g.device, &dai, &set) != VK_SUCCESS) return false;
    if (mem_on_) { mem_priv_sets_ += (long long)fury_private_bytes() - (long long)p0; mem_sets_++; }
    VkDescriptorBufferInfo bi[2] = { { buf, vsat, vs_n }, { buf, psat, ps_n } };
    VkDescriptorImageInfo ii[16], si[16];
    for (uint32_t u = 0; u < 16; u++) {
        const Image* im = (tex.mask >> u & 1) ? image_of(tex.unit[u].handle) : nullptr;
        auto v = objs_.find(tex.unit[u].handle);
        const VkImageLayout il = (im && (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
                                     ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                     : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[u] = { VK_NULL_HANDLE, im ? v->second.im.view : dummy_.view, il };
        rec_unit def{}; def.wrap_s = def.wrap_t = def.wrap_r = 3;
        si[u] = { sampler(im ? tex.unit[u] : def), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet wr[4] = {};
    for (int k = 0; k < 4; k++) { wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstSet = set; }
    wr[0].dstBinding = 0; wr[0].descriptorCount = 1; wr[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; wr[0].pBufferInfo = &bi[0];
    wr[1].dstBinding = 1; wr[1].descriptorCount = 1; wr[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; wr[1].pBufferInfo = &bi[1];
    wr[2].dstBinding = kTextureBinding; wr[2].descriptorCount = 16; wr[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; wr[2].pImageInfo = ii;
    wr[3].dstBinding = kSamplerBinding; wr[3].descriptorCount = 16; wr[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; wr[3].pImageInfo = si;
    vkUpdateDescriptorSets(g.device, 4, wr, 0, nullptr);
    return true;
}

bool Player::build(uint32_t last_draw, bool live, const std::string& dump_inputs,
                   const std::string& dump_final, std::string& err, const std::vector<uint32_t>& per_frame)
{
    // Detect the recording's full-res target dimensions (REC_INIT can be 1280x720 even on 1080.rec).
    rec_init_w_ = rec_init_h_ = 0;
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        if (op == REC_TARGET_CREATE && bytes >= 16) {
            uint32_t tw, th;
            memcpy(&tw, &rec_[o + 16], 4);
            memcpy(&th, &rec_[o + 20], 4);
            if ((uint64_t)tw * th > (uint64_t)rec_init_w_ * rec_init_h_) { rec_init_w_ = tw; rec_init_h_ = th; }
        }
        o += 8 + bytes;
    }

    // Detect single-pass compute exposure ladder before Pass 1 so unused internal
    // ladder targets & snapshots are never even allocated.
    std::set<uint32_t> expo_skip;
    if (live && g.has_compute && prep_reads_.size() == 1) {
        if (detect_compute_expo(last_draw, prep_reads_[0], prep_carry_, expo_plan_) && expo_plan_.valid) {
            expo_skip.insert(expo_plan_.skip_draws.begin(), expo_plan_.skip_draws.end());
        }
    }

    // A depth target only matters to a draw that tests depth or stencil;
    // the engine gives most passes one they never use (a 2560x720 D32S8
    // each). Those are not made, and their draws bind none: same pixels.
    std::unordered_map<uint32_t, bool> depth_used;
    // Live with skip_draws(): the objects a drawn draw samples (a view as
    // its owner), so that a snapshot no drawn draw reads is not taken.
    const bool skipping = live && (!skip_.empty() || !expo_skip.empty());
    auto skipped = [&](uint32_t d) {
        return skipping && (std::find(skip_.begin(), skip_.end(), d) != skip_.end() || expo_skip.count(d) > 0);
    };
    std::unordered_map<uint32_t, bool> sampled;
    std::unordered_map<uint32_t, bool> needed;
    std::unordered_map<uint32_t, uint64_t> twin_only;
    std::unordered_map<uint32_t, bool> stencil_used;
    std::unordered_map<uint32_t, bool> srgb_viewed;
    // Zero-copy mip-slice aliasing for REC_COPY_TARGET (e.g. glitch blur mip pyramid).
    struct TexMeta { uint32_t fmt = 0, w = 0, h = 0, mips = 1, sel[4]{ 3, 0, 1, 2 }; bool has_upload = false; };
    struct TgtMeta { uint32_t fmt = 0, w = 0, h = 0, seed_rb = 0; bool ms_used = false, snapped = false; };
    struct CopyRec { uint32_t dst = 0, mip = 0, src = 0, cw = 0, ch = 0; };
    std::unordered_map<uint32_t, TexMeta> tex_meta;
    std::unordered_map<uint32_t, TgtMeta> tgt_meta;
    std::vector<CopyRec> copy_recs;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> mip_alias;   // src_tgt -> {dst_tex, mip}
    std::set<uint32_t> copy_dst_rt;
    {
        uint32_t pipe = 0, depth = 0, draw = 0, targets[4] = {}, ntargets = 0, gx = 1, gy = 1;
        std::unordered_map<uint32_t, bool> read;   // sampled, copied, viewed: through shows to the source
        std::unordered_map<uint32_t, uint32_t> owner;   // view -> the object it shows
        std::unordered_map<uint32_t, uint32_t> shows;   // view, sRGB view, snapshot -> its source
        std::vector<uint32_t> srgb_srcs;
        rec_textures tex{}, bound{};
        for (size_t o = 8; o + 8 <= rec_.size();) {
            uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
            const uint32_t* w = (const uint32_t*)&rec_[o + 8];
            if (op == REC_MARK) draw = w[0];
            if (op == REC_BIND_PIPELINE) pipe = w[0];
            if (op == REC_BIND_TARGETS) {
                depth = w[1];
                ntargets = w[0] > 4 ? 4 : w[0];
                for (uint32_t i = 0; i < ntargets; i++) targets[i] = w[2 + i];
            }
            if (op == REC_TEXTURE_CREATE) {
                TexMeta tm; tm.fmt = w[1]; tm.w = w[2]; tm.h = w[3]; tm.mips = w[4] ? w[4] : 1;
                for (int k = 0; k < 4; k++) tm.sel[k] = w[8 + k];
                tex_meta[w[0]] = tm;
            }
            if (op == REC_TEXTURE_UPLOAD && tex_meta.count(w[0])) tex_meta[w[0]].has_upload = true;
            if (op == REC_TARGET_CREATE) tgt_meta[w[0]] = { w[1], w[2], w[3], w[4], false, false };
            if (op == REC_SRGB_VIEW) srgb_srcs.push_back(w[1]);
            if (op == REC_COLOR_SNAPSHOT && tgt_meta.count(w[1])) tgt_meta[w[1]].snapped = true;
            if (live) {
                if (op == REC_SURFACE_VIEW || op == REC_SRGB_VIEW || op == REC_COLOR_SNAPSHOT) { shows[w[0]] = w[1]; read[w[1]] = true; }
                if (op == REC_BIND_TEXTURES) memcpy(&bound, &rec_[o + 8], sizeof bound);
                if (op == REC_SAMPLE_GRID) { gx = w[0] ? w[0] : 1; gy = w[1] ? w[1] : 1; }
                if (op == REC_DRAW && (draw <= last_draw || draw >= REC_VARIANT_MARK) && !expo_skip.count(draw)) {
                    for (uint32_t i = 0; i < ntargets; i++) {
                        needed[targets[i]] = true;
                        if (gx * gy > 1 && tgt_meta.count(targets[i])) tgt_meta[targets[i]].ms_used = true;
                    }
                    if (depth) needed[depth] = true;
                    for (uint32_t u = 0; u < 16; u++)
                        if (bound.mask >> u & 1) needed[bound.unit[u].handle] = read[bound.unit[u].handle] = true;
                    if (depth && (!pipes_.count(pipe) || !pipes_[pipe].rec)) stencil_used[depth] = true;
                    else if (depth) {
                        rec_pipeline r; memcpy(&r, pipes_[pipe].rec, sizeof r);
                        if (r.rs[RS_STENCIL]) stencil_used[depth] = true;
                    }
                    if (depth) {
                        const uint64_t grid = gx * gy == 2 || gx * gy == 4 ? (uint64_t)gx | (uint64_t)gy << 32 : 0;
                        auto it = twin_only.find(depth);
                        if (it == twin_only.end()) twin_only[depth] = grid;
                        else if (it->second != grid) it->second = 0;
                    }
                }
                if (op == REC_COPY_TARGET && draw <= last_draw) {
                    needed[w[0]] = needed[w[2]] = read[w[0]] = read[w[2]] = true;
                    copy_recs.push_back({ w[0], w[1], w[2], w[3], w[4] });
                }
            }
            if (skipping) {
                if (op == REC_SURFACE_VIEW || op == REC_SRGB_VIEW) owner[w[0]] = w[1];
                if (op == REC_BIND_TEXTURES) memcpy(&tex, &rec_[o + 8], sizeof tex);
                if (op == REC_DRAW && draw <= last_draw && !skipped(draw))
                    for (uint32_t u = 0; u < 16; u++)
                        if (tex.mask >> u & 1) {
                            uint32_t h = tex.unit[u].handle;
                            sampled[h] = true;
                            for (int k = 0; k < 4 && owner.count(h); k++) sampled[h = owner[h]] = true;
                        }
            }
            if (op == REC_DRAW && depth && draw <= last_draw && !expo_skip.count(draw) && pipes_.count(pipe)) {
                rec_pipeline r; memcpy(&r, pipes_[pipe].rec, sizeof r);
                if (r.rs[RS_DEPTH_TEST] || r.rs[RS_STENCIL]) depth_used[depth] = true;
            }
            o += 8 + bytes;
        }
        if (expo_plan_.valid) needed[expo_plan_.in_obj] = true;
        for (uint32_t h : srgb_srcs) {
            for (int k = 0; k < 8 && shows.count(h); k++) h = shows[h];
            srgb_viewed[h] = true;
        }
        std::vector<uint32_t> ids;
        for (const auto& kv : needed) ids.push_back(kv.first);
        for (uint32_t h : ids)
            for (int k = 0; k < 8 && shows.count(h); k++) needed[h = shows[h]] = true;
        std::vector<uint32_t> rd;
        for (const auto& kv : read) rd.push_back(kv.first);
        for (uint32_t h : rd)
            for (int k = 0; k < 8 && shows.count(h); k++) read[h = shows[h]] = true;
        for (auto& kv : twin_only)
            if (read.count(kv.first) || !g.sample_shading) kv.second = 0;

        // Prove zero-copy mip-slice aliasing for REC_COPY_TARGET pyramid targets.
        if (live && !copy_recs.empty()) {
            std::unordered_map<uint32_t, int> src_cnt;
            for (const CopyRec& cr : copy_recs) src_cnt[cr.src]++;
            std::set<uint32_t> protected_objs;
            for (const Carry& c : prep_carry_) { protected_objs.insert(c.from); protected_objs.insert(c.to); }
            for (const Read& r : prep_reads_) protected_objs.insert(r.obj);
            for (const CopyRec& cr : copy_recs) {
                if (src_cnt[cr.src] != 1 || protected_objs.count(cr.src) || protected_objs.count(cr.dst)) continue;
                auto ti = tex_meta.find(cr.dst);
                auto si = tgt_meta.find(cr.src);
                if (ti == tex_meta.end() || si == tgt_meta.end()) continue;
                if (ti->second.has_upload || ti->second.fmt != si->second.fmt || cr.mip >= ti->second.mips) continue;
                if (si->second.seed_rb != 0 || si->second.ms_used || si->second.snapped) continue;
                const uint32_t mw = std::max(1u, ti->second.w >> cr.mip);
                const uint32_t mh = std::max(1u, ti->second.h >> cr.mip);
                if (si->second.w != mw || si->second.h != mh || cr.cw != mw || cr.ch != mh) continue;
                mip_alias[cr.src] = { cr.dst, cr.mip };
                copy_dst_rt.insert(cr.dst);
            }
        }
    }
    auto make = [&](uint32_t id) {   // an object the drawn range needs (live), any (verification)
        if (!live || needed.count(id)) return true;
        if (mem_on_) mem_left_++;
        return false;
    };
    // Live: creation and uploads go to g.cmd, run once at the end; clears,
    // copies and draws to frame_cmd_, submitted every frame. Verification:
    // everything to g.cmd, once.
    cmd_ = live ? frame_cmd_ : g.cmd;
    uint32_t draw = 0, drawn = 0, last_target = 0;
    std::vector<uint32_t> pf_sorted = per_frame;   // membership only (binary search)
    std::sort(pf_sorted.begin(), pf_sorted.end());
    auto is_per_frame = [&](uint32_t d) { return std::binary_search(pf_sorted.begin(), pf_sorted.end(), d); };
    auto alloc = [&](VkDeviceSize bytes, VkDeviceSize align) -> std::pair<Buffer*, VkDeviceSize> {
        if (!live) return { &ring_, ring_alloc(bytes, align) };
        Buffer* b = is_per_frame(draw) ? &dyn_ : &stage_;
        const VkDeviceSize at = (b->used + align - 1) / align * align;
        b->used = at + bytes;
        return { b, at };   // stage_: written here, drawn from static_ at the same offset
    };
    auto drawn_from = [&](Buffer* b) { return b == &stage_ ? &static_ : b; };
    struct {
        uint32_t targets[4] = {}, ntargets = 0, depth = 0, pipe = 0;
        const uint8_t *vs = nullptr, *ps = nullptr; uint32_t vs_n = 0, ps_n = 0;
        rec_textures tex{};
        float vp[4] = {}, blend[4] = {};
        uint32_t sc[4] = {}, stencil_ref = 0;
        uint32_t sx = 1, sy = 1, aa = 0;
    } st;
    // Live with segments (prepare): the antialiased targets' twin/grid states
    // as the first segment found them. At the end of each segment each is
    // made to hold again (a conversion where the segment left the needed
    // image stale; a twin a segment made counts as MS_GRID, its state on
    // creation), and the next segment, or what follows them in tail_cmd_, is
    // recorded against the same states whichever segments ran.
    std::unordered_map<uint32_t, int> seg_ms;
    auto seg_end = [&](VkCommandBuffer next) {
        for (auto& kv : objs_) {
            Obj& ob = kv.second;
            if (!ob.ms.img) continue;
            auto it = seg_ms.find(kv.first);
            const int want = it == seg_ms.end() ? MS_GRID : it->second;
            if (want != MS_TWIN) ms_to_grid(&ob);   // the grid must be current
            if (want != MS_GRID) ms_to_twin(&ob);   // the twin must be current
            ob.ms_state = want;
        }
        cmd_ = next;
    };
    size_t seg_at = 0;   // the next segment to start
    // merge_runs() (live): open_, the pass a draw of a run left open (cb null:
    // none); prev_, the last plain draw's pass while only state followed it
    // (the rule's count outside the runs, nothing merged there).
    struct PassKey {
        VkCommandBuffer cb = VK_NULL_HANDLE;
        uint32_t targets[4]{}, ntargets = 0, depth = 0, msi = 0, rw = 0, rh = 0;
        VkImage ca_img[4]{}, da_img = VK_NULL_HANDLE;
        uint32_t ca_mip[4]{};
        VkImageAspectFlags da_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        bool with_depth = false;
        uint32_t first = 0, last = 0;
    };
    PassKey open_, prev_;
    uint32_t merged_saved = 0, merged_runs = 0, would_n = 0;
    std::string merged_list, would_list;
    uint32_t would_first = 0, would_last = 0;
    // A depth whose test cannot fail (live): the image holds its clear value
    // 1.0 (a whole depth clear to 1.0, no drawn draw has written depth since),
    // the draw writes no depth and tests no stencil, and compares LEQUAL or
    // ALWAYS (or tests nothing): every fragment the clip keeps (z in [0, 1])
    // passes, so the draw is the same without the attachment (no load, test or
    // store). depth_one: depth objects holding 1.0 as the frame stands.
    std::unordered_map<uint32_t, bool> depth_one;
    std::string dropped_depth;
    auto rs_of = [&](uint32_t pipe, rec_pipeline& r) {
        auto it = pipes_.find(pipe);
        if (it == pipes_.end() || !it->second.rec) return false;
        memcpy(&r, it->second.rec, sizeof r);
        return true;
    };
    auto writes_depth = [&](uint32_t pipe) {
        rec_pipeline r;
        return !rs_of(pipe, r) || (r.rs[RS_DEPTH_TEST] && r.rs[RS_DEPTH_WRITE]) || r.rs[RS_STENCIL];
    };
    auto depth_noop = [&](uint32_t pipe, uint32_t depth) {
        rec_pipeline r;
        if (!live || !drop_depth_ || !rs_of(pipe, r)) return false;
        auto it = depth_one.find(depth);
        if (it == depth_one.end() || !it->second) return false;
        if (r.rs[RS_STENCIL] || (r.rs[RS_DEPTH_TEST] && r.rs[RS_DEPTH_WRITE])) return false;
        return !r.rs[RS_DEPTH_TEST] || r.rs[RS_DEPTH_FUNC] == 0x0203u || r.rs[RS_DEPTH_FUNC] == 0x0207u;
    };
    // twin_clear() (live): at a clear of colour target T (no twin yet), the
    // stream from `from` on, with the state st as it stands: T's next use is a
    // drawn draw into it antialiased at grid (gx, gy), whose twins ms_twin will
    // make (the same conditions), with only clears of T and ops that touch
    // nothing of T between (no segment boundary, no draw sampling T, no copy,
    // write, snapshot or release of it, nothing created).
    auto twin_due = [&](uint32_t T, size_t from, uint32_t& gx, uint32_t& gy) -> bool {
        if (!live || !twin_clear_ || !g.sample_shading) return false;
        auto ti = objs_.find(T);
        if (ti == objs_.end() || ti->second.kind != 2 || ti->second.ms.img) return false;
        uint32_t targets[4], ntargets = st.ntargets, depth = st.depth, sx = st.sx, sy = st.sy, d = draw;
        memcpy(targets, st.targets, sizeof targets);
        rec_textures tex; memcpy(&tex, &st.tex, sizeof tex);
        std::vector<uint32_t> shows_t{ T };   // T and its views
        for (const auto& kv : objs_) if (kv.second.kind == 3 && kv.second.owner == T) shows_t.push_back(kv.first);
        auto is_t = [&](uint32_t h) { return std::find(shows_t.begin(), shows_t.end(), h) != shows_t.end(); };
        std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> made;   // created after the clear: its size
        auto twin_ok = [&](uint32_t id) {   // ms_twin(id, sx, sy) succeeds
            auto mi = made.find(id);
            if (mi != made.end()) return mi->second.first % sx == 0 && mi->second.second % sy == 0;
            auto it = objs_.find(id);
            if (it == objs_.end()) return true;   // not made: not bound
            const Obj& ob = it->second;
            return ob.ms.img ? ob.sx == sx && ob.sy == sy : ob.im.w % sx == 0 && ob.im.h % sy == 0;
        };
        for (size_t o = from; o + 8 <= rec_.size();) {
            uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
            const uint32_t* w = (const uint32_t*)&rec_[o + 8];
            o += 8 + bytes;
            switch (op) {
            case REC_MARK:
                d = w[0];
                for (const Segment& s : segs_) if (d == s.first) return false;
                if (!segs_.empty() && d == segs_.back().last + 1) return false;
                break;
            case REC_SAMPLE_GRID: sx = w[0] ? w[0] : 1; sy = w[1] ? w[1] : 1; break;
            case REC_BIND_TARGETS:
                ntargets = w[0] > 4 ? 4 : w[0]; depth = w[1];
                for (uint32_t i = 0; i < ntargets; i++) targets[i] = w[2 + i];
                break;
            case REC_BIND_TEXTURES: memcpy(&tex, &rec_[o - bytes], sizeof tex); break;
            case REC_SURFACE_VIEW: case REC_SRGB_VIEW: if (is_t(w[1])) shows_t.push_back(w[0]); break;
            case REC_CLEAR_COLOR: case REC_CLEAR_COLOR_RECT: break;   // cleared again: both, then
            case REC_TARGET_WRITE: if (w[0] == T) return false; break;
            case REC_COPY_TARGET: if (w[0] == T || w[2] == T) return false; break;
            case REC_COLOR_SNAPSHOT: if (w[1] == T) return false; break;
            case REC_RELEASE: if (w[0] == T) return false; break;
            case REC_TARGET_CREATE: if (w[0] == T) return false; made[w[0]] = { w[2], w[3] }; break;
            case REC_DEPTH_CREATE: made[w[0]] = { w[1], w[2] }; break;
            case REC_DRAW: {
                if (d >= REC_VARIANT_MARK || skipped(d)) break;   // no command
                if (d > last_draw) return false;
                for (uint32_t u = 0; u < 16; u++) if ((tex.mask >> u & 1) && is_t(tex.unit[u].handle)) return false;
                bool into = false;
                for (uint32_t i = 0; i < ntargets; i++) into |= targets[i] == T;
                if (!into) break;
                const uint32_t n = sx * sy;
                if (n != 2 && n != 4) return false;
                for (uint32_t i = 0; i < ntargets; i++) if (!twin_ok(targets[i])) return false;
                if (depth && !twin_ok(depth)) return false;
                gx = sx; gy = sy;
                return true;
            }
            default: break;
            }
        }
        return false;
    };
    uint32_t twins_cleared = 0;
    std::string twin_list;
    // dont_care_loads() (live): the fragment program may drop samples (kill,
    // terminate, demote, or writes the sample mask).
    auto ps_may_drop = [&](uint32_t pipe) {
        auto it = pipes_.find(pipe);
        if (it == pipes_.end()) return true;
        const std::vector<uint32_t>& s = it->second.ps;
        if (s.size() < 5) return true;
        for (size_t i = 5; i < s.size();) {
            const uint32_t opc = s[i] & 0xFFFFu, len = s[i] >> 16;
            if (!len || i + len > s.size()) return true;
            if (opc == 252 || opc == 4416 || opc == 5380) return true;   // OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation
            if (opc == 71 && len >= 4 && s[i + 2] == 11 && s[i + 3] == 20) return true;   // OpDecorate BuiltIn SampleMask
            if (opc == 72 && len >= 5 && s[i + 3] == 11 && s[i + 4] == 20) return true;   // OpMemberDecorate BuiltIn SampleMask
            i += len;
        }
        return false;
    };
    std::string dont_care_list, load_kept;
    uint32_t dont_care_n = 0, per_frame_unchecked = 0;
    auto note_would = [&]() {   // a stretch of draws the rule would join, closed
        if (!would_first) return;
        would_n += would_last - would_first;   // pass boundaries the rule would drop there
        would_list += (would_list.empty() ? "" : ", ") + std::to_string(would_first) + ".." + std::to_string(would_last);
        would_first = 0;
    };
    auto close_pass = [&]() {
        if (!open_.cb) return;
        vkCmdEndRendering(open_.cb);
        end_render_barriers(open_.cb, open_.ntargets, open_.ca_img, open_.ca_mip,
                            open_.with_depth, open_.da_img, open_.da_aspect);
        if (open_.last > open_.first) {
            merged_saved += open_.last - open_.first;
            merged_runs++;
            merged_list += (merged_list.empty() ? "" : ", ") + std::to_string(open_.first) + ".." + std::to_string(open_.last);
        }
        open_ = PassKey();
    };
    // The rule: whether draw d, with the state st as it stands at its REC_DRAW,
    // may be recorded into pass k without anything between them.
    auto joins = [&](const PassKey& k, uint32_t d) -> bool {
        if (!live || !k.cb || k.cb != cmd_ || d >= REC_VARIANT_MARK || d > last_draw || skipped(d) || d == inst_draw_ ||
            (d == blend_draw_ && !blend_cmds_.empty()))
            return false;
        if (st.ntargets != k.ntargets || !st.ntargets) return false;
        for (uint32_t i = 0; i < st.ntargets; i++) {
            if (st.targets[i] != k.targets[i] || !objs_.count(st.targets[i])) return false;
            if (objs_[st.targets[i]].pending_clear) return false;
        }
        const bool wd = st.depth && objs_.count(st.depth);
        if (wd != k.with_depth || (wd && st.depth != k.depth)) return false;
        // The sample grid as the draw below takes it, with no twin to make:
        // a twin made here would need a conversion inside the pass.
        uint32_t m = 0;
        if (st.sx * st.sy > 1 && g.sample_shading) {
            m = st.sx * st.sy == 2 ? 1 : st.sx * st.sy == 4 ? 2 : 0;
            auto twin_ok = [&](uint32_t id) { const Obj& ob = objs_[id]; return ob.ms.img && ob.sx == st.sx && ob.sy == st.sy; };
            for (uint32_t i = 0; m && i < st.ntargets; i++) if (!twin_ok(st.targets[i])) return false;
            if (m && wd && !twin_ok(st.depth)) return false;
        }
        if (m != k.msi) return false;
        // Its attachments need no conversion: the pass's draws left them in the
        // state this draw wants (MS_TWIN when drawn at pixel size).
        auto conv_free = [&](uint32_t id) {
            const Obj& ob = objs_[id];
            return !ob.ms.img || (m ? ob.ms_state != MS_GRID : ob.ms_state != MS_TWIN);
        };
        for (uint32_t i = 0; i < st.ntargets; i++) if (!conv_free(st.targets[i])) return false;
        if (wd && !conv_free(st.depth)) return false;
        const uint32_t sx = m ? st.sx : 1, sy = m ? st.sy : 1;
        const Image& t0 = objs_[st.targets[0]].im;
        if (t0.w / sx != k.rw || t0.h / sy != k.rh) return false;
        // No texture is an image of the pass (no feedback), none needs a
        // conversion (ms_to_grid of a twin newer than its grid).
        std::vector<VkImage> att;
        for (uint32_t i = 0; i < st.ntargets; i++) { att.push_back(objs_[st.targets[i]].im.img); att.push_back(objs_[st.targets[i]].ms.img); }
        if (wd) { att.push_back(objs_[st.depth].im.img); att.push_back(objs_[st.depth].ms.img); }
        for (uint32_t u = 0; u < 16; u++) {
            if (!(st.tex.mask >> u & 1)) continue;
            const uint32_t h = st.tex.unit[u].handle;
            const Image* im = image_of(h);
            if (im && im->img && std::find(att.begin(), att.end(), im->img) != att.end()) return false;
            const Obj* to = target_of(h);
            if (to && to->ms.img && to->ms_state == MS_TWIN) return false;
            for (uint32_t i = 0; to && i < st.ntargets; i++) if (to == &objs_[st.targets[i]]) return false;
        }
        return true;
    };
    g.begin();
    // Pre-create mip-aliased REC_COPY_TARGET destination textures with COLOR_ATTACHMENT_BIT
    // so pyramid target draws render directly into their mip slices with zero copies.
    for (uint32_t dst_id : copy_dst_rt) {
        if (!make(dst_id)) continue;
        const TexMeta& tm = tex_meta[dst_id];
        uint32_t sw = tm.w, sh = tm.h;
        scaled_dims(tm.w, tm.h, sw, sh);
        Obj& ob = objs_[dst_id]; ob.kind = 1;
        mem_what_ = "texture (mip-aliased RT)"; mem_obj_ = dst_id;
        if (!make_image(ob.im, be_format(tm.fmt), sw, sh, tm.mips, true, VK_SAMPLE_COUNT_1_BIT, srgb_viewed.count(dst_id) > 0)) {
            err = "mip-aliased texture"; return false;
        }
        ob.im.rec_w = tm.w; ob.im.rec_h = tm.h;
        vkDestroyImageView(g.device, ob.im.view, nullptr);
        VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = ob.im.img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = ob.im.fmt;
        vci.components = { sel_swizzle(tm.sel[1]), sel_swizzle(tm.sel[2]), sel_swizzle(tm.sel[3]), sel_swizzle(tm.sel[0]) };
        ob.comps = vci.components;
        vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, ob.im.mips, 0, 1 };
        vkCreateImageView(g.device, &vci, nullptr, &ob.im.view);
    }
    for (size_t o = 8; o + 8 <= rec_.size();) {
        uint32_t op, bytes; memcpy(&op, &rec_[o], 4); memcpy(&bytes, &rec_[o + 4], 4);
        const uint8_t* p = &rec_[o + 8];
        const uint32_t* w = (const uint32_t*)p;
        o += 8 + bytes;
        // Generalized pass coalescing: between two draws of one pass only state;
        // anything else ends the open pass first.
        if (live && op != REC_DRAW) {
            const bool boundary = op == REC_MARK && ((seg_at < segs_.size() && w[0] == segs_[seg_at].first) ||
                                                     (!segs_.empty() && w[0] == segs_.back().last + 1));
            const bool state_op = op == REC_BIND_TARGETS || op == REC_BIND_PIPELINE || op == REC_VS_CONST || op == REC_PS_CONST ||
                                  op == REC_BIND_TEXTURES || op == REC_VIEWPORT || op == REC_SCISSOR || op == REC_STENCIL_REF ||
                                  op == REC_BLEND_CONST || op == REC_DEPTH_BIAS || op == REC_SAMPLE_GRID || (op == REC_MARK && !boundary) ||
                                  // no case below: recorded as nothing
                                  op == REC_DEPTH_BOUNDS || op == REC_BIND_VTEXTURES;
            if (!state_op) { close_pass(); prev_ = PassKey(); note_would(); }
        }
        switch (op) {
        case REC_TEXTURE_CREATE: {
            if (be_format(w[1]) == VK_FORMAT_UNDEFINED) {
                fprintf(stderr, "player: texture %u format %u not supported, left unbound\n", w[0], w[1]);
                break;
            }
            if (!make(w[0]) || objs_.count(w[0])) break;   // already pre-created for mip-aliasing
            Obj& ob = objs_[w[0]]; ob.kind = 1;
            mem_what_ = "texture"; mem_obj_ = w[0];
            if (!make_image(ob.im, be_format(w[1]), w[2], w[3], w[4] ? w[4] : 1, false,
                            VK_SAMPLE_COUNT_1_BIT, srgb_viewed.count(w[0]) > 0)) { err = "texture"; return false; }
            // The crossbar is the view's (the port's vk_remap): sel = outputs A, R, G, B.
            vkDestroyImageView(g.device, ob.im.view, nullptr);
            VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vci.image = ob.im.img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = ob.im.fmt;
            vci.components = { sel_swizzle(w[9]), sel_swizzle(w[10]), sel_swizzle(w[11]), sel_swizzle(w[8]) };
            ob.comps = vci.components;
            vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, ob.im.mips, 0, 1 };
            vkCreateImageView(g.device, &vci, nullptr, &ob.im.view);
            break;
        }
        case REC_TEXTURE_UPLOAD:
            if (objs_.count(w[0])) upload(objs_[w[0]].im, w[2], 0, 0, w[3], w[4], p + 28, w[5]);
            break;
        case REC_TARGET_CREATE: {
            if (!make(w[0])) break;
            auto ma = mip_alias.find(w[0]);
            if (ma != mip_alias.end() && objs_.count(ma->second.first)) {
                // Zero-copy 1-mip view directly into the mipmapped pyramid texture.
                const Image& par = objs_[ma->second.first].im;
                const uint32_t mip = ma->second.second;
                Obj& ob = objs_[w[0]]; ob.kind = 2; ob.alias_parent = ma->second.first; ob.alias_mip = mip;
                ob.im = par; ob.im.mem = VK_NULL_HANDLE;
                ob.im.w = std::max(1u, par.w >> mip); ob.im.h = std::max(1u, par.h >> mip);
                ob.im.rec_w = w[2]; ob.im.rec_h = w[3];
                ob.im.mips = 1; ob.im.base_mip = mip;
                VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
                vci.image = par.img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = par.fmt;
                vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1 };
                vkCreateImageView(g.device, &vci, nullptr, &ob.im.view);
                break;
            }
            Obj& ob = objs_[w[0]]; ob.kind = 2;
            mem_what_ = "target"; mem_obj_ = w[0];
            uint32_t sw = w[2], sh = w[3];
            scaled_dims(w[2], w[3], sw, sh);
            if (!make_image(ob.im, be_format(w[1]), sw, sh, 1, true,
                            VK_SAMPLE_COUNT_1_BIT, srgb_viewed.count(w[0]) > 0)) { err = "target"; return false; }
            ob.im.rec_w = w[2]; ob.im.rec_h = w[3];
            if (w[4] && sw == w[2] && sh == w[3]) upload(ob.im, 0, 0, 0, w[2], w[3], p + 24, w[4]);
            else {
                const VkClearColorValue zero{};
                const VkImageSubresourceRange r{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                img_barrier(g.cmd, ob.im.img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                vkCmdClearColorImage(g.cmd, ob.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &r);
                img_barrier(g.cmd, ob.im.img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
            }
            break;
        }
        case REC_TARGET_WRITE: {
            if (!objs_.count(w[0])) break;   // not made (live: no drawn draw sees it)
            Obj& t = objs_[w[0]];
            flush_clear(t, cmd_);
            ms_to_grid(&t);   // the rest of the grid must be current
            upload(t.im, 0, w[1], w[2], w[3], w[4], p + 24, w[5]);
            if (t.ms.img) t.ms_state = MS_GRID;
            break;
        }
        case REC_SURFACE_VIEW: {
            if (!make(w[0])) break;
            Obj& ob = objs_[w[0]]; ob.kind = 3; ob.owner = w[1];
            const Image& t = objs_[w[1]].im;
            ob.im = t; ob.im.img = VK_NULL_HANDLE; ob.im.mem = VK_NULL_HANDLE;
            VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vci.image = t.img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = t.fmt;
            vci.components = { sel_swizzle(w[5]), sel_swizzle(w[6]), sel_swizzle(w[7]), sel_swizzle(w[4]) };
            ob.comps = vci.components;
            vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, t.base_mip, 1, 0, 1 };
            vkCreateImageView(g.device, &vci, nullptr, &ob.im.view);
            break;
        }
        case REC_SRGB_VIEW: {   // the same image through its sRGB format, same swizzle
            auto src = objs_.find(w[1]);
            if (src == objs_.end() || !make(w[0])) break;
            const uint32_t owner = src->second.kind == 3 ? src->second.owner : w[1];
            const VkComponentMapping comps = src->second.comps;
            const Image& t = objs_[owner].im;
            Obj& ob = objs_[w[0]]; ob.kind = 3; ob.owner = owner; ob.comps = comps;
            ob.im = t; ob.im.img = VK_NULL_HANDLE; ob.im.mem = VK_NULL_HANDLE;
            ob.im.fmt = srgb_twin(t.fmt);
            VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vci.image = t.img; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = ob.im.fmt;
            vci.components = comps;
            vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, t.base_mip, t.mips, 0, 1 };
            vkCreateImageView(g.device, &vci, nullptr, &ob.im.view);
            break;
        }
        case REC_SAMPLE_GRID: st.sx = w[0] ? w[0] : 1; st.sy = w[1] ? w[1] : 1; st.aa = w[2]; break;
        case REC_DEPTH_CREATE: {
            if (!depth_used.count(w[0])) break;
            Obj& ob = objs_[w[0]]; ob.kind = 4;
            mem_what_ = "depth"; mem_obj_ = w[0];
            uint32_t sw = w[1], sh = w[2];
            scaled_dims(w[1], w[2], sw, sh);
            const VkFormat fmt = live && !stencil_used.count(w[0]) && g.depth_only_format != VK_FORMAT_UNDEFINED
                                 ? g.depth_only_format : g.depth_format;
            auto to = twin_only.find(w[0]);
            if (to != twin_only.end() && to->second) {   // its twin alone (twin_only above)
                const uint32_t sx = (uint32_t)to->second, sy = (uint32_t)(to->second >> 32);
                ob.im.fmt = fmt; ob.im.w = sw; ob.im.h = sh; ob.im.rec_w = w[1]; ob.im.rec_h = w[2]; ob.im.mips = 1;
                ob.im.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
                if (!ms_twin(ob, sx, sy)) { err = "depth " + std::to_string(w[0]) + ": its twin"; return false; }
                ob.ms_state = MS_TWIN;   // the only image: always the current one
                break;
            }
            if (!make_image(ob.im, fmt, sw, sh, 1, false)) { err = "depth"; return false; }
            ob.im.rec_w = w[1]; ob.im.rec_h = w[2];
            break;
        }
        case REC_COLOR_SNAPSHOT: {   // a texture holding the target as it is now
            if (!make(w[0])) break;
            if (skipping && !sampled.count(w[0])) {   // read by skipped draws only: made, never filled
                const Image& t = objs_[w[1]].im;
                Obj& ob = objs_[w[0]]; ob.kind = 1;
                mem_what_ = "snapshot (skipped draws only)"; mem_obj_ = w[0];
                make_image(ob.im, t.fmt, t.w, t.h, 1, false, VK_SAMPLE_COUNT_1_BIT, srgb_viewed.count(w[0]) > 0);
                break;
            }
            flush_clear(objs_[w[1]], cmd_);
            ms_to_grid(target_of(w[1]));
            const Image& t = objs_[w[1]].im;
            Obj& ob = objs_[w[0]]; ob.kind = 1;
            if (mem_on_) { char b[48]; snprintf(b, sizeof b, "snapshot of %#x", w[1]); mem_what_ = b; mem_obj_ = w[0]; mem_used(w[1]); }
            make_image(ob.im, t.fmt, t.w, t.h, 1, false, VK_SAMPLE_COUNT_1_BIT, srgb_viewed.count(w[0]) > 0);
            ob.im.rec_w = t.rec_w; ob.im.rec_h = t.rec_h;
            copy_image(cmd_, t, ob.im);
            break;
        }
        case REC_COPY_TARGET: {
            if (!objs_.count(w[0]) || !objs_.count(w[2])) break;   // not made (live: past the drawn range)
            auto ma = mip_alias.find(w[2]);
            if (ma != mip_alias.end() && ma->second.first == w[0] && ma->second.second == w[1]) {
                // Zero-copy mip-slice alias: draw already rendered directly into dst mip w[1].
                if (live && draw <= last_draw) written_.push_back(w[0]);
                break;
            }
            if (mem_on_) { mem_used(w[0]); mem_used(w[2]); }
            flush_clear(objs_[w[2]], cmd_);
            ms_to_grid(target_of(w[2]));
            const Image& t = objs_[w[2]].im;
            const Image& dst = objs_[w[0]].im;
            const VkPipelineStageFlags st_all = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                VK_PIPELINE_STAGE_TRANSFER_BIT;
            img_barrier(cmd_, t.img, VK_IMAGE_ASPECT_COLOR_BIT, t.base_mip, 1,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        st_all, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            img_barrier(cmd_, dst.img, VK_IMAGE_ASPECT_COLOR_BIT, w[1], 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        st_all, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkImageCopy c{};
            c.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, t.base_mip, 0, 1 };
            c.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, w[1], 0, 1 };
            c.extent = { t.w, t.h, 1 };
            vkCmdCopyImage(cmd_, t.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            img_barrier(cmd_, t.img, VK_IMAGE_ASPECT_COLOR_BIT, t.base_mip, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, st_all, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
            img_barrier(cmd_, dst.img, VK_IMAGE_ASPECT_COLOR_BIT, w[1], 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        st_all, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
            if (live && draw <= last_draw) written_.push_back(w[0]);
            break;
        }
        case REC_CLEAR_COLOR: case REC_CLEAR_COLOR_RECT: {
            if (!objs_.count(w[0])) break;   // not made (live: no drawn draw sees it)
            VkClearColorValue c; memcpy(c.float32, p + 4, 16);
            if (op == REC_CLEAR_COLOR_RECT) {
                fprintf(stderr, "player: draw %u clears a rectangle; whole target cleared\n", draw);
            }
            Obj& to = objs_[w[0]];
            uint32_t gx = 1, gy = 1;
            if (!to.ms.img && twin_due(w[0], o, gx, gy)) {
                mem_obj_ = w[0];
                if (!ms_twin(to, gx, gy)) { err = "target " + std::to_string(w[0]) + ": its twin"; return false; }
                twins_cleared++;
                twin_list += (twin_list.empty() ? "" : ", ") + std::to_string(w[0]) + " before draw " + std::to_string(draw + 1);
            }
            // Fold into the next render pass's VK_ATTACHMENT_LOAD_OP_CLEAR in live mode
            // (zero vkCmdClearColorImage + zero tile load on TBDR GPUs!).
            to.pending_clear = true;
            to.clear_val = c;
            if (!live) flush_clear(to, cmd_);
            if (live && draw <= last_draw) written_.push_back(w[0]);
            break;
        }
        case REC_CLEAR_DS: case REC_CLEAR_DS_RECT: {
            if (w[1] & 1) {   // depth cleared: to 1.0 over the whole image, or not known to hold 1.0
                float z; memcpy(&z, &w[2], 4);
                depth_one[w[0]] = op == REC_CLEAR_DS && z == 1.0f;
            }
            if (!objs_.count(w[0])) break;   // a depth no draw tests
            const Image& t = objs_[w[0]].im;
            VkClearDepthStencilValue v; memcpy(&v.depth, &w[2], 4); v.stencil = w[3];
            VkImageAspectFlags a = 0;
            if (w[1] & 1) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if ((w[1] & 2) && has_stencil(t.fmt)) a |= VK_IMAGE_ASPECT_STENCIL_BIT;   // D32 alone: no stencil to clear
            if (!a) break;
            Obj& zo = objs_[w[0]];
            const VkImageSubresourceRange r{ a, 0, 1, 0, 1 };
            auto clear_ds_img = [&](const Image& di) {
                const bool full_asp = (a == di.aspect);
                const VkPipelineStageFlags ds_st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
                img_barrier(cmd_, di.img, di.aspect, 0, 1,
                            full_asp ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            ds_st, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                vkCmdClearDepthStencilImage(cmd_, di.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
                img_barrier(cmd_, di.img, di.aspect, 0, 1,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                            ds_st, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            };
            if (!t.img) {   // its twin alone: cleared there, nothing else holds it
                clear_ds_img(zo.ms);
                break;
            }
            if (!(a & VK_IMAGE_ASPECT_DEPTH_BIT)) ms_to_grid(&zo);   // stencil alone: depth from the newer image
            clear_ds_img(t);
            if (zo.ms.img) {   // a twin: both cleared
                clear_ds_img(zo.ms);
                zo.ms_state = MS_SYNC;
            }
            break;
        }
        case REC_BIND_TARGETS:
            st.ntargets = w[0] > 4 ? 4 : w[0]; st.depth = w[1];
            for (uint32_t i = 0; i < st.ntargets; i++) st.targets[i] = w[2 + i];
            break;
        case REC_BIND_PIPELINE: st.pipe = w[0]; break;
        case REC_VS_CONST: st.vs = p; st.vs_n = bytes; break;
        case REC_PS_CONST: st.ps = p; st.ps_n = bytes; break;
        case REC_BIND_TEXTURES: memcpy(&st.tex, p, sizeof st.tex); break;
        case REC_VIEWPORT: memcpy(st.vp, p, 16); break;
        case REC_SCISSOR: memcpy(st.sc, p, 16); break;
        case REC_STENCIL_REF: st.stencil_ref = w[0]; break;
        case REC_BLEND_CONST: memcpy(st.blend, p, 16); break;
        case REC_DEPTH_BIAS: {
            float slope, units; memcpy(&slope, &w[0], 4); memcpy(&units, &w[1], 4);
            if (slope != 0.0f || units != 0.0f) fprintf(stderr, "player: draw %u has a depth bias, not applied\n", draw);
            break;
        }
        case REC_MARK:
            draw = w[0];
            mem_draw_ = draw;
            if (live && seg_at < segs_.size() && draw == segs_[seg_at].first) {   // a segment starts: its own command buffer
                for (auto& kv : objs_) flush_clear(kv.second, cmd_);
                if (seg_at == 0) {
                    for (auto& kv : objs_) if (kv.second.ms.img) seg_ms[kv.first] = kv.second.ms_state;
                    cmd_ = seg_cmds_[0];
                } else {
                    seg_end(seg_cmds_[seg_at]);
                }
                seg_at++;
            } else if (live && !segs_.empty() && draw == segs_.back().last + 1) {
                for (auto& kv : objs_) flush_clear(kv.second, cmd_);
                seg_end(tail_cmd_);
            }
#ifdef __ANDROID__
            if (live && fury_prof_mark) fury_prof_mark(cmd_, draw);
#endif
            break;
        case REC_DRAW: {
            // Single-pass compute exposure replacement at the ladder's final draw.
            if (live && expo_plan_.valid && draw == expo_plan_.last_draw) {
                close_pass();
                Obj& in_ob = objs_[expo_plan_.in_obj];
                flush_clear(in_ob, cmd_);
                ms_to_grid(&in_ob);
                if (!init_compute_expo(in_ob.im, err)) return false;
                record_compute_expo(cmd_);
                has_compute_expo_ = true;
                break;
            }
            if (live && expo_skip.count(draw)) break;

            // Generalized render pass coalescing in live mode: join any consecutive
            // draw where the exact safety rule holds (merges glitch strips AND D517+D518).
            if (open_.cb && !joins(open_, draw)) close_pass();
            if (live && !open_.cb) {
                if (prev_.cb && joins(prev_, draw)) {
                    if (!would_first) would_first = prev_.last;
                    would_last = draw;
                } else note_would();
            }
            if (draw >= REC_VARIANT_MARK) {
                // A variant of the instanced draw: no command, its pipeline,
                // constants and descriptor set made for select_instanced.
                // Anything else (a replay, another draw's variant): skipped.
                if (!live || !inst_draw_ || (draw & 0xFFu) != inst_draw_) break;
                if (!inst_st_.pipe) { err = "a variant of draw " + std::to_string(inst_draw_) + " before the draw"; return false; }
                const InstBase& b = inst_base_;
                rec_textures tx{}; memcpy(&tx, &st.tex, sizeof tx);
                const bool same = st.ntargets == b.ntargets && !memcmp(st.targets, b.targets, sizeof b.targets) &&
                                  st.depth == b.depth && st.stencil_ref == b.stencil_ref && st.sx == b.sx && st.sy == b.sy &&
                                  st.aa == b.aa && !memcmp(st.vp, b.vp, sizeof b.vp) && !memcmp(st.blend, b.blend, sizeof b.blend) &&
                                  !memcmp(st.sc, b.sc, sizeof b.sc) && b.tex.size() == sizeof tx && !memcmp(&tx, b.tex.data(), sizeof tx);
                auto P = pipes_.find(st.pipe);
                bool shape = P != pipes_.end() && P->second.rec, has_b = false;
                if (shape) {
                    rec_pipeline r; memcpy(&r, P->second.rec, sizeof r);
                    int seen[6] = {};
                    for (uint32_t s = 0; s < r.layout_count && s < 16; s++) {
                        const uint32_t a = r.layout_attrs[s];
                        if (a == 4 || a > 5 || seen[a]++) shape = false;
                    }
                    shape = shape && seen[0] && seen[1] && seen[2] && seen[3] && r.layout_count <= 5;
                    has_b = shape && seen[5];
                    rec_pipeline r0; memcpy(&r0, pipes_[b.pipe].rec, sizeof r0);
                    shape = shape && !memcmp(r.rs, r0.rs, sizeof r.rs) && r.rt_fmt == r0.rt_fmt && r.rt_count == r0.rt_count;
                }
                if (!same || !shape) {
                    err = "variant " + std::to_string((draw >> 8) & 0xFFu) + " of draw " + std::to_string(inst_draw_) +
                          (same ? ": its pipeline's render state or layout is not the draw's" : ": its state is not the draw's");
                    return false;
                }
                const VkDeviceSize ua = g.props.limits.minUniformBufferOffsetAlignment;
                const auto [cb, vsat] = alloc(st.vs_n, ua);
                memcpy(cb->map + vsat, st.vs, st.vs_n);
                const VkDeviceSize psat = alloc(st.ps_n, ua).second;
                memcpy(cb->map + psat, st.ps, st.ps_n);
                if (cb != &dyn_) { err = "variant constants not in host memory"; return false; }
                patches_[draw] = { (float(*)[4])(cb->map + vsat), (float(*)[4])(cb->map + psat), nullptr, 0, 0 };
                VkDescriptorSet set;
                if (!make_set(drawn_from(cb)->buf, vsat, st.vs_n, psat, st.ps_n, st.tex, set)) { err = "descriptor pool"; return false; }
                VkPipeline pl = pipeline(st.pipe, b.with_depth, b.ms_key, true, b.with_depth ? objs_[b.depth].im.fmt : VK_FORMAT_UNDEFINED);
                if (!pl) { err = "variant pipeline"; return false; }
                inst_vars_.push_back({ draw, pl, set, has_b });
                break;
            }
            if (draw > last_draw) break;
            if (skipped(draw)) {
                if (draw == inst_draw_ || draw == blend_draw_) { err = "draw " + std::to_string(draw) + " cannot be skipped"; return false; }
                break;
            }
            for (uint32_t u = 0; u < 16; u++) {   // what it samples: clears flushed & grids current
                if (st.tex.mask >> u & 1) {
                    if (Obj* to = target_of(st.tex.unit[u].handle)) {
                        flush_clear(*to, cmd_);
                        ms_to_grid(to);
                    }
                }
            }
            if (mem_on_) {
                for (uint32_t i = 0; i < st.ntargets; i++) mem_used(st.targets[i]);
                if (st.depth && objs_.count(st.depth)) mem_used(st.depth);
                for (uint32_t u = 0; u < 16; u++) if (st.tex.mask >> u & 1) mem_used(st.tex.unit[u].handle);
            }
            if (!live && !dump_inputs.empty()) {   // what this draw samples, before it runs
                g.submit_wait();
                for (uint32_t u = 0; u < 16; u++) {
                    if (!(st.tex.mask >> u & 1)) continue;
                    auto it = objs_.find(st.tex.unit[u].handle);
                    if (it == objs_.end() || it->second.kind == 1) continue;
                    char name[64]; snprintf(name, sizeof name, "/d%03u_t%u.rgba", draw, u);
                    readback(*image_of(st.tex.unit[u].handle), dump_inputs + name);
                }
                g.begin();
            }
            const uint32_t topo = w[0], nv = w[1], stride = w[2], ni = w[3];
            if (topo != 4) fprintf(stderr, "player: draw %u topology %u drawn as a triangle list\n", draw, topo);
            const bool inst = live && draw == inst_draw_;
            Buffer* vb = nullptr; VkDeviceSize vat = 0;
            Buffer* ib = nullptr; VkDeviceSize iat = 0;
            if (inst) {
                InstRecorded d;
                if (!inst_recorded(d, err)) return false;
                for (uint32_t k = 0; k < 4; k++)
                    memcpy(inst_head_ + 16 * k, d.verts + (size_t)k * (d.stride / 4) + d.slot[3] * 4, 16);
                memcpy(inst_head_ + 64, d.idx, 24);
            } else {
                if (rec_draw_kept(w, bytes) != nv) {
                    err = "draw " + std::to_string(draw) + " is stripped (a shipped record): it can be drawn instanced only";
                    return false;
                }
                std::tie(vb, vat) = alloc((VkDeviceSize)nv * stride, 16);
                memcpy(vb->map + vat, p + 16, (size_t)nv * stride);
                if (ni) { std::tie(ib, iat) = alloc((VkDeviceSize)ni * 4, 4); memcpy(ib->map + iat, p + 16 + (size_t)nv * stride, (size_t)ni * 4); }
            }
            const VkDeviceSize ua = g.props.limits.minUniformBufferOffsetAlignment;
            const auto [cb, vsat] = alloc(st.vs_n, ua);
            memcpy(cb->map + vsat, st.vs, st.vs_n);
            const VkDeviceSize psat = alloc(st.ps_n, ua).second;
            memcpy(cb->map + psat, st.ps, st.ps_n);
            const bool fixed = live && std::find(fixed_.begin(), fixed_.end(), draw) != fixed_.end();
            if (cb == &dyn_)
                patches_[draw] = { fixed ? nullptr : (float(*)[4])(cb->map + vsat), (float(*)[4])(cb->map + psat),
                                   vb && !fixed ? vb->map + vat : nullptr, vb && !fixed ? nv : 0, fixed ? 0 : stride };

            VkDescriptorSet set;
            if (!make_set(drawn_from(cb)->buf, vsat, st.vs_n, psat, st.ps_n, st.tex, set)) { err = "descriptor pool"; return false; }

            // An antialiased target: drawn into its twin, at pixel size.
            uint32_t msi = 0;
            bool with_depth = st.depth && objs_.count(st.depth);
            if (with_depth && depth_noop(st.pipe, st.depth)) {   // a test that cannot fail: no attachment
                with_depth = false;
                dropped_depth += (dropped_depth.empty() ? "" : ", ") + std::to_string(draw);
            }
            if (st.depth && writes_depth(st.pipe)) depth_one[st.depth] = false;
            if (st.sx * st.sy > 1) {
                msi = st.sx * st.sy == 2 ? 1 : st.sx * st.sy == 4 ? 2 : 0;
                if (!g.sample_shading) msi = 0;
                for (uint32_t i = 0; msi && i < st.ntargets; i++) {
                    mem_obj_ = st.targets[i];
                    if (!ms_twin(objs_[st.targets[i]], st.sx, st.sy)) msi = 0;
                }
                mem_obj_ = st.depth;
                if (msi && with_depth && !ms_twin(objs_[st.depth], st.sx, st.sy)) msi = 0;
                if (!msi) fprintf(stderr, "player: draw %u: a %ux%u antialiased target drawn at its sample grid\n", draw, st.sx, st.sy);
            }
            for (uint32_t i = 0; i < st.ntargets; i++) {
                Obj& ob = objs_[st.targets[i]];
                if (!ob.pending_clear) {   // pending clear folds into LOAD_OP_CLEAR; no conversion needed!
                    if (msi) ms_to_twin(&ob);
                    else ms_to_grid(&ob);
                }
            }
            if (with_depth) {
                if (msi) ms_to_twin(&objs_[st.depth]);
                else if (!objs_[st.depth].im.img) {
                    err = "draw " + std::to_string(draw) + ": its depth has a twin alone but it is not drawn antialiased";
                    return false;
                } else ms_to_grid(&objs_[st.depth]);
            }
            const uint32_t sx = msi ? st.sx : 1, sy = msi ? st.sy : 1;
            const Image& t0 = objs_[st.targets[0]].im;
            const uint32_t rw = t0.w / sx, rh = t0.h / sy;
            const uint32_t rec_rw = (t0.rec_w ? t0.rec_w : t0.w) / sx;
            const uint32_t rec_rh = (t0.rec_h ? t0.rec_h : t0.h) / sy;
            VkRenderingAttachmentInfo ca[4]{};
            VkImage ca_img[4]{};
            uint32_t ca_mip[4]{};
            for (uint32_t i = 0; i < st.ntargets; i++) {
                Obj& ob = objs_[st.targets[i]];
                const Image& ai = msi ? ob.ms : ob.im;
                ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                ca[i].imageView = ai.view;
                ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                if (ob.pending_clear && !open_.cb) {
                    ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    ca[i].clearValue.color = ob.clear_val;
                    ob.pending_clear = false;
                } else {
                    ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                }
                ca_img[i] = ai.img;
                ca_mip[i] = ai.base_mip;
            }
            VkRenderingAttachmentInfo da{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            VkImage da_img = VK_NULL_HANDLE;
            VkImageAspectFlags da_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            if (with_depth) {
                const Image& di = msi ? objs_[st.depth].ms : objs_[st.depth].im;
                da.imageView = di.view;
                da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                da_img = di.img;
                da_aspect = di.aspect;
            }
            VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
            ri.renderArea = { { 0, 0 }, { rw, rh } };
            ri.layerCount = 1;
            ri.colorAttachmentCount = st.ntargets; ri.pColorAttachments = ca;
            ri.pDepthAttachment = with_depth ? &da : nullptr;
            const VkFormat dfmt = with_depth ? objs_[st.depth].im.fmt : VK_FORMAT_UNDEFINED;
            ri.pStencilAttachment = with_depth && has_stencil(dfmt) ? &da : nullptr;
            VkPipeline pl = pipeline(st.pipe, with_depth, ms_key_of(msi, st.aa), inst, dfmt);
            if (!pl) break;
            VkViewport rec_vp{ st.vp[0], st.vp[1], st.vp[2], st.vp[3], 0.0f, 1.0f };
            VkRect2D rec_sc{ { (int32_t)st.sc[0], (int32_t)st.sc[1] }, { st.sc[2], st.sc[3] } };
            if (msi) {   // the engine's are at the sample grid (vk_eng_draw)
                if (st.vp[2] > 0.0f && st.vp[3] > 0.0f) {
                    rec_vp.x = st.vp[0] / (float)sx; rec_vp.y = st.vp[1] / (float)sy;
                    rec_vp.width = st.vp[2] / (float)sx; rec_vp.height = st.vp[3] / (float)sy;
                } else {
                    rec_vp.x = rec_vp.y = 0.0f; rec_vp.width = (float)rec_rw; rec_vp.height = (float)rec_rh;
                }
                const uint32_t x0 = std::min(st.sc[0] / sx, rec_rw), y0 = std::min(st.sc[1] / sy, rec_rh);
                const uint32_t x1 = std::min((st.sc[0] + st.sc[2] + sx - 1) / sx, rec_rw);
                const uint32_t y1 = std::min((st.sc[1] + st.sc[3] + sy - 1) / sy, rec_rh);
                rec_sc = { { (int32_t)x0, (int32_t)y0 }, { x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 } };
            }
            VkViewport vp = rec_vp;
            VkRect2D sc = rec_sc;
            if (rw != rec_rw || rh != rec_rh) {
                const float fx = (float)rw / (float)rec_rw;
                const float fy = (float)rh / (float)rec_rh;
                vp.x *= fx; vp.y *= fy; vp.width *= fx; vp.height *= fy;
                const uint32_t x0 = std::min((uint32_t)std::lround(rec_sc.offset.x * fx), rw);
                const uint32_t y0 = std::min((uint32_t)std::lround(rec_sc.offset.y * fy), rh);
                const uint32_t x1 = std::min((uint32_t)std::lround((rec_sc.offset.x + (int32_t)rec_sc.extent.width) * fx), rw);
                const uint32_t y1 = std::min((uint32_t)std::lround((rec_sc.offset.y + (int32_t)rec_sc.extent.height) * fy), rh);
                sc = { { (int32_t)x0, (int32_t)y0 }, { x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 } };
            }
            // dont_care_loads(): a draw that begins its pass (and is not already CLEAR)
            // and overwrites every sample of its one target (checked at recorded dims).
            if (live && dont_care_ && !inst && !(draw == blend_draw_ && !blend_cmds_.empty()) && !open_.cb &&
                ca[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
                const bool pf = is_per_frame(draw);
                std::string why;
                rec_pipeline r;
                if (pf && !fixed) per_frame_unchecked++;
                else if (!rs_of(st.pipe, r)) why = "no pipeline record";
                else if (st.ntargets != 1 || r.rt_count > 1) why = "several targets";
                else if (r.rs[RS_BLEND]) why = "blend";
                else if (!(r.rs[RS_COLOR_MASK] & 0xFFu) || !(r.rs[RS_COLOR_MASK] & 0xFF00u) || !(r.rs[RS_COLOR_MASK] & 0xFF0000u) ||
                         !(r.rs[RS_COLOR_MASK] & 0xFF000000u))
                    why = "write mask";
                else if (r.rs[RS_ALPHA_TEST]) why = "alpha test";
                else if (r.rs[RS_DEPTH_TEST] || r.rs[RS_STENCIL]) why = "depth or stencil test";
                else if ((st.aa & 0x11u) == 0x11u) why = "alpha to coverage";
                else if (msi && ((st.aa >> 16) & ((1u << (sx * sy)) - 1u)) != (1u << (sx * sy)) - 1u) why = "sample mask";
                else if (ps_may_drop(st.pipe)) why = "the fragment program may drop samples";
                else if (rec_sc.offset.x > 0 || rec_sc.offset.y > 0 || (uint32_t)rec_sc.offset.x + rec_sc.extent.width < rec_rw ||
                         (uint32_t)rec_sc.offset.y + rec_sc.extent.height < rec_rh)
                    why = "scissor";
                else if (!(rec_vp.x <= 0.0f && rec_vp.y <= 0.0f && rec_vp.x + rec_vp.width >= (float)rec_rw &&
                           rec_vp.y + rec_vp.height >= (float)rec_rh))
                    why = "viewport";
                else {
                    const Obj& tg = objs_[st.targets[0]];
                    for (uint32_t u = 0; u < 16 && why.empty(); u++) {
                        if (!(st.tex.mask >> u & 1)) continue;
                        const Image* im = image_of(st.tex.unit[u].handle);
                        if (im && im->img && (im->img == tg.im.img || im->img == tg.ms.img) && im->base_mip == tg.im.base_mip)
                            why = "samples its target";
                    }
                    if (why.empty()) overwrite_full(st.pipe, p + 16, nv, stride, ni, st.vs, st.vs_n, rec_vp, rec_rw, rec_rh, why);
                }
                if (!(pf && !fixed)) {
                    if (why.empty()) {
                        ca[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                        dont_care_n++;
                        dont_care_list += (dont_care_list.empty() ? "" : ", ") + std::to_string(draw);
                    } else {
                        load_kept += (load_kept.empty() ? "" : ", ") + std::to_string(draw) + " (" + why + ")";
                    }
                }
            }
            if (inst) {
                InstState& s = inst_st_;
                s.pipe = pl; s.set = set;
                memcpy(s.ca, ca, sizeof ca); s.nca = st.ntargets;
                memcpy(s.ca_img, ca_img, sizeof ca_img); memcpy(s.ca_mip, ca_mip, sizeof ca_mip);
                s.da = da; s.depth = with_depth; s.stencil = with_depth && has_stencil(dfmt);
                s.da_img = da_img; s.da_aspect = da_aspect;
                s.area = ri.renderArea; s.vp = vp; s.sc = sc; s.stencil_ref = st.stencil_ref;
                memcpy(s.blend, st.blend, sizeof s.blend);
                InstRecorded d;
                inst_recorded(d, err);
                s.has_b = d.slot[5] >= 0;
                inst_vars_.assign(1, { draw, pl, set, s.has_b });
                inst_var_ = 0;
                InstBase& b = inst_base_;
                memcpy(b.targets, st.targets, sizeof b.targets); b.ntargets = st.ntargets; b.depth = st.depth;
                b.stencil_ref = st.stencil_ref; b.sx = st.sx; b.sy = st.sy; b.aa = st.aa;
                b.ms_key = ms_key_of(msi, st.aa); b.pipe = st.pipe; b.with_depth = with_depth;
                memcpy(b.vp, st.vp, sizeof b.vp); memcpy(b.blend, st.blend, sizeof b.blend); memcpy(b.sc, st.sc, sizeof b.sc);
                b.tex.assign((const uint8_t*)&st.tex, (const uint8_t*)&st.tex + sizeof st.tex);
                record_instanced();
                cmd_ = post_cmd_;
            } else {
                auto record = [&](VkCommandBuffer c, const float blend[4], bool begin = true, bool end = true) {
                    if (begin) {
                        begin_render_barriers(c, st.ntargets, ca_img, ca_mip, ca, with_depth, da_img, da_aspect, da);
                        vkCmdBeginRendering(c, &ri);
                    }
                    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pl);
                    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
                    vkCmdSetViewport(c, 0, 1, &vp);
                    vkCmdSetScissor(c, 0, 1, &sc);
                    vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, st.stencil_ref & 0xFF);
                    vkCmdSetBlendConstants(c, blend);
                    vkCmdBindVertexBuffers(c, 0, 1, &drawn_from(vb)->buf, &vat);
                    if (ni) {
                        vkCmdBindIndexBuffer(c, drawn_from(ib)->buf, iat, VK_INDEX_TYPE_UINT32);
                        vkCmdDrawIndexed(c, ni, 1, 0, 0, 0);
                    } else {
                        vkCmdDraw(c, nv, 1, 0, 0);
                    }
                    if (end) {
                        vkCmdEndRendering(c);
                        end_render_barriers(c, st.ntargets, ca_img, ca_mip, with_depth, da_img, da_aspect);
                    }
                };
                if (live && draw == blend_draw_ && !blend_cmds_.empty()) {
                    for (size_t k = 0; k < blend_cmds_.size(); k++) {
                        record(blend_cmds_[k], blend_k_[k].k);
                        if (blend_sel_ >= blend_cmds_.size() && !memcmp(blend_k_[k].k, st.blend, sizeof st.blend))
                            blend_sel_ = (uint32_t)k;
                    }
                    cmd_ = blend_post_cmd_;
                    prev_ = PassKey();
                } else {
                    PassKey key;
                    key.cb = cmd_; key.ntargets = st.ntargets; key.depth = st.depth; key.with_depth = with_depth;
                    for (uint32_t i = 0; i < st.ntargets; i++) {
                        key.targets[i] = st.targets[i];
                        key.ca_img[i] = ca_img[i];
                        key.ca_mip[i] = ca_mip[i];
                    }
                    key.da_img = da_img; key.da_aspect = da_aspect;
                    key.msi = msi; key.rw = rw; key.rh = rh; key.first = key.last = draw;
                    const bool join = open_.cb != VK_NULL_HANDLE;
                    if (join && (open_.msi != msi || open_.rw != rw || open_.rh != rh || open_.cb != cmd_)) {
                        err = "draw " + std::to_string(draw) + ": the merge rule's prediction does not hold";
                        return false;
                    }
                    const bool keep = live;   // keep open in live mode so any compatible next draw coalesces
                    record(cmd_, st.blend, !join, !keep);
                    if (keep) {
                        if (!join) open_ = key;
                        open_.last = draw;
                    }
                    if (!join) prev_ = key;
                    prev_.last = draw;
                }
            }
            if (msi) {   // the twins now hold the latest
                for (uint32_t i = 0; i < st.ntargets; i++) objs_[st.targets[i]].ms_state = MS_TWIN;
                if (with_depth) objs_[st.depth].ms_state = MS_TWIN;
            }
            drawn++;
            if (live) written_.insert(written_.end(), st.targets, st.targets + st.ntargets);
            last_target = st.targets[0];
            output_ = &objs_[last_target].im;
            break;
        }
        default: break;
        }
    }
    close_pass();
    for (auto& kv : objs_) flush_clear(kv.second, cmd_);
    note_would();
    if (live && !segs_.empty() && cmd_ != tail_cmd_ && cmd_ != frame_cmd_ && cmd_ != post_cmd_ && cmd_ != blend_post_cmd_)
        seg_end(tail_cmd_);
    if (live && !merge_.empty()) {
        merge_note_ = "merged " + std::to_string(merged_saved) + " pass boundaries in " + std::to_string(merged_runs) + " passes (draws " +
                      (merged_list.empty() ? std::string("none") : merged_list) + "); the rule holds outside the runs at draws " +
                      (would_list.empty() ? std::string("none") : would_list) + " (" + std::to_string(would_n) + " boundaries, not merged)";
        fprintf(stderr, "player: %s\n", merge_note_.c_str());
    }
    if (live) {
        depth_note_ = dropped_depth.empty() ? std::string("no depth attachment dropped")
                                            : "depth attachment dropped (its test cannot fail) at draws " + dropped_depth;
        fprintf(stderr, "player: %s\n", depth_note_.c_str());
        overwrite_note_ = (twin_clear_ ? "twins cleared with their target (no conversion): " + std::to_string(twins_cleared) +
                                             (twin_list.empty() ? std::string() : " (" + twin_list + ")")
                                       : std::string("twin clear off")) +
                          "; " + (!dont_care_ ? std::string("loads DONT_CARE off")
                                  : "load DONT_CARE (the draw overwrites its target) at " + std::to_string(dont_care_n) + " draws (" +
                                        (dont_care_list.empty() ? std::string("none") : dont_care_list) + "); LOAD kept at " +
                                        (load_kept.empty() ? std::string("none") : load_kept) + "; " + std::to_string(per_frame_unchecked) +
                                        " per-frame draws with free geometry not checked");
        fprintf(stderr, "player: %s\n", overwrite_note_.c_str());
    }
    if (!live) for (auto& kv : objs_) ms_to_grid(&kv.second);   // for the dumps
    g.submit_wait();
    fprintf(stderr, "player: %u draws %s\n", drawn, live ? "recorded" : "drawn");
    if (!dump_final.empty() && last_target) readback(objs_[last_target].im, dump_final + "/last.rgba");
    if (!dump_final.empty())
        for (auto& kv : objs_)
            if (kv.second.kind == 2) {
                char name[64]; snprintf(name, sizeof name, "/target%u.rgba", kv.first);
                readback(kv.second.im, dump_final + name);
            }
    return true;
}

// ---- FURY_MEM_LOG's account ---------------------------------------------------

void Player::mem_used(uint32_t handle)
{
    auto it = objs_.find(handle);
    if (it != objs_.end() && it->second.kind == 3) handle = it->second.owner;   // a view: its image
    MemUse& u = mem_use_[handle];
    u.first = std::min(u.first, mem_draw_);
    u.last = std::max(u.last, mem_draw_);
    u.n++;
}

void Player::mem_freed(VkDeviceMemory m)
{
    for (MemRec& r : mem_) if (r.mem == m && !r.freed) { r.freed = true; break; }
}

static const char* mem_fmt_name(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_UNDEFINED: return "-";
    case VK_FORMAT_R8_UNORM: return "R8";
    case VK_FORMAT_R8G8_UNORM: return "RG8";
    case VK_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return "BC1";
    case VK_FORMAT_BC2_UNORM_BLOCK: return "BC2";
    case VK_FORMAT_BC3_UNORM_BLOCK: return "BC3";
    case VK_FORMAT_R16G16B16A16_SFLOAT: return "RGBA16F";
    case VK_FORMAT_R32G32B32A32_SFLOAT: return "RGBA32F";
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "D32S8";
    case VK_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
    case VK_FORMAT_D32_SFLOAT: return "D32";
    default: return "other";
    }
}

void Player::mem_report(const char* what) const
{
    FILE* f = fury_mem_log();
    if (!f || !mem_on_) return;
    const double MB = 1048576.0;
    fprintf(f, "== %s: player allocations (vkGet*MemoryRequirements sizes), last drawn draw %u\n", what, mem_last_);
    fprintf(f, "   %-52s %10s %-8s %11s %4s %2s %9s %-6s %8s %-22s %s\n", "what", "object", "format", "extent", "mips", "ms",
            "MB", "memory", "+private", "drawn draws using it", "state");
    std::vector<size_t> order(mem_.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return mem_[a].bytes > mem_[b].bytes; });
    double dev = 0, host = 0, freed = 0, unplayed = 0, sum_priv = 0;
    std::map<std::string, std::pair<double, uint32_t>> by;   // kind -> MB, count (alive)
    for (size_t i : order) {
        const MemRec& r = mem_[i];
        // A twin is used by the draws of the object it doubles.
        auto u = r.obj ? mem_use_.find(r.obj) : mem_use_.end();
        char uses[48] = "-";
        bool played = !r.obj;   // buffers: for what they hold
        if (r.obj) {
            if (u == mem_use_.end()) snprintf(uses, sizeof uses, "none");
            else {
                snprintf(uses, sizeof uses, "%u..%u (%u)", u->second.first, u->second.last, u->second.n);
                played = u->second.first <= mem_last_;
            }
        }
        char obj[16] = "", ext[24] = "";
        if (r.obj) snprintf(obj, sizeof obj, "%#x", r.obj);
        if (r.w) snprintf(ext, sizeof ext, "%ux%u", r.w, r.h);
        const char* state = r.freed ? "freed" : played ? "kept" : "kept, NO DRAWN DRAW";
        fprintf(f, "   %-52s %10s %-8s %11s %4u %2u %9.3f %-6s %8.3f %-22s %s\n", r.what.c_str(), obj, mem_fmt_name(r.fmt), ext,
                r.mips, r.samples, r.bytes / MB, r.device ? "device" : "host", r.priv / MB, uses, state);
        sum_priv += r.priv / MB;
        if (r.freed) { freed += r.bytes / MB; continue; }
        (r.device ? dev : host) += r.bytes / MB;
        if (!played) unplayed += r.bytes / MB;
        std::string k = r.what.substr(0, r.what.find_first_of(":(")); 
        if (k.compare(0, 11, "snapshot of") == 0) k = "snapshot";
        while (!k.empty() && k.back() == ' ') k.pop_back();
        by[k].first += r.bytes / MB; by[k].second++;
    }
    fprintf(f, "   kept: device-local %.1f MB, host-visible %.1f MB; of them used by no drawn draw %.1f MB; freed after prepare %.1f MB; "
               "private bytes across all the allocations (freed ones too) %+.1f MB\n",
            dev, host, unplayed, freed, sum_priv);
    for (const auto& kv : by) fprintf(f, "     %-22s %3u allocations %8.1f MB\n", kv.first.c_str(), kv.second.second, kv.second.first);
    // Pipelines: by program id, the draw that first needed each.
    uint32_t nms = 0;
    size_t spirv = 0;
    std::string ids;
    for (const MemPipe& p : mem_pipes_) {
        nms += p.ms;
        spirv += p.spirv;
        char b[48];
        snprintf(b, sizeof b, "%s%#x@%u%s", ids.empty() ? "" : " ", p.id, p.draw, (p.key >> 40) & 1 ? "i" : "");
        ids += b;
    }
    uint32_t unplayed_pipes = 0;
    for (const MemPipe& p : mem_pipes_) unplayed_pipes += !p.ms && p.draw > mem_last_ && p.draw < REC_VARIANT_MARK;
    fprintf(f, "   pipelines made: %zu (%u antialiasing conversions; %u first needed past the last drawn draw) of %zu programs in the "
               ".spv; their SPIR-V %.2f MB; private bytes during vkCreateGraphicsPipelines %+.1f MB\n",
            mem_pipes_.size(), nms, unplayed_pipes, mem_spv_entries_, spirv / MB, mem_priv_pipes_ / MB);
    fprintf(f, "     program@draw (i: instanced): %s\n", ids.c_str());
    fprintf(f, "   private bytes during vkAllocateMemory (all above) %+.1f MB; descriptor sets %u of 2048, during their "
               "allocation %+.1f MB; command buffers %u\n", mem_priv_alloc_ / MB, mem_sets_, mem_priv_sets_ / MB, mem_cmds_);
    size_t spirv_now = 0;
    for (const auto& kv : pipes_) spirv_now += 4 * (kv.second.vs.capacity() + kv.second.ps.capacity());
    fprintf(f, "   host copies: record %.2f MB and .spv file %.2f MB read at load (its SPIR-V copied: %.2f MB); now: record "
               "%.2f MB, SPIR-V %.2f MB; per-frame patches %zu (pointers into dyn's mapped memory)\n",
            mem_rec_bytes_ / MB, mem_spv_file_ / MB, mem_spirv_ / MB, rec_.capacity() / MB, spirv_now / MB, patches_.size());
    fprintf(f, "   objects %zu (not made: %u, no draw up to the last drawn one uses them), samplers %zu, pipelines kept %zu\n",
            objs_.size(), mem_left_, samplers_.size(), mem_pipes_.size());
    fflush(f);
}
