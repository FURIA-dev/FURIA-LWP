// The Android build's settings: <files dir>/settings.ini, written by the settings
// screen (java/furia/lwp/Settings.java), read here. The same file format, sections,
// keys and value meanings as the Windows build's settings.ini (src/wallpaper_main.cpp
// load_settings / save_settings), so the two stay in step and a file can move between
// them; keys of the Windows build the phone has no use for (fps, [pause]) are kept
// by the screen and ignored here. [music] source=pc is the phone's own output here
// (furia_audio.h), the Windows build's PC audio there; pc_response is read as there.
// Android only: [android] pause_battery_saver. The key table: android/README.md.
#pragma once
#include "fury_scene.h"

#include <string>
#include <vector>

enum { kAndroidMusicMenu = 0, kAndroidMusicPc = 1, kAndroidMusicNone = 2 };   // [music] source: menu, pc, none (Windows' kMusicMenu, kMusicPc, kMusicNone)

struct AndroidSettings {
    int res = 720;               // [display] resolution: 0 = Auto (match screen), or 720, 1080, 1440, 2160
    bool glitch = true;          // [display] glitch (FuryScene::show_fx)
    FuryEffects fx;              // [effects], [colours] (FuryEffects::load_ini); fx.glitch = glitch
    int music = -1;              // [music] source: kAndroidMusicMenu, kAndroidMusicPc, kAndroidMusicNone; -1 none given (menu if the table is there)
    float pc_response = 2.0f;    // [music] pc_response: bands 10..12 raised to it (load_settings': 0.25..8, else 2)
    std::vector<std::wstring> models{ L"Fury" };   // [models] count, model1..: entries relative to the model root
    float hold = 0.0f;           // [models] hold_seconds (FuryBackdrop::set_hold; 0 the game's)
    float morph_wait = 0.0f;     // [models] morph_wait_seconds (FuryBackdrop::set_morph_wait; 0 the game's)
    bool pause_battery_saver = false;  // [android] pause_battery_saver (default off)
    // [android] free_after_minutes: 5, 10, 15, 30 (default), 45 or 60 (anything else reads
    // as 30): the screen off this long (or deep sleep first), the GPU memory to be
    // released. Stored and logged; NOT YET ACTED ON (furia_lwp.cpp read_settings,
    // "HOOK free_after_minutes").
    int free_after_minutes = 30;
    std::string line() const;    // for the log
};

// As src/wallpaper_main.cpp load_settings (GetPrivateProfile* there, a parser of
// the same reading here): a key missing or not understood keeps its default.
// False when the file is not there (the defaults then).
bool android_settings_load(const std::string& path, AndroidSettings& s);
