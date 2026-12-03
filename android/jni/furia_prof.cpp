// The profiler and switches: see furia_prof.h.
#include <cstdint>

#include "furia_prof.h"
#include "prof_flat_frag.h"

#include <android/log.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>
#include <unordered_set>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "FURIA-LWP", __VA_ARGS__)

// ---- switches -----------------------------------------------------------------------

ProfConfig prof_config(const std::string& files_dir)
{
    ProfConfig c;
    FILE* f = fopen((files_dir + "/prof.txt").c_str(), "rb");
    if (!f) return c;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        if (s.empty() || s[0] == '#') continue;
        c.text += (c.text.empty() ? "" : " ") + s;
        const size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = s.substr(0, eq), v = s.substr(eq + 1);
        if (k == "prof") c.prof = v == "1";
        else if (k == "rate") c.rate = v == "1";
        else if (k == "glitch") c.glitch = v != "0";
        else if (k == "present_only") c.present_only = v == "1";
        else if (k == "split_submit") c.split_submit = v == "1";
        else if (k == "saver") c.saver = v == "1";
        else if (k == "particles_scissor") c.particles_scissor = v == "1";
        else if (k == "merge") c.merge = v != "0";
        else if (k == "depth_drop") c.depth_drop = v != "0";
        else if (k == "twin_clear") c.twin_clear = v != "0";
        else if (k == "dont_care") c.dont_care = v != "0";
        else if (k == "pipeline_cache") c.pipeline_cache = v != "0";
        else if (k == "premake") c.premake = v != "0";
        else if (k == "swap_release") c.swap_release = v != "0";
        else if (k == "p_nocolor") c.p_nocolor = v == "1";
        else if (k == "p_flatfs") c.p_flatfs = v == "1";
        else if (k == "p_nodepthtest") c.p_nodepthtest = v == "1";
        else if (k == "p_collapse") c.p_collapse = v == "1";
        else if (k == "stats") c.stats = v == "1";
        else if (k == "p_prog") c.p_prog = atoi(v.c_str());
        else if (k == "p_depthclamp") c.p_depthclamp = v == "1";
        else if (k == "spv") c.spv = v;
        else if (k == "kind") c.kind = atoi(v.c_str());
        else if (k == "seed") { c.has_seed = true; c.seed = (uint32_t)strtoul(v.c_str(), nullptr, 0); }
        else if (k == "fx") {
            size_t a = 0;
            while (a < v.size()) {
                size_t b = v.find(',', a);
                if (b == std::string::npos) b = v.size();
                const std::string kv = v.substr(a, b - a);
                const size_t e2 = kv.find('=');
                if (e2 != std::string::npos && kv.substr(e2 + 1) == "0") c.fx_off.push_back(kv.substr(0, e2));
                a = b + 1;
            }
        }
    }
    fclose(f);
    return c;
}

// ---- state ---------------------------------------------------------------------------

static bool s_on = false;
bool g_prof_particles_scissor = false;   // set from ProfConfig before prof_install
static Gpu* s_g = nullptr;
static std::string s_dir;
static VkQueryPool s_pool = VK_NULL_HANDLE;
static constexpr uint32_t kMaxQ = 16384;
static uint32_t s_nextq = 1;   // 0: the frame's start
static bool s_overflow = false;
static double s_period = 1;    // ns a tick
static uint64_t s_mask = ~0ull;
static VkCommandPool s_cpool = VK_NULL_HANDLE;
static VkCommandBuffer s_reset = VK_NULL_HANDLE;

static PFN_vkCreateQueryPool p_vkCreateQueryPool;
static PFN_vkDestroyQueryPool p_vkDestroyQueryPool;
static PFN_vkCmdResetQueryPool p_vkCmdResetQueryPool;
static PFN_vkCmdWriteTimestamp p_vkCmdWriteTimestamp;
static PFN_vkGetQueryPoolResults p_vkGetQueryPoolResults;

#define PROF_WRAPPED(X)                                                                                                 \
    X(vkBeginCommandBuffer) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdDraw) X(vkCmdDrawIndexed)              \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCmdCopyImage)      \
    X(vkCmdBlitImage) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdCopyBufferToImage)                \
    X(vkCmdCopyImageToBuffer) X(vkUpdateDescriptorSets) X(vkQueueWaitIdle) X(vkAllocateMemory) X(vkCreateImage)       \
    X(vkCreateImageView) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCreateGraphicsPipelines)
#define PROF_ORIG(name) static PFN_##name o_##name;
PROF_WRAPPED(PROF_ORIG)
#undef PROF_ORIG

struct ImgInfo { VkFormat fmt; uint32_t w, h; VkSampleCountFlagBits samples; };
static std::unordered_map<VkImage, ImgInfo> s_imgs;
static std::unordered_map<VkImageView, VkImage> s_views;

// The particle draw's experiments (switches p_*, stats).
static ProfConfig s_cfg;
static std::unordered_set<VkPipeline> s_particle_pipes;      // pipelines with an instance-rate binding
static std::vector<VkPipeline> s_particle_order;              // the same, in creation order (draw 1, then its variants)
static std::unordered_map<VkCommandBuffer, VkPipeline> s_bound;
static VkShaderModule s_flat_fs = VK_NULL_HANDLE;
static VkBuffer s_zero_buf = VK_NULL_HANDLE;                 // 64 bytes of zeros: the collapsed corners
static VkDeviceMemory s_zero_mem = VK_NULL_HANDLE;
static VkQueryPool s_stats = VK_NULL_HANDLE;                 // pipeline statistics around the particle draw
static PFN_vkCmdBeginQuery p_vkCmdBeginQuery;
static PFN_vkCmdEndQuery p_vkCmdEndQuery;
static const VkQueryPipelineStatisticFlags kStatFlags =
    VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
    VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;


enum { kPass, kCopyBuf, kCopyImg, kBlit, kClear, kClearDs, kUpload, kReadback };
static const char* const kTypeName[] = { "pass", "copy-buffer", "copy-image", "blit", "clear", "clear-ds", "upload", "readback" };

struct Item {
    uint32_t q = 0;
    int type = kPass;
    uint32_t draw = 0, ndraw = 0, verts = 0, inst = 0, pixels = 0;
    std::string desc;
};
struct Counts {
    uint32_t passes = 0, draws = 0, pipes = 0, sets = 0, vbufs = 0, barriers = 0, img_barriers = 0, layouts = 0, copies = 0;
    uint64_t copy_bytes = 0;
    void add(const Counts& o)
    {
        passes += o.passes; draws += o.draws; pipes += o.pipes; sets += o.sets; vbufs += o.vbufs; barriers += o.barriers;
        img_barriers += o.img_barriers; layouts += o.layouts; copies += o.copies; copy_bytes += o.copy_bytes;
    }
};
struct CbRec {
    std::vector<uint32_t> qs;   // this command buffer's queries, reused when it is recorded again
    uint32_t used = 0, draw = 0;
    std::vector<Item> items;
    Counts c;
    bool in_pass = false;
    Item cur;
    std::string role;
    // stats over the window: per item, and the whole command buffer
    std::vector<double> sum, mx;
    std::vector<uint32_t> n;
    double cb_sum = 0;
    uint32_t cb_n = 0;
};
static std::unordered_map<VkCommandBuffer, CbRec> s_cbs;
static VkCommandBuffer s_excluded = VK_NULL_HANDLE;   // Gpu::cmd (one-time uploads)

static CbRec* rec_of(VkCommandBuffer cb)
{
    if (cb == s_excluded) return nullptr;
    auto it = s_cbs.find(cb);
    return it == s_cbs.end() ? nullptr : &it->second;
}

static void stamp(VkCommandBuffer cb, CbRec& r, Item it)
{
    if (r.used == r.qs.size()) {
        if (s_nextq >= kMaxQ) { s_overflow = true; return; }
        r.qs.push_back(s_nextq++);
    }
    it.q = r.qs[r.used++];
    p_vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_pool, it.q);
    r.items.push_back(it);
}

static std::string img_desc(VkImageView v, VkAttachmentLoadOp lo, VkAttachmentStoreOp so, uint32_t& pixels)
{
    static const char* L[] = { "load", "clear", "dontcare" };
    static const char* S[] = { "store", "dontcare" };
    char b[160];
    const char* ls = lo <= 2 ? L[lo] : "none";
    const char* ss = so <= 1 ? S[so] : "none";
    auto iv = s_views.find(v);
    auto ii = iv == s_views.end() ? s_imgs.end() : s_imgs.find(iv->second);
    if (ii == s_imgs.end()) { snprintf(b, sizeof b, "swapchain %s/%s", ls, ss); return b; }
    const ImgInfo& i = ii->second;
    pixels += i.w * i.h * (uint32_t)i.samples;
    snprintf(b, sizeof b, "%ux%u fmt%d x%d %s/%s", i.w, i.h, (int)i.fmt, (int)i.samples, ls, ss);
    return b;
}

// ---- wrappers ---------------------------------------------------------------------------

static uint64_t s_desc_updates = 0, s_allocs = 0, s_waitidles = 0;

static VKAPI_ATTR VkResult VKAPI_CALL w_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi)
{
    if (cb != s_excluded) {
        CbRec& r = s_cbs[cb];
        r.used = 0; r.items.clear();   // r.draw kept: a re-recorded buffer (draw 1's) gets no new marker r.c = Counts(); r.in_pass = false;
        r.sum.clear(); r.mx.clear(); r.n.clear(); r.cb_sum = 0; r.cb_n = 0;
    }
    return o_vkBeginCommandBuffer(cb, bi);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri)
{
    o_vkCmdBeginRendering(cb, ri);
    CbRec* r = rec_of(cb);
    if (!r) return;
    r->c.passes++;
    r->in_pass = true;
    r->cur = Item();
    r->cur.type = kPass;
    r->cur.draw = r->draw;
    char b[96];
    snprintf(b, sizeof b, "area %ux%u", ri->renderArea.extent.width, ri->renderArea.extent.height);
    std::string d = b;
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) {
        const VkRenderingAttachmentInfo& a = ri->pColorAttachments[i];
        d += " | c" + std::to_string(i) + " " + img_desc(a.imageView, a.loadOp, a.storeOp, r->cur.pixels);
        if (a.resolveImageView) d += " resolve";
    }
    if (ri->pDepthAttachment && ri->pDepthAttachment->imageView)
        d += " | depth " + img_desc(ri->pDepthAttachment->imageView, ri->pDepthAttachment->loadOp, ri->pDepthAttachment->storeOp, r->cur.pixels);
    if (ri->pStencilAttachment && ri->pStencilAttachment->imageView) d += " +stencil";
    r->cur.desc = d;
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdEndRendering(VkCommandBuffer cb)
{
    o_vkCmdEndRendering(cb);
    CbRec* r = rec_of(cb);
    if (!r) return;
    r->in_pass = false;
    stamp(cb, *r, r->cur);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdDraw(VkCommandBuffer cb, uint32_t v, uint32_t i, uint32_t fv, uint32_t fi)
{
    o_vkCmdDraw(cb, v, i, fv, fi);
    if (CbRec* r = rec_of(cb)) { r->c.draws++; if (r->in_pass) { r->cur.ndraw++; r->cur.verts += v * i; r->cur.inst += i; } }
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t fi, int32_t vo, uint32_t fin)
{
    if (g_prof_particles_scissor && i >= 1000) {   // the instanced particle draw (thousands of instances): the experiment
        const VkRect2D one{ { 0, 0 }, { 1, 1 } };
        vkCmdSetScissor(cb, 0, 1, &one);
    }
    if (i >= 1000) {   // the particle draw, recorded (again on a cloud or mode change): what it draws
        auto at = std::find(s_particle_order.begin(), s_particle_order.end(), s_bound[cb]) - s_particle_order.begin();
        LOGI("prof: particle draw recorded: %u instances x %u indices, pipeline variant %d", i, n, (int)at);
    }
    const bool stat = s_stats && i >= 1000;   // the particle draw: its pipeline statistics
    if (stat) p_vkCmdBeginQuery(cb, s_stats, 0, 0);
    o_vkCmdDrawIndexed(cb, n, i, fi, vo, fin);
    if (stat) p_vkCmdEndQuery(cb, s_stats, 0);
    if (CbRec* r = rec_of(cb)) { r->c.draws++; if (r->in_pass) { r->cur.ndraw++; r->cur.verts += n * i; r->cur.inst += i; } }
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{
    if (s_cfg.p_prog >= 0 && s_particle_pipes.count(p) && s_cfg.p_prog < (int)s_particle_order.size()) {
        const VkPipeline q = s_particle_order[s_cfg.p_prog];   // p_prog: another variant's program
        auto at = std::find(s_particle_order.begin(), s_particle_order.end(), p) - s_particle_order.begin();
        LOGI("prof: particle draw recorded with variant %d's pipeline in place of variant %d's", s_cfg.p_prog, (int)at);
        p = q;
    }
    o_vkCmdBindPipeline(cb, bp, p);
    s_bound[cb] = p;
    if (CbRec* r = rec_of(cb)) r->c.pipes++;
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first,
                                                            uint32_t n, const VkDescriptorSet* s, uint32_t nd, const uint32_t* d)
{
    o_vkCmdBindDescriptorSets(cb, bp, l, first, n, s, nd, d);
    if (CbRec* r = rec_of(cb)) r->c.sets++;
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkBuffer* b, const VkDeviceSize* o)
{
    if (s_cfg.p_collapse && s_zero_buf && f == 0 && n >= 1 && s_particle_pipes.count(s_bound[cb])) {
        // p_collapse: binding 0 (the 4 corners) read from zeros: every quad at its point.
        std::vector<VkBuffer> bb(b, b + n);
        std::vector<VkDeviceSize> oo(o, o + n);
        bb[0] = s_zero_buf; oo[0] = 0;
        o_vkCmdBindVertexBuffers(cb, f, n, bb.data(), oo.data());
    } else {
        o_vkCmdBindVertexBuffers(cb, f, n, b, o);
    }
    if (CbRec* r = rec_of(cb)) r->c.vbufs++;
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t)
{
    o_vkCmdBindIndexBuffer(cb, b, o, t);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                                                         uint32_t nm, const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b,
                                                         uint32_t ni, const VkImageMemoryBarrier* im)
{
    o_vkCmdPipelineBarrier(cb, s, d, f, nm, m, nb, b, ni, im);
    if (CbRec* r = rec_of(cb)) {
        r->c.barriers++;
        r->c.img_barriers += ni;
        for (uint32_t i = 0; i < ni; i++) if (im[i].oldLayout != im[i].newLayout) r->c.layouts++;
    }
}
static void transfer_item(VkCommandBuffer cb, int type, const std::string& desc, uint64_t bytes)
{
    CbRec* r = rec_of(cb);
    if (!r) return;
    r->c.copies++;
    r->c.copy_bytes += bytes;
    Item it;
    it.type = type; it.draw = r->draw; it.desc = desc;
    stamp(cb, *r, it);
}
static std::string img_of(VkImage i)
{
    auto it = s_imgs.find(i);
    if (it == s_imgs.end()) return "swapchain";
    char b[64];
    snprintf(b, sizeof b, "%ux%u fmt%d x%d", it->second.w, it->second.h, (int)it->second.fmt, (int)it->second.samples);
    return b;
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* c)
{
    o_vkCmdCopyBuffer(cb, s, d, n, c);
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < n; i++) bytes += c[i].size;
    transfer_item(cb, kCopyBuf, std::to_string(bytes) + " bytes", bytes);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                                                   const VkImageCopy* c)
{
    o_vkCmdCopyImage(cb, s, sl, d, dl, n, c);
    transfer_item(cb, kCopyImg, img_of(s) + " -> " + img_of(d) + " " + std::to_string(c[0].extent.width) + "x" + std::to_string(c[0].extent.height), 0);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdBlitImage(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                                                   const VkImageBlit* r, VkFilter f)
{
    o_vkCmdBlitImage(cb, s, sl, d, dl, n, r, f);
    transfer_item(cb, kBlit, img_of(s) + " -> " + img_of(d), 0);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdClearColorImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue* v, uint32_t n,
                                                         const VkImageSubresourceRange* r)
{
    o_vkCmdClearColorImage(cb, i, l, v, n, r);
    transfer_item(cb, kClear, img_of(i), 0);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* v,
                                                                uint32_t n, const VkImageSubresourceRange* r)
{
    o_vkCmdClearDepthStencilImage(cb, i, l, v, n, r);
    transfer_item(cb, kClearDs, img_of(i), 0);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n,
                                                           const VkBufferImageCopy* r)
{
    o_vkCmdCopyBufferToImage(cb, b, i, l, n, r);
    transfer_item(cb, kUpload, img_of(i), 0);
}
static VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n,
                                                           const VkBufferImageCopy* r)
{
    o_vkCmdCopyImageToBuffer(cb, i, l, b, n, r);
    transfer_item(cb, kReadback, img_of(i) + " " + std::to_string(r[0].imageExtent.width) + "x" + std::to_string(r[0].imageExtent.height), 0);
}
static VKAPI_ATTR void VKAPI_CALL w_vkUpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc,
                                                           const VkCopyDescriptorSet* c)
{
    s_desc_updates += nw + nc;
    o_vkUpdateDescriptorSets(d, nw, w, nc, c);
}
static VKAPI_ATTR VkResult VKAPI_CALL w_vkQueueWaitIdle(VkQueue q)
{
    s_waitidles++;
    return o_vkQueueWaitIdle(q);
}
static VKAPI_ATTR VkResult VKAPI_CALL w_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo* a, const VkAllocationCallbacks* cb, VkDeviceMemory* m)
{
    s_allocs++;
    return o_vkAllocateMemory(d, a, cb, m);
}
static VKAPI_ATTR VkResult VKAPI_CALL w_vkCreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* i)
{
    const VkResult r = o_vkCreateImage(d, ci, a, i);
    if (r == VK_SUCCESS) s_imgs[*i] = { ci->format, ci->extent.width, ci->extent.height, ci->samples };
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL w_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v)
{
    const VkResult r = o_vkCreateImageView(d, ci, a, v);
    if (r == VK_SUCCESS) s_views[*v] = ci->image;
    return r;
}

// ---- the particle draw's experiments (switches p_*, stats) --------------------------

static VKAPI_ATTR VkResult VKAPI_CALL w_vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n,
                                                                  const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks* a,
                                                                  VkPipeline* out)
{
    std::vector<VkGraphicsPipelineCreateInfo> mod(ci, ci + n);
    std::vector<bool> particle(n, false);
    // Copies the modified state lives in, per create info.
    std::vector<std::vector<VkPipelineColorBlendAttachmentState>> cba(n);
    std::vector<VkPipelineColorBlendStateCreateInfo> cbs(n);
    std::vector<VkPipelineDepthStencilStateCreateInfo> dss(n);
    std::vector<std::vector<VkPipelineShaderStageCreateInfo>> stages(n);
    std::vector<VkPipelineRasterizationStateCreateInfo> ras(n);
    for (uint32_t i = 0; i < n; i++) {
        const VkPipelineVertexInputStateCreateInfo* vi = ci[i].pVertexInputState;
        for (uint32_t b = 0; vi && b < vi->vertexBindingDescriptionCount; b++)
            if (vi->pVertexBindingDescriptions[b].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE) particle[i] = true;
        if (!particle[i]) continue;
        if (s_cfg.p_nocolor && ci[i].pColorBlendState) {
            cbs[i] = *ci[i].pColorBlendState;
            cba[i].assign(cbs[i].pAttachments, cbs[i].pAttachments + cbs[i].attachmentCount);
            for (auto& x : cba[i]) x.colorWriteMask = 0;
            cbs[i].pAttachments = cba[i].data();
            mod[i].pColorBlendState = &cbs[i];
        }
        if (s_cfg.p_nodepthtest && ci[i].pDepthStencilState) {
            dss[i] = *ci[i].pDepthStencilState;
            dss[i].depthTestEnable = VK_FALSE; dss[i].depthWriteEnable = VK_FALSE;
            mod[i].pDepthStencilState = &dss[i];
        }
        if (s_cfg.p_depthclamp && ci[i].pRasterizationState) {
            ras[i] = *ci[i].pRasterizationState;
            ras[i].depthClampEnable = VK_TRUE;
            mod[i].pRasterizationState = &ras[i];
        }
        if (s_cfg.p_flatfs && s_flat_fs) {
            stages[i].assign(ci[i].pStages, ci[i].pStages + ci[i].stageCount);
            for (auto& s : stages[i]) if (s.stage == VK_SHADER_STAGE_FRAGMENT_BIT) { s.module = s_flat_fs; s.pName = "main"; s.pSpecializationInfo = nullptr; }
            mod[i].pStages = stages[i].data();
        }
    }
    const VkResult r = o_vkCreateGraphicsPipelines(d, c, n, mod.data(), a, out);
    if (r == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++)
            if (particle[i]) { s_particle_pipes.insert(out[i]); s_particle_order.push_back(out[i]); }
    return r;
}

static void mark(VkCommandBuffer cb, uint32_t draw)
{
    if (CbRec* r = rec_of(cb)) r->draw = draw;
    else if (cb != s_excluded) s_cbs[cb].draw = draw;
}

// ---- install --------------------------------------------------------------------------

bool prof_on() { return s_on; }

void prof_install(Gpu& g, const std::string& files_dir, const ProfConfig& cfg)
{
    s_cfg = cfg;
    s_g = &g;
    s_dir = files_dir + "/prof";
    mkdir(s_dir.c_str(), 0700);
    s_excluded = g.cmd;
    p_vkCreateQueryPool = (PFN_vkCreateQueryPool)vkGetDeviceProcAddr(g.device, "vkCreateQueryPool");
    p_vkDestroyQueryPool = (PFN_vkDestroyQueryPool)vkGetDeviceProcAddr(g.device, "vkDestroyQueryPool");
    p_vkCmdResetQueryPool = (PFN_vkCmdResetQueryPool)vkGetDeviceProcAddr(g.device, "vkCmdResetQueryPool");
    p_vkCmdWriteTimestamp = (PFN_vkCmdWriteTimestamp)vkGetDeviceProcAddr(g.device, "vkCmdWriteTimestamp");
    p_vkGetQueryPoolResults = (PFN_vkGetQueryPoolResults)vkGetDeviceProcAddr(g.device, "vkGetQueryPoolResults");
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &nq, qf.data());
    const uint32_t bits = g.family < nq ? qf[g.family].timestampValidBits : 0;
    s_period = g.props.limits.timestampPeriod;
    s_mask = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
    LOGI("prof: timestampValidBits %u, timestampPeriod %.3f ns, timestampComputeAndGraphics %d", bits, s_period,
         (int)g.props.limits.timestampComputeAndGraphics);
    if (!bits || !p_vkCreateQueryPool) { LOGI("prof: no timestamps on this queue: off"); return; }
    VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = kMaxQ;
    if (p_vkCreateQueryPool(g.device, &qi, nullptr, &s_pool) != VK_SUCCESS) { LOGI("prof: no query pool: off"); return; }
    // The experiments' objects.
    if (cfg.p_flatfs) {
        VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        mi.codeSize = sizeof kProfFlatFrag; mi.pCode = kProfFlatFrag;
        vkCreateShaderModule(g.device, &mi, nullptr, &s_flat_fs);
    }
    if (cfg.p_collapse) {
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = 64; bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        vkCreateBuffer(g.device, &bi, nullptr, &s_zero_buf);
        VkMemoryRequirements mr; vkGetBufferMemoryRequirements(g.device, s_zero_buf, &mr);
        VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = g.memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkAllocateMemory(g.device, &ai, nullptr, &s_zero_mem);
        vkBindBufferMemory(g.device, s_zero_buf, s_zero_mem, 0);
        void* m = nullptr; vkMapMemory(g.device, s_zero_mem, 0, 64, 0, &m); memset(m, 0, 64); vkUnmapMemory(g.device, s_zero_mem);
    }
    if (cfg.stats) {
        VkPhysicalDeviceFeatures2 f2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        vkGetPhysicalDeviceFeatures2(g.phys, &f2);
        p_vkCmdBeginQuery = (PFN_vkCmdBeginQuery)vkGetDeviceProcAddr(g.device, "vkCmdBeginQuery");
        p_vkCmdEndQuery = (PFN_vkCmdEndQuery)vkGetDeviceProcAddr(g.device, "vkCmdEndQuery");
        if (f2.features.pipelineStatisticsQuery && fury_prof_pipeline_stats) {
            VkQueryPoolCreateInfo si{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            si.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS; si.queryCount = 1; si.pipelineStatistics = kStatFlags;
            if (p_vkCreateQueryPool(g.device, &si, nullptr, &s_stats) != VK_SUCCESS) s_stats = VK_NULL_HANDLE;
        }
        LOGI("prof: pipeline statistics %s (device feature %d)", s_stats ? "on" : "NOT available", (int)f2.features.pipelineStatisticsQuery);
    }
    LOGI("prof: particle experiments: nocolor %d flatfs %d nodepthtest %d collapse %d", (int)cfg.p_nocolor, (int)cfg.p_flatfs,
         (int)cfg.p_nodepthtest, (int)cfg.p_collapse);
    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = g.family;
    vkCreateCommandPool(g.device, &pci, nullptr, &s_cpool);
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = s_cpool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(g.device, &cai, &s_reset);
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(s_reset, &bi);
    p_vkCmdResetQueryPool(s_reset, s_pool, 0, kMaxQ);
    if (s_stats) p_vkCmdResetQueryPool(s_reset, s_stats, 0, 1);
    p_vkCmdWriteTimestamp(s_reset, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_pool, 0);
    vkEndCommandBuffer(s_reset);
#define PROF_SWAP(name) o_##name = name; name = w_##name;
    PROF_WRAPPED(PROF_SWAP)
#undef PROF_SWAP
    fury_prof_mark = mark;
    s_on = true;
    LOGI("prof: on (query pool %u)", kMaxQ);
}

void prof_uninstall(Gpu& g)
{
    if (!s_on) return;
#define PROF_BACK(name) name = o_##name;
    PROF_WRAPPED(PROF_BACK)
#undef PROF_BACK
    fury_prof_mark = nullptr;
    vkDeviceWaitIdle(g.device);
    if (s_cpool) vkDestroyCommandPool(g.device, s_cpool, nullptr);
    if (s_pool) p_vkDestroyQueryPool(g.device, s_pool, nullptr);
    s_cpool = VK_NULL_HANDLE; s_pool = VK_NULL_HANDLE; s_reset = VK_NULL_HANDLE;
    if (s_stats) p_vkDestroyQueryPool(g.device, s_stats, nullptr);
    if (s_flat_fs) vkDestroyShaderModule(g.device, s_flat_fs, nullptr);
    if (s_zero_buf) vkDestroyBuffer(g.device, s_zero_buf, nullptr);
    if (s_zero_mem) vkFreeMemory(g.device, s_zero_mem, nullptr);
    s_stats = VK_NULL_HANDLE; s_flat_fs = VK_NULL_HANDLE; s_zero_buf = VK_NULL_HANDLE; s_zero_mem = VK_NULL_HANDLE;
    s_particle_pipes.clear(); s_particle_order.clear(); s_bound.clear();
    s_cbs.clear(); s_imgs.clear(); s_views.clear();
    s_nextq = 1; s_overflow = false; s_on = false;
}

// ---- roles ----------------------------------------------------------------------------

void prof_role(VkCommandBuffer cb, const char* name)
{
    if (s_on) s_cbs[cb].role = name;
}

void prof_roles(const VkCommandBuffer* all, uint32_t n, bool instanced, bool glow)
{
    if (!s_on) return;
    uint32_t i = 0;
    prof_role(all[i++], "main (from draw 1)");
    if (instanced && i + 1 < n) { prof_role(all[i++], "particles (draw 1, instanced)"); prof_role(all[i++], "after draw 1"); }
    if (glow && i + 1 < n) { prof_role(all[i++], "glow choice (draw 3)"); prof_role(all[i++], "after draw 3"); }
    const uint32_t last = n - 1;   // the tail, when there are segments
    for (uint32_t s = 0; i < last; i++, s++) {
        CbRec& r = s_cbs[all[i]];
        uint32_t first = UINT32_MAX, lastd = 0, small = 0, big = 0;
        for (const Item& it : r.items)
            if (it.draw) { first = std::min(first, it.draw); lastd = std::max(lastd, it.draw); }
        for (const Item& it : r.items) if (it.type == kPass) (it.pixels > 400000 ? big : small)++;
        const uint32_t passes = (uint32_t)std::count_if(r.items.begin(), r.items.end(), [](const Item& x) { return x.type == kPass; });
        // By draws: a merged strip run is one pass of 501 draws (Player::merge_runs).
        const char* kind = r.c.draws >= 400 ? (passes == 1 ? "strips (one pass)" : "strips") : passes == 5 ? "chain"
                         : passes == 1 ? "one quad (blend/level)" : passes > 10 ? "frame draws" : "segment";
        char b[160];
        snprintf(b, sizeof b, "seg %u: %s, draws %u..%u, %u passes", s, kind, first == UINT32_MAX ? 0 : first, lastd, passes);
        r.role = b;
    }
    if (i < n) prof_role(all[i], "tail (after the segments)");
    // The pass table, once: every live command buffer's items as recorded.
    FILE* f = fopen((s_dir + "/passes.txt").c_str(), "w");
    if (!f) return;
    for (uint32_t k = 0; k < n; k++) {
        const CbRec& r = s_cbs[all[k]];
        fprintf(f, "== %s: %zu items; passes %u draws %u pipeline binds %u set binds %u vertex-buffer binds %u barriers %u (image %u, layout "
                   "changes %u) transfers %u (buffer bytes %llu)\n",
                r.role.c_str(), r.items.size(), r.c.passes, r.c.draws, r.c.pipes, r.c.sets, r.c.vbufs, r.c.barriers, r.c.img_barriers,
                r.c.layouts, r.c.copies, (unsigned long long)r.c.copy_bytes);
        for (size_t j = 0; j < r.items.size(); j++) {
            const Item& it = r.items[j];
            fprintf(f, "  %4zu draw %4u %-11s draws %u verts %u inst %u px %u  %s\n", j, it.draw, kTypeName[it.type], it.ndraw, it.verts,
                    it.inst, it.pixels, it.desc.c_str());
        }
    }
    fclose(f);
    LOGI("prof: pass table written to %s/passes.txt (%u query slots used)", s_dir.c_str(), s_nextq);
}

// ---- per frame --------------------------------------------------------------------------

static std::vector<VkCommandBuffer> s_last;   // the frame in flight (or last finished)
static bool s_have_last = false;
static int s_last_kind = 0, s_last_mode = 0, s_last_path = 0;
static bool s_last_fx = false, s_last_start = false;
static std::vector<uint64_t> s_res;
// window stats
struct Group { double sum = 0, mx = 0; uint32_t n = 0; };
struct Stat { uint64_t vs = 0, clip_in = 0, clip_out = 0, fs = 0, fs_max = 0; uint32_t n = 0; };
static std::map<std::string, Stat> s_stat;   // the particle draw's statistics, by the frame's state
static std::map<std::string, Group> s_by_frame;   // by the frame's segment set and state
static Group s_total;
static uint32_t s_unavail = 0;
static uint64_t s_du0 = 0, s_al0 = 0, s_wi0 = 0;
static uint32_t s_frames = 0;
static Counts s_frame_counts;   // summed over the window's frames
static int s_window = 0;

VkCommandBuffer prof_frame_begin()
{
    if (!s_on) return VK_NULL_HANDLE;
    if (s_have_last) {
        const uint32_t nq = s_nextq;
        s_res.assign((size_t)nq * 2, 0);
        p_vkGetQueryPoolResults(s_g->device, s_pool, 0, nq, s_res.size() * 8, s_res.data(), 16,
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        auto ts = [&](uint32_t q, uint64_t& v) { v = s_res[(size_t)q * 2] & s_mask; return s_res[(size_t)q * 2 + 1] != 0; };
        uint64_t t0 = 0, prev = 0;
        if (ts(0, t0)) {
            prev = t0;
            std::string key;
            for (VkCommandBuffer cb : s_last) {
                auto it = s_cbs.find(cb);
                if (it == s_cbs.end()) continue;
                CbRec& r = it->second;
                if (r.role.compare(0, 4, "seg ") == 0) key += r.role.substr(0, r.role.find(',')) + "+";
                r.sum.resize(r.items.size(), 0); r.mx.resize(r.items.size(), 0); r.n.resize(r.items.size(), 0);
                const uint64_t cb0 = prev;
                for (size_t j = 0; j < r.items.size(); j++) {
                    uint64_t v;
                    if (!ts(r.items[j].q, v)) { s_unavail++; continue; }
                    const double ms = (double)((v - prev) & s_mask) * s_period * 1e-6;
                    r.sum[j] += ms; r.mx[j] = std::max(r.mx[j], ms); r.n[j]++;
                    prev = v;
                }
                r.cb_sum += (double)((prev - cb0) & s_mask) * s_period * 1e-6;
                r.cb_n++;
            }
            const double total = (double)((prev - t0) & s_mask) * s_period * 1e-6;
            char b[96];
            snprintf(b, sizeof b, " | %s mode %d path %d fx %d start %d", s_last_kind == 1 ? "morph" : s_last_kind == 2 ? "dynamic" : "static",
                     s_last_mode, s_last_path, (int)s_last_fx, (int)s_last_start);
            const std::string gkey = (key.empty() ? std::string("no segment") : key) + b;
            Group& g = s_by_frame[gkey];
            if (s_stats) {
                uint64_t st[5] = {};   // vertex inv, clipping inv, clipping prims, fragment inv (flag bit order), availability
                if (p_vkGetQueryPoolResults(s_g->device, s_stats, 0, 1, sizeof st, st, sizeof st,
                                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS && st[4]) {
                    Stat& s = s_stat[std::string(b)];
                    s.vs += st[0]; s.clip_in += st[1]; s.clip_out += st[2]; s.fs += st[3]; s.n++;
                    s.fs_max = std::max(s.fs_max, st[3]);
                }
            }
            g.sum += total; g.mx = std::max(g.mx, total); g.n++;
            s_total.sum += total; s_total.mx = std::max(s_total.mx, total); s_total.n++;
        }
        s_have_last = false;
    }
    return s_reset;
}

void prof_frame_submitted(const VkCommandBuffer* cbs, uint32_t n, int kind, int mode, int path, bool fx_on, bool start_on)
{
    if (!s_on) return;
    s_last.assign(cbs, cbs + n);
    s_have_last = true;
    s_last_kind = kind; s_last_mode = mode; s_last_path = path; s_last_fx = fx_on; s_last_start = start_on;
    s_frames++;
    for (uint32_t i = 0; i < n; i++) {
        auto it = s_cbs.find(cbs[i]);
        if (it != s_cbs.end()) s_frame_counts.add(it->second.c);
    }
}

void prof_window(double ms)
{
    if (!s_on || !s_frames) return;
    const double fr = s_frames;
    LOGI("prof: window %d: %u frames in %.2f s; GPU frame (stamped) mean %.2f max %.2f ms over %u frames; stamps unavailable %u%s", s_window,
         s_frames, ms / 1000.0, s_total.n ? s_total.sum / s_total.n : 0.0, s_total.mx, s_total.n, s_unavail,
         s_overflow ? "; QUERY POOL OVERFLOW" : "");
    LOGI("prof: window %d: per frame: passes %.1f, draws %.1f, pipeline binds %.1f, set binds %.1f, vertex-buffer binds %.1f, barriers %.1f "
         "(image %.1f, layout changes %.1f), transfers %.1f (buffer bytes %.0f); descriptor updates %.2f, allocations %.2f, queue wait idles %.2f",
         s_window, s_frame_counts.passes / fr, s_frame_counts.draws / fr, s_frame_counts.pipes / fr, s_frame_counts.sets / fr,
         s_frame_counts.vbufs / fr, s_frame_counts.barriers / fr, s_frame_counts.img_barriers / fr, s_frame_counts.layouts / fr,
         s_frame_counts.copies / fr, s_frame_counts.copy_bytes / fr, (s_desc_updates - s_du0) / fr, (s_allocs - s_al0) / fr,
         (s_waitidles - s_wi0) / fr);
    for (auto& kv : s_by_frame)
        LOGI("prof: window %d: frames [%s]: %u, GPU mean %.2f max %.2f ms", s_window, kv.first.c_str(), kv.second.n, kv.second.sum / kv.second.n,
             kv.second.mx);
    // Per command buffer (role), and per draw inside it.
    char path[512];
    snprintf(path, sizeof path, "%s/window_%03d.txt", s_dir.c_str(), s_window);
    FILE* f = fopen(path, "w");
    if (f) fprintf(f, "window %d: %u frames, %.2f s, GPU frame mean %.3f max %.3f ms\n", s_window, s_frames, ms / 1000.0,
                   s_total.n ? s_total.sum / s_total.n : 0.0, s_total.mx);
    std::vector<std::pair<double, std::string>> lines;
    for (auto& kv : s_cbs) {
        CbRec& r = kv.second;
        if (!r.cb_n) continue;
        const double per = r.cb_sum / r.cb_n;
        // by draw
        std::map<uint32_t, std::pair<double, uint32_t>> by_draw;   // draw -> (mean ms summed over items, items)
        double pass_min = 1e9, pass_max = 0;
        uint32_t npass = 0;
        for (size_t j = 0; j < r.items.size() && j < r.n.size(); j++) {
            if (!r.n[j]) continue;
            const double m = r.sum[j] / r.n[j];
            by_draw[r.items[j].draw].first += m;
            by_draw[r.items[j].draw].second++;
            if (r.items[j].type == kPass) { pass_min = std::min(pass_min, m); pass_max = std::max(pass_max, m); npass++; }
        }
        char b[512];
        snprintf(b, sizeof b, "%-60s submitted %5u frames, mean %7.3f ms when submitted, %7.3f ms a frame of the window; %u passes (each %.3f..%.3f ms)",
                 r.role.empty() ? "(unnamed: an unselected glow choice?)" : r.role.c_str(), r.cb_n, per, r.cb_sum / fr, npass,
                 npass ? pass_min : 0.0, pass_max);
        lines.push_back({ r.cb_sum / fr, b });
        if (f) {
            fprintf(f, "\n== %s\n", b);
            for (auto& d : by_draw) fprintf(f, "   draw %4u: %3u items, %8.3f ms (sum of item means)\n", d.first, d.second.second, d.second.first);
            for (size_t j = 0; j < r.items.size() && j < r.n.size(); j++)
                if (r.n[j])
                    fprintf(f, "   item %4zu draw %4u %-11s n %5u mean %7.3f max %7.3f ms  draws %u verts %u px %u  %s\n", j, r.items[j].draw,
                            kTypeName[r.items[j].type], r.n[j], r.sum[j] / r.n[j], r.mx[j], r.items[j].ndraw, r.items[j].verts,
                            r.items[j].pixels, r.items[j].desc.c_str());
        }
        r.sum.assign(r.items.size(), 0); r.mx.assign(r.items.size(), 0); r.n.assign(r.items.size(), 0); r.cb_sum = 0; r.cb_n = 0;
    }
    std::sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (auto& l : lines) LOGI("prof: window %d: %s", s_window, l.second.c_str());
    if (f) fclose(f);
    for (auto& kv : s_stat) {
        const Stat& s = kv.second;
        if (!s.n) continue;
        const double fs = (double)s.fs / s.n, prims = (double)s.clip_out / s.n;
        LOGI("prof: window %d: particle draw [%s]: %u frames: vertex invocations %.0f, primitives to clipper %.0f, out %.0f, fragment "
             "invocations %.0f (max %llu) = %.2f a pixel of 1280x720, %.1f a primitive out",
             s_window, kv.first.c_str(), s.n, (double)s.vs / s.n, (double)s.clip_in / s.n, prims, fs, (unsigned long long)s.fs_max,
             fs / 921600.0, prims > 0 ? fs / prims : 0.0);
    }
    s_stat.clear();
    s_by_frame.clear(); s_total = Group(); s_unavail = 0; s_frames = 0; s_frame_counts = Counts();
    s_du0 = s_desc_updates; s_al0 = s_allocs; s_wi0 = s_waitidles;
    s_window++;
}
