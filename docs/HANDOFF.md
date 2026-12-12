# Current work

Archive model setup and desktop screensavers are implemented; see [setup](SETUP.md).
The Mac screensaver sandbox now receives the ship pack and model selection;
its separate HOME previously caused fallback to example models. Local thumbnail
generation now supplies ship or branded bundle artwork before signing. On the
owner's Mac, the single FURIA cached tile was backed up and replaced once;
System Settings visibly showed the red ship tile afterward. No cache locks,
watchers, or system-wide cache changes were installed.
Android remains a live wallpaper only; models download at APK build time and seed
locally on first use.

## Validation and remaining checks

- Mac arm64, x86_64, and universal app/saver builds passed. Native saver host
  passed loading, preview start/resize/stop/restart/destruction, including an
  independent repeat. Isolated installer and existing-bundle protection passed.
- Archive download verified 102 models; repeat installation preserved files.
  Same-size corruption and destination symlinks were rejected. Shell/Python/XML
  checks and Java syntax parsing passed.
- Installed Mac System Settings selection and live preview were verified. The
  installed saver loaded 102 selected models from its sandbox in a native
  start/resize/stop/restart check.
- Windows build/runtime and Android SDK build/device checks remain outstanding:
  their toolchains are unavailable on this Mac. Java syntax parsing is not an
  Android compilation. Physical Intel runtime remains untested.

## References

- [Pull request](https://github.com/FURIA-dev/FURIA-LWP/pull/1)
- [Archive source](https://archive.org/details/futuristicshipmodels)
- Local validation receipts: `build/checks/` (ignored build output).
