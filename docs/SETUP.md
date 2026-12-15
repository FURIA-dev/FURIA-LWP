# Installation and screensavers

FURIA-LWP draws the animated scene live. Windows and macOS support desktop
wallpaper and screensaver modes; Android uses the system live wallpaper service.
No game files are included: users extract ships from their own copy of the game
or convert their own 3D models.

## Models

Extract ships from your own copy of WipEout HD Fury with `extract_game_models.exe`
(or `extract_game_models.py`), or convert your own `.fbx`, `.obj`, `.stl` or `.pmx`
models with `convert_model.py`. See the
[user guide](USER_GUIDE.md#extracting-the-models) for extraction and conversion.

Place `.points2` model subfolders in your platform's models folder (for example,
`models/Fury/<ship>.points2`) and select them in **Settings → Models**:

- **macOS:** `~/Library/Application Support/FURIA-LWP/models/`
- **Windows:** `models/` alongside `furia-lwp.exe`
- **Android:** the folder selected in the app's model folder picker (copy files
  with your file manager, then refresh or reopen Settings)

Each platform also includes the three free example models from `examples/` so
a fresh install can render immediately before you add your own models.

## macOS

Build with Xcode Command Line Tools, then install:

```sh
bash macos/build-macos.sh
bash macos/install.sh
```

The installer copies `FURIA-LWP.app` into `~/Applications/` and the native
`FURIA-LWP.saver` bundle into `~/Library/Screen Savers/` for the current user.
If a destination already exists, follow the installer's message rather than
replacing it automatically.

Open **FURIA-LWP** for the live wallpaper. For the screensaver, open macOS
Screen Saver settings, select **FURIA-LWP**, and use the system preview. macOS
controls activation and password protection. The screensaver uses the shared
Metal renderer.

macOS runs legacy screen savers in a sandbox with a separate model folder and
settings file; `macos/install.sh` copies your existing local models and
`settings.ini` into that sandbox without replacing existing files. To copy new
models into the screensaver sandbox later, run:

```sh
python3 tools/seed_macos_screensaver.py \
  "$HOME/Library/Application Support/FURIA-LWP/models" \
  "$HOME/Library/Application Support/FURIA-LWP/settings.ini" \
  "$HOME/Library/Containers/com.apple.ScreenSaver.Engine.legacyScreenSaver/Data/Library/Application Support/FURIA-LWP"
```

## Windows

Unpack the Windows package and run the setup script from PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File .\install-windows.ps1
```

This seeds `models\Examples` (preserving any existing files) and places
`FURIA-LWP.scr` alongside `furia-lwp.exe`. Keep the executable, `data/`, and
`models/` together.

Start `furia-lwp.exe` for the desktop wallpaper, or right-click `FURIA-LWP.scr`
and choose **Install** for the Windows screensaver. The screensaver supports
Windows' `/s` (fullscreen), `/p <HWND>` (embedded preview), and `/c`
(configuration) switches. Windows controls idle activation and the sign-in
requirement.

## Android

Install `furia-lwp.apk`, open **FURIA-LWP**, pick a model folder (empty folders
are seeded with the three example models from `examples/`), and tap **Set as
wallpaper**. Copy any extracted or converted `.points2` folders into that model
folder using your file manager. Android does not use the desktop `.scr` or
`.saver` bundles.
