# Installation, models and screensavers

FURIA-LWP draws the animated scene live. Windows and macOS support desktop
wallpaper and screensaver modes; Android uses the system live wallpaper service.

## Models

The model source is [Futuristic Ship Models on Internet Archive](https://archive.org/details/futuristicshipmodels).
Its ZIP contains 102 `.points2` files (about 52 MB compressed, 88 MB unpacked),
including the `Fury` and `HD` folders. Downloads are checked against a pinned
SHA-256 checksum before extraction. A changed or incomplete archive is rejected.
Model data is downloaded separately from the source repository. Desktop
installers fetch it during setup. Android builds fetch it into APK assets,
which are unpacked on first use; the installed Android app stays offline.

The installers preserve existing files. Download failure leaves the examples
and manual installation available; it does not prevent using your own models.

For a source checkout, download into a chosen folder with Python 3:

```sh
python3 tools/fetch_models.py models
```

For offline setup, copy the original ZIP to the machine and run:

```sh
python3 tools/fetch_models.py models --archive "/path/to/futuristic ship models.zip"
```

### Manual model installation

Download the ZIP from the archive page, unpack it, and copy its model folders
into your platform's models folder. Preserve the subfolders: for example,
`models/Fury/<ship>.points2`. Select the desired folders in **Settings → Models**.

- **macOS:** `~/Library/Application Support/FURIA-LWP/models/`.
- **Windows:** `models/` alongside `furia-lwp.exe`.
- **Android:** the folder selected in the app's model folder picker. Copy files
  with your file manager, then refresh or reopen Settings.

You can instead extract ships from your own game with `extract_game_models.py`
or convert your own models with `convert_model.py`. See the
[user guide](USER_GUIDE.md#extracting-the-models) for extraction and conversion.

## macOS

Build with Xcode Command Line Tools, then install:

```sh
bash macos/build-macos.sh
bash macos/install.sh
```

The installer fetches models and installs the app in `~/Applications/` and the
native `.saver` bundle in `~/Library/Screen Savers/` for the current user.
Python 3 is needed for automatic downloading. Use `bash macos/install.sh --no-models` to skip downloading.
If a destination already exists, follow the installer's message rather than
replacing it automatically.

Open FURIA-LWP for wallpaper. For the screensaver, open macOS screen saver
settings, select **FURIA-LWP**, and use the system preview. macOS controls
activation and password protection. The screensaver uses the shared Metal
renderer. macOS runs legacy screen savers in a sandbox with a separate model
folder and settings file; the installer seeds both from the wallpaper setup
without replacing existing files. Open the wallpaper app's Settings to choose
models and effects. To copy new model files into the screensaver sandbox later,
run the following from the source checkout:

```sh
python3 tools/seed_macos_screensaver.py \
  "$HOME/Library/Application Support/FURIA-LWP/models" \
  "$HOME/Library/Application Support/FURIA-LWP/settings.ini" \
  "$HOME/Library/Containers/com.apple.ScreenSaver.Engine.legacyScreenSaver/Data/Library/Application Support/FURIA-LWP"
```

Existing screensaver settings are preserved. For manual installation, copy ship
folders into the sandbox path above under `models/`; keep its model selection
pointed at the ship folders rather than `Examples/`.

## Windows

Unpack the Windows package and run its installer from PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File .\install-windows.ps1
```

Use `-SkipModels` for offline setup. Keep the program, `data/`, and `models/`
together. Start `furia-lwp.exe` for wallpaper; use the `.scr` file for Windows
screen saver selection. The screensaver supports Windows' `/s` (fullscreen),
`/p <HWND>` (embedded preview), and `/c` (configuration) switches. Windows
controls idle activation and the sign-in requirement.

## Android

The default APK build downloads the verified pack and includes it in the APK.
First launch makes these models available automatically. An empty model folder
selected in the app is seeded from those assets; populated folders are preserved.
If the build cannot download the pack, or uses `FURIA_SKIP_MODELS=1`, the APK
uses the three examples instead.

Install the APK, choose a model folder, and select **Set as wallpaper**.
Manual model installation remains available through that folder. Android does
not use the desktop `.scr` or `.saver` bundles.
