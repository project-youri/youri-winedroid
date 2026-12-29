# youri-winedroid
Winedroid: Android-native (Bionic only — no glibc, no X11) Wine 11 for running Windows apps and games, delivered as embeddable libraries.

This is a full source tree based on the Wine layer of [DroidDeck](https://github.com/Droid-Deck/DroidDeck)-Bionic, [The412Banner/proton-wine](https://github.com/The412Banner/proton-wine) (Wine 11.0 with its Android patches applied, LGPL-2.1), plus our changes
(`dlls/wineandroid.drv`, `dlls/wineaaudio.drv`, `dlls/winebus.sys/bus_android.c`, small edits in ntdll/win32u/mmdevapi/winebus, `android/` build scripts; X11/Pulse/ALSA/Wayland/mac/Steam client removed).

Credits: the patches come from The412Banner, the DroidDeck contributors, GameNative (Utkarsh Dalal and others, including [ntsync-android](https://github.com/GameNative/ntsync-android) by Joshua Tam, LGPL-3.0) and Valve's Proton; each patch is credited upstream in its `build-scripts/build-step-arm64ec.sh`.
Host API for the app: `android/HOST_API.md`. `UPSTREAM` is the upstream tag the tree is currently based on.

## Automatic updates
- `sync.yml` (daily): when upstream publishes a newer tag, it applies the upstream changes onto this tree (3-way, so our changes are kept) on branch `sync/<tag>` and opens a pull request. Conflicts are left as markers and the PR is a draft.
- `winedroid.yml`: builds arm64-v8a and x86_64 only on "Run workflow" (on main it also publishes a Release) or when sync.yml starts it on a `sync/<tag>` branch. On a sync branch, if every ABI is green and the PR is not a draft, it merges the PR and publishes the Release by itself. Ordinary pushes build nothing.
- The release contains Wine only. FEX, DXVK and Zink are separate repositories (youri-FEX, yuri-dxvk, youri-zink) with their own releases; the host app installs each one (see android/HOST_API.md "Components").

## Video and audio decoding

`android/wg-mediacodec` is the Unix side of `winegstreamer` on Android: H.264 and AAC through the phone's MediaCodec,
written in Rust. It serves 64-bit programs; parsers, muxers and 32-bit callers are not covered.

## Audio

`android/wineaaudio` is the Unix side of `wineaaudio.drv`: WASAPI shared mode on AAudio, written in Rust without the
standard library. 32-bit and 64-bit programs share the same code. MIDI and loopback capture are not implemented.
`cargo test` there runs it against a fake device.
