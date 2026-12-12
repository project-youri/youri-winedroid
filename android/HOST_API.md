# Host API of wineandroid.drv

`wineandroid.so` is loaded by Wine inside the host app's process, so the app calls
these C functions directly (JNI → `dlsym`). All are in `wineandroid.so`.

## Display
- `void wine_android_set_surface(ANativeWindow *window, int refresh_hz)`
  Give Wine the Surface to draw on (and the display refresh rate; 0 keeps the old
  one). Call before the first window is created. `NULL` releases it.
  Android allows one producer per window: only the first GL/Vulkan window shows.
  Normal windows do **not** need this: they go through the shared framebuffer below.

## Shared framebuffer (normal window path)
- The host creates one shared-memory buffer and passes `WINEANDROID_FB="fd,eventfd,size"`
  to every Wine process through `exec()`. Layout is in `dlls/wineandroid.drv/youri_fb.h`
  (keep identical to `host/app/src/main/cpp/youri_fb.h`): a 4096-byte header
  (`magic` "YFB1", `width`, `height`, spinlocked dirty rect `dx0,dy0,dx1,dy1`) followed
  by RGBA pixels, top-down, stride = width * 4.
- Wine holds `lock` while copying pixels and updating the rectangle, then signals the
  eventfd; the host's GPU compositor copies those rows under the same lock (whole frames,
  never torn) and presents them. No `ANativeWindow_lock` is involved.
- `WINEANDROID_DISPLAY="<width>x<height>"` gives the display size to processes that do
  not have the Surface. Without `WINEANDROID_FB` the host is too old and nothing is shown.

- `unsigned int wine_android_frame_count(void)`
  GL swaps so far (software presents are gone; the host counts its own composited frames).
  Sample it once a second and take the difference for an FPS counter.

## Input (any thread, never blocks)
- `void wine_android_input_touch(int action, int pointer_id, float x, float y)`
  action: 0 DOWN, 1 UP, 2 MOVE, 3 CANCEL (map from `MotionEvent`). Coordinates in
  Surface pixels. First finger = mouse + left button, second finger = right button.
- `void wine_android_input_button(int button, int down, float x, float y)`
  Physical mouse: button 0 left, 1 right, 2 middle.
- `void wine_android_input_key(int android_keycode, int down)`
  `AKEYCODE_*` values. Back is sent as Escape.
- `void wine_android_input_scroll(float dx, float dy)`
  In wheel notches (AXIS_HSCROLL / AXIS_VSCROLL).

## Gamepad (in `winebus.so`, not `wineandroid.so`)
Each controller appears to Windows as an Xbox 360 pad (XInput + DirectInput). Never blocks.
- `void wine_android_gamepad_connect(int id, const char *name)` id 0..7.
- `void wine_android_gamepad_disconnect(int id)`
- `void wine_android_gamepad_state(int id, unsigned buttons, int lx, int ly, int rx, int ry, int lt, int rt)`
  Sticks -32768..32767 with Y **down-positive** (Android `AXIS_Y`/`AXIS_RZ` scaled as is),
  triggers 0..32767. Button bits: A0 B1 X2 Y3 LB4 RB5 BACK6 START7 LSTICK8 RSTICK9
  DPAD_UP10 DPAD_RIGHT11 DPAD_DOWN12 DPAD_LEFT13 GUIDE16. Send a full state on every change.
- `void wine_android_gamepad_set_rumble_callback(void (*cb)(int id, unsigned low, unsigned high, unsigned ms))`
  Called (from a Wine thread) when a game rumbles; map to `VibrationEffect`/`InputDevice.getVibrator`.
  `low=high=0` means stop.

Not done yet: text input (IME), multi-touch as real touch.

## Required environment before `__wine_main`

`WINELOADERNOEXEC=1` is mandatory when the host runs Wine in-process. Without it `__wine_main`
re-execs `bin/wine-preloader` (check_command_line -> reexec_loader) and the exec replaces the
whole app process: other threads die (their pthread_create fails with EAGAIN) and the app just
disappears without a message. Wine child processes set it themselves.

`WINEANDROID_FRAMES=1` restores Windows captions/frames; by default the driver reports
`steamcompmgr`, so Wine runs undecorated and maximised windows fill the display.

## Android seccomp: a disallowed syscall KILLS the process

Android's app seccomp filter does not return ENOSYS for syscalls it does not list; it raises
SIGSYS and the whole process dies ("Fatal signal 31 (SIGSYS), SYS_SECCOMP"). So Wine must never
*probe* syscalls the filter may lack (the crash seen was a WRONG syscall number: `uffd_tmp_defs.h` had the i386 number 374 for arm64;
arm64 `userfaultfd` is 282, which is allowed on Android 12..main). `futex_waitv` is NOT in any
Android allow list (checked bionic SECCOMP_ALLOWLIST_COMMON.TXT, 12 -> main).
Do not set `WINEFSYNC` on devices below Android 13 until it is tested.

## Components (each one has its own repository, release and update cycle)

The Winedroid release contains **only Wine** (`winedroid-<abi>.tar.xz`). The host installs the rest itself:

| Component | Release asset | Install |
|---|---|---|
| Winedroid | `youri-winedroid` → `winedroid-<abi>.tar.xz` | extract to `files/winedroid-<abi>/` |
| FEX (arm64 only, x86 apps) | `youri-FEX` → `fex-arm64.tar.xz` (`pe/*.dll`, `unix/*.so`) | `pe/*.dll` → `<root>/lib/wine/aarch64-windows/`, `unix/*.so` → `<root>/lib/wine/aarch64-unix/` |
| Zink (OpenGL on Vulkan) | `youri-zink` → `zink-android-arm64.zip` | extract to `files/components/zink/` (keep out of the Wine tree) |
| DXVK (Direct3D 8-11) | `youri-dxvk` → `dxvk-android.tar.xz` | copy the DLLs into the prefix `system32`/`syswow64` when the prefix is created |

`<root>` = `files/winedroid-<abi>/<abi>`. Updating one component never requires touching the others.
