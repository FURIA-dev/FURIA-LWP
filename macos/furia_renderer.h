// FURIA-LWP macOS native Metal renderer: wraps the shared src/ core
// (FuryScene, FuryEnv, FuryMenuTheme, FuryGameClock) over furia_metal_player.mm
// and presents 720p..5K / Auto display-matched output onto one or more
// CAMetalLayer surfaces (desktop wallpaper displays or a preview window).
#pragma once

#include "furia_settings.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef __OBJC__
@class CAMetalLayer;
#else
struct CAMetalLayer;
#endif

struct MacSurfaceSpec {
    int id = 0;
    CAMetalLayer* layer = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool letterbox = false;   // false: cover crop (desktop), true: letterbox 16:9 (preview/window)
};

enum MacGpuTier {
    kMacGpuHigh = 0,     // Apple Silicon or discrete GPU -> Full (1:1 game) recommended
    kMacGpuMedium = 1,   // Intel Iris / Iris Plus / Iris Xe -> Balanced or Full
    kMacGpuLow = 2,      // Older Intel HD/UHD integrated GPU -> Balanced / Minimal recommended
};

struct MacRendererInfo {
    bool has_1080 = false;
    bool has_fx = false;
    bool has_theme = false;
    bool has_game_colours = false;
    bool no_models = false;
    float game_colours[2][3]{};
    std::wstring model_root;
    std::string status;
    std::string gpu_name;
    MacGpuTier gpu_tier = kMacGpuHigh;
    MacPerfPreset recommended_preset = kMacPerfFull;
    std::string gpu_summary;
    uint32_t display_w = 0;
    uint32_t display_h = 0;
    uint32_t auto_w = 1920;
    uint32_t auto_h = 1080;
    uint32_t render_w = 1920;
    uint32_t render_h = 1080;
    std::string res_suggestion;
};

class MacRenderer {
public:
    MacRenderer();
    ~MacRenderer();

    MacRenderer(const MacRenderer&) = delete;
    MacRenderer& operator=(const MacRenderer&) = delete;

    // Optional single-file preview mode (must be set before start()).
    void set_preview_file(const std::wstring& path);

    // Optional callback invoked on status/info updates (called from render thread).
    void set_status_callback(std::function<void(const std::string&)> cb);

    // Initializes data/env/theme/GPU and starts the background render thread.
    bool start(const MacSettings& initial, const std::vector<MacSurfaceSpec>& surfaces, std::string& err);

    // Stops the render thread and tears down all Vulkan resources cleanly.
    void stop();

    // Replaces the active set of presentation surfaces (e.g. display hotplug/toggle).
    void set_surfaces(const std::vector<MacSurfaceSpec>& surfaces);

    // Notifies that surface `id` changed backing pixel size.
    void resize_surface(int id, uint32_t width, uint32_t height);

    // Updates live settings (applied cleanly between frames on the render thread).
    void apply_settings(const MacSettings& s, bool reload_models = false);

    // Pause signals updated by the Cocoa host (every 250 ms and on sleep/lock notifications).
    void set_system_paused(bool paused);
    void set_fullscreen_active(bool fullscreen);
    void set_surface_covered(int id, bool covered);

    // Snapshot of capabilities & loaded state for the Settings window.
    MacRendererInfo info() const;

    // Headless render of `frames` frames (at `s.res` 720 or 1080) and PNG save
    // of Player::output(), for verification without a desktop window.
    static bool render_screenshot(const MacSettings& s, const std::wstring& preview_file,
                                  const std::string& png_path, int frames, std::string& err);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};
