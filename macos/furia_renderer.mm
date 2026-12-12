#import "furia_renderer.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/CAMetalLayer.h>

#include "furia_audio.h"
#include "fury_models.h"
#include "fury_scene.h"
#include "player.h"
#include "present_frag.h"
#include "present_vert.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

int64_t steady_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

double ms_since(Clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

void log_msg(const char* fmt, ...)
{
    static FILE* log_file = nullptr;
    static bool log_tried = false;
    if (!log_tried) {
        log_tried = true;
        if (const char* p = getenv("FURY_LOG")) if (*p) log_file = fopen(p, "a");
    }
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "furia-lwp: %s\n", buf);
    if (log_file) {
        fprintf(log_file, "furia-lwp: %s\n", buf);
        fflush(log_file);
    }
}

bool file_exists(const std::string& p)
{
    struct stat st{};
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

uint64_t file_size_bytes(const std::string& p)
{
    struct stat st{};
    return stat(p.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0;
}

std::string binary_stamp()
{
    const std::string exe = macos_exe_path();
    struct stat st{};
    if (stat(exe.c_str(), &st) != 0) return "macos";
    char b[64];
    snprintf(b, sizeof b, "%lld:%lld", (long long)st.st_mtime, (long long)st.st_size);
    return b;
}

bool write_rgba_png(const std::string& path, uint32_t w, uint32_t h, const uint8_t* rgba)
{
    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef prov = CGDataProviderCreateWithData(nullptr, rgba, (size_t)w * h * 4, nullptr);
        CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs,
                                       kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast,
                                       prov, nullptr, false, kCGRenderingIntentDefault);
        bool ok = false;
        if (img) {
            NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
            CGImageDestinationRef dst = CGImageDestinationCreateWithURL((__bridge CFURLRef)url,
                                                                        CFSTR("public.png"),
                                                                        1, nullptr);
            if (dst) {
                CGImageDestinationAddImage(dst, img, nullptr);
                ok = CGImageDestinationFinalize(dst);
                CFRelease(dst);
            }
            CGImageRelease(img);
        }
        if (prov) CGDataProviderRelease(prov);
        if (cs) CGColorSpaceRelease(cs);
        return ok;
    }
}

// ---- pipeline cache & premake keys on disk (matching android/jni/furia_lwp.cpp) ----

struct CacheHead {
    char magic[8];
    uint32_t vendor, device, driver;
    uint8_t uuid[VK_UUID_SIZE];
    char stamp[64];
    uint64_t bytes;
};

struct KeysHead {
    char magic[8];
    uint64_t rec_bytes, spv_bytes;
    uint32_t n, key_bytes;
};

struct PipelineCacheState {
    PFN_vkCreatePipelineCache create_cache = nullptr;
    PFN_vkGetPipelineCacheData get_data = nullptr;
    PFN_vkDestroyPipelineCache destroy_cache = nullptr;
    std::string stamp;
    size_t saved_bytes = 0;

    static std::string path() { return macos_app_support_dir() + "/pipeline_cache.bin"; }

    CacheHead make_head(const Gpu& g, uint64_t bytes) const
    {
        CacheHead h{};
        memcpy(h.magic, "FURIAPC1", 8);
        h.vendor = g.props.vendorID;
        h.device = g.props.deviceID;
        h.driver = g.props.driverVersion;
        memcpy(h.uuid, g.props.pipelineCacheUUID, VK_UUID_SIZE);
        strncpy(h.stamp, stamp.c_str(), sizeof h.stamp - 1);
        h.bytes = bytes;
        return h;
    }

    void open(Gpu& g)
    {
        stamp = binary_stamp();
        saved_bytes = 0;
        create_cache = (PFN_vkCreatePipelineCache)vkGetDeviceProcAddr(g.device, "vkCreatePipelineCache");
        get_data = (PFN_vkGetPipelineCacheData)vkGetDeviceProcAddr(g.device, "vkGetPipelineCacheData");
        destroy_cache = (PFN_vkDestroyPipelineCache)vkGetDeviceProcAddr(g.device, "vkDestroyPipelineCache");
        if (!create_cache || !get_data || !destroy_cache) return;

        std::vector<uint8_t> file;
        const uint8_t* blob = nullptr;
        size_t blob_n = 0;
        if (FILE* f = fopen(path().c_str(), "rb")) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > (long)sizeof(CacheHead)) {
                file.resize((size_t)n);
                if (fread(file.data(), 1, file.size(), f) == file.size()) {
                    const CacheHead want = make_head(g, 0);
                    CacheHead h{};
                    memcpy(&h, file.data(), sizeof h);
                    const size_t bn = file.size() - sizeof h;
                    if (!memcmp(h.magic, want.magic, 8) && h.vendor == want.vendor && h.device == want.device &&
                        h.driver == want.driver && !memcmp(h.uuid, want.uuid, VK_UUID_SIZE) &&
                        !memcmp(h.stamp, want.stamp, sizeof h.stamp) && h.bytes == bn) {
                        blob = file.data() + sizeof h;
                        blob_n = bn;
                    }
                }
            }
            fclose(f);
        }

        VkPipelineCacheCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        ci.initialDataSize = blob_n;
        ci.pInitialData = blob;
        VkResult r = create_cache(g.device, &ci, nullptr, &g.pipeline_cache);
        if (r != VK_SUCCESS && blob_n > 0) {
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            r = create_cache(g.device, &ci, nullptr, &g.pipeline_cache);
            blob_n = 0;
        }
        if (r != VK_SUCCESS) { g.pipeline_cache = VK_NULL_HANDLE; return; }
        saved_bytes = blob_n;
        if (blob_n > 0) log_msg("pipeline cache: %zu bytes loaded", blob_n);
    }

    void save(Gpu& g)
    {
        if (!g.pipeline_cache || !get_data) return;
        size_t n = 0;
        if (get_data(g.device, g.pipeline_cache, &n, nullptr) != VK_SUCCESS || n == 0 || n == saved_bytes) return;
        const CacheHead h = make_head(g, n);
        std::vector<uint8_t> out(sizeof h + n);
        memcpy(out.data(), &h, sizeof h);
        if (get_data(g.device, g.pipeline_cache, &n, out.data() + sizeof h) != VK_SUCCESS) return;
        out.resize(sizeof h + n);
        memcpy(out.data() + offsetof(CacheHead, bytes), &n, sizeof(uint64_t));
        const std::string p = path(), part = p + ".part";
        FILE* f = fopen(part.c_str(), "wb");
        bool ok = f && fwrite(out.data(), 1, out.size(), f) == out.size();
        if (f) ok = fclose(f) == 0 && ok;
        if (ok) ok = rename(part.c_str(), p.c_str()) == 0;
        if (ok) { saved_bytes = n; log_msg("pipeline cache: %zu bytes saved", n); }
        else unlink(part.c_str());
    }

    void close(Gpu& g)
    {
        if (!g.pipeline_cache) return;
        save(g);
        destroy_cache(g.device, g.pipeline_cache, nullptr);
        g.pipeline_cache = VK_NULL_HANDLE;
    }
};

struct PipelineKeysState {
    std::vector<Player::PipeKey> keys;
    uint64_t rec_bytes = 0, spv_bytes = 0;
    bool loaded = false;

    static std::string path() { return macos_app_support_dir() + "/pipeline_keys.bin"; }

    void premake(Player& p, const std::string& rec, const std::string& spv)
    {
        const uint64_t rb = file_size_bytes(rec), sb = file_size_bytes(spv);
        if (!loaded) {
            loaded = true;
            if (FILE* f = fopen(path().c_str(), "rb")) {
                KeysHead h{};
                if (fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "FURIAPK1", 8) &&
                    h.key_bytes == sizeof(Player::PipeKey) && h.n <= 4096) {
                    std::vector<Player::PipeKey> k(h.n);
                    if (fread(k.data(), sizeof(Player::PipeKey), h.n, f) == h.n) {
                        keys = std::move(k);
                        rec_bytes = h.rec_bytes;
                        spv_bytes = h.spv_bytes;
                    }
                }
                fclose(f);
            }
        }
        if (rec_bytes != rb || spv_bytes != sb || keys.empty()) return;
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned threads = std::min(8u, hw ? hw : 1u);
        p.premake(keys, threads);
    }

    void keep(const Player& p, const std::string& rec, const std::string& spv)
    {
        const std::vector<Player::PipeKey>& k = p.keys();
        const uint64_t rb = file_size_bytes(rec), sb = file_size_bytes(spv);
        const bool same = rb == rec_bytes && sb == spv_bytes && k.size() == keys.size() &&
                          (k.empty() || !memcmp(k.data(), keys.data(), k.size() * sizeof k[0]));
        if (same) return;
        keys = k;
        rec_bytes = rb;
        spv_bytes = sb;
        KeysHead h{};
        memcpy(h.magic, "FURIAPK1", 8);
        h.rec_bytes = rb;
        h.spv_bytes = sb;
        h.n = (uint32_t)k.size();
        h.key_bytes = sizeof(Player::PipeKey);
        const std::string dst = path(), part = dst + ".part";
        FILE* f = fopen(part.c_str(), "wb");
        bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 &&
                  (k.empty() || fwrite(k.data(), sizeof k[0], k.size(), f) == k.size());
        if (f) ok = fclose(f) == 0 && ok;
        if (ok) ok = rename(part.c_str(), dst.c_str()) == 0;
        if (!ok) unlink(part.c_str());
    }
};

// ---- model set resolution ---------------------------------------------------

struct ModelSet {
    std::vector<std::wstring> files;
    std::vector<std::string> names;
    const char* how = "";
};

ModelSet resolve_model_set(const std::wstring& root, const std::vector<std::wstring>& sel,
                           const std::wstring& preview_file)
{
    ModelSet m;
    if (!preview_file.empty()) {
        m.files = { preview_file };
        const size_t sl = preview_file.find_last_of(L"\\/");
        std::wstring n = sl == std::wstring::npos ? preview_file : preview_file.substr(sl + 1);
        if (n.size() > 8) {
            std::wstring tail = n.substr(n.size() - 8);
            for (wchar_t& c : tail) c = (wchar_t)towlower((wint_t)c);
            if (tail == L".points2") n.resize(n.size() - 8);
        }
        m.names = { fury_utf8(n) };
        m.how = "preview file";
        return m;
    }
    if (root.empty()) return m;
    m.files = fury_models_resolve(root, sel, &m.names);
    m.how = "as chosen";
    if (m.files.empty()) {
        m.names.clear();
        m.files = fury_models_resolve(root, fury_models_default(), &m.names);
        m.how = "default (Fury)";
    }
    if (m.files.empty()) {
        const std::vector<FuryModelNode> nodes = fury_models_scan(root);
        std::vector<std::wstring> all;
        for (int i : fury_models_top(nodes)) all.push_back(nodes[i].rel);
        m.names.clear();
        m.files = fury_models_resolve(root, all, &m.names);
        m.how = "all models in root";
    }
    return m;
}

bool load_model_set(Player& player, FuryScene& scene, const std::wstring& root, ModelSet& m,
                    bool is_preview, std::string& err)
{
    if (is_preview) {
        std::string skipped;
        if (!scene.load_models(player, m.files, m.names, skipped, err)) {
            if (!skipped.empty()) err = skipped;
            return false;
        }
        return true;
    }
    std::vector<ModelSet> tries{ m };
    ModelSet def = resolve_model_set(root, fury_models_default(), L"");
    def.how = "fallback default";
    if (def.files != m.files) tries.push_back(def);
    for (const ModelSet& t : tries) {
        if (t.files.empty()) continue;
        std::string skipped;
        const bool ok = scene.load_models(player, t.files, t.names, skipped, err);
        if (!skipped.empty()) log_msg("models skipped: %s", skipped.c_str());
        if (ok) { m = t; return true; }
    }
    if (err.empty()) err = "no models could be loaded";
    return false;
}

// ---- per-display presentation swapchain -------------------------------------

struct SurfaceSlot {
    int id = 0;
    CAMetalLayer* layer = nullptr;
    uint32_t req_w = 0, req_h = 0;
    bool letterbox = false;
    bool covered = false;
    bool resized = false;

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> done;
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> cmds;
    const Image* drawn = nullptr;
    uint64_t gen = 0;

    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    float map[8]{};
};

VkShaderModule make_shader(Gpu& g, const uint32_t* code, size_t bytes)
{
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(g.device, &ci, nullptr, &m);
    return m;
}

void destroy_chain(Gpu& g, SurfaceSlot& s)
{
    if (!s.chain && !s.pool && !s.pipe) return;
    vkDeviceWaitIdle(g.device);
    if (s.pool) { vkDestroyCommandPool(g.device, s.pool, nullptr); s.pool = VK_NULL_HANDLE; }
    for (VkImageView v : s.views) vkDestroyImageView(g.device, v, nullptr);
    s.views.clear();
    for (VkSemaphore sem : s.done) vkDestroySemaphore(g.device, sem, nullptr);
    s.done.clear();
    if (s.acquired) { vkDestroySemaphore(g.device, s.acquired, nullptr); s.acquired = VK_NULL_HANDLE; }
    if (s.pipe) { vkDestroyPipeline(g.device, s.pipe, nullptr); s.pipe = VK_NULL_HANDLE; }
    if (s.layout) { vkDestroyPipelineLayout(g.device, s.layout, nullptr); s.layout = VK_NULL_HANDLE; }
    if (s.dpool) { vkDestroyDescriptorPool(g.device, s.dpool, nullptr); s.dpool = VK_NULL_HANDLE; }
    if (s.dsl) { vkDestroyDescriptorSetLayout(g.device, s.dsl, nullptr); s.dsl = VK_NULL_HANDLE; }
    if (s.sampler) { vkDestroySampler(g.device, s.sampler, nullptr); s.sampler = VK_NULL_HANDLE; }
    if (s.chain) { vkDestroySwapchainKHR(g.device, s.chain, nullptr); s.chain = VK_NULL_HANDLE; }
    s.images.clear();
    s.cmds.clear();
    s.drawn = nullptr;
    s.set = VK_NULL_HANDLE;
}

void destroy_surface(Gpu& g, SurfaceSlot& s)
{
    destroy_chain(g, s);
    if (s.surface) {
        vkDestroySurfaceKHR(g.instance, s.surface, nullptr);
        s.surface = VK_NULL_HANDLE;
    }
    s.layer = nil;
}

void compute_present_map(SurfaceSlot& s, uint32_t fw, uint32_t fh, VkViewport& vp)
{
    const double W = s.extent.width, H = s.extent.height;
    if (s.letterbox) {
        const double sc = std::min(W / fw, H / fh);
        const double dw = fw * sc, dh = fh * sc;
        vp = { (float)((W - dw) * 0.5), (float)((H - dh) * 0.5), (float)dw, (float)dh, 0.0f, 1.0f };
        // Full UV [0, 1] across the viewport.
        const float m[8] = { 0.5f, 0.0f, 0.0f, 0.5f, 0.5f, 0.5f, 0.0f, 0.0f };
        memcpy(s.map, m, sizeof m);
    } else {
        vp = { 0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f };
        const double sc = std::max(W / fw, H / fh);
        const double cw = W / (fw * sc), ch = H / (fh * sc);
        const float m[8] = { (float)(0.5 * cw), 0.0f, 0.0f, (float)(0.5 * ch), 0.5f, 0.5f, 0.0f, 0.0f };
        memcpy(s.map, m, sizeof m);
    }
}

bool make_present_pass(Gpu& g, SurfaceSlot& s, const Image& out)
{
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    if (vkCreateSampler(g.device, &si, nullptr, &s.sampler) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dci.bindingCount = 1;
    dci.pBindings = &b;
    if (vkCreateDescriptorSetLayout(g.device, &dci, nullptr, &s.dsl) != VK_SUCCESS) return false;

    VkPushConstantRange pr{ VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    lci.setLayoutCount = 1;
    lci.pSetLayouts = &s.dsl;
    lci.pushConstantRangeCount = 1;
    lci.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(g.device, &lci, nullptr, &s.layout) != VK_SUCCESS) return false;

    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pci.maxSets = 1;
    pci.poolSizeCount = 1;
    pci.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(g.device, &pci, nullptr, &s.dpool) != VK_SUCCESS) return false;

    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = s.dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s.dsl;
    if (vkAllocateDescriptorSets(g.device, &ai, &s.set) != VK_SUCCESS) return false;

    VkDescriptorImageInfo ii{ s.sampler, out.view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w.dstSet = s.set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);

    VkShaderModule vs = make_shader(g, kPresentVert, sizeof kPresentVert);
    VkShaderModule fs = make_shader(g, kPresentFrag, sizeof kPresentFrag);
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &s.format;

    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gi.pNext = &ri;
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = s.layout;
    const VkResult res = (vs && fs) ? vkCreateGraphicsPipelines(g.device, g.pipeline_cache, 1, &gi, nullptr, &s.pipe)
                                    : VK_ERROR_UNKNOWN;
    if (vs) vkDestroyShaderModule(g.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(g.device, fs, nullptr);
    return res == VK_SUCCESS;
}

bool make_chain(Gpu& g, SurfaceSlot& s, PFN_vkCmdPushConstants push, const Image* out, uint64_t gen)
{
    if (!s.surface) return false;
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, s.surface, &caps) != VK_SUCCESS) return false;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s.surface, &n, nullptr);
    if (!n) return false;
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, s.surface, &n, fmts.data());

    VkSurfaceFormatKHR fmt = fmts[0];
    for (const VkSurfaceFormatKHR& c : fmts) {
        if ((c.format == VK_FORMAT_B8G8R8A8_UNORM || c.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            c.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            fmt = c;
            break;
        }
    }
    if (fmt.format != VK_FORMAT_B8G8R8A8_UNORM && fmt.format != VK_FORMAT_R8G8B8A8_UNORM) {
        for (const VkSurfaceFormatKHR& c : fmts)
            if (c.format == VK_FORMAT_B8G8R8A8_UNORM || c.format == VK_FORMAT_R8G8B8A8_UNORM) { fmt = c; break; }
    }
    s.format = fmt.format;
    s.extent = caps.currentExtent;
    if (s.extent.width == 0xFFFFFFFFu || s.extent.width == 0 || s.extent.height == 0) {
        s.extent.width = std::clamp(s.req_w, caps.minImageExtent.width, caps.maxImageExtent.width);
        s.extent.height = std::clamp(s.req_h, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (s.extent.width == 0 || s.extent.height == 0) return false;

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        alpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);

    VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = s.surface;
    ci.minImageCount = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = fmt.format;
    ci.imageColorSpace = fmt.colorSpace;
    ci.imageExtent = s.extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                          ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                          : caps.currentTransform;
    ci.compositeAlpha = alpha;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    ci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(g.device, &ci, nullptr, &s.chain) != VK_SUCCESS) {
        s.chain = VK_NULL_HANDLE;
        return false;
    }

    vkGetSwapchainImagesKHR(g.device, s.chain, &n, nullptr);
    s.images.resize(n);
    vkGetSwapchainImagesKHR(g.device, s.chain, &n, s.images.data());

    VkSemaphoreCreateInfo semi{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    vkCreateSemaphore(g.device, &semi, nullptr, &s.acquired);
    s.views.resize(n);
    s.done.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = s.images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = s.format;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCreateImageView(g.device, &vi, nullptr, &s.views[i]);
        vkCreateSemaphore(g.device, &semi, nullptr, &s.done[i]);
    }

    VkViewport vp{ 0.0f, 0.0f, (float)s.extent.width, (float)s.extent.height, 0.0f, 1.0f };
    if (out) {
        if (!make_present_pass(g, s, *out)) return false;
        compute_present_map(s, out->w, out->h, vp);
    }
    s.drawn = out;
    s.gen = gen;

    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = g.family;
    vkCreateCommandPool(g.device, &pci, nullptr, &s.pool);
    s.cmds.resize(n);
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = s.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = n;
    vkAllocateCommandBuffers(g.device, &cai, s.cmds.data());

    for (uint32_t i = 0; i < n; i++) {
        VkCommandBuffer c = s.cmds[i];
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(c, &bi);

        VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        b.image = s.images[i];
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 1, &mb, 0, nullptr, 1, &b);

        VkRenderingAttachmentInfo ca{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        ca.imageView = s.views[i];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = (!out || s.letterbox) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = VkClearColorValue{ { 0.0f, 0.0f, 0.0f, 1.0f } };

        VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea = { { 0, 0 }, s.extent };
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vkCmdBeginRendering(c, &ri);
        if (out) {
            VkRect2D sc{ { 0, 0 }, s.extent };
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
            vkCmdSetViewport(c, 0, 1, &vp);
            vkCmdSetScissor(c, 0, 1, &sc);
            vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 1, &s.set, 0, nullptr);
            push(c, s.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, s.map);
            vkCmdDraw(c, 3, 1, 0, 0);
        }
        vkCmdEndRendering(c);

        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = 0;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        vkEndCommandBuffer(c);
    }
    return true;
}

}   // namespace

// ---- MacRenderer::Impl ------------------------------------------------------

struct MacRenderer::Impl {
    Gpu g;
    bool gpu_ok = false;
    PipelineCacheState pcache;
    PipelineKeysState pkeys;
    PFN_vkCmdPushConstants push = nullptr;
    VkFence fence = VK_NULL_HANDLE;

    std::string data_dir;
    std::wstring model_root;
    std::wstring preview_file;
    bool has_1080 = false;
    bool has_theme = false;
    bool has_fx = false;
    bool no_models = false;
    FuryEnv env;
    FuryMenuTheme theme;

    std::unique_ptr<Player> player;
    std::unique_ptr<FuryScene> scene;
    bool playing = false;
    std::string rec_path, spv_path;
    int kind = 0;
    uint32_t seed = 0;
    std::vector<std::wstring> loaded_models;
    uint64_t gen = 0;

    FuryGameClock clock;
    int64_t t0 = 0;
    int64_t last_tick = 0;
    long long frames = 0;

    MacAudioCapture audio;
    int64_t audio_retry_ns = 0;

    // Shared mutable state between Cocoa main thread and render thread:
    mutable std::mutex mx;
    std::condition_variable cv;
    MacSettings cur_set;
    MacSettings pend_set;
    bool set_dirty = false;
    bool force_reload_models = false;
    std::vector<MacSurfaceSpec> pend_surfaces;
    bool surfaces_dirty = false;
    std::vector<SurfaceSlot> slots;
    std::vector<std::pair<int, std::pair<uint32_t, uint32_t>>> pend_resizes;
    std::vector<std::pair<int, bool>> pend_covered;
    std::atomic<bool> system_paused{ false };
    std::atomic<bool> fullscreen_active{ false };
    std::atomic<bool> quit{ false };
    std::string status_text;
    std::function<void(const std::string&)> status_cb;

    std::thread th;

    void set_status(const std::string& s)
    {
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> l(mx);
            status_text = s;
            cb = status_cb;
        }
        if (cb) cb(s);
    }

    int resolve_music(const MacSettings& s) const
    {
        if (s.music < 0 || (s.music == kMacMusicMenu && !has_theme))
            return has_theme ? kMacMusicMenu : kMacMusicNone;
        return s.music;
    }

    void update_audio_state(bool active_drawing)
    {
        const bool want_mac_audio = active_drawing && playing && cur_set.fx.music &&
                                    resolve_music(cur_set) == kMacMusicPc;
        audio.set_response(cur_set.pc_response);
        if (want_mac_audio) {
            if (!audio.running()) {
                const int64_t now = steady_ns();
                if (now >= audio_retry_ns) {
                    std::string err;
                    if (audio.start(err)) {
                        log_msg("audio: Mac audio capture started");
                        audio_retry_ns = 0;
                    } else {
                        log_msg("audio: %s", err.c_str());
                        audio_retry_ns = now + 10000000000LL;   // retry after 10 s
                    }
                }
            }
        } else if (audio.running()) {
            audio.stop();
            log_msg("audio: Mac audio capture stopped");
        }
    }

    bool prepare_scene(const MacSettings& s, std::string& err)
    {
        const auto t_start = Clock::now();
        const int want_res = (s.res == 1080 && has_1080) ? 1080 : 720;
        rec_path = data_dir + (want_res == 1080 ? "/1080.rec" : "/720.rec");
        spv_path = data_dir + (want_res == 1080 ? "/1080.spv" : "/720.spv");

        if (preview_file.empty()) model_root = macos_models_root();
        ModelSet models = resolve_model_set(model_root, s.models, preview_file);
        if (models.files.empty()) {
            no_models = true;
            playing = false;
            set_status("No models found in the models folder. Extract game ships or add .points2 files.");
            return true;   // stays black until models arrive
        }

        std::unique_ptr<Player> np(new Player(g));
        std::unique_ptr<FuryScene> ns(new FuryScene);
        FuryEffects fx = s.fx;
        fx.glitch = s.glitch;
        ns->set_effects(fx);
        if (!np->load(rec_path, spv_path, err, kLiveRing)) return false;
        pkeys.premake(*np, rec_path, spv_path);
        if (!load_model_set(*np, *ns, model_root, models, !preview_file.empty(), err)) return false;
        if (!ns->prepare(*np, np->draws() > FuryScene::kBaseDraws, err)) return false;
        pkeys.keep(*np, rec_path, spv_path);

        kind = ns->can_play(env, 0) ? 0 : 3;
        ns->set_kind(kind);
        ns->draw_start_fx(fx.start_effect);
        ns->logic().set_hold(preview_file.empty() ? s.hold : 0.0f);
        ns->logic().set_morph_wait(s.morph_wait);
        seed = (uint32_t)steady_ns();
        if (!ns->start(*np, env, seed, err)) return false;

        vkDeviceWaitIdle(g.device);
        scene = std::move(ns);
        player = std::move(np);
        loaded_models = models.files;
        has_fx = scene->has_fx();
        no_models = false;
        playing = true;
        gen++;
        last_tick = 0;

        char st[256];
        snprintf(st, sizeof st, "Playing %d %s at %dp.", scene->clouds(),
                 scene->clouds() == 1 ? "model" : "models", scene->height());
        set_status(st);
        log_msg("scene ready in %.1f ms: %dp, %d models (%s)", ms_since(t_start),
                scene->height(), scene->clouds(), models.how);
        pcache.save(g);
        return true;
    }

    bool rebuild_scene_live(const MacSettings& s, ModelSet& want, std::string& err)
    {
        const auto t_start = Clock::now();
        std::unique_ptr<Player> np(new Player(g));
        std::unique_ptr<FuryScene> ns(new FuryScene);
        FuryEffects fx = s.fx;
        fx.glitch = s.glitch;
        ns->set_effects(fx);
        if (!np->load(rec_path, spv_path, err, kLiveRing)) return false;
        pkeys.premake(*np, rec_path, spv_path);
        if (!load_model_set(*np, *ns, model_root, want, !preview_file.empty(), err)) return false;
        if (!ns->prepare(*np, np->draws() > FuryScene::kBaseDraws, err)) return false;
        pkeys.keep(*np, rec_path, spv_path);
        ns->set_kind(kind);
        if (!ns->start(*np, env, seed, err)) return false;
        ns->adopt(*scene);
        ns->draw_start_fx(fx.start_effect);
        if (!np->adopt_targets(*player, err)) return false;

        scene = std::move(ns);
        player = std::move(np);
        loaded_models = want.files;
        has_fx = scene->has_fx();
        gen++;

        char st[256];
        snprintf(st, sizeof st, "Playing %d %s at %dp.", scene->clouds(),
                 scene->clouds() == 1 ? "model" : "models", scene->height());
        set_status(st);
        log_msg("scene rebuilt live in %.1f ms (%d models)", ms_since(t_start), scene->clouds());
        pcache.save(g);
        return true;
    }

    void apply_pending_settings(const MacSettings& s, bool force_reload)
    {
        const int prev_music = resolve_music(cur_set);
        const int next_music = resolve_music(s);
        if (next_music == kMacMusicPc && prev_music != kMacMusicPc) {
            audio.reset();
            audio_retry_ns = 0;
        }
        cur_set = s;

        if (!playing) {
            std::string err;
            if (!prepare_scene(cur_set, err)) {
                log_msg("prepare failed: %s", err.c_str());
                set_status("Error: " + err);
            }
            return;
        }

        const int want_res = (cur_set.res == 1080 && has_1080) ? 1080 : 720;
        if (want_res != scene->height()) {
            std::string err;
            if (!prepare_scene(cur_set, err)) {
                log_msg("resolution switch failed: %s", err.c_str());
                set_status("Error: " + err);
            }
            return;
        }

        if (preview_file.empty()) model_root = macos_models_root();
        ModelSet want = resolve_model_set(model_root, cur_set.models, preview_file);
        FuryEffects fx = cur_set.fx;
        fx.glitch = cur_set.glitch;

        const bool new_models = !want.files.empty() && (force_reload || want.files != loaded_models);
        const bool need_rebuild = FuryScene::shape_differs(fx, scene->effects()) || new_models;
        if (!need_rebuild) {
            scene->update_effects(fx);
        } else {
            std::string err;
            if (!rebuild_scene_live(cur_set, want, err)) {
                log_msg("live rebuild failed (%s), re-preparing", err.c_str());
                err.clear();
                prepare_scene(cur_set, err);
                return;
            }
        }
        scene->draw_start_fx(fx.start_effect);
        if (preview_file.empty() && scene->logic().hold() != cur_set.hold)
            scene->logic().set_hold(cur_set.hold);
        if (scene->logic().morph_wait() != cur_set.morph_wait)
            scene->logic().set_morph_wait(cur_set.morph_wait);
    }

    void sync_surfaces(const std::vector<MacSurfaceSpec>& specs)
    {
        vkDeviceWaitIdle(g.device);
        for (SurfaceSlot& s : slots) destroy_surface(g, s);
        slots.clear();

        for (const MacSurfaceSpec& sp : specs) {
            if (!sp.layer) continue;
            SurfaceSlot slot;
            slot.id = sp.id;
            slot.layer = sp.layer;
            slot.req_w = sp.width;
            slot.req_h = sp.height;
            slot.letterbox = sp.letterbox;

            VkMetalSurfaceCreateInfoEXT sci{ VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT };
            sci.pLayer = sp.layer;
            if (vkCreateMetalSurfaceEXT(g.instance, &sci, nullptr, &slot.surface) != VK_SUCCESS) {
                log_msg("surface %d: vkCreateMetalSurfaceEXT failed", sp.id);
                continue;
            }
            VkBool32 sup = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g.phys, g.family, slot.surface, &sup);
            if (!sup) {
                log_msg("surface %d: queue cannot present", sp.id);
                destroy_surface(g, slot);
                continue;
            }
            slots.push_back(std::move(slot));
        }
    }

    void render_loop()
    {
        const auto period = std::chrono::nanoseconds(16666667);   // 60 fps
        auto next_frame = Clock::now();

        while (!quit.load(std::memory_order_acquire)) {
            bool do_settings = false, do_reload = false, do_surfaces = false;
            MacSettings new_set;
            std::vector<MacSurfaceSpec> new_surfaces;
            std::vector<std::pair<int, std::pair<uint32_t, uint32_t>>> resizes;
            std::vector<std::pair<int, bool>> covs;

            {
                std::lock_guard<std::mutex> l(mx);
                if (surfaces_dirty) {
                    new_surfaces = pend_surfaces;
                    surfaces_dirty = false;
                    do_surfaces = true;
                }
                if (set_dirty) {
                    new_set = pend_set;
                    do_reload = force_reload_models;
                    set_dirty = false;
                    force_reload_models = false;
                    do_settings = true;
                }
                resizes.swap(pend_resizes);
                covs.swap(pend_covered);
            }

            if (do_surfaces) {
                vkWaitForFences(g.device, 1, &fence, VK_TRUE, UINT64_MAX);
                sync_surfaces(new_surfaces);
            }
            if (do_settings) {
                vkWaitForFences(g.device, 1, &fence, VK_TRUE, UINT64_MAX);
                apply_pending_settings(new_set, do_reload);
            }
            for (const auto& r : resizes) {
                for (SurfaceSlot& s : slots) {
                    if (s.id == r.first) {
                        s.req_w = r.second.first;
                        s.req_h = r.second.second;
                        s.resized = true;
                    }
                }
            }
            for (const auto& c : covs) {
                for (SurfaceSlot& s : slots) {
                    if (s.id == c.first) s.covered = c.second;
                }
            }

            // Determine active (unpaused, uncovered) surfaces.
            const bool global_pause = system_paused.load(std::memory_order_acquire) ||
                                      (preview_file.empty() && cur_set.pause_fullscreen &&
                                       fullscreen_active.load(std::memory_order_acquire));
            std::vector<SurfaceSlot*> active;
            if (!global_pause) {
                for (SurfaceSlot& s : slots) {
                    if (!s.surface) continue;
                    if (preview_file.empty() && cur_set.pause_covered && s.covered) continue;
                    active.push_back(&s);
                }
            }

            if (active.empty()) {
                update_audio_state(false);
                last_tick = 0;
                std::unique_lock<std::mutex> l(mx);
                cv.wait_for(l, std::chrono::milliseconds(250), [&] {
                    return quit.load(std::memory_order_acquire) || set_dirty || surfaces_dirty;
                });
                next_frame = Clock::now();
                continue;
            }

            update_audio_state(true);

            // Wait for previous frame to finish before mutating per-frame buffers or swapchains.
            vkWaitForFences(g.device, 1, &fence, VK_TRUE, UINT64_MAX);

            const Image* out = playing ? player->output() : nullptr;

            struct Acquired {
                SurfaceSlot* slot;
                uint32_t img;
            };
            std::vector<Acquired> acq;
            acq.reserve(active.size());

            for (SurfaceSlot* s : active) {
                if (!s->chain || s->resized || s->drawn != out || s->gen != gen) {
                    s->resized = false;
                    destroy_chain(g, *s);
                    if (!make_chain(g, *s, push, out, gen)) {
                        destroy_chain(g, *s);
                        continue;
                    }
                }
                uint32_t idx = 0;
                const VkResult r = vkAcquireNextImageKHR(g.device, s->chain, 100000000ULL,
                                                         s->acquired, VK_NULL_HANDLE, &idx);
                if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
                    acq.push_back({ s, idx });
                    if (r == VK_SUBOPTIMAL_KHR) s->resized = true;
                } else if (r == VK_ERROR_OUT_OF_DATE_KHR) {
                    s->resized = true;
                }
            }

            if (acq.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                next_frame = Clock::now();
                continue;
            }

            // Step the animation simulation once for this frame.
            VkCommandBuffer sim_cmds[6 + 32];
            uint32_t nsim = 0;
            if (playing) {
                FuryScene& sc = *scene;
                const int64_t now = steady_ns();
                sc.logic().set_fps(60);
                if (last_tick) clock.tick(now - last_tick, 1e9);
                else clock.tick_dt(1.0f / 60.0f);
                last_tick = now;

                float bands[16];
                const int msrc = resolve_music(cur_set);
                if (sc.effects().music && msrc == kMacMusicMenu && has_theme) {
                    theme.bands((double)(now - t0) / 1e9, clock.frame_dt(), bands);
                    sc.logic().set_bands(bands);
                } else if (sc.effects().music && msrc == kMacMusicPc) {
                    audio.bands(clock.frame_dt(), bands);
                    sc.logic().set_bands(bands);
                } else {
                    sc.logic().set_bands(nullptr);
                }

                sc.show_fx(cur_set.glitch);
                sc.frame(clock.t(), clock.frame_dt());
                nsim = sc.commands(*player, sim_cmds);
                frames++;
            }

            vkResetFences(g.device, 1, &fence);

            // Submit: first surface carries simulation commands + its present pass;
            // additional surfaces present the same rendered frame with zero extra simulation cost.
            std::vector<VkCommandBuffer> first_cmds;
            first_cmds.reserve(nsim + 1);
            for (uint32_t i = 0; i < nsim; i++) first_cmds.push_back(sim_cmds[i]);
            first_cmds.push_back(acq[0].slot->cmds[acq[0].img]);

            const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            for (size_t i = 0; i < acq.size(); i++) {
                VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
                si.waitSemaphoreCount = 1;
                si.pWaitSemaphores = &acq[i].slot->acquired;
                si.pWaitDstStageMask = &wait_stage;
                if (i == 0) {
                    si.commandBufferCount = (uint32_t)first_cmds.size();
                    si.pCommandBuffers = first_cmds.data();
                } else {
                    si.commandBufferCount = 1;
                    si.pCommandBuffers = &acq[i].slot->cmds[acq[i].img];
                }
                si.signalSemaphoreCount = 1;
                si.pSignalSemaphores = &acq[i].slot->done[acq[i].img];
                const VkFence f = (i + 1 == acq.size()) ? fence : VK_NULL_HANDLE;
                vkQueueSubmit(g.queue, 1, &si, f);
            }

            for (const Acquired& a : acq) {
                VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
                pi.waitSemaphoreCount = 1;
                pi.pWaitSemaphores = &a.slot->done[a.img];
                pi.swapchainCount = 1;
                pi.pSwapchains = &a.slot->chain;
                pi.pImageIndices = &a.img;
                const VkResult pr = vkQueuePresentKHR(g.queue, &pi);
                if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) a.slot->resized = true;
            }

            // Pace strictly to 60 fps (so 120 Hz ProMotion displays don't double GPU load).
            next_frame += period;
            const auto now_tp = Clock::now();
            if (next_frame < now_tp - period) next_frame = now_tp;
            if (next_frame > now_tp) {
                std::unique_lock<std::mutex> l(mx);
                cv.wait_until(l, next_frame, [&] {
                    return quit.load(std::memory_order_acquire) || set_dirty || surfaces_dirty;
                });
            }
        }

        audio.stop();
        vkDeviceWaitIdle(g.device);
        for (SurfaceSlot& s : slots) destroy_surface(g, s);
        slots.clear();
        scene.reset();
        player.reset();
        if (fence) { vkDestroyFence(g.device, fence, nullptr); fence = VK_NULL_HANDLE; }
        pcache.close(g);
        g.destroy();
        gpu_ok = false;
    }
};

// ---- MacRenderer public API -------------------------------------------------

MacRenderer::MacRenderer() : d_(new Impl) {}

MacRenderer::~MacRenderer() { stop(); }

void MacRenderer::set_preview_file(const std::wstring& path) { d_->preview_file = path; }

void MacRenderer::set_status_callback(std::function<void(const std::string&)> cb)
{
    std::lock_guard<std::mutex> l(d_->mx);
    d_->status_cb = std::move(cb);
}

bool MacRenderer::start(const MacSettings& initial, const std::vector<MacSurfaceSpec>& surfaces, std::string& err)
{
    d_->data_dir = macos_data_dir();
    if (d_->data_dir.empty()) {
        err = "cannot find data/ (720.rec, 720.spv, fury.env)";
        return false;
    }
    if (!d_->env.load(d_->data_dir + "/fury.env", err)) return false;
    d_->has_1080 = file_exists(d_->data_dir + "/1080.rec") && file_exists(d_->data_dir + "/1080.spv");
    std::string terr;
    d_->has_theme = d_->theme.load(d_->data_dir + "/fury_menu_eq.bin", terr);
    if (!d_->has_theme) log_msg("menu theme table not loaded (%s)", terr.c_str());

    if (!d_->g.init(true, err)) {
        d_->g.destroy();
        return false;
    }
    d_->gpu_ok = true;
    log_msg("vulkan: %s (API %u.%u.%u, depth %d%s, sample shading %d, alpha to one %d)",
            d_->g.props.deviceName,
            VK_API_VERSION_MAJOR(d_->g.props.apiVersion),
            VK_API_VERSION_MINOR(d_->g.props.apiVersion),
            VK_API_VERSION_PATCH(d_->g.props.apiVersion),
            (int)d_->g.depth_format, d_->g.depth_only_format ? " +D32" : "",
            (int)d_->g.sample_shading, (int)d_->g.alpha_to_one);

    d_->pcache.open(d_->g);
    d_->push = (PFN_vkCmdPushConstants)vkGetDeviceProcAddr(d_->g.device, "vkCmdPushConstants");
    if (!d_->push) {
        err = "missing vkCmdPushConstants";
        d_->pcache.close(d_->g);
        d_->g.destroy();
        d_->gpu_ok = false;
        return false;
    }
    VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(d_->g.device, &fi, nullptr, &d_->fence);

    d_->t0 = steady_ns();
    d_->cur_set = initial;
    if (!d_->prepare_scene(initial, err)) {
        vkDestroyFence(d_->g.device, d_->fence, nullptr);
        d_->fence = VK_NULL_HANDLE;
        d_->pcache.close(d_->g);
        d_->g.destroy();
        d_->gpu_ok = false;
        return false;
    }

    d_->sync_surfaces(surfaces);
    d_->quit.store(false, std::memory_order_release);
    d_->th = std::thread([this] { d_->render_loop(); });
    return true;
}

void MacRenderer::stop()
{
    if (!d_) return;
    d_->quit.store(true, std::memory_order_release);
    d_->cv.notify_all();
    if (d_->th.joinable()) d_->th.join();
}

void MacRenderer::set_surfaces(const std::vector<MacSurfaceSpec>& surfaces)
{
    {
        std::lock_guard<std::mutex> l(d_->mx);
        d_->pend_surfaces = surfaces;
        d_->surfaces_dirty = true;
    }
    d_->cv.notify_all();
}

void MacRenderer::resize_surface(int id, uint32_t width, uint32_t height)
{
    {
        std::lock_guard<std::mutex> l(d_->mx);
        d_->pend_resizes.push_back({ id, { width, height } });
    }
    d_->cv.notify_all();
}

void MacRenderer::apply_settings(const MacSettings& s, bool reload_models)
{
    {
        std::lock_guard<std::mutex> l(d_->mx);
        d_->pend_set = s;
        d_->set_dirty = true;
        if (reload_models) d_->force_reload_models = true;
    }
    d_->cv.notify_all();
}

void MacRenderer::set_system_paused(bool paused)
{
    const bool prev = d_->system_paused.exchange(paused, std::memory_order_acq_rel);
    if (prev != paused) d_->cv.notify_all();
}

void MacRenderer::set_fullscreen_active(bool fullscreen)
{
    const bool prev = d_->fullscreen_active.exchange(fullscreen, std::memory_order_acq_rel);
    if (prev != fullscreen) d_->cv.notify_all();
}

void MacRenderer::set_surface_covered(int id, bool covered)
{
    {
        std::lock_guard<std::mutex> l(d_->mx);
        d_->pend_covered.push_back({ id, covered });
    }
    if (!covered) d_->cv.notify_all();
}

static MacGpuTier classify_gpu(const VkPhysicalDeviceProperties& props, MacPerfPreset& rec, std::string& summary)
{
    const std::string name = props.deviceName[0] ? props.deviceName : "Unknown GPU";
    std::string lc = name;
    for (char& c : lc) c = (char)tolower((unsigned char)c);

    // Apple Silicon (vendor 0x106B) or discrete GPU (AMD Radeon / NVIDIA): full 1:1 quality easily.
    if (props.vendorID == 0x106Bu || lc.find("apple ") != std::string::npos ||
        props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        rec = kMacPerfFull;
        summary = name + " (High — Full 1:1 recommended)";
        return kMacGpuHigh;
    }
    // Newer Intel Iris integrated GPUs: full works, Balanced saves power/heat.
    if (lc.find("iris") != std::string::npos) {
        rec = kMacPerfBalanced;
        summary = name + " (Medium — Balanced recommended)";
        return kMacGpuMedium;
    }
    // Older Intel HD/UHD integrated GPUs or software/unknown: lighter preset recommended.
    rec = kMacPerfBalanced;
    summary = name + " (Integrated — Balanced/Minimal recommended)";
    return kMacGpuLow;
}

MacRendererInfo MacRenderer::info() const
{
    std::lock_guard<std::mutex> l(d_->mx);
    MacRendererInfo out;
    out.has_1080 = d_->has_1080;
    out.has_fx = d_->has_fx;
    out.has_theme = d_->has_theme;
    out.has_game_colours = true;
    out.no_models = d_->no_models;
    memcpy(out.game_colours[0], d_->env.particle_colour, sizeof out.game_colours[0]);
    memcpy(out.game_colours[1], d_->env.ramp_colour, sizeof out.game_colours[1]);
    out.model_root = d_->model_root;
    out.status = d_->status_text;
    out.gpu_name = d_->g.props.deviceName;
    out.gpu_tier = classify_gpu(d_->g.props, out.recommended_preset, out.gpu_summary);
    return out;
}

bool MacRenderer::render_screenshot(const MacSettings& s, const std::wstring& preview_file,
                                    const std::string& png_path, int frames, std::string& err)
{
    const std::string data_dir = macos_data_dir();
    if (data_dir.empty()) { err = "cannot find data/"; return false; }
    FuryEnv env;
    if (!env.load(data_dir + "/fury.env", err)) return false;
    FuryMenuTheme theme;
    std::string terr;
    const bool has_theme = theme.load(data_dir + "/fury_menu_eq.bin", terr);

    Gpu g;
    if (!g.init(false, err)) { g.destroy(); return false; }
    log_msg("screenshot: GPU %s (API %u.%u.%u, depth %d%s)",
            g.props.deviceName,
            VK_API_VERSION_MAJOR(g.props.apiVersion),
            VK_API_VERSION_MINOR(g.props.apiVersion),
            VK_API_VERSION_PATCH(g.props.apiVersion),
            (int)g.depth_format, g.depth_only_format ? " +D32" : "");

    const bool has_1080 = file_exists(data_dir + "/1080.rec") && file_exists(data_dir + "/1080.spv");
    const int res = (s.res == 1080 && has_1080) ? 1080 : 720;
    const std::string rec = data_dir + (res == 1080 ? "/1080.rec" : "/720.rec");
    const std::string spv = data_dir + (res == 1080 ? "/1080.spv" : "/720.spv");

    const std::wstring root = preview_file.empty() ? macos_models_root() : L"";
    ModelSet models = resolve_model_set(root, s.models, preview_file);
    if (models.files.empty()) { g.destroy(); err = "no models found"; return false; }

    bool ok = false;
    {
        Player player(g);
        FuryScene scene;
        FuryEffects fx = s.fx;
        fx.glitch = s.glitch;
        scene.set_effects(fx);
        if (!player.load(rec, spv, err, kLiveRing) ||
            !load_model_set(player, scene, root, models, !preview_file.empty(), err) ||
            !scene.prepare(player, player.draws() > FuryScene::kBaseDraws, err)) {
            g.destroy();
            return false;
        }
        scene.set_kind(scene.can_play(env, 0) ? 0 : 3);
        scene.draw_start_fx(fx.start_effect);
        scene.logic().set_hold(preview_file.empty() ? s.hold : 0.0f);
        scene.logic().set_morph_wait(s.morph_wait);
        if (!scene.start(player, env, FuryBackdrop::kPortSeed, err)) {
            g.destroy();
            return false;
        }

        FuryGameClock clk;
        const int nframes = std::max(1, frames);
        VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkFence fence = VK_NULL_HANDLE;
        vkCreateFence(g.device, &fi, nullptr, &fence);

        for (int f = 0; f < nframes; f++) {
            scene.logic().set_fps(60);
            clk.tick_dt(1.0f / 60.0f);
            float bands[16];
            if (fx.music && s.music != kMacMusicNone && has_theme) {
                theme.bands((double)f / 60.0, clk.frame_dt(), bands);
                scene.logic().set_bands(bands);
            } else {
                scene.logic().set_bands(nullptr);
            }
            scene.show_fx(s.glitch);
            scene.frame(clk.t(), clk.frame_dt());
            VkCommandBuffer cmds[6 + 32];
            const uint32_t nc = scene.commands(player, cmds);
            vkResetFences(g.device, 1, &fence);
            VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            si.commandBufferCount = nc;
            si.pCommandBuffers = cmds;
            vkQueueSubmit(g.queue, 1, &si, fence);
            vkWaitForFences(g.device, 1, &fence, VK_TRUE, UINT64_MAX);
        }
        vkDestroyFence(g.device, fence, nullptr);

        // Read back Player::output() into a host-visible buffer and write PNG.
        const Image* out = player.output();
        if (out && out->img && out->w && out->h) {
            const VkDeviceSize bytes = (VkDeviceSize)out->w * out->h * 4;
            VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
            bi.size = bytes;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkBuffer buf = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            if (vkCreateBuffer(g.device, &bi, nullptr, &buf) == VK_SUCCESS) {
                VkMemoryRequirements mr{};
                vkGetBufferMemoryRequirements(g.device, buf, &mr);
                VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                ai.allocationSize = mr.size;
                ai.memoryTypeIndex = g.memory_type(mr.memoryTypeBits,
                                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                if (vkAllocateMemory(g.device, &ai, nullptr, &mem) == VK_SUCCESS) {
                    vkBindBufferMemory(g.device, buf, mem, 0);
                    g.begin();
                    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
                    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                    b.image = out->img;
                    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
                    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                    VkBufferImageCopy cp{};
                    cp.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                    cp.imageExtent = { out->w, out->h, 1 };
                    vkCmdCopyImageToBuffer(g.cmd, out->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &cp);
                    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
                    vkCmdPipelineBarrier(g.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                    g.submit_wait();

                    void* p = nullptr;
                    if (vkMapMemory(g.device, mem, 0, bytes, 0, &p) == VK_SUCCESS) {
                        ok = write_rgba_png(png_path, out->w, out->h, static_cast<const uint8_t*>(p));
                        if (!ok) err = "failed to write PNG " + png_path;
                        vkUnmapMemory(g.device, mem);
                    }
                    vkFreeMemory(g.device, mem, nullptr);
                }
                vkDestroyBuffer(g.device, buf, nullptr);
            }
        }
    }
    g.destroy();
    return ok;
}
