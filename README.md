# youri-winedroid
Winedroid: Android-native (Bionic only — no glibc, no X11) Wine 11 for running Windows apps and games, delivered as embeddable libraries.

This repository holds **no copy of Wine**. It is a set of changes applied on top of
[GameNative/proton-wine](https://github.com/GameNative/proton-wine):

| Path | What |
|---|---|
| `delete-dirs.txt`, `delete-files.txt` | what is removed (X11, Pulse, ALSA, Wayland, mac, Steam client, old Android driver) |
| `patches/` | small patches to files that stay (configure.ac, ntdll/unix, mmdevapi, winebus, win32u EGL, explorer, fsync) |
| `overlay/` | files that are entirely ours: `wineandroid.drv` (window, Vulkan, EGL/Zink, input), `wineaaudio.drv` (AAudio), `winebus.sys/bus_android.c` (gamepads) |
| `android/` | build scripts (`build-wine.sh`, `freetype.sh`, `package.sh`) and `HOST_API.md` |
| `apply.sh` | turns an upstream checkout into the Winedroid source tree |

## Automatic updates
`.github/workflows/winedroid.yml` runs daily: it finds the newest upstream tag, and if that tag has no release yet it fetches it,
runs `apply.sh`, builds arm64-v8a and x86_64, and publishes a GitHub Release (`winedroid-<upstream tag>-<n>`).
FEX, DXVK and Zink come from their own repositories (youri-FEX, yuri-dxvk, youri-zink), which track their upstreams the same way.
If a patch stops applying, the run fails and an issue is opened.

The host app calls `wine_android_set_surface`, `wine_android_gamepad_*` — see `android/HOST_API.md`.
