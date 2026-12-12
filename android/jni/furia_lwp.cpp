// FURIA-LWP on Android (libfurialwp.so): the glue between the WallpaperService
// (java/furia/lwp/FuriaWallpaperService.java) and the core in src/, which is the
// same code the Windows exes compile.
//
// One renderer per process (Renderer: the Vulkan instance and device, the player,
// the scene, the logic's clock), shared by every Engine: the picker's preview,
// the wallpaper itself, one per display. Each Engine with a surface has a render
// thread of its own (started on surfaceCreated, joined on surfaceDestroyed) and
// its own VkSurfaceKHR and swapchain; the frames are serialised: only the active
// Engine draws (the one made visible last; when it hides or loses its surface,
// another visible one with a surface takes over), under g_gpu. Why serialised:
// the Vulkan entry points are process globals (vk.h) and the scene is one
// animation; two players would double the ~200 MB, and a second display shows
// the same backdrop. A hidden Engine's thread sleeps on its condition variable:
// no frame, no timer.
//
// The frame: the player's output (720p: 1280x720) drawn over the swapchain image
// by one triangle (present.vert / .frag), scaled to cover it (16:9 kept, the
// overflow cropped, centred, linear filter) and pre-rotated to the surface's
// currentTransform, so the compositor need not rotate it. FIFO, one frame each
// 1/60 s by our own clock (the backdrop is a 60 fps simulation; FIFO at a 120 Hz
// display's rate would draw twice as often), and ANativeWindow_setFrameRate(60)
// where the platform has it (API 30+), so the display may drop to 60 Hz.
//
// Data: the APK's assets/data/ (data/ of the repository); the files the loaders
// read by path are copied once into the app's files dir (files/data/, again only
// when the APK's install time changes; 1080p's record when first chosen). Models:
// a root with the same layout as models/ on Windows, chosen by the Java side
// (ModelFolder.java: the mirror of the folder the user picked, the old external
// files dir's models/, or the APK's examples) and given at nativeInit and by
// nativeModelsChanged; the set of the settings (default Fury), else Fury, else
// every model under the root. None at all: a black surface, looked for again when
// the wallpaper is shown again or the settings or the models change.
//
// Settings: <files dir>/settings.ini (furia_settings.h: the Windows build's keys),
// written by the settings screen, which then calls nativeSettingsChanged: read and
// applied before the next frame drawn (apply_settings: in place, or a new player
// and scene for the shape keys and the model set, or the record prepared anew for
// the resolution), as wallpaper_main.cpp play() applies the Windows settings
// window's Apply. Battery saver (nativePowerSave, the service's receiver) with
// [android] pause_battery_saver: no frame drawn, the last one kept on screen.
//
// Memory (0.5): a hidden Engine's swapchain is released after kSwapReleaseAfter
// hidden (render_thread; prof.txt swap_release=0 keeps it) and made anew when shown;
// the whole renderer (player, scene, device, every Engine's surface and swapchain) is
// released on nativeReleaseRenderer (FuriaWallpaperService: deep idle, or the screen
// off for [android] free_after_minutes) while no Engine is visible, and built again
// by the next frame as at the start. Each return to visible logs the time from the
// visibility callback to the first frame presented, and what was made anew.
//
// Log: logcat tag FURIA-LWP.

#include <cstddef>
#include <cstdint>

#include "fury_models.h"
#include "fury_scene.h"
#include "player.h"
#include "present_frag.h"
#include "present_vert.h"
#include "furia_audio.h"
#include "furia_prof.h"
#include "furia_settings.h"

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <jni.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "FURIA-LWP", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "FURIA-LWP", __VA_ARGS__)

using Clock = std::chrono::steady_clock;

static double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// The build's steps (fury_time_mark, src/player.h): each logged with the time since
// the step before (g_time_last, set where a build starts); a note (no step) as it is,
// its own time left out. Render thread only, under g_gpu.
static Clock::time_point g_time_last;
static void time_mark(const char* what, bool step)
{
    const auto t0 = Clock::now();
    if (!step) { LOGI("build:            %s", what); g_time_last += Clock::now() - t0; return; }
    LOGI("build: %7.1f ms  %s", ms_since(g_time_last), what);
    g_time_last = Clock::now();
}

static int64_t cpu_ns(clockid_t id)
{
    timespec ts{};
    clock_gettime(id, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// ---- process state (nativeInit) ------------------------------------------------

static std::string g_files, g_models, g_stamp;   // files dir, the model root (ModelFolder.java), the APK's install time
// Bumped by nativeModelsChanged: the files under the root changed (a sync of the
// picked folder), so a set of the same paths is loaded again.
static std::atomic<unsigned> g_models_gen{ 0 };
static bool g_stamp_ok = false;                   // files/data was current at the first data_files (data_1080)

// The settings screen wrote settings.ini: read and applied before the next frame.
static std::atomic<bool> g_settings_dirty{ false };
// Battery saver: the system's state (nativePowerSave), the setting ([android]
// pause_battery_saver), the switch saver=1 (files/prof.txt: a test without the
// system setting). While it holds, no frame: the last one stays on screen.
static std::atomic<bool> g_power_save{ false }, g_pause_saver{ false }, g_saver_forced{ false };
static bool saver_holds() { return (g_power_save || g_saver_forced) && g_pause_saver; }
// Bumped by a settings change: an Engine held by the battery saver draws one frame
// more (the change shown).
static std::atomic<unsigned> g_redraw{ 0 };
static std::string settings_path() { return g_files + "/settings.ini"; }
// A hidden Engine's swapchain released after this long hidden (switch swap_release,
// read with the device; on by default).
static constexpr auto kSwapReleaseAfter = std::chrono::seconds(30);
static std::atomic<bool> g_swap_release{ true };
// Under g_gpu: the renderer was released (nativeReleaseRenderer); the next one built
// logs its time (from g_rebuild_t0, the frame that started it).
static bool g_renderer_released = false;
static std::chrono::steady_clock::time_point g_rebuild_t0;
static AAssetManager* g_assets = nullptr;
static jobject g_assets_ref = nullptr;            // keeps the AssetManager alive

// The glue's own Vulkan objects alive (made minus destroyed), logged when an
// Engine stops and when the renderer goes: all 0 after the last Engine.
static std::atomic<int> g_live_surfaces{ 0 }, g_live_chains{ 0 }, g_live_threads{ 0 }, g_live_renderers{ 0 };

static void log_live(const char* when)
{
    LOGI("live objects %s: renderers %d, surfaces %d, swapchains %d, render threads %d", when, g_live_renderers.load(),
         g_live_surfaces.load(), g_live_chains.load(), g_live_threads.load());
}

static std::string prop(const char* name)
{
    char v[PROP_VALUE_MAX] = {};
    __system_property_get(name, v);
    return v;
}

// ---- data: assets -> files/data -------------------------------------------------

// assets/data/<name> as files/data/<name>: copied when missing, of another size, or
// when the APK's install time (g_stamp) is not the one the copy was made from.
static bool data_file(const char* name, bool stamp_ok, std::string& path, size_t& copied, std::string& err)
{
    path = g_files + "/data/" + name;
    AAsset* a = AAssetManager_open(g_assets, (std::string("data/") + name).c_str(), AASSET_MODE_STREAMING);
    if (!a) { err = std::string("no asset data/") + name; return false; }
    const off64_t len = AAsset_getLength64(a);
    struct stat st;
    if (stamp_ok && stat(path.c_str(), &st) == 0 && st.st_size == len) { AAsset_close(a); return true; }
    const std::string tmp = path + ".part";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) { AAsset_close(a); err = "cannot write " + tmp; return false; }
    char buf[1 << 16];
    int n;
    off64_t total = 0;
    bool ok = true;
    while ((n = AAsset_read(a, buf, sizeof buf)) > 0) {
        if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) { ok = false; break; }
        total += n;
    }
    AAsset_close(a);
    ok = fclose(f) == 0 && ok && n == 0 && total == len;
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) { remove(tmp.c_str()); err = "cannot copy data/" + std::string(name); return false; }
    copied += (size_t)total;
    return true;
}

struct DataPaths { std::string rec, spv, env, eq, rec1080, spv1080; };

static bool data_files(DataPaths& d, std::string& err)
{
    const auto t0 = Clock::now();
    mkdir((g_files + "/data").c_str(), 0700);
    const std::string stamp_path = g_files + "/data/stamp";
    bool stamp_ok = false;
    if (FILE* f = fopen(stamp_path.c_str(), "rb")) {
        char b[64] = {};
        stamp_ok = fgets(b, sizeof b, f) && g_stamp == b;
        fclose(f);
    }
    size_t copied = 0;
    if (!stamp_ok) {   // 1080p's copies are made when it is chosen (data_1080): an old one goes now
        remove((g_files + "/data/1080.rec").c_str());
        remove((g_files + "/data/1080.spv").c_str());
    }
    g_stamp_ok = stamp_ok;
    if (!data_file("720.rec", stamp_ok, d.rec, copied, err) || !data_file("720.spv", stamp_ok, d.spv, copied, err) ||
        !data_file("fury.env", stamp_ok, d.env, copied, err) || !data_file("fury_menu_eq.bin", stamp_ok, d.eq, copied, err))
        return false;
    if (!stamp_ok)
        if (FILE* f = fopen(stamp_path.c_str(), "wb")) { fputs(g_stamp.c_str(), f); fclose(f); }
    LOGI("data: %s in %.1f ms (%.1f MB copied from the APK)", copied ? "copied to files/data" : "files/data current",
         ms_since(t0), copied / 1048576.0);
    return true;
}

// 1080p's record and programs (12 MB), copied when the resolution is first chosen.
static bool data_1080(DataPaths& d, std::string& err)
{
    if (!d.rec1080.empty()) return true;
    const auto t0 = Clock::now();
    size_t copied = 0;
    std::string rec, spv;
    if (!data_file("1080.rec", g_stamp_ok, rec, copied, err) || !data_file("1080.spv", g_stamp_ok, spv, copied, err)) return false;
    d.rec1080 = rec; d.spv1080 = spv;
    LOGI("data: 1080p %s in %.1f ms (%.1f MB copied from the APK)", copied ? "copied to files/data" : "current", ms_since(t0), copied / 1048576.0);
    return true;
}

// ---- the renderer (one per process, under g_gpu) --------------------------------

struct Renderer {
    Gpu g;
    bool gpu = false, gpu_failed = false;
    FuryEnv env;
    DataPaths data;
    std::unique_ptr<Player> player;
    std::unique_ptr<FuryScene> scene;
    bool playing = false;
    VkFence fence = VK_NULL_HANDLE;   // the last submitted frame, whichever Engine drew it
    FuryGameClock clock;
    int64_t last_tick = 0;            // ns, steady clock, at the last frame (0: none yet)
    long long frames = 0;
    PFN_vkCmdPushConstants push = nullptr;   // not among vk.h's (the Windows player has no use for it)
    ProfConfig cfg;                          // files/prof.txt (furia_prof.h): read with the device
    // The settings as applied, and what play() keeps on Windows for its rebuild:
    AndroidSettings set;
    std::string rec, spv;                    // the record playing (720p or 1080p)
    uint32_t render_w = 1280, render_h = 720;
    bool use_1080 = false, has_1080 = true;
    int kind = 0;
    uint32_t seed = 0;
    std::vector<std::wstring> model_files;   // the set loaded
    unsigned models_gen = 0;                 // g_models_gen when it was loaded
    FuryMenuTheme theme;                     // data/fury_menu_eq.bin ([music] source=menu)
    bool has_theme = false;
    int64_t t0 = 0;                          // ns, steady clock: the theme's time 0 (the renderer's start), kept across rebuilds
    uint64_t gen = 0;                        // bumped when the player changes: every Engine's present pass made anew
    size_t cache_bytes = 0;                  // the pipeline cache's size as read or last written (cache_open, cache_save)
};
static std::mutex g_gpu;
static Renderer* g_r = nullptr;

// ---- the pipeline cache on disk ----------------------------------------------------
// <files>/pipeline_cache.bin: CacheHead, then vkGetPipelineCacheData's bytes. Read
// after the device is made (cache_open): used only when our header and the
// driver's own (VkPipelineCacheHeaderVersionOne) both name this GPU (vendor,
// device, pipelineCacheUUID; ours also the driver version) and ours this APK's
// install time; else ignored (logged) and written anew. Written (cache_save) when
// its size differs from what was read or last written: by a render thread going
// hidden (the data fetched under g_gpu, the file written after it), and before the
// device goes (nativeReleaseRenderer, renderer_destroy: nothing visible then);
// pipeline_cache.bin.part first, then renamed over. Switch pipeline_cache=0: none.

struct CacheHead {
    char magic[8];             // "FURIAPC1"
    uint32_t vendor, device, driver;
    uint8_t uuid[VK_UUID_SIZE];
    char stamp[64];            // g_stamp, NUL-padded
    uint64_t bytes;            // the driver's data that follows
};
static PFN_vkCreatePipelineCache s_create_cache = nullptr;
static PFN_vkGetPipelineCacheData s_cache_data = nullptr;
static PFN_vkDestroyPipelineCache s_destroy_cache = nullptr;
static std::mutex g_cache_file;   // one writer at a time

static std::string cache_path() { return g_files + "/pipeline_cache.bin"; }

static CacheHead cache_head(const Gpu& g, uint64_t bytes)
{
    CacheHead h{};
    memcpy(h.magic, "FURIAPC1", 8);
    h.vendor = g.props.vendorID; h.device = g.props.deviceID; h.driver = g.props.driverVersion;
    memcpy(h.uuid, g.props.pipelineCacheUUID, VK_UUID_SIZE);
    strncpy(h.stamp, g_stamp.c_str(), sizeof h.stamp - 1);
    h.bytes = bytes;
    return h;
}

// After Gpu::init (r.g), before the player: the cache made, from the file when valid.
static void cache_open(Renderer& r)
{
    Gpu& g = r.g;
    r.cache_bytes = 0;
    if (!r.cfg.pipeline_cache) { LOGI("pipeline cache: off (switch pipeline_cache=0)"); return; }
    s_create_cache = (PFN_vkCreatePipelineCache)vkGetDeviceProcAddr(g.device, "vkCreatePipelineCache");
    s_cache_data = (PFN_vkGetPipelineCacheData)vkGetDeviceProcAddr(g.device, "vkGetPipelineCacheData");
    s_destroy_cache = (PFN_vkDestroyPipelineCache)vkGetDeviceProcAddr(g.device, "vkDestroyPipelineCache");
    if (!s_create_cache || !s_cache_data || !s_destroy_cache) { LOGE("pipeline cache: no entry points: none"); return; }
    const auto t0 = Clock::now();
    std::vector<uint8_t> file;
    std::string why;
    if (FILE* f = fopen(cache_path().c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        const long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0) { file.resize((size_t)n); if (fread(file.data(), 1, file.size(), f) != file.size()) file.clear(); }
        fclose(f);
        if (file.empty()) why = "unreadable";
    } else why = "no file";
    const uint8_t* blob = nullptr;
    size_t blob_n = 0;
    if (why.empty()) {
        const CacheHead want = cache_head(g, 0);
        CacheHead h{};
        if (file.size() < sizeof h) why = "shorter than its header";
        else {
            memcpy(&h, file.data(), sizeof h);
            blob = file.data() + sizeof h;
            blob_n = file.size() - sizeof h;
            if (memcmp(h.magic, want.magic, 8)) why = "not ours";
            else if (h.vendor != want.vendor || h.device != want.device || memcmp(h.uuid, want.uuid, VK_UUID_SIZE)) why = "another GPU";
            else if (h.driver != want.driver) why = "another driver version";
            else if (memcmp(h.stamp, want.stamp, sizeof h.stamp)) why = "another APK";
            else if (h.bytes != blob_n) why = "truncated";
            else {
                // The driver's header: VkPipelineCacheHeaderVersionOne.
                uint32_t vh[4];
                if (blob_n < 16 + VK_UUID_SIZE) why = "no driver header";
                else {
                    memcpy(vh, blob, 16);
                    if (vh[0] < 16 + VK_UUID_SIZE || vh[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE) why = "driver header of another version";
                    else if (vh[2] != want.vendor || vh[3] != want.device || memcmp(blob + 16, want.uuid, VK_UUID_SIZE)) why = "driver header for another GPU";
                }
            }
        }
    }
    VkPipelineCacheCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    if (why.empty()) { ci.initialDataSize = blob_n; ci.pInitialData = blob; }
    VkResult res = s_create_cache(g.device, &ci, nullptr, &g.pipeline_cache);
    if (res != VK_SUCCESS && why.empty()) {   // the driver refused the data: an empty one
        why = "refused by the driver (" + std::to_string((int)res) + ")";
        ci.initialDataSize = 0; ci.pInitialData = nullptr;
        res = s_create_cache(g.device, &ci, nullptr, &g.pipeline_cache);
    }
    if (res != VK_SUCCESS) { g.pipeline_cache = VK_NULL_HANDLE; LOGE("pipeline cache: none (vkCreatePipelineCache %d)", (int)res); return; }
    if (why.empty()) {
        r.cache_bytes = blob_n;
        LOGI("pipeline cache: %zu bytes read from %s in %.1f ms", blob_n, cache_path().c_str(), ms_since(t0));
    } else {
        LOGI("pipeline cache: %s ignored (%s): empty, written anew", cache_path().c_str(), why.c_str());
    }
}

// The cache's data when it changed since read or last written (g_gpu held); empty
// when not.
static std::vector<uint8_t> cache_fetch(Renderer& r)
{
    std::vector<uint8_t> out;
    Gpu& g = r.g;
    if (!g.pipeline_cache || !s_cache_data) return out;
    size_t n = 0;
    if (s_cache_data(g.device, g.pipeline_cache, &n, nullptr) != VK_SUCCESS || n == 0 || n == r.cache_bytes) return out;
    const CacheHead h = cache_head(g, n);
    out.resize(sizeof h + n);
    memcpy(out.data(), &h, sizeof h);
    if (s_cache_data(g.device, g.pipeline_cache, &n, out.data() + sizeof h) != VK_SUCCESS) { out.clear(); return out; }
    out.resize(sizeof h + n);
    memcpy(out.data() + offsetof(CacheHead, bytes), &n, sizeof(uint64_t));
    r.cache_bytes = n;
    return out;
}

// `data` (cache_fetch's) to the file: .part, then renamed over.
static void cache_write(const std::vector<uint8_t>& data, const char* when)
{
    if (data.empty()) return;
    std::lock_guard<std::mutex> l(g_cache_file);
    const auto t0 = Clock::now();
    const std::string path = cache_path(), part = path + ".part";
    FILE* f = fopen(part.c_str(), "wb");
    bool ok = f && fwrite(data.data(), 1, data.size(), f) == data.size();
    if (f) {
        ok = fflush(f) == 0 && ok;
        ok = fsync(fileno(f)) == 0 && ok;
        ok = fclose(f) == 0 && ok;
    }
    if (ok) ok = rename(part.c_str(), path.c_str()) == 0;
    if (ok) LOGI("pipeline cache: %zu bytes written (%s) in %.1f ms", data.size() - sizeof(CacheHead), when, ms_since(t0));
    else { LOGE("pipeline cache: writing %s failed (%s)", path.c_str(), when); unlink(part.c_str()); }
}

// Before Gpu::destroy (g_gpu held, nothing visible): written if changed, then gone.
static void cache_close(Renderer& r, const char* when)
{
    if (!r.g.pipeline_cache) return;
    cache_write(cache_fetch(r), when);
    s_destroy_cache(r.g.device, r.g.pipeline_cache, nullptr);
    r.g.pipeline_cache = VK_NULL_HANDLE;
}

// ---- the pipelines made ahead (0.7) ------------------------------------------------
// The last build's pipeline keys (Player::keys): kept in the process (g_keys, across a
// renderer release) and in <files>/pipeline_keys.bin (across a service restart):
// "FURIAPK1", the record's and the SPIR-V's sizes, the count, the keys. The next build
// gives them to Player::premake after load: the pipelines made on up to 8 threads at
// once, which the build then finds made (same key, same create info); those it does not
// ask for are destroyed after it. Keys of another record: dropped. Switch premake=0:
// none. Written only when they changed (a new record, settings or APK).
struct KeysHead { char magic[8]; uint64_t rec_bytes, spv_bytes; uint32_t n, key_bytes; };
static std::vector<Player::PipeKey> g_keys;
static uint64_t g_keys_rec = 0, g_keys_spv = 0;
static bool g_keys_read = false;

static std::string keys_path() { return g_files + "/pipeline_keys.bin"; }

static uint64_t file_bytes(const std::string& path)
{
    struct stat st{};
    return stat(path.c_str(), &st) == 0 ? (uint64_t)st.st_size : 0;
}

// The keys for this record: the process's, else the file's (read once a process).
static std::vector<Player::PipeKey> keys_for(const std::string& rec, const std::string& spv, const char*& from)
{
    const uint64_t rb = file_bytes(rec), sb = file_bytes(spv);
    if (!g_keys_read) {
        g_keys_read = true;
        if (FILE* f = fopen(keys_path().c_str(), "rb")) {
            KeysHead h{};
            if (fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "FURIAPK1", 8) && h.key_bytes == sizeof(Player::PipeKey) &&
                h.n <= 4096) {
                std::vector<Player::PipeKey> k(h.n);
                if (fread(k.data(), sizeof(Player::PipeKey), h.n, f) == h.n) { g_keys = k; g_keys_rec = h.rec_bytes; g_keys_spv = h.spv_bytes; }
            }
            fclose(f);
        }
        from = "files/pipeline_keys.bin";
    } else from = "the last build";
    if (g_keys_rec != rb || g_keys_spv != sb) return {};
    return g_keys;
}

// After a build: its keys kept, and written when they changed.
static void keys_keep(const Player& p, const std::string& rec, const std::string& spv)
{
    const std::vector<Player::PipeKey>& k = p.keys();
    const uint64_t rb = file_bytes(rec), sb = file_bytes(spv);
    const bool same = rb == g_keys_rec && sb == g_keys_spv && k.size() == g_keys.size() &&
                      (k.empty() || !memcmp(k.data(), g_keys.data(), k.size() * sizeof k[0]));
    if (same) return;
    g_keys = k; g_keys_rec = rb; g_keys_spv = sb;
    KeysHead h{};
    memcpy(h.magic, "FURIAPK1", 8);
    h.rec_bytes = rb; h.spv_bytes = sb; h.n = (uint32_t)k.size(); h.key_bytes = sizeof(Player::PipeKey);
    const std::string path = keys_path(), part = path + ".part";
    FILE* f = fopen(part.c_str(), "wb");
    bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 && (k.empty() || fwrite(k.data(), sizeof k[0], k.size(), f) == k.size());
    if (f) ok = fclose(f) == 0 && ok;
    if (ok) ok = rename(part.c_str(), path.c_str()) == 0;
    if (ok) LOGI("pipelines: %zu keys written to files/pipeline_keys.bin", k.size());
    else { LOGE("pipelines: writing %s failed", path.c_str()); unlink(part.c_str()); }
}

// After Player::load: the last build's pipelines made ahead, on several threads.
static void premake(Renderer& r, Player& p)
{
    if (!r.cfg.premake) { LOGI("pipelines: none made ahead (switch premake=0)"); return; }
    const char* from = "";
    const std::vector<Player::PipeKey> keys = keys_for(r.rec, r.spv, from);
    if (keys.empty()) { LOGI("pipelines: no keys for this record (%s): made one by one by the build", from); return; }
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned threads = std::min(8u, hw ? hw : 1u);
    if (p.premake(keys, threads))
        LOGI("pipelines: %zu keys (%s): being made on %u threads while the models load (joined at the player's prepare)", keys.size(), from, threads);
    else LOGI("pipelines: %zu keys (%s): none of this record's", keys.size(), from);
}

static void log_device(Gpu& g)
{
    LOGI("device: %s %s (%s, soc %s %s), Android %s (API %s)", prop("ro.product.manufacturer").c_str(), prop("ro.product.model").c_str(),
         prop("ro.product.device").c_str(), prop("ro.soc.manufacturer").c_str(), prop("ro.soc.model").c_str(),
         prop("ro.build.version.release").c_str(), prop("ro.build.version.sdk").c_str());
    const uint32_t v = g.props.apiVersion;
    std::string driver;
    // VkPhysicalDeviceDriverProperties (Vulkan 1.2), through the loader's own entry point.
    if (void* m = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL)) {
        auto gipa = (PFN_vkGetInstanceProcAddr)dlsym(m, "vkGetInstanceProcAddr");
        auto p2 = gipa ? (PFN_vkGetPhysicalDeviceProperties2)gipa(g.instance, "vkGetPhysicalDeviceProperties2") : nullptr;
        if (p2) {
            VkPhysicalDeviceDriverProperties dp{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
            VkPhysicalDeviceProperties2 pp{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
            pp.pNext = &dp;
            p2(g.phys, &pp);
            driver = std::string(dp.driverName) + " " + dp.driverInfo + ", conformance " + std::to_string(dp.conformanceVersion.major) +
                     "." + std::to_string(dp.conformanceVersion.minor) + "." + std::to_string(dp.conformanceVersion.subminor);
        }
        dlclose(m);
    }
    LOGI("vulkan: %s, API %u.%u.%u, driver version 0x%08x (%s), depth %d%s, sample shading %d, alpha to one %d", g.props.deviceName,
         VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v), g.props.driverVersion, driver.c_str(),
         (int)g.depth_format, g.depth_only_format ? " (+D32 alone)" : "", (int)g.sample_shading, (int)g.alpha_to_one);
}

// ---- the model set (wallpaper_main.cpp model_set, load_set) ----------------------

struct ModelSet {
    std::vector<std::wstring> files;
    std::vector<std::string> names;
    const char* how = "";
};

// The files the selection gives under the model root; none: the default's (Fury);
// none either: every model under the root (Android only: the root may be the APK's
// examples or a folder of the user's without Fury; SettingsActivity shows the same).
// (Windows' last fallback, the extracted folder's 19 ships, has no Android twin.)
// Under g_gpu (g_models).
static ModelSet model_set(const std::vector<std::wstring>& sel)
{
    ModelSet m;
    const std::wstring root = fury_wide(g_models);
    m.files = fury_models_resolve(root, sel, &m.names);
    m.how = "as chosen";
    if (m.files.empty()) {
        m.names.clear();
        m.files = fury_models_resolve(root, fury_models_default(), &m.names);
        m.how = "the chosen give none: the default, Fury";
    }
    if (m.files.empty()) {
        const std::vector<FuryModelNode> nodes = fury_models_scan(root);
        std::vector<std::wstring> all;
        for (int i : fury_models_top(nodes)) all.push_back(nodes[i].rel);
        m.names.clear();
        m.files = fury_models_resolve(root, all, &m.names);
        m.how = "neither the chosen nor Fury here: every model of the root";
    }
    return m;
}

// The set into a scene; when none of it loads, the default's. `m` ends as the set loaded.
static bool load_set(Player& player, FuryScene& scene, ModelSet& m, std::string& err)
{
    std::vector<ModelSet> tries{ m };
    ModelSet d = model_set(fury_models_default());
    d.how = "none of the chosen loads: the default";
    if (d.files != m.files) tries.push_back(d);
    for (const ModelSet& t : tries) {
        if (t.files.empty()) continue;
        std::string skipped;
        const bool ok = scene.load_models(player, t.files, t.names, skipped, err);
        if (!skipped.empty()) LOGI("models left out: %s", skipped.c_str());
        if (ok) { m = t; return true; }
    }
    if (err.empty()) err = "no models";
    return false;
}

static void log_set(const char* what, const ModelSet& m, const FuryScene& scene)
{
    std::string list;
    for (int i = 0; i < scene.clouds(); i++) list += (i ? ", " : "") + std::string(scene.cloud_name(i));
    LOGI("%s: %d of %zu loaded (%s) from %s: %s", what, scene.clouds(), m.files.size(), m.how, g_models.c_str(), list.c_str());
}

// ---- the settings ----------------------------------------------------------------------

// settings.ini as the renderer plays it: the music source's default as wWinMain
// resolves it (the menu theme when its table is there, else none).
static AndroidSettings read_settings(const Renderer& r)
{
    AndroidSettings s;
    const bool there = android_settings_load(settings_path(), s);
    if (s.music < 0 || (s.music == kAndroidMusicMenu && !r.has_theme)) s.music = r.has_theme ? kAndroidMusicMenu : kAndroidMusicNone;
    if (s.music == kAndroidMusicPc && r.set.music != kAndroidMusicPc) audio_reset();   // chosen anew: the normaliser from silence
    g_pause_saver = s.pause_battery_saver;
    // free_after_minutes: acted on by the Java side (FuriaWallpaperService: a
    // non-wakeup alarm at screen off, or deep idle first), which then calls
    // nativeReleaseRenderer.
    LOGI("settings: received (%s): %s", there ? "files/settings.ini" : "no file: the defaults", s.line().c_str());
    return s;
}

// The effects drawn: the settings', then the switches' fx=k=0 (files/prof.txt).
static FuryEffects effects_of(const Renderer& r, const AndroidSettings& s)
{
    FuryEffects fx = s.fx;
    fx.glitch = s.glitch;
    for (const std::string& k : r.cfg.fx_off)
        if (!fx.set(k, false)) LOGE("switches: no effect key %s", k.c_str());
    return fx;
}

static void resolve_android_resolution(int setting_res, int win_w, int win_h, bool has_1080,
                                       uint32_t& out_w, uint32_t& out_h, bool& use_1080)
{
    auto round4 = [](uint32_t x) { return (x + 3u) & ~3u; };
    if (!has_1080 || setting_res == 720) {
        use_1080 = false; out_w = 1280; out_h = 720; return;
    }
    if (setting_res > 0) {
        uint32_t h = (uint32_t)setting_res;
        if (h < 1080u) h = 1080u;
        if (h > 2160u) h = 2160u;
        h = round4(h);
        out_h = h;
        out_w = round4((h * 16u + 4u) / 9u);
        use_1080 = true;
        return;
    }
    // Auto: match screen short edge up to 1440p (capped for mobile battery/thermals).
    const uint32_t short_edge = (win_w > 0 && win_h > 0) ? (uint32_t)std::min(win_w, win_h) : 1080u;
    if (short_edge <= 900u) {
        use_1080 = false; out_w = 1280; out_h = 720;
    } else if (short_edge <= 1200u) {
        use_1080 = true; out_w = 1920; out_h = 1080;
    } else {
        use_1080 = true; out_w = 2560; out_h = 1440;
    }
}

// The renderer as far as it can go: data, Vulkan, then the record and the models.
// False while it cannot play (no models, or an error: logged once per try).
static bool renderer_ready(Renderer& r, int win_w, int win_h)
{
    if (r.playing) return true;
    std::string err;
    if (!r.gpu) {
        if (r.gpu_failed) return false;
        if (!data_files(r.data, err) || !r.env.load(r.data.env, err)) { LOGE("data: %s", err.c_str()); r.gpu_failed = true; return false; }
        std::string terr;
        r.has_theme = r.theme.load(r.data.eq, terr);
        if (!r.has_theme) LOGE("music: no menu theme table (%s): music none", terr.c_str());
        r.t0 = cpu_ns(CLOCK_MONOTONIC);
        r.cfg = prof_config(g_files);   // before the device: the statistics feature
        if (!r.cfg.text.empty()) LOGI("switches (files/prof.txt): %s", r.cfg.text.c_str());
        g_saver_forced = r.cfg.saver;
        g_swap_release = r.cfg.swap_release;
        if (!r.cfg.swap_release) LOGI("memory: a hidden Engine keeps its swapchain (switch swap_release=0)");
        fury_prof_pipeline_stats = r.cfg.prof && (r.cfg.stats || r.cfg.p_depthclamp);
        const auto t0 = Clock::now();
        if (!r.g.init(true, err)) { LOGE("vulkan: %s", err.c_str()); r.g.destroy(); r.gpu_failed = true; return false; }
        log_device(r.g);
        cache_open(r);   // before any pipeline (the player's, the present pass's)
        extern bool g_prof_particles_scissor;
        g_prof_particles_scissor = r.cfg.particles_scissor;
        if (r.cfg.prof) prof_install(r.g, g_files, r.cfg);   // before the record's command buffers are recorded
        VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(r.g.device, &fi, nullptr, &r.fence);
        r.push = (PFN_vkCmdPushConstants)vkGetDeviceProcAddr(r.g.device, "vkCmdPushConstants");
        r.gpu = true;
        LOGI("vulkan: instance and device in %.1f ms", ms_since(t0));
    }
    g_settings_dirty = false;   // read now: a change from here on is applied after
    r.set = read_settings(r);
    // The record: the resolution's (wallpaper_main.cpp find_record: 720p if 1080p's is missing).
    uint32_t rw = 1280, rh = 720;
    bool want_1080 = false;
    resolve_android_resolution(r.set.res, win_w, win_h, r.has_1080, rw, rh, want_1080);
    r.rec = r.data.rec;
    r.spv = r.cfg.spv.empty() ? r.data.spv : g_files + "/" + r.cfg.spv;
    if (want_1080) {
        if (data_1080(r.data, err)) { r.rec = r.data.rec1080; r.spv = r.data.spv1080; }
        else { LOGE("data: %s: 720p plays", err.c_str()); err.clear(); r.has_1080 = false; want_1080 = false; rw = 1280; rh = 720; }
    } else if (!r.cfg.spv.empty()) LOGI("record: SPIR-V from %s (switch spv)", r.spv.c_str());
    r.render_w = rw;
    r.render_h = rh;
    r.use_1080 = want_1080;
    ModelSet models = model_set(r.set.models);
    if (models.files.empty()) {
        LOGI("models: none in %s: the surface stays black until models come", g_models.c_str());
        return false;
    }
    const auto t0 = Clock::now();
    fury_time_mark = time_mark;
    g_time_last = t0;
    std::unique_ptr<Player> player(new Player(r.g));
    std::unique_ptr<FuryScene> scene(new FuryScene);
    const FuryEffects fx = effects_of(r, r.set);
    scene->set_effects(fx);
    scene->merge_strips(r.cfg.merge);
    player->drop_dead_depth(r.cfg.depth_drop);
    player->twin_clear(r.cfg.twin_clear);
    player->dont_care_loads(r.cfg.dont_care);
    bool ok = player->load(r.rec, r.spv, err, kLiveRing);
    if (ok && want_1080 && (rw != 1920 || rh != 1080)) player->set_render_scale(rw, rh);
    if (ok) LOGI("record: %s, %u draws, read in %.1f ms", r.rec.c_str(), player->draws(), ms_since(t0));
    if (ok) premake(r, *player);
    ok = ok && load_set(*player, *scene, models, err);
    ok = ok && scene->prepare(*player, player->draws() > FuryScene::kBaseDraws, err);
    if (ok) {
        if (player->premade()) LOGI("pipelines: %u made ahead; of them %u not asked for by the build: destroyed", player->premade(), player->premade_unused());
        keys_keep(*player, r.rec, r.spv);
        log_set("models", models, *scene);
        LOGI("record: %s", player->depth_note().c_str());
        LOGI("record: %s", player->overwrite_note().c_str());
        LOGI("record: strip runs %s: %s", r.cfg.merge ? "merged" : "not merged (merge=0)", player->merge_note().empty() ? "(none)" : player->merge_note().c_str());
        // The game's roll where the record has every mode; a pinned kind (switches) where it can.
        r.kind = r.cfg.kind && scene->can_play(r.env, r.cfg.kind) ? r.cfg.kind : scene->can_play(r.env, 0) ? 0 : 3;
        scene->set_kind(r.kind);
        // As play(): the start effect as [effects] start_effect says; the hold and
        // the morph wait before start (they count from the first frame).
        scene->draw_start_fx(fx.start_effect);
        scene->logic().set_hold(r.set.hold);
        scene->logic().set_morph_wait(r.set.morph_wait);
        r.seed = r.cfg.has_seed ? r.cfg.seed : (uint32_t)cpu_ns(CLOCK_MONOTONIC);
        ok = scene->start(*player, r.env, r.seed, err);
    }
    if (!ok) { LOGE("record: cannot play: %s", err.c_str()); return false; }
    const Image* out = player->output();
    LOGI("record: prepared and started in %.1f ms: %dp, output %ux%u format %d, glitch records %d, start effect %d", ms_since(t0),
         scene->height(), out->w, out->h, (int)out->fmt, (int)scene->has_fx(), (int)scene->has_start_fx());
    r.player = std::move(player);
    r.scene = std::move(scene);
    r.model_files = models.files;
    r.models_gen = g_models_gen;
    r.playing = true;
    r.gen++;
    if (prof_on()) {
        VkCommandBuffer all[6 + 32];
        const uint32_t n = r.player->frame_commands(all, ~0u);
        prof_roles(all, n, r.scene->instanced(), r.scene->effects().glow);
    }
    r.last_tick = 0;
    return true;
}

// The player and scene go (no frame in flight after this); renderer_ready makes them
// again from the settings.
static void renderer_unprepare(Renderer& r)
{
    vkDeviceWaitIdle(r.g.device);
    r.scene.reset();
    r.player.reset();
    r.playing = false;
    r.gen++;
}

// wallpaper_main.cpp play()'s rebuild: the record prepared again with `fx` and the
// set `want` beside the playing one, which hands over its logic and exposure
// (FuryScene::adopt) and its targets' contents (Player::adopt_targets); then the
// old ones go. The fence waited: no frame in flight.
static bool rebuild(Renderer& r, const FuryEffects& fx, ModelSet& want, std::string& why)
{
    fury_time_mark = time_mark;
    g_time_last = Clock::now();
    std::unique_ptr<Player> np(new Player(r.g));
    std::unique_ptr<FuryScene> ns(new FuryScene);
    ns->set_effects(fx);
    ns->merge_strips(r.cfg.merge);
    np->drop_dead_depth(r.cfg.depth_drop);
    np->twin_clear(r.cfg.twin_clear);
    np->dont_care_loads(r.cfg.dont_care);
    if (!np->load(r.rec, r.spv, why, kLiveRing)) return false;
    if (r.use_1080 && (r.render_w != 1920 || r.render_h != 1080)) np->set_render_scale(r.render_w, r.render_h);
    premake(r, *np);
    if (!load_set(*np, *ns, want, why) || !ns->prepare(*np, np->draws() > FuryScene::kBaseDraws, why))
        return false;
    keys_keep(*np, r.rec, r.spv);
    ns->set_kind(r.kind);
    if (!ns->start(*np, r.env, r.seed, why)) return false;
    ns->adopt(*r.scene);
    ns->draw_start_fx(fx.start_effect);
    if (!np->adopt_targets(*r.player, why)) return false;
    r.scene = std::move(ns);
    r.player = std::move(np);
    r.model_files = want.files;
    r.models_gen = g_models_gen;
    r.gen++;
    if (prof_on()) {
        VkCommandBuffer all[6 + 32];
        const uint32_t n = r.player->frame_commands(all, ~0u);
        prof_roles(all, n, r.scene->instanced(), r.scene->effects().glow);
    }
    return true;
}

// settings.ini changed, between frames (the fence waited), as play() takes the
// settings window's Apply (take_request): the effects in place
// (FuryScene::update_effects), a shape key or a new model set by rebuild, the
// hold and the morph wait in place; another resolution: the record prepared anew
// (play() ends and the caller plays the other record), in this same frame.
static void apply_settings(Renderer& r, int win_w, int win_h)
{
    const auto t0 = Clock::now();
    const AndroidSettings s = read_settings(r);
    uint32_t rw = 1280, rh = 720;
    bool want_1080 = false;
    resolve_android_resolution(s.res, win_w, win_h, r.has_1080, rw, rh, want_1080);
    if (rw != r.render_w || rh != r.render_h || want_1080 != r.use_1080) {
        renderer_unprepare(r);
        LOGI("settings: resolution %ux%u: the record prepared anew", rw, rh);
        return;
    }
    ModelSet want = model_set(s.models);
    const FuryEffects fx = effects_of(r, s);
    // An empty want (no model at all under the root): the set playing is kept
    // (Windows would end play() and wait for models). The same paths with files
    // changed under them (g_models_gen): loaded again.
    const bool new_models = !want.files.empty() && (want.files != r.model_files || r.models_gen != g_models_gen);
    const bool shape = FuryScene::shape_differs(fx, r.scene->effects()) || new_models;
    const bool new_colours = fx.colours != r.scene->effects().colours;
    std::string why;
    if (!shape) r.scene->update_effects(fx);
    else if (!rebuild(r, fx, want, why)) {
        renderer_unprepare(r);
        LOGE("settings: applied by a new scene: FAILED (%s), preparing anew (%.1f ms)", why.c_str(), ms_since(t0));
        return;
    }
    r.scene->draw_start_fx(fx.start_effect);
    if (r.scene->logic().hold() != s.hold) r.scene->logic().set_hold(s.hold);
    if (r.scene->logic().morph_wait() != s.morph_wait) r.scene->logic().set_morph_wait(s.morph_wait);
    r.set = s;
    LOGI("settings: applied %s (%.1f ms)", shape ? "by a new player and scene" : "in place", ms_since(t0));
    if (new_models) log_set("models applied", want, *r.scene);
    if (new_colours) {
        const float* pc = r.scene->logic().particle_colour();
        const float* rc = r.scene->logic().ramp_colour();
        LOGI("settings: colours applied: %s (particle %.9g %.9g %.9g, ramp %.9g %.9g %.9g)", fx.colours.spec().c_str(), pc[0], pc[1], pc[2],
             rc[0], rc[1], rc[2]);
    }
}

static void renderer_destroy()
{
    std::lock_guard<std::mutex> gl(g_gpu);
    if (!g_r) return;
    Renderer& r = *g_r;
    if (r.gpu) {
        vkDeviceWaitIdle(r.g.device);
        r.scene.reset();
        r.player.reset();
        vkDestroyFence(r.g.device, r.fence, nullptr);
        cache_close(r, "the renderer destroyed");
        prof_uninstall(r.g);
        r.g.destroy();
    }
    LOGI("renderer: destroyed after %lld frames", r.frames);
    delete g_r;
    g_r = nullptr;
    g_live_renderers--;
    log_live("after the renderer");
}

// ---- an Engine's surface and swapchain (its render thread, under g_gpu) ----------

struct Present {
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> done;   // per image: the frame's commands, then its present
    VkSemaphore acquired = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> cmds;   // per image, recorded once: the present pass (or black)
    const Image* drawn = nullptr;        // the output the commands sample (null: black)
    uint64_t gen = 0;                    // Renderer::gen they were made for
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    float map[8]{};                      // present_map
};

struct Engine {
    int id = 0;
    bool preview = false;
    // Under g_reg:
    bool visible = false, quit = false, hold = false, resized = false;
    int width = 0, height = 0;           // surfaceChanged's
    std::condition_variable cv;
    // The surface's thread (JNI side starts and joins it):
    std::thread th;
    ANativeWindow* win = nullptr;
    bool running = false;                // th started and not joined (g_reg)
    // The render thread's own:
    Present p;
    long long drawn = 0;
    long long surf_drawn = 0;            // frames drawn to this surface
    unsigned redraw_seen = 0;            // g_redraw at the last frame drawn
    // A return to visible: CLOCK_MONOTONIC ns of the visibility callback (0: none
    // pending), logged with the first frame presented after it.
    std::atomic<int64_t> shown_ns{ 0 };
    // Under g_gpu: made anew since the last frame presented: the swapchain (released
    // while hidden), the whole renderer (released).
    bool chain_released = false, renderer_released = false;
    // The rate log's window: the fence wait (the previous frame's GPU work still
    // running), the acquire, frames that missed their 1/60 s slot.
    double fence_ms = 0, fence_max = 0, acq_ms = 0, acq_max = 0;
    int late = 0;
    long long n_static = 0, n_morph = 0, n_dynamic = 0, n_fx = 0, n_start = 0;   // frames in the window, by the logic's state
};
static std::mutex g_reg;
static std::vector<Engine*> g_engines;
static Engine* g_active = nullptr;
static int g_next_id = 1;

static void destroy_chain(Gpu& g, Present& p)
{
    if (!p.chain && !p.pool) return;
    vkDeviceWaitIdle(g.device);
    if (p.pool) vkDestroyCommandPool(g.device, p.pool, nullptr);
    for (VkImageView v : p.views) vkDestroyImageView(g.device, v, nullptr);
    for (VkSemaphore s : p.done) vkDestroySemaphore(g.device, s, nullptr);
    if (p.acquired) vkDestroySemaphore(g.device, p.acquired, nullptr);
    if (p.pipe) vkDestroyPipeline(g.device, p.pipe, nullptr);
    if (p.layout) vkDestroyPipelineLayout(g.device, p.layout, nullptr);
    if (p.dpool) vkDestroyDescriptorPool(g.device, p.dpool, nullptr);
    if (p.dsl) vkDestroyDescriptorSetLayout(g.device, p.dsl, nullptr);
    if (p.sampler) vkDestroySampler(g.device, p.sampler, nullptr);
    if (p.chain) { vkDestroySwapchainKHR(g.device, p.chain, nullptr); g_live_chains--; }
    const VkSurfaceKHR keep = p.surface;
    p = Present();
    p.surface = keep;
}

// NDC of the swapchain image (the panel's orientation: p.extent) -> the frame's
// uv: the cover crop in the surface's logical (displayed) orientation, then the
// pre-rotation. With preTransform
// ROTATE_90 the image holds the displayed picture turned 90 degrees clockwise: a
// displayed point (lx, ly) (0..1, y down) is at image (1 - ly, lx).
static void present_map(Present& p, uint32_t fw, uint32_t fh)
{
    const bool turned = p.transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || p.transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
    const double W = turned ? p.extent.height : p.extent.width, H = turned ? p.extent.width : p.extent.height;
    const double s = std::max(W / fw, H / fh);                // cover: the frame scaled to fill
    const double cw = W / (fw * s), ch = H / (fh * s);         // the part of the frame shown (fractions)
    auto uv = [&](double px, double py, double out[2]) {
        const double nx = (px + 1) / 2, ny = (py + 1) / 2;
        double lx = nx, ly = ny;
        switch (p.transform) {
        case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR: lx = ny; ly = 1 - nx; break;
        case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR: lx = 1 - nx; ly = 1 - ny; break;
        case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR: lx = 1 - ny; ly = nx; break;
        default: break;
        }
        out[0] = 0.5 + (lx - 0.5) * cw;
        out[1] = 0.5 + (ly - 0.5) * ch;
    };
    double o[2], x[2], y[2];
    uv(0, 0, o); uv(1, 0, x); uv(0, 1, y);
    const float m[8] = { (float)(x[0] - o[0]), (float)(x[1] - o[1]), (float)(y[0] - o[0]), (float)(y[1] - o[1]), (float)o[0], (float)o[1], 0, 0 };
    memcpy(p.map, m, sizeof m);
}

static VkShaderModule shader(Gpu& g, const uint32_t* code, size_t bytes)
{
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = bytes; ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(g.device, &ci, nullptr, &m);
    return m;
}

// The present pass's pipeline and the set sampling `out`.
static bool make_pass(Gpu& g, Present& p, const Image& out)
{
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    if (vkCreateSampler(g.device, &si, nullptr, &p.sampler) != VK_SUCCESS) return false;
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0; b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dci.bindingCount = 1; dci.pBindings = &b;
    if (vkCreateDescriptorSetLayout(g.device, &dci, nullptr, &p.dsl) != VK_SUCCESS) return false;
    VkPushConstantRange pr{ VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    lci.setLayoutCount = 1; lci.pSetLayouts = &p.dsl; lci.pushConstantRangeCount = 1; lci.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(g.device, &lci, nullptr, &p.layout) != VK_SUCCESS) return false;
    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pci.maxSets = 1; pci.poolSizeCount = 1; pci.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(g.device, &pci, nullptr, &p.dpool) != VK_SUCCESS) return false;
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = p.dpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &p.dsl;
    if (vkAllocateDescriptorSets(g.device, &ai, &p.set) != VK_SUCCESS) return false;
    VkDescriptorImageInfo ii{ p.sampler, out.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };   // the player leaves its targets in SHADER_READ_ONLY_OPTIMAL
    VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w.dstSet = p.set; w.dstBinding = 0; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g.device, 1, &w, 0, nullptr);

    VkShaderModule vs = shader(g, kPresentVert, sizeof kPresentVert), fs = shader(g, kPresentFrag, sizeof kPresentFrag);
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &p.format;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gi.pNext = &ri;
    gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp;
    gi.pRasterizationState = &rs; gi.pMultisampleState = &ms; gi.pColorBlendState = &cb; gi.pDynamicState = &ds;
    gi.layout = p.layout;
    const VkResult r = vs && fs ? vkCreateGraphicsPipelines(g.device, g.pipeline_cache, 1, &gi, nullptr, &p.pipe) : VK_ERROR_UNKNOWN;
    if (vs) vkDestroyShaderModule(g.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(g.device, fs, nullptr);
    return r == VK_SUCCESS;
}

static void (*s_set_frame_rate)(ANativeWindow*, float, int8_t) = nullptr;   // ANativeWindow_setFrameRate, API 30+

// The swapchain at the surface's current size and transform, and its commands:
// the present pass sampling `out`, or (null) a black clear.
static bool make_chain(Renderer& r, Engine& e, const Image* out)
{
    Gpu& g = r.g;
    Present& p = e.p;
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, p.surface, &caps) != VK_SUCCESS) return false;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, p.surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, p.surface, &n, fmts.data());
    if (fmts.empty()) return false;
    VkSurfaceFormatKHR f = fmts[0];
    for (const VkSurfaceFormatKHR& c : fmts)   // UNORM, as on Windows: the frame's bytes shown as stored
        if (c.format == VK_FORMAT_R8G8B8A8_UNORM || c.format == VK_FORMAT_B8G8R8A8_UNORM) { f = c; break; }
    p.format = f.format;
    p.extent = caps.currentExtent;
    if (p.extent.width == 0xFFFFFFFFu) p.extent = { (uint32_t)ANativeWindow_getWidth(e.win), (uint32_t)ANativeWindow_getHeight(e.win) };
    if (!p.extent.width || !p.extent.height) return false;
    p.transform = (caps.supportedTransforms & caps.currentTransform) ? caps.currentTransform : VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    // Android reports currentExtent in the displayed orientation; a pre-rotated
    // swapchain is made in the panel's own (seen on the Fold6's main display:
    // 1856x2160 with ROTATE_270, a 2160x1856 panel).
    if (p.transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR || p.transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR)
        std::swap(p.extent.width, p.extent.height);
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        alpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                                                                                   : (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    ci.surface = p.surface;
    ci.minImageCount = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = f.format; ci.imageColorSpace = f.colorSpace; ci.imageExtent = p.extent;
    ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.preTransform = p.transform;
    ci.compositeAlpha = alpha;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;   // always there; paced by our clock (the render loop)
    ci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(g.device, &ci, nullptr, &p.chain) != VK_SUCCESS) { p.chain = VK_NULL_HANDLE; return false; }
    g_live_chains++;
    vkGetSwapchainImagesKHR(g.device, p.chain, &n, nullptr);
    p.images.resize(n);
    vkGetSwapchainImagesKHR(g.device, p.chain, &n, p.images.data());
    VkSemaphoreCreateInfo semi{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    vkCreateSemaphore(g.device, &semi, nullptr, &p.acquired);
    p.views.resize(n);
    p.done.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = p.images[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = p.format;
        vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCreateImageView(g.device, &vi, nullptr, &p.views[i]);
        vkCreateSemaphore(g.device, &semi, nullptr, &p.done[i]);
    }
    if (out && !make_pass(g, p, *out)) { LOGE("surface: engine %d: the present pass cannot be made", e.id); return false; }
    if (out) present_map(p, out->w, out->h);
    p.drawn = out;
    p.gen = r.gen;

    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pci.queueFamilyIndex = g.family;
    vkCreateCommandPool(g.device, &pci, nullptr, &p.pool);
    p.cmds.resize(n);
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cai.commandPool = p.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = n;
    vkAllocateCommandBuffers(g.device, &cai, p.cmds.data());
    for (uint32_t i = 0; i < n; i++) {
        VkCommandBuffer c = p.cmds[i];
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(c, &bi);
        VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        b.image = p.images[i];
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        if (out) {
            VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };   // the frame's last draw, then the pass sampling it
            mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        VkRenderingAttachmentInfo ca{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        ca.imageView = p.views[i]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = out ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;   // the triangle covers every pixel
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = VkClearColorValue{ { 0.0f, 0.0f, 0.0f, 1.0f } };
        VkRenderingInfo ri{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea = { { 0, 0 }, p.extent };
        ri.layerCount = 1; ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        vkCmdBeginRendering(c, &ri);
        if (out) {
            VkViewport v{ 0, 0, (float)p.extent.width, (float)p.extent.height, 0, 1 };
            VkRect2D sc{ { 0, 0 }, p.extent };
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
            vkCmdSetViewport(c, 0, 1, &v);
            vkCmdSetScissor(c, 0, 1, &sc);
            vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, 1, &p.set, 0, nullptr);
            r.push(c, p.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, p.map);
            vkCmdDraw(c, 3, 1, 0, 0);
        }
        vkCmdEndRendering(c);
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; b.dstAccessMask = 0;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b);
        vkEndCommandBuffer(c);
        prof_role(c, "present pass (ours)");
    }
    int8_t hint = -1;
    if (s_set_frame_rate) { s_set_frame_rate(e.win, 60.0f, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */); hint = 0; }
    LOGI("surface: engine %d%s: window %dx%d, caps extent %ux%u, current transform 0x%x, pre-transform 0x%x, swapchain %ux%u, %u images "
         "(min %u), format %d, colour space %d, present mode FIFO, composite alpha 0x%x, %s; frame rate hint 60: %s",
         e.id, e.preview ? " (preview)" : "", ANativeWindow_getWidth(e.win), ANativeWindow_getHeight(e.win), caps.currentExtent.width,
         caps.currentExtent.height, (unsigned)caps.currentTransform, (unsigned)p.transform, p.extent.width, p.extent.height, n,
         caps.minImageCount, (int)p.format, (int)f.colorSpace, (unsigned)alpha,
         out ? "present pass (cover, linear)" : "black (nothing to play)", hint == 0 ? "set" : "not available (API < 30)");
    if (out)
        LOGI("surface: engine %d: frame %ux%u to uv map a=(%.6f %.6f %.6f %.6f) b=(%.6f %.6f)", e.id, out->w, out->h, p.map[0], p.map[1],
             p.map[2], p.map[3], p.map[4], p.map[5]);
    return true;
}

// ---- one frame ---------------------------------------------------------------------

enum FrameResult { kDrawn, kHold, kRetry };

static FrameResult frame(Engine& e, bool resized)
{
    if (!g_r) {
        g_r = new Renderer;
        g_live_renderers++;
        if (g_renderer_released) g_rebuild_t0 = Clock::now();
    }
    Renderer& r = *g_r;
    const int win_w = e.win ? ANativeWindow_getWidth(e.win) : e.width;
    const int win_h = e.win ? ANativeWindow_getHeight(e.win) : e.height;
    bool playing = renderer_ready(r, win_w, win_h);
    if (playing && g_renderer_released) {
        g_renderer_released = false;
        LOGI("memory: renderer rebuilt in %.1f ms", ms_since(g_rebuild_t0));
    }
    if (!r.gpu) return kHold;
    Gpu& g = r.g;
    if (playing && g_settings_dirty.exchange(false)) {   // the settings screen wrote settings.ini
        vkWaitForFences(g.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
        apply_settings(r, win_w, win_h);
        playing = renderer_ready(r, win_w, win_h);
    }
    Present& p = e.p;
    if (!p.surface) {
        VkAndroidSurfaceCreateInfoKHR sci{ VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
        sci.window = e.win;
        VkBool32 ok = VK_FALSE;
        if (vkCreateAndroidSurfaceKHR(g.instance, &sci, nullptr, &p.surface) != VK_SUCCESS) { LOGE("surface: engine %d: vkCreateAndroidSurfaceKHR failed", e.id); return kHold; }
        g_live_surfaces++;
        vkGetPhysicalDeviceSurfaceSupportKHR(g.phys, g.family, p.surface, &ok);
        if (!ok) { LOGE("surface: engine %d: the queue cannot present to it", e.id); return kHold; }
    }
    const Image* out = playing ? r.player->output() : nullptr;
    if (!p.chain || resized || p.drawn != out || p.gen != r.gen) {
        destroy_chain(g, p);
        if (!make_chain(r, e, out)) { destroy_chain(g, p); LOGE("surface: engine %d: no swapchain", e.id); return kRetry; }
    }
    auto t0 = Clock::now();
    vkWaitForFences(g.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
    double w = ms_since(t0);
    e.fence_ms += w; e.fence_max = std::max(e.fence_max, w);
    uint32_t img = 0;
    t0 = Clock::now();
    VkResult res = vkAcquireNextImageKHR(g.device, p.chain, UINT64_MAX, p.acquired, VK_NULL_HANDLE, &img);
    w = ms_since(t0);
    e.acq_ms += w; e.acq_max = std::max(e.acq_max, w);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) { LOGI("surface: engine %d: acquire out of date: swapchain made anew", e.id); destroy_chain(g, p); return kRetry; }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) { LOGE("surface: engine %d: acquire error %d", e.id, (int)res); destroy_chain(g, p); return kRetry; }
    VkCommandBuffer all[1 + 6 + 32 + 1];   // the profiler's reset, Player::max_commands() (at most 32 segments), the present pass
    const VkCommandBuffer prof_cb = prof_frame_begin();
    uint32_t ncmds = 0;
    if (prof_cb) all[ncmds++] = prof_cb;
    VkCommandBuffer* cmds = all + ncmds;
    const uint32_t head = ncmds;
    ncmds = 0;
    if (playing) {
        // As furia-lwp.exe's frame (wallpaper_main.cpp play()): the game's timer
        // once a frame, the sound system's bands (the menu theme at the time since
        // the start, through the normaliser with this frame's dt; or none: every
        // band at Music Pulse Base), then the widget's update with its frame dt.
        FuryScene& s = *r.scene;
        const int64_t now = cpu_ns(CLOCK_MONOTONIC);
        s.logic().set_fps(60);
        if (r.last_tick) r.clock.tick(now - r.last_tick, 1e9);
        else r.clock.tick_dt(1.0f / 60.0f);
        r.last_tick = now;
        float bands[16];
        if (s.effects().music && r.set.music == kAndroidMusicMenu && r.has_theme) {
            r.theme.bands((double)(now - r.t0) / 1e9, r.clock.frame_dt(), bands);
            s.logic().set_bands(bands);
        } else if (s.effects().music && r.set.music == kAndroidMusicPc) {
            // The phone's output (furia_audio.h), as play()'s LoopbackBands::bands:
            // silence through the normaliser while nothing is captured.
            audio_bands(now, r.clock.frame_dt(), r.set.pc_response, bands);
            s.logic().set_bands(bands);
        } else s.logic().set_bands(nullptr);
        s.show_fx(r.set.glitch && r.cfg.glitch);
        s.frame(r.clock.t(), r.clock.frame_dt());
        if (!r.cfg.present_only) ncmds = s.commands(*r.player, cmds);
        const FuryBackdrop& L = s.logic();
        (L.kind() == FuryBackdrop::kMorph ? e.n_morph : L.kind() == FuryBackdrop::kDynamic ? e.n_dynamic : e.n_static)++;
        if (s.fx_on()) e.n_fx++;
        if (s.start_fx_on()) e.n_start++;
    }
    cmds[ncmds++] = p.cmds[img];
    vkResetFences(g.device, 1, &r.fence);
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1; si.pWaitSemaphores = &p.acquired; si.pWaitDstStageMask = &wait;
    si.commandBufferCount = head + ncmds; si.pCommandBuffers = all;
    si.signalSemaphoreCount = 1; si.pSignalSemaphores = &p.done[img];
    // split_submit (switch, an experiment): the frame's own command buffers in a
    // batch of their own, without the image's wait; only the present pass (the last)
    // waits for the swapchain image.
    VkSubmitInfo two[2] = { si, si };
    const bool split = r.cfg.split_submit && head + ncmds > 1;
    if (split) {
        two[0].waitSemaphoreCount = 0; two[0].pWaitSemaphores = nullptr; two[0].pWaitDstStageMask = nullptr;
        two[0].commandBufferCount = head + ncmds - 1;
        two[0].signalSemaphoreCount = 0; two[0].pSignalSemaphores = nullptr;
        two[1].commandBufferCount = 1; two[1].pCommandBuffers = all + head + ncmds - 1;
    }
    if (vkQueueSubmit(g.queue, split ? 2 : 1, split ? two : &si, r.fence) != VK_SUCCESS) { LOGE("submit failed"); return kHold; }
    VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &p.done[img];
    pi.swapchainCount = 1; pi.pSwapchains = &p.chain; pi.pImageIndices = &img;
    res = vkQueuePresentKHR(g.queue, &pi);
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        LOGI("surface: engine %d: present %s: swapchain made anew", e.id, res == VK_SUBOPTIMAL_KHR ? "suboptimal" : "out of date");
        destroy_chain(g, p);
    } else if (res != VK_SUCCESS) LOGE("surface: engine %d: present error %d", e.id, (int)res);
    if (!playing) return kHold;   // black shown; nothing more until shown again
    r.frames++;
    if (playing && prof_on()) {
        const FuryBackdrop& L = r.scene->logic();
        prof_frame_submitted(cmds, ncmds, L.kind() == FuryBackdrop::kMorph ? 1 : L.kind() == FuryBackdrop::kDynamic ? 2 : 0, L.mode(), L.path(),
                             r.scene->fx_on(), r.scene->start_fx_on());
    }
    e.drawn++;
    if (e.drawn == 1) LOGI("frame: engine %d: first frame presented", e.id);
    if (const int64_t sn = e.shown_ns.exchange(0)) {
        const char* what = e.renderer_released ? "renderer released while hidden, rebuilt"
                         : e.chain_released ? "swapchain released while hidden, made anew"
                         : e.surf_drawn == 0 ? "a new surface" : "swapchain kept";
        LOGI("frame: engine %d: shown again: first frame presented %.1f ms after the visibility callback (%s)", e.id,
             (cpu_ns(CLOCK_MONOTONIC) - sn) / 1e6, what);
    }
    e.chain_released = e.renderer_released = false;
    return kDrawn;
}

// ---- the render thread ------------------------------------------------------------------

static void stop_surface(Engine& e)
{
    std::lock_guard<std::mutex> gl(g_gpu);
    if (g_r && g_r->gpu) {
        destroy_chain(g_r->g, e.p);
        if (e.p.surface) { vkDestroySurfaceKHR(g_r->g.instance, e.p.surface, nullptr); g_live_surfaces--; }
    }
    e.p = Present();
}

static void render_thread(Engine* ep)
{
    Engine& e = *ep;
    LOGI("thread: engine %d: render thread started (tid %d)", e.id, (int)gettid());
    const auto period = std::chrono::nanoseconds(1000000000 / 60);
    auto next = Clock::now();
    // The rate log: every 5 s of drawing.
    auto win0 = Clock::now();
    long long frames0 = e.drawn;
    int64_t tcpu0 = cpu_ns(CLOCK_THREAD_CPUTIME_ID), pcpu0 = cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
    bool waited = false;
    auto paused_at = Clock::now();
    // Battery saver (g_reg held): held once this surface has drawn ~2 s and shows
    // a frame that has every settings change in it (a resize still draws).
    // A surface new to the saver draws kSaverWarmup frames (~2 s) first, so the
    // picture kept is a formed one, not the dark opening.
    constexpr long long kSaverWarmup = 120;
    auto saver = [&] { return saver_holds() && e.surf_drawn >= kSaverWarmup && !e.resized && e.redraw_seen == g_redraw.load(); };
    for (;;) {
        bool resized = false;
        {
            std::unique_lock<std::mutex> l(g_reg);
            auto go = [&] { return e.quit || (e.visible && g_active == &e && !e.hold && !saver()); };
            if (!go()) {
                waited = true;
                paused_at = Clock::now();
                LOGI("thread: engine %d: waiting (%s) after %lld frames", e.id,
                     !e.visible ? "not visible" : e.hold ? "nothing to play" : g_active != &e ? "another engine draws"
                                                                                           : "battery saver: the last frame kept",
                     e.drawn);
                // Hidden: the pipeline cache saved if it grew (furia_lwp.cpp cache_*):
                // its data fetched under g_gpu, the file written after (g_reg let go
                // first: nothing takes g_gpu while holding g_reg).
                if (!e.visible && !e.quit) {
                    l.unlock();
                    std::vector<uint8_t> data;
                    {
                        std::lock_guard<std::mutex> gl(g_gpu);
                        if (g_r && g_r->gpu) data = cache_fetch(*g_r);
                    }
                    cache_write(data, "an engine hidden");
                    l.lock();
                }
                // Hidden: the swapchain released after kSwapReleaseAfter (its images
                // are the memory; the surface stays), made anew by the frame shown.
                if (!e.visible && !e.quit && g_swap_release && !e.cv.wait_for(l, kSwapReleaseAfter, go)) {
                    l.unlock();
                    bool released = false;
                    {
                        std::lock_guard<std::mutex> gl(g_gpu);
                        if (g_r && g_r->gpu && e.p.chain) {
                            destroy_chain(g_r->g, e.p);
                            e.chain_released = released = true;
                        }
                    }
                    if (released) LOGI("memory: engine %d: swapchain released after %.0f s hidden", e.id, ms_since(paused_at) / 1000.0);
                    l.lock();
                }
                e.cv.wait(l, go);
            }
            if (e.quit) break;
            resized = e.resized;
            e.resized = false;
        }
        if (waited) {
            waited = false;
            LOGI("thread: engine %d: drawing again after %.2f s", e.id, ms_since(paused_at) / 1000.0);
            next = Clock::now();
            win0 = Clock::now(); frames0 = e.drawn;
            tcpu0 = cpu_ns(CLOCK_THREAD_CPUTIME_ID); pcpu0 = cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
            e.fence_ms = e.fence_max = e.acq_ms = e.acq_max = 0; e.late = 0;
            e.n_static = e.n_morph = e.n_dynamic = e.n_fx = e.n_start = 0;
        }
        FrameResult fr;
        const unsigned redraw = g_redraw.load();
        {
            std::lock_guard<std::mutex> gl(g_gpu);
            fr = frame(e, resized);
        }
        if (fr == kDrawn) { e.surf_drawn++; e.redraw_seen = redraw; }
        if (fr == kHold) {
            std::lock_guard<std::mutex> l(g_reg);
            e.hold = true;
            continue;
        }
        if (fr == kRetry) {
            std::unique_lock<std::mutex> l(g_reg);
            e.cv.wait_for(l, std::chrono::milliseconds(50), [&] { return e.quit; });
            continue;
        }
        const double win_ms = ms_since(win0);
        if (win_ms >= 5000.0) {
            const int64_t t = cpu_ns(CLOCK_THREAD_CPUTIME_ID), pc = cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
            const long long n = std::max(1LL, e.drawn - frames0);
            const bool rate = g_r && g_r->cfg.rate;   // written once, before the first frame (switch rate=1)
            if (rate)
                LOGI("rate: engine %d: %lld frames in %.3f s = %.2f fps; CPU (of one core) render thread %.1f%%, process %.1f%%; "
                     "fence wait mean %.2f max %.2f ms, acquire mean %.2f max %.2f ms, slots missed %d; shots (frames) static %lld "
                     "morph %lld dynamic %lld, glitch drawn %lld, start effect %lld; %lld frames in all",
                     e.id, e.drawn - frames0, win_ms / 1000.0, (e.drawn - frames0) * 1000.0 / win_ms, (t - tcpu0) / (win_ms * 1e4),
                     (pc - pcpu0) / (win_ms * 1e4), e.fence_ms / n, e.fence_max, e.acq_ms / n, e.acq_max, e.late, e.n_static, e.n_morph,
                     e.n_dynamic, e.n_fx, e.n_start, e.drawn);
            {
                std::lock_guard<std::mutex> gl(g_gpu);
                prof_window(win_ms);
            }
            win0 = Clock::now(); frames0 = e.drawn; tcpu0 = t; pcpu0 = pc;
            e.fence_ms = e.fence_max = e.acq_ms = e.acq_max = 0; e.late = 0;
            e.n_static = e.n_morph = e.n_dynamic = e.n_fx = e.n_start = 0;
        }
        // One frame every 1/60 s; fallen behind by more than a frame: no catching up.
        next += period;
        const auto now = Clock::now();
        if (next < now - period) { next = now; e.late++; }
        std::unique_lock<std::mutex> l(g_reg);
        e.cv.wait_until(l, next, [&] { return e.quit || !e.visible || g_active != &e || e.resized || saver(); });
    }
    stop_surface(e);
    LOGI("thread: engine %d: render thread ends after %lld frames", e.id, e.drawn);
}

// g_reg held: the Engine that draws: the one shown last, else none.
static void pick_active(Engine* prefer)
{
    Engine* old = g_active;
    if (prefer && prefer->visible && prefer->running) g_active = prefer;
    else if (!g_active || !g_active->visible || !g_active->running) {
        g_active = nullptr;
        for (Engine* x : g_engines) if (x->visible && x->running) g_active = x;   // the newest
    }
    if (g_active != old) {
        LOGI("engines: engine %d draws (was %d)", g_active ? g_active->id : 0, old ? old->id : 0);
        if (old) old->cv.notify_all();
        if (g_active) g_active->cv.notify_all();
    }
}

static void stop_thread(Engine& e)
{
    {
        std::lock_guard<std::mutex> l(g_reg);
        if (!e.running) return;
        e.quit = true;
        e.cv.notify_all();
    }
    e.th.join();
    {
        std::lock_guard<std::mutex> l(g_reg);
        e.running = false;
        g_live_threads--;
        pick_active(nullptr);
    }
    if (e.win) { ANativeWindow_release(e.win); e.win = nullptr; }
}

// ---- JNI: furia.lwp.FuriaWallpaperService ---------------------------------------

extern "C" {

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeInit(JNIEnv* env, jclass, jobject assets, jstring files, jstring models,
                                                                        jstring stamp)
{
    auto str = [&](jstring s) {
        const char* c = s ? env->GetStringUTFChars(s, nullptr) : nullptr;
        std::string r = c ? c : "";
        if (c) env->ReleaseStringUTFChars(s, c);
        return r;
    };
    std::lock_guard<std::mutex> gl(g_gpu);
    if (g_assets_ref) env->DeleteGlobalRef(g_assets_ref);
    g_assets_ref = env->NewGlobalRef(assets);
    g_assets = AAssetManager_fromJava(env, g_assets_ref);
    g_files = str(files);
    g_models = str(models);
    g_stamp = str(stamp);
    if (void* m = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL))
        s_set_frame_rate = (void (*)(ANativeWindow*, float, int8_t))dlsym(m, "ANativeWindow_setFrameRate");
    AndroidSettings st;
    android_settings_load(settings_path(), st);
    g_pause_saver = st.pause_battery_saver;
    LOGI("service: created (pid %d); files %s, models %s, APK stamp %s", (int)getpid(), g_files.c_str(), g_models.c_str(), g_stamp.c_str());
}

// Every Engine looks again: settings changed, or the battery saver let go.
static void wake_engines()
{
    std::lock_guard<std::mutex> l(g_reg);
    for (Engine* x : g_engines) { x->hold = false; x->cv.notify_all(); }
}

// The settings screen wrote settings.ini (the same process: the screen and the
// service are one app).
JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeSettingsChanged(JNIEnv*, jclass)
{
    if (g_files.empty()) return;   // no wallpaper in this process: read when it starts
    AndroidSettings st;
    android_settings_load(settings_path(), st);
    g_pause_saver = st.pause_battery_saver;
    g_settings_dirty = true;
    g_redraw++;
    LOGI("settings: changed by the settings screen: applied before the next frame drawn");
    wake_engines();
}

// The model root (ModelFolder.java) is `root` now; `changed`: files under it changed
// (a sync). Applied as a settings change, before the next frame drawn. Called from
// the Java side's background thread (it waits for g_gpu, i.e. a frame or a prepare).
JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeModelsChanged(JNIEnv* env, jclass, jstring root, jboolean changed)
{
    const char* c = root ? env->GetStringUTFChars(root, nullptr) : nullptr;
    const std::string r = c ? c : "";
    if (c) env->ReleaseStringUTFChars(root, c);
    {
        std::lock_guard<std::mutex> gl(g_gpu);
        g_models = r;
        if (changed) g_models_gen++;
    }
    if (g_files.empty()) return;   // no wallpaper in this process: nativeInit gives the root
    g_settings_dirty = true;
    g_redraw++;
    LOGI("models: root %s%s: applied before the next frame drawn", r.c_str(), changed ? ", files changed" : "");
    wake_engines();
}

// The Visualizer's snapshots (AudioCapture.java, its listener thread): furia_audio.h.
JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeAudioSnapshot(JNIEnv* env, jclass, jbyteArray wave, jint rate_mhz)
{
    if (!wave) return;
    const jsize n = env->GetArrayLength(wave);
    jbyte* b = env->GetByteArrayElements(wave, nullptr);
    if (!b) return;
    audio_snapshot((const uint8_t*)b, (int)n, (int)rate_mhz, cpu_ns(CLOCK_MONOTONIC));
    env->ReleaseByteArrayElements(wave, b, JNI_ABORT);
}

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeAudioCapturing(JNIEnv*, jclass, jboolean on, jint size, jint rate_mhz,
                                                                                 jint capture_mhz)
{
    audio_capturing(on);
    if (on) LOGI("audio: capture on: Visualizer on the output mix, %d samples at %.1f Hz, %.2f snapshots a second", (int)size,
                 rate_mhz / 1000.0, capture_mhz / 1000.0);
    else LOGI("audio: capture off (%lld snapshots so far)", audio_snapshots());
}

// Releases the whole renderer (FuriaWallpaperService: deep idle, or the screen off
// for [android] free_after_minutes): every Engine's swapchain and surface, the player
// and scene, the device and instance; the process, the Engines and their (parked)
// render threads stay. The next frame of a visible Engine builds it again as at the
// start (renderer_ready, the start effect). Refused while an Engine is visible.
// Under g_gpu (no frame in flight then: the threads draw under it), with g_reg nested
// for the Engines (nothing takes g_gpu while holding g_reg).
JNIEXPORT jboolean JNICALL Java_furia_lwp_FuriaWallpaperService_nativeReleaseRenderer(JNIEnv* env, jclass, jstring why)
{
    const char* c = why ? env->GetStringUTFChars(why, nullptr) : nullptr;
    const std::string w = c ? c : "";
    if (c) env->ReleaseStringUTFChars(why, c);
    const auto t0 = Clock::now();
    std::lock_guard<std::mutex> gl(g_gpu);
    if (!g_r) { LOGI("memory: release (%s): no renderer", w.c_str()); return JNI_FALSE; }
    {
        std::lock_guard<std::mutex> l(g_reg);
        for (Engine* x : g_engines)
            if (x->visible) { LOGI("memory: release (%s) refused: engine %d is visible", w.c_str(), x->id); return JNI_FALSE; }
        Renderer& r = *g_r;
        if (r.gpu) {
            vkDeviceWaitIdle(r.g.device);
            for (Engine* x : g_engines) {
                destroy_chain(r.g, x->p);
                if (x->p.surface) { vkDestroySurfaceKHR(r.g.instance, x->p.surface, nullptr); g_live_surfaces--; }
                x->p = Present();
                x->renderer_released = true;
                x->hold = false;
            }
        }
    }
    Renderer& r = *g_r;
    const long long frames = r.frames;
    if (r.gpu) {
        r.scene.reset();
        r.player.reset();
        vkDestroyFence(r.g.device, r.fence, nullptr);
        cache_close(r, "the renderer released");
        prof_uninstall(r.g);
        r.g.destroy();
    }
    delete g_r;
    g_r = nullptr;
    g_live_renderers--;
    g_renderer_released = true;
    LOGI("memory: renderer released (%s) after %lld frames, in %.1f ms", w.c_str(), frames, ms_since(t0));
    log_live("after the release");
    return JNI_TRUE;
}

// PowerManager.isPowerSaveMode, at the service's start and on each change.
JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativePowerSave(JNIEnv*, jclass, jboolean on)
{
    g_power_save = on;
    LOGI("battery saver %s (pause in battery saver %s): %s", on ? "on" : "off", g_pause_saver ? "on" : "off",
         saver_holds() ? "no frame drawn, the last one kept" : "drawing");
    wake_engines();
}

JNIEXPORT jlong JNICALL Java_furia_lwp_FuriaWallpaperService_nativeCreate(JNIEnv*, jclass, jboolean preview)
{
    Engine* e = new Engine;
    std::lock_guard<std::mutex> l(g_reg);
    e->id = g_next_id++;
    e->preview = preview;
    g_engines.push_back(e);
    LOGI("engine %d: created%s (%zu engines)", e->id, preview ? " (preview)" : "", g_engines.size());
    return (jlong)(intptr_t)e;
}

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeSurfaceCreated(JNIEnv* env, jclass, jlong h, jobject surface)
{
    Engine& e = *(Engine*)(intptr_t)h;
    stop_thread(e);   // none expected
    e.win = ANativeWindow_fromSurface(env, surface);
    if (!e.win) { LOGE("engine %d: no native window", e.id); return; }
    std::lock_guard<std::mutex> l(g_reg);
    LOGI("engine %d: surface created %dx%d", e.id, ANativeWindow_getWidth(e.win), ANativeWindow_getHeight(e.win));
    e.quit = false; e.hold = false; e.resized = false;
    e.surf_drawn = 0;
    e.running = true;
    g_live_threads++;
    e.th = std::thread(render_thread, &e);
    pick_active(e.visible ? &e : nullptr);
}

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeSurfaceChanged(JNIEnv*, jclass, jlong h, jint w, jint hh)
{
    Engine& e = *(Engine*)(intptr_t)h;
    std::lock_guard<std::mutex> l(g_reg);
    LOGI("engine %d: surface changed %dx%d (was %dx%d)", e.id, (int)w, (int)hh, e.width, e.height);
    if (e.width && (e.width != w || e.height != hh)) e.resized = true;   // the first call is the creation's size
    e.width = w; e.height = hh;
    e.hold = false;
    e.cv.notify_all();
}

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeSurfaceDestroyed(JNIEnv*, jclass, jlong h)
{
    Engine& e = *(Engine*)(intptr_t)h;
    LOGI("engine %d: surface destroyed after %lld frames", e.id, e.drawn);
    stop_thread(e);   // the thread has let go of the window before this returns
    {
        std::lock_guard<std::mutex> l(g_reg);
        e.width = e.height = 0;
    }
    log_live("after the surface");
}

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeVisibility(JNIEnv*, jclass, jlong h, jboolean visible)
{
    Engine& e = *(Engine*)(intptr_t)h;
    std::lock_guard<std::mutex> l(g_reg);
    LOGI("engine %d: %s at frame %lld", e.id, visible ? "visible" : "hidden: paused", e.drawn);
    e.visible = visible;
    e.shown_ns = visible ? cpu_ns(CLOCK_MONOTONIC) : 0;
    e.hold = false;   // shown again: look for models again
    pick_active(visible ? &e : nullptr);
    e.cv.notify_all();
}

JNIEXPORT void JNICALL Java_furia_lwp_FuriaWallpaperService_nativeDestroy(JNIEnv*, jclass, jlong h)
{
    Engine* e = (Engine*)(intptr_t)h;
    stop_thread(*e);
    bool last;
    {
        std::lock_guard<std::mutex> l(g_reg);
        g_engines.erase(std::remove(g_engines.begin(), g_engines.end(), e), g_engines.end());
        if (g_active == e) g_active = nullptr;
        pick_active(nullptr);
        last = g_engines.empty();
        LOGI("engine %d: destroyed after %lld frames (%zu engines left)", e->id, e->drawn, g_engines.size());
    }
    delete e;
    if (last) renderer_destroy();   // no Engine left: the GPU memory goes too
    log_live(last ? "with no engine" : "after the engine");
}

}   // extern "C"
