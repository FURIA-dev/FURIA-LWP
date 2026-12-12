# Current work

Archive model setup and desktop screensavers are implemented; see [setup](SETUP.md).
Android remains a live wallpaper only; models download at APK build time and seed
locally on first use.

## Validation and remaining checks

- Mac arm64, x86_64, and universal app/saver builds passed. Native saver host
  passed loading, preview start/resize/stop/restart/destruction, including an
  independent repeat. Isolated installer and existing-bundle protection passed.
- Archive download verified 102 models; repeat installation preserved files.
  Same-size corruption and destination symlinks were rejected. Shell/Python/XML
  checks and Java syntax parsing passed.
- Windows build/runtime and Android SDK build/device checks remain outstanding:
  their toolchains are unavailable on this Mac. Java syntax parsing is not an
  Android compilation. Mac System Settings activation and physical Intel runtime
  have not been tested.

## References

- [Pull request](https://github.com/FURIA-dev/FURIA-LWP/pull/1)
- [Archive source](https://archive.org/details/futuristicshipmodels)
- Local validation receipts: `build/checks/` (ignored build output).
