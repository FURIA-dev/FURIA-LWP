// FURIA-LWP's settings window (Win32, built in code, its own thread):
// resolution, the glitch, the 19 effect toggles in groups, the PC audio
// response, start with Windows, the model set (a tree of the model root's
// folders and .points2 files with three-state checkboxes), the particles'
// colours (game, hue shift, custom: FuryColours); Default, Save, Apply. The tray keeps the pause options, the music source, Settings...
// and Exit. The window edits a copy; Apply hands it to the host (which writes
// settings.ini and applies it between frames) and writes the Run key; closing
// discards what was not applied.
#pragma once
#include "fury_scene.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

// What the window edits (settings.ini's keys of the same names).
struct SettingsView {
    int res = 720;               // [display] resolution (720 default, 0 = Auto, 1080, 1440, 2160, 2880)
    bool glitch = true;          // [display] glitch
    FuryEffects fx;              // [effects]; fx.colours: [colours]
    float pc_response = 2.0f;    // [music] pc_response
    int music = 0;               // [music] source (0 menu, 1 pc, 2 none): only Default changes it here
    // [models]: the checked entries relative to the model root (fury_models.h:
    // a folder for all under it, a file with its .points2), never empty here:
    // an Apply with nothing checked keeps the previous set.
    std::vector<std::wstring> models{ L"Fury" };
    float hold_seconds = 0.0f;   // [models] hold_seconds: the least time a model stays (0: the game's)
    float morph_wait_seconds = 0.0f;   // [models] morph_wait_seconds: the least time between morph shots (0: the game's)
};

// The host's side. Every callback is called on the window's thread.
struct SettingsHost {
    bool has_1080 = false;       // a 1080p record (else only Auto/720p offered)
    bool has_fx = false;         // the record is a spliced one (else the glitch greyed)
    bool has_theme = false;      // the menu theme's table (Default's music source)
    uint32_t display_w = 0, display_h = 0;   // primary monitor physical pixels
    uint32_t auto_w = 1920, auto_h = 1080;   // what Auto resolves to on this monitor/GPU
    std::wstring res_hint;       // recommendation shown under Resolution
    std::wstring model_root;     // the models folder the tree shows (empty: none found)
    std::wstring status;         // shown on the status line when the window opens (empty: none)
    // The envsettings' Particle Colour and Particle Ramp Colour (the colours'
    // swatches; without them the swatches show grey for the game's).
    bool has_game_colours = false;
    float game_colours[2][3]{};
    SettingsView (*current)() = nullptr;                                  // as applied
    void (*apply)(const SettingsView& v, bool music_changed) = nullptr;   // write and apply
};

// Opens the window, or brings it to the front when it is open (one at a time).
void settings_open(const SettingsHost& host);
bool settings_is_open();
// The status line set from the host's thread (posted to the window's): what
// an Apply led to when only the host knows it (the first models loaded).
// Nothing when the window is closed.
void settings_set_status(const std::wstring& text);
// Closes it (Exit), waiting for its thread.
void settings_close();

// The Run key (HKCU\Software\Microsoft\Windows\CurrentVersion\Run), value
// "FURIA-LWP" (FURY_RUN_VALUE overrides the name, for tests) = the exe's
// quoted path. The pre-rename value "FuryBackground" (under FURY_RUN_VALUE:
// FURY_RUN_VALUE_OLD, else none) reads as on and is deleted at each write.
bool settings_run_enabled();
bool settings_set_run(bool on);

// Tests without a human:
//   settings_shot: the window, opened as Settings... opens it, captured
//     (PrintWindow) to a PNG, then closed; nothing applied or written.
//     dpi > 0 lays the window out at that DPI instead of its monitor's.
//   settings_actions: a script run against the open window through its
//     controls' messages, as clicks would: tokens separated by spaces,
//       click:<name>  resauto res720 res1080 res1440 res2160 res2880 glitch run
//                     default save apply, or an [effects] key (trail, glow, ...)
//       state:<name>  the same names: logs a checkbox's state, no click
//       slider:<n>    the response slider at n tenths (10..40)
//       hold:<i>      the model-hold slider at step i (0 game .. 14, 10 min);
//                     logs the value shown
//       morphwait:<i> the morph-wait slider at step i (0 game .. 11, 10 min);
//                     logs the value shown
//       tree:<path>   the model tree's checkbox of <path> (relative to the
//                     root, '/' between parts, a file with or without
//                     .points2; the script's code page) clicked; logs the
//                     node's state after (checked, unchecked, partly)
//       treestate:<path>  logs that state, no click
//       models        logs what Apply would store and how many files
//       status        logs the status line
//       key:esc       Escape to the focused control
//       close         the window's X (WM_CLOSE)
//       shot:<png>    a capture now
//       wait:<ms>
//     Returns when the script ends (the window may still be open).
//       select:<path> the tree item selected (the name clicked, not its checkbox)
//       enabled:<name>  preview, openfolder: logs enabled or disabled
//       click:preview   the Preview button (starts furia-lwp --preview <file>)
//       lastpreview     logs the last preview's command line
//     The colours:
//       click:col_game, click:col_hue, click:col_custom   the three choices
//       hue:<deg>       the hue slider at <deg> (0..360); logs the value shown
//       pick:particles=<c>, pick:ramp=<c>   what the colour dialog would return
//                       (the dialog itself is not opened): <c> #rrggbb or
//                       <h>/<s>; only hue and saturation are taken
//       colours         logs what Apply would store (FuryColours::spec), the
//                       swatches' RGB as shown, and which controls are enabled
//       enabled:<name>  also hue, particles, ramp
bool settings_shot(const SettingsHost& host, const std::wstring& png, int dpi, std::string& err);
// A PNG from top-down BGRA rows (the preview's FURY_PREVIEW_SCRIPT shots).
bool settings_write_png(const std::wstring& path, int w, int h, const uint8_t* bgra);
bool settings_actions(const SettingsHost& host, const std::string& script, std::string& log);
void settings_set_dpi_override(int dpi);
