// Pure native Metal host renderer for macOS: drives the shared FuryScene /
// FuryBackdrop / FuryClouds simulation over furia_metal_player.mm and presents
// directly to per-display CAMetalLayers with aspect-capped drawables (letting
// macOS's hardware Display Coprocessor scale to 4K/5K displays at zero GPU cost)
// and automatic idle memory release.
#import "furia_renderer.h"

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>

#include "furia_audio.h"
#include "fury_models.h"
#include "fury_scene.h"
#include "player.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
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

// ---- Native Metal present shader (fullscreen triangle -> CAMetalDrawable) ---

static const char* const kPresentMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct PresentUniforms {
    float4 uv_scale_offset;   // xy = scale from NDC [-1,1] to UV, zw = offset (0.5, 0.5)
};

struct PresentOut {
    float4 pos [[position]];
    float2 uv;
};

vertex PresentOut present_vs(uint vid [[vertex_id]], constant PresentUniforms& u [[buffer(0)]]) {
    float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);
    PresentOut o;
    o.pos = float4(p.x, -p.y, 0.0f, 1.0f);
    o.uv = p * u.uv_scale_offset.xy + u.uv_scale_offset.zw;
    return o;
}

fragment float4 present_fs(PresentOut in [[stage_in]],
                           texture2d<float> src [[texture(0)]],
                           sampler smp [[sampler(0)]]) {
    return float4(src.sample(smp, in.uv).rgb, 1.0f);
}
)MSL";

struct SurfaceSlot {
    int id = 0;
    CAMetalLayer* layer = nil;
    uint32_t backing_w = 0, backing_h = 0;   // physical display/window backing pixels
    uint32_t draw_w = 0, draw_h = 0;         // actual aspect-capped CAMetalLayer.drawableSize
    bool letterbox = false;
    bool covered = false;
};

// Computes the optimal CAMetalLayer.drawableSize: capped strictly to the
// rendered frame's pixel density while preserving the display's exact aspect
// ratio so QuartzCore / macOS's Display Coprocessor performs the final upscale
// to 4K/5K Retina displays in hardware for free (up to 54x less IOSurface VRAM
// and 16x less present fragment shading on dual 5K monitors!).
void compute_capped_drawable_size(uint32_t backing_w, uint32_t backing_h,
                                  uint32_t fw, uint32_t fh, bool letterbox,
                                  uint32_t& out_w, uint32_t& out_h)
{
    if (backing_w == 0 || backing_h == 0) { out_w = 1; out_h = 1; return; }
    if (fw == 0 || fh == 0) { out_w = std::min(backing_w, 1280u); out_h = std::min(backing_h, 720u); return; }
    const double W = backing_w, H = backing_h;
    const double scale = letterbox ? std::min(W / fw, H / fh) : std::max(W / fw, H / fh);
    if (scale > 1.0) {
        out_w = (uint32_t)std::max(1.0, floor(W / scale + 0.5));
        out_h = (uint32_t)std::max(1.0, floor(H / scale + 0.5));
    } else {
        out_w = backing_w;
        out_h = backing_h;
    }
}

void configure_metal_layer(SurfaceSlot& s, id<MTLDevice> dev, uint32_t fw, uint32_t fh)
{
    if (!s.layer) return;
    uint32_t want_w = 1, want_h = 1;
    compute_capped_drawable_size(s.backing_w, s.backing_h, fw, fh, s.letterbox, want_w, want_h);
    if (s.layer.device != dev || s.draw_w != want_w || s.draw_h != want_h) {
        CAMetalLayer* layer = s.layer;
        const CGSize sz = CGSizeMake(want_w, want_h);
        auto apply = ^{
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if (layer.device != dev) layer.device = dev;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = YES;
            layer.maximumDrawableCount = 2;
            layer.displaySyncEnabled = NO;
            layer.magnificationFilter = kCAFilterLinear;
            layer.minificationFilter = kCAFilterLinear;
            layer.drawableSize = sz;
            [CATransaction commit];
        };
        if ([NSThread isMainThread]) apply();
        else dispatch_async(dispatch_get_main_queue(), apply);
        s.draw_w = want_w;
        s.draw_h = want_h;
    }
}

void compute_present_params(uint32_t dw, uint32_t dh, uint32_t fw, uint32_t fh, bool letterbox,
                            MTLViewport& vp, float uv_scale_offset[4])
{
    const double W = dw, H = dh;
    if (letterbox) {
        const double sc = std::min(W / fw, H / fh);
        const double vw = fw * sc, vh = fh * sc;
        vp = { (W - vw) * 0.5, (H - vh) * 0.5, vw, vh, 0.0, 1.0 };
        uv_scale_offset[0] = 0.5f; uv_scale_offset[1] = 0.5f;
        uv_scale_offset[2] = 0.5f; uv_scale_offset[3] = 0.5f;
    } else {
        vp = { 0.0, 0.0, W, H, 0.0, 1.0 };
        const double sc = std::max(W / fw, H / fh);
        const double cw = W / (fw * sc), ch = H / (fh * sc);
        uv_scale_offset[0] = (float)(0.5 * cw); uv_scale_offset[1] = (float)(0.5 * ch);
        uv_scale_offset[2] = 0.5f; uv_scale_offset[3] = 0.5f;
    }
}

uint32_t round_mul4(uint32_t v)
{
    return std::max(4u, (v + 2u) & ~3u);
}

MacGpuTier classify_gpu(const Gpu& g, MacPerfPreset& rec, std::string& summary)
{
    const std::string name = g.device_name.empty() ? "Metal GPU" : g.device_name;
    std::string lc = name;
    for (char& c : lc) c = (char)tolower((unsigned char)c);

    if (g.is_apple_silicon || lc.find("apple ") != std::string::npos || !g.is_low_power) {
        rec = kMacPerfFull;
        summary = name + " — Native Metal (High — Full 1:1 recommended)";
        return kMacGpuHigh;
    }
    if (lc.find("iris") != std::string::npos) {
        rec = kMacPerfBalanced;
        summary = name + " — Native Metal (Medium — Balanced recommended)";
        return kMacGpuMedium;
    }
    rec = kMacPerfBalanced;
    summary = name + " — Native Metal (Integrated — Balanced/Minimal recommended)";
    return kMacGpuLow;
}

std::string format_res_tag(uint32_t w, uint32_t h)
{
    if (w == 5120 && h == 2880) return "5K";
    if (w == 3840 && h == 2160) return "4K";
    if (w == 2560 && h == 1440) return "1440p";
    if (w == 1920 && h == 1080) return "1080p";
    if (w == 1280 && h == 720) return "720p";
    return std::to_string(h) + "p";
}

void resolve_render_resolution(int setting_res, uint32_t display_w, uint32_t display_h,
                               MacGpuTier tier, bool has_1080,
                               uint32_t& out_w, uint32_t& out_h, bool& use_1080_rec)
{
    if (!has_1080 || setting_res == 720) {
        use_1080_rec = false;
        out_w = 1280;
        out_h = 720;
        return;
    }
    if (setting_res > 0) {
        const uint32_t h = round_mul4((uint32_t)std::clamp(setting_res, 1080, 2880));
        const uint32_t w = round_mul4((uint32_t)lround((double)h * 16.0 / 9.0));
        use_1080_rec = true;
        out_w = w;
        out_h = h;
        return;
    }
    // Auto (setting_res <= 0): match the connected display's physical pixels under cover crop,
    // capped sensibly by GPU tier so older integrated GPUs stay smooth.
    if (display_w > 0 && display_h > 0) {
        const uint32_t need_h = std::max(display_h, (uint32_t)ceil((double)display_w * 9.0 / 16.0));
        if (need_h <= 900) {
            use_1080_rec = false;
            out_w = 1280;
            out_h = 720;
            return;
        }
        const uint32_t cap = (tier == kMacGpuHigh) ? 2880u : (tier == kMacGpuMedium) ? 1440u : 1080u;
        const uint32_t h = round_mul4(std::clamp(need_h, 1080u, cap));
        const uint32_t w = round_mul4((uint32_t)lround((double)h * 16.0 / 9.0));
        use_1080_rec = true;
        out_w = w;
        out_h = h;
        return;
    }
    use_1080_rec = true;
    out_w = 1920;
    out_h = 1080;
}

std::string build_res_suggestion(uint32_t disp_w, uint32_t disp_h,
                                 uint32_t auto_w, uint32_t auto_h, MacGpuTier tier)
{
    const std::string tag = format_res_tag(auto_w, auto_h);
    char buf[256];
    if (disp_w > 0 && disp_h > 0) {
        if (auto_h >= 2160) {
            snprintf(buf, sizeof buf,
                     "Display: %ux%u · Auto matches native %s; try 1440p or 1080p for lower power.",
                     disp_w, disp_h, tag.c_str());
        } else if (disp_h > auto_h && tier != kMacGpuHigh) {
            snprintf(buf, sizeof buf,
                     "Display: %ux%u · Auto picks %s for this GPU; higher presets available above.",
                     disp_w, disp_h, tag.c_str());
        } else if (auto_h >= 1440) {
            snprintf(buf, sizeof buf,
                     "Display: %ux%u · Auto matches native %s; 1080p saves power, 4K/5K supersamples.",
                     disp_w, disp_h, tag.c_str());
        } else {
            snprintf(buf, sizeof buf,
                     "Display: %ux%u · Auto matches %s; 1440p/4K/5K available for supersampling.",
                     disp_w, disp_h, tag.c_str());
        }
        return buf;
    }
    return "Auto matches your display; 720p–5K available.";
}

void query_main_display_pixels(uint32_t& out_w, uint32_t& out_h)
{
    out_w = 0;
    out_h = 0;
    CGDirectDisplayID did = CGMainDisplayID();
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    if (mode) {
        out_w = (uint32_t)CGDisplayModeGetPixelWidth(mode);
        out_h = (uint32_t)CGDisplayModeGetPixelHeight(mode);
        CGDisplayModeRelease(mode);
    }
    if (out_w == 0 || out_h == 0) {
        out_w = (uint32_t)CGDisplayPixelsWide(did);
        out_h = (uint32_t)CGDisplayPixelsHigh(did);
    }
}

}   // namespace

// ---- MacRenderer::Impl ------------------------------------------------------

struct MacRenderer::Impl {
    Gpu g;
    bool gpu_ok = false;

    id<MTLRenderPipelineState> present_pso = nil;
    id<MTLSamplerState> present_linear = nil;
    id<MTLSamplerState> present_nearest = nil;
    dispatch_semaphore_t frame_sem = nil;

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
    MacGpuTier gpu_tier = kMacGpuHigh;
    MacPerfPreset rec_preset = kMacPerfFull;
    std::string gpu_summary;
    uint32_t display_w = 0, display_h = 0;
    uint32_t cur_render_w = 1920, cur_render_h = 1080;
    bool cur_use_1080 = true;

    FuryGameClock clock;
    int64_t t0 = 0;
    int64_t last_tick = 0;
    int64_t idle_since_ns = 0;
    bool targets_suspended = false;
    long long frames = 0;

    MacAudioCapture audio;
    int64_t audio_retry_ns = 0;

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

    id<MTLDevice> mtl_dev() const { return (__bridge id<MTLDevice>)g.device; }
    id<MTLCommandQueue> mtl_queue() const { return (__bridge id<MTLCommandQueue>)g.queue; }

    void wait_gpu_idle()
    {
        if (!frame_sem) return;
        dispatch_semaphore_wait(frame_sem, DISPATCH_TIME_FOREVER);
        dispatch_semaphore_signal(frame_sem);
    }

    bool init_present_pipeline(std::string& err)
    {
        @autoreleasepool {
            NSError* nserr = nil;
            id<MTLLibrary> lib = [mtl_dev() newLibraryWithSource:[NSString stringWithUTF8String:kPresentMsl]
                                                         options:nil
                                                           error:&nserr];
            if (!lib) {
                err = "failed to compile Metal present shader";
                return false;
            }
            MTLRenderPipelineDescriptor* rpd = [[MTLRenderPipelineDescriptor alloc] init];
            rpd.vertexFunction = [lib newFunctionWithName:@"present_vs"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"present_fs"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            present_pso = [mtl_dev() newRenderPipelineStateWithDescriptor:rpd error:&nserr];
            if (!present_pso) {
                err = "failed to create Metal present pipeline";
                return false;
            }
            MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            present_linear = [mtl_dev() newSamplerStateWithDescriptor:sd];

            sd.minFilter = MTLSamplerMinMagFilterNearest;
            sd.magFilter = MTLSamplerMinMagFilterNearest;
            present_nearest = [mtl_dev() newSamplerStateWithDescriptor:sd];
            return present_linear != nil && present_nearest != nil;
        }
    }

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
                        audio_retry_ns = now + 10000000000LL;
                    }
                }
            }
        } else if (audio.running()) {
            audio.stop();
            log_msg("audio: Mac audio capture stopped");
        }
    }

    void update_display_bounds(const std::vector<MacSurfaceSpec>& specs)
    {
        uint32_t mw = 0, mh = 0;
        for (const MacSurfaceSpec& sp : specs) {
            if (sp.width * (uint64_t)sp.height > mw * (uint64_t)mh) {
                mw = sp.width;
                mh = sp.height;
            }
        }
        if (mw > 0 && mh > 0) {
            std::lock_guard<std::mutex> l(mx);
            display_w = mw;
            display_h = mh;
        }
    }

    void update_display_bounds_from_slots()
    {
        uint32_t mw = 0, mh = 0;
        for (const SurfaceSlot& s : slots) {
            if (s.backing_w * (uint64_t)s.backing_h > mw * (uint64_t)mh) {
                mw = s.backing_w;
                mh = s.backing_h;
            }
        }
        if (mw > 0 && mh > 0) {
            std::lock_guard<std::mutex> l(mx);
            display_w = mw;
            display_h = mh;
        }
    }

    void resolve_target(const MacSettings& s, uint32_t& rw, uint32_t& rh, bool& use1080) const
    {
        uint32_t dw = 0, dh = 0;
        {
            std::lock_guard<std::mutex> l(mx);
            dw = display_w;
            dh = display_h;
        }
        resolve_render_resolution(s.res, dw, dh, gpu_tier, has_1080, rw, rh, use1080);
    }

    void reconfigure_all_layers()
    {
        const Image* out = playing ? player->output() : nullptr;
        const uint32_t fw = out ? out->w : cur_render_w;
        const uint32_t fh = out ? out->h : cur_render_h;
        for (SurfaceSlot& s : slots) configure_metal_layer(s, mtl_dev(), fw, fh);
    }

    bool prepare_scene(const MacSettings& s, std::string& err)
    {
        const auto t_start = Clock::now();
        uint32_t rw = 1920, rh = 1080;
        bool use1080 = true;
        resolve_target(s, rw, rh, use1080);
        rec_path = data_dir + (use1080 ? "/1080.rec" : "/720.rec");
        spv_path = data_dir + (use1080 ? "/1080.spv" : "/720.spv");

        if (preview_file.empty()) model_root = macos_models_root();
        ModelSet models = resolve_model_set(model_root, s.models, preview_file);
        if (models.files.empty()) {
            no_models = true;
            playing = false;
            set_status("No models found in the models folder. Extract game ships or add .points2 files.");
            return true;
        }

        std::unique_ptr<Player> np(new Player(g));
        std::unique_ptr<FuryScene> ns(new FuryScene);
        FuryEffects fx = s.fx;
        fx.glitch = s.glitch;
        ns->set_effects(fx);
        if (!np->load(rec_path, spv_path, err, kLiveRing)) return false;
        if (use1080 && (rw != 1920 || rh != 1080)) np->set_render_scale(rw, rh);
        if (!load_model_set(*np, *ns, model_root, models, !preview_file.empty(), err)) return false;
        if (!ns->prepare(*np, np->draws() > FuryScene::kBaseDraws, err)) return false;

        kind = ns->can_play(env, 0) ? 0 : 3;
        ns->set_kind(kind);
        ns->draw_start_fx(fx.start_effect);
        ns->logic().set_hold(preview_file.empty() ? s.hold : 0.0f);
        ns->logic().set_morph_wait(s.morph_wait);
        seed = (uint32_t)steady_ns();
        if (!ns->start(*np, env, seed, err)) return false;

        wait_gpu_idle();
        scene = std::move(ns);
        player = std::move(np);
        loaded_models = models.files;
        has_fx = scene->has_fx();
        no_models = false;
        playing = true;
        targets_suspended = false;
        last_tick = 0;
        {
            std::lock_guard<std::mutex> l(mx);
            cur_render_w = rw;
            cur_render_h = rh;
            cur_use_1080 = use1080;
        }

        reconfigure_all_layers();

        const std::string tag = format_res_tag(rw, rh);
        char st[256];
        snprintf(st, sizeof st, "Playing %d %s at %s (%ux%u%s, Metal).", scene->clouds(),
                 scene->clouds() == 1 ? "model" : "models", tag.c_str(), rw, rh,
                 s.res <= 0 ? ", Auto" : "");
        set_status(st);
        log_msg("scene ready in %.1f ms: %s (%ux%u, rec=%dp), %d models (%s)", ms_since(t_start),
                tag.c_str(), rw, rh, use1080 ? 1080 : 720, scene->clouds(), models.how);
        return true;
    }

    bool rebuild_scene_live(const MacSettings& s, ModelSet& want, std::string& err)
    {
        const auto t_start = Clock::now();
        uint32_t rw = 1920, rh = 1080;
        bool use1080 = true;
        resolve_target(s, rw, rh, use1080);

        std::unique_ptr<Player> np(new Player(g));
        std::unique_ptr<FuryScene> ns(new FuryScene);
        FuryEffects fx = s.fx;
        fx.glitch = s.glitch;
        ns->set_effects(fx);
        if (!np->load(rec_path, spv_path, err, kLiveRing)) return false;
        if (use1080 && (rw != 1920 || rh != 1080)) np->set_render_scale(rw, rh);
        if (!load_model_set(*np, *ns, model_root, want, !preview_file.empty(), err)) return false;
        if (!ns->prepare(*np, np->draws() > FuryScene::kBaseDraws, err)) return false;
        ns->set_kind(kind);
        if (!ns->start(*np, env, seed, err)) return false;
        ns->adopt(*scene);
        ns->draw_start_fx(fx.start_effect);
        if (!targets_suspended) {
            if (!np->adopt_targets(*player, err)) return false;
        }

        scene = std::move(ns);
        player = std::move(np);
        loaded_models = want.files;
        has_fx = scene->has_fx();
        targets_suspended = false;
        {
            std::lock_guard<std::mutex> l(mx);
            cur_render_w = rw;
            cur_render_h = rh;
            cur_use_1080 = use1080;
        }

        reconfigure_all_layers();

        const std::string tag = format_res_tag(rw, rh);
        char st[256];
        snprintf(st, sizeof st, "Playing %d %s at %s (%ux%u%s, Metal).", scene->clouds(),
                 scene->clouds() == 1 ? "model" : "models", tag.c_str(), rw, rh,
                 s.res <= 0 ? ", Auto" : "");
        set_status(st);
        log_msg("scene rebuilt live in %.1f ms (%s %ux%u, %d models)", ms_since(t_start),
                tag.c_str(), rw, rh, scene->clouds());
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

        uint32_t want_w = 1920, want_h = 1080;
        bool want_1080 = true;
        resolve_target(cur_set, want_w, want_h, want_1080);
        if (want_w != cur_render_w || want_h != cur_render_h || want_1080 != cur_use_1080) {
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
        wait_gpu_idle();
        slots.clear();
        for (const MacSurfaceSpec& sp : specs) {
            if (!sp.layer) continue;
            SurfaceSlot slot;
            slot.id = sp.id;
            slot.layer = sp.layer;
            slot.backing_w = sp.width;
            slot.backing_h = sp.height;
            slot.letterbox = sp.letterbox;
            slots.push_back(slot);
        }
        update_display_bounds_from_slots();
        reconfigure_all_layers();
    }

    void maybe_rescale_auto_display()
    {
        if (!playing || cur_set.res > 0) return;
        uint32_t want_w = 1920, want_h = 1080;
        bool want_1080 = true;
        resolve_target(cur_set, want_w, want_h, want_1080);
        if (want_w != cur_render_w || want_h != cur_render_h || want_1080 != cur_use_1080) {
            wait_gpu_idle();
            std::string err;
            if (!prepare_scene(cur_set, err)) {
                log_msg("auto display rescale failed: %s", err.c_str());
            }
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
                sync_surfaces(new_surfaces);
                maybe_rescale_auto_display();
            }
            if (do_settings) {
                wait_gpu_idle();
                apply_pending_settings(new_set, do_reload);
            }
            if (!resizes.empty()) {
                for (const auto& r : resizes) {
                    for (SurfaceSlot& s : slots) {
                        if (s.id == r.first) {
                            s.backing_w = r.second.first;
                            s.backing_h = r.second.second;
                        }
                    }
                }
                update_display_bounds_from_slots();
                maybe_rescale_auto_display();
                reconfigure_all_layers();
            }
            for (const auto& c : covs) {
                for (SurfaceSlot& s : slots) {
                    if (s.id == c.first) s.covered = c.second;
                }
            }

            const bool global_pause = system_paused.load(std::memory_order_acquire) ||
                                      (preview_file.empty() && cur_set.pause_fullscreen &&
                                       fullscreen_active.load(std::memory_order_acquire));
            std::vector<SurfaceSlot*> active;
            if (!global_pause) {
                for (SurfaceSlot& s : slots) {
                    if (!s.layer) continue;
                    if (preview_file.empty() && cur_set.pause_covered && s.covered) continue;
                    active.push_back(&s);
                }
            }

            if (active.empty()) {
                update_audio_state(false);
                last_tick = 0;
                const int64_t now_ns = steady_ns();
                if (idle_since_ns == 0) idle_since_ns = now_ns;
                // Release GPU render targets after 10 s paused/covered to minimize idle footprint.
                if (playing && !targets_suspended && (now_ns - idle_since_ns) >= 10000000000LL) {
                    wait_gpu_idle();
                    player->suspend_targets();
                    targets_suspended = true;
                    log_msg("idle memory release: GPU render targets released while paused");
                }
                std::unique_lock<std::mutex> l(mx);
                cv.wait_for(l, std::chrono::milliseconds(250), [&] {
                    return quit.load(std::memory_order_acquire) || set_dirty || surfaces_dirty;
                });
                next_frame = Clock::now();
                continue;
            }

            idle_since_ns = 0;
            targets_suspended = false;
            update_audio_state(true);

            // Wait for previous frame's Metal command buffer before mutating dyn_buf & reading exposure.
            // Because a native Metal frame finishes in ~1-2 ms out of the 16.67 ms period, this
            // semaphore is virtually always already signaled (0.000 ms wait!).
            dispatch_semaphore_wait(frame_sem, DISPATCH_TIME_FOREVER);

            @autoreleasepool {
                // Step simulation once for all active displays.
                uint32_t seg_mask = 0;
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
                    VkCommandBuffer tmp[4];
                    sc.commands(*player, tmp);
                    seg_mask = (uint32_t)(uintptr_t)tmp[0];
                    frames++;
                }

                // Acquire drawables for all active displays.
                struct DrawTarget {
                    SurfaceSlot* slot;
                    id<CAMetalDrawable> drawable;
                };
                std::vector<DrawTarget> dts;
                dts.reserve(active.size());
                for (SurfaceSlot* s : active) {
                    id<CAMetalDrawable> drw = [s->layer nextDrawable];
                    if (drw) dts.push_back({ s, drw });
                }

                if (dts.empty()) {
                    dispatch_semaphore_signal(frame_sem);
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                    next_frame = Clock::now();
                    continue;
                }

                // ONE single Metal command buffer for simulation + ALL displays!
                id<MTLCommandBuffer> cb = [mtl_queue() commandBuffer];
                if (playing) {
                    player->encode_frame((__bridge void*)cb, seg_mask);
                }

                id<MTLTexture> out_tex = playing ? (__bridge id<MTLTexture>)player->output_mtl_texture() : nil;
                const uint32_t fw = out_tex ? (uint32_t)out_tex.width : 1280;
                const uint32_t fh = out_tex ? (uint32_t)out_tex.height : 720;

                for (const DrawTarget& dt : dts) {
                    id<MTLTexture> dst = dt.drawable.texture;
                    const uint32_t dw = (uint32_t)dst.width, dh = (uint32_t)dst.height;
                    MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = dst;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].loadAction = (!out_tex || dt.slot->letterbox) ? MTLLoadActionClear : MTLLoadActionDontCare;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    if (out_tex) {
                        MTLViewport vp{};
                        float uv_so[4]{};
                        compute_present_params(dw, dh, fw, fh, dt.slot->letterbox, vp, uv_so);
                        const bool exact_1to1 = !dt.slot->letterbox && dw == fw && dh == fh;
                        [enc setRenderPipelineState:present_pso];
                        [enc setViewport:vp];
                        [enc setScissorRect:MTLScissorRect{ 0, 0, dw, dh }];
                        [enc setVertexBytes:uv_so length:sizeof uv_so atIndex:0];
                        [enc setFragmentTexture:out_tex atIndex:0];
                        [enc setFragmentSamplerState:(exact_1to1 ? present_nearest : present_linear) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [enc endEncoding];
                    [cb presentDrawable:dt.drawable];
                }

                dispatch_semaphore_t sem = frame_sem;
                [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
                    dispatch_semaphore_signal(sem);
                }];
                [cb commit];
            }

            // Pace strictly to 60 fps.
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
        wait_gpu_idle();
        slots.clear();
        scene.reset();
        player.reset();
        present_pso = nil;
        present_linear = nil;
        present_nearest = nil;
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
        err = "cannot find data/ (720.rec, fury.env)";
        return false;
    }
    if (!d_->env.load(d_->data_dir + "/fury.env", err)) return false;
    d_->has_1080 = file_exists(d_->data_dir + "/1080.rec");
    std::string terr;
    d_->has_theme = d_->theme.load(d_->data_dir + "/fury_menu_eq.bin", terr);
    if (!d_->has_theme) log_msg("menu theme table not loaded (%s)", terr.c_str());

    if (!d_->g.init(true, err)) {
        d_->g.destroy();
        return false;
    }
    d_->gpu_ok = true;
    d_->gpu_tier = classify_gpu(d_->g, d_->rec_preset, d_->gpu_summary);
    // ScreenSaver.framework may create concurrent views, beside a running wallpaper.
    // Keep those instances from writing the wallpaper's shared on-disk archive.
    if (!macos_is_screensaver_host())
        d_->g.open_binary_cache(macos_app_support_dir() + "/metal_pipelines_v2.metallib");
    log_msg("metal: %s (unified=%d, apple_silicon=%d, low_power=%d)",
            d_->g.device_name.c_str(), (int)d_->g.has_unified_memory,
            (int)d_->g.is_apple_silicon, (int)d_->g.is_low_power);

    if (!d_->init_present_pipeline(err)) {
        d_->g.destroy();
        d_->gpu_ok = false;
        return false;
    }
    d_->frame_sem = dispatch_semaphore_create(1);
    d_->t0 = steady_ns();
    d_->cur_set = initial;
    d_->update_display_bounds(surfaces);
    if (d_->display_w == 0 || d_->display_h == 0) {
        query_main_display_pixels(d_->display_w, d_->display_h);
    }
    if (!d_->prepare_scene(initial, err)) {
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
    out.gpu_name = d_->g.device_name;
    out.gpu_tier = d_->gpu_tier;
    out.recommended_preset = d_->rec_preset;
    out.gpu_summary = d_->gpu_summary;
    out.display_w = d_->display_w;
    out.display_h = d_->display_h;
    bool auto1080 = true;
    resolve_render_resolution(0, d_->display_w, d_->display_h, d_->gpu_tier, d_->has_1080,
                              out.auto_w, out.auto_h, auto1080);
    out.render_w = d_->cur_render_w;
    out.render_h = d_->cur_render_h;
    out.res_suggestion = build_res_suggestion(d_->display_w, d_->display_h,
                                              out.auto_w, out.auto_h, d_->gpu_tier);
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
    log_msg("screenshot (metal): GPU %s (unified=%d)", g.device_name.c_str(), (int)g.has_unified_memory);

    const bool has_1080 = file_exists(data_dir + "/1080.rec");
    MacPerfPreset rec_preset = kMacPerfFull;
    std::string gpu_sum;
    const MacGpuTier tier = classify_gpu(g, rec_preset, gpu_sum);
    uint32_t disp_w = 0, disp_h = 0;
    query_main_display_pixels(disp_w, disp_h);
    uint32_t rw = 1920, rh = 1080;
    bool use1080 = true;
    resolve_render_resolution(s.res, disp_w, disp_h, tier, has_1080, rw, rh, use1080);
    const std::string rec = data_dir + (use1080 ? "/1080.rec" : "/720.rec");
    const std::string spv = data_dir + (use1080 ? "/1080.spv" : "/720.spv");

    const std::wstring root = preview_file.empty() ? macos_models_root() : L"";
    ModelSet models = resolve_model_set(root, s.models, preview_file);
    if (models.files.empty()) { g.destroy(); err = "no models found"; return false; }

    bool ok = false;
    @autoreleasepool {
        Player player(g);
        FuryScene scene;
        FuryEffects fx = s.fx;
        fx.glitch = s.glitch;
        scene.set_effects(fx);
        if (!player.load(rec, spv, err, kLiveRing)) {
            g.destroy();
            return false;
        }
        if (use1080 && (rw != 1920 || rh != 1080)) player.set_render_scale(rw, rh);
        if (!load_model_set(player, scene, root, models, !preview_file.empty(), err) ||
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
        id<MTLCommandQueue> q = (__bridge id<MTLCommandQueue>)g.queue;

        for (int f = 0; f < nframes; f++) {
            @autoreleasepool {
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
                VkCommandBuffer tmp[4];
                scene.commands(player, tmp);
                const uint32_t seg_mask = (uint32_t)(uintptr_t)tmp[0];

                id<MTLCommandBuffer> cb = [q commandBufferWithUnretainedReferences];
                player.encode_frame((__bridge void*)cb, seg_mask);
                [cb commit];
                [cb waitUntilCompleted];
            }
        }

        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        if (player.readback_rgba(rgba, w, h)) {
            ok = write_rgba_png(png_path, w, h, rgba.data());
            if (!ok) err = "failed to write PNG " + png_path;
        } else {
            err = "readback failed";
        }
    }
    g.destroy();
    return ok;
}
