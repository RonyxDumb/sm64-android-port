# DroidNew — native Android port

DroidNew is an Android port of the [Super Mario 64 decompilation](https://github.com/n64decomp/sm64),
written from scratch on top of the unmodified-as-possible decomp sources.

**No game data is included.** The APK contains only code; on first launch you pick your own
Super Mario 64 (USA) ROM (`.z64`, `.v64` or `.n64`). It is verified by SHA-1, copied into the
app's private storage, and textures, sounds and music are unpacked from it at startup.

## Features

| Area | What it does |
| --- | --- |
| Rendering | F3DEX2 display lists interpreted directly to OpenGL ES 3.0, generated combiner shaders, N64 3-point texture filtering, widescreen (3D world + sky fill the display, HUD stays 4:3-correct), adjustable internal resolution, MSAA |
| Audio | Audio microcode implemented natively (ADPCM, resampling, envelopes, reverb mixing); AAudio low-latency output, survives headphone/route changes |
| Rumble | The Shindou (1997 Rumble Pak) vibration logic is enabled and driven every frame; duty cycle → amplitude on phones with amplitude control, and **controller motors** on Android 12+ |
| Controls | Multitouch virtual N64 pad (floating stick, slide between buttons, haptic ticks), Bluetooth/USB gamepads (right stick = C buttons, triggers = Z/R), gyroscope camera, keyboards / Android TV remotes |
| Android | Edge-to-edge immersive mode with display-cutout and rounded-corner safe areas, frame-rate API (fixed 30 fps source), sustained performance mode, battery-saver & thermal throttling, Game Mode metadata, pause/resume without losing state |
| In-game settings | Tap ≡ at the top of the screen, or press Back / Select. Video, Controls, Rumble & Audio and System tabs, saved to `droidnew_settings.ini` |
| Saves | EEPROM saved atomically to the app's storage |

## Building

The APK is built by GitHub Actions (`.github/workflows/droidnew-android.yml`) on every push to the
`DroidNew` branch; download it from the run's artifacts. To build locally you need the Android SDK,
NDK 27, CMake 3.22+, Python 3 and a host C compiler:

```sh
cd android
./gradlew assembleRelease
```

The same native code can be run on a desktop with SDL2 for development:

```sh
cmake -S . -B build-desktop -G Ninja -DDROID_DESKTOP=ON -DCMAKE_C_COMPILER=clang
ninja -C build-desktop
./build-desktop/droidnew path/to/baserom.us.z64
# keys: arrows, X=A, C=B, Z, Enter=Start, A/S=L/R, I/J/K/L=C, Shift=walk, Esc=settings
# automated runs: --frames N --screenshot-every N --shot-dir DIR --script FILE --wav out.wav
```

## Layout

```
CMakeLists.txt          one native build for Android and desktop
droid/tools/            build-time generator: text, animation tables, ROM-free asset placeholders
droid/src/core/         libultra replacement, VI/audio scheduling, ROM loading & asset install, settings, rumble
droid/src/gfx/          F3DEX2/RDP → GLES 3 renderer, 2D overlay, frame pacing
droid/src/audio/        audio microcode and sound bank conversion
droid/src/input/        touch / gamepad / keyboard / gyro → N64 controller
droid/src/ui/           in-game settings menu
droid/src/android/      EGL, AAudio, JNI
droid/src/desktop/      SDL2 harness
android/                Gradle project (Kotlin activities, ROM import, haptics, sensors, gamepads)
```

Upstream files touched (behaviour changes are under `#ifdef DROIDNEW`; `os.h` also gets 64-bit-clean
prototypes matching `os_pi.h`, identical on the N64, so the original ROM builds are unaffected):
`include/PR/os.h`, `include/PR/abi.h`, `include/config.h`, `src/game/rumble_init.c`,
`src/game/skybox.c`, `src/audio/heap.c`.
