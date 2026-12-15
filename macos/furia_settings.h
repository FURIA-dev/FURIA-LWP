// FURIA-LWP macOS settings: ~/Library/Application Support/FURIA-LWP/settings.ini
// (overridden by FURY_SETTINGS_INI). Uses the exact same INI format, sections,
// keys and value meanings as Windows (src/wallpaper_main.cpp) and Android
// (android/jni/furia_settings.cpp) so settings.ini files are interchangeable.
// Unknown sections and keys (e.g. [android]) are preserved on save.
#pragma once
#ifdef MS_SYNC
#undef MS_SYNC
#endif
#include "fury_scene.h"

#include <string>
#include <vector>

enum { kMacMusicMenu = 0, kMacMusicPc = 1, kMacMusicNone = 2 };

struct MacSettings {
    int fps = 60;
    int res = 0;                     // [display] resolution: 0=Auto (match display), 720, 1080, 1440, 2160 (4K), 2880 (5K)
    bool glitch = true;              // [display] glitch
    FuryEffects fx;                  // [effects], [colours]; fx.glitch mirrors glitch
    bool pause_fullscreen = true;    // [pause] fullscreen
    bool pause_covered = true;       // [pause] covered
    int music = -1;                  // [music] source: kMacMusicMenu, kMacMusicPc, kMacMusicNone; -1 unset
    float pc_response = 2.0f;        // [music] pc_response: 0.25..8 (slider 1.0..4.0)
    std::vector<std::wstring> models{ L"Fury" };   // [models] count, model1..
    float hold = 0.0f;               // [models] hold_seconds
    float morph_wait = 0.0f;         // [models] morph_wait_seconds
    bool all_displays = true;        // [macos] all_displays: draw on every display or primary only
    bool pause_low_power = true;     // [macos] pause_low_power: pause while macOS Low Power Mode is on
    bool pause_on_battery = false;   // [macos] pause_on_battery: pause while running on battery power

    std::string summary() const;
};

// Performance detail presets mapped cleanly onto standard [display]/[effects] keys.
enum MacPerfPreset {
    kMacPerfFull = 0,       // 1:1 game (all effects on)
    kMacPerfBalanced = 1,   // lighter GPU: 720p, bloom & smear band off
    kMacPerfMinimal = 2,    // lowest GPU: 720p, bloom, band, glow, scanlines, glitch off
    kMacPerfCustom = 3,     // user customised individual effect toggles
};

MacPerfPreset macos_detect_perf_preset(const MacSettings& s);
void macos_apply_perf_preset(MacSettings& s, MacPerfPreset preset);

// Loads settings.ini into `s`. Missing or invalid keys keep their defaults.
// Returns false if the file does not exist.
bool macos_settings_load(const std::string& path, MacSettings& s);

// Saves `s` atomically (.new -> rename) in CRLF INI format while preserving
// unknown sections and keys already present in `path`.
bool macos_settings_save(const std::string& path, const MacSettings& s);

// Standard paths on macOS.
std::string macos_exe_path();
// ScreenSaver.framework runs bundles inside a system host executable.
void macos_set_resource_dir(const std::string& directory);
bool macos_is_screensaver_host();
std::string macos_app_support_dir();
std::string macos_settings_path();
std::string macos_data_dir();        // directory containing 720.rec, 720.spv, fury.env, fury_menu_eq.bin
std::string macos_examples_dir();    // directory containing bundled example .points2 models (may be empty)
std::wstring macos_models_root();    // active models/ root (seeds Examples/ if empty on first launch)

// LaunchAgent login item (~/Library/LaunchAgents/dev.furia.lwp.plist, or FURY_LAUNCH_AGENT).
bool macos_login_item_enabled();
bool macos_set_login_item(bool on);
