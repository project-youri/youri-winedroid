# youri-winedroid
Winedroid: Android-native (Bionic only — no glibc, no X11) Wine 11 for running Windows apps and games, delivered as embeddable libraries.

This is a full source tree: [GameNative/proton-wine](https://github.com/GameNative/proton-wine) plus our changes
(`dlls/wineandroid.drv`, `dlls/wineaaudio.drv`, `dlls/winebus.sys/bus_android.c`, small edits in ntdll/win32u/mmdevapi/winebus, `android/` build scripts; X11/Pulse/ALSA/Wayland/mac/Steam client removed).
Host API for the app: `android/HOST_API.md`. `UPSTREAM` is the upstream tag the tree is currently based on.

## Automatic updates
- `sync.yml` (daily): when GameNative publishes a newer tag, it applies the upstream changes onto this tree (3-way, so our changes are kept) on branch `sync/<tag>` and opens a pull request. Conflicts are left as markers and the PR is a draft.
- `winedroid.yml`: builds arm64-v8a and x86_64 only on "Run workflow" (on main it also publishes a Release) or when sync.yml starts it on a `sync/<tag>` branch. On a sync branch, if every ABI is green and the PR is not a draft, it merges the PR and publishes the Release by itself. Ordinary pushes build nothing.
- The release contains Wine only. FEX, DXVK and Zink are separate repositories (youri-FEX, yuri-dxvk, youri-zink) with their own releases; the host app installs each one (see android/HOST_API.md "Components").
