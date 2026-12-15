// Native macOS Cocoa Settings window for FURIA-LWP.
// Exposes all Windows settings (display, pause, music & Mac audio response,
// all 19 effect toggles, game/hue/custom colours with live swatches, 3-state
// model folder outline tree, preview, hold & morph-wait sliders, login item,
// Default / Apply / Save).
#pragma once

#include "furia_renderer.h"
#include "furia_settings.h"

#include <functional>
#include <string>

struct MacSettingsCallbacks {
    std::function<MacSettings()> current_settings;
    std::function<MacRendererInfo()> renderer_info;
    std::function<void(const MacSettings& s, bool reload_models)> apply;
    std::function<void(const std::wstring& model_path)> preview_model;
};

void macos_settings_open(const MacSettingsCallbacks& cbs);
void macos_settings_set_status(const std::string& status);
void macos_settings_refresh_from_host();
void macos_settings_close();
