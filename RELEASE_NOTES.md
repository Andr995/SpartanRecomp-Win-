# SpartanRecomp-Win v1.0.0

Native **Windows x64** static recompilation of **Spartan: Total Warrior** (Original Xbox, PAL/Europe), ported from the original Apple Silicon project [`stw-recomp/spartan-total-warrior-recomp`](https://github.com/stw-recomp/spartan-total-warrior-recomp).

> **No copyrighted game files are included.** You must supply your own PAL/Europe Xbox `.iso` or extracted game folder (`default.xbe`). On first run, the launcher translates your game executable into a native Windows DLL locally on your PC.

## What's included

* **Native Direct3D 11 renderer (`gpu_d3d11.c`)** with resolution scaling up to 4K (`480p / 720p / 1080p / 1440p / 2160p`), 4:3 and 16:9 widescreen, FXAA 3.11 / MSAA 2x–8x, anisotropic filtering (up to 16x), CAS sharpening, HQ bicubic bloom, color profiles, vibrance, gamma, debanding, vignette, and V-Sync.
* **Native Win32 launcher & input**: XInput controller support (with rumble, dead zones, and button remapping), full keyboard & mouse rebinding, and in-game language selector (English, German, French, Spanish, Italian).
* **Native WinMM audio mixer** for Xbox ADPCM / PCM game audio.
* **Portable Windows x64 package**: zero external MinGW runtime DLL dependencies.

## How to run

1. Extract `SpartanRecomp-Win-v1.0.0-windows-x64.zip` anywhere (or install directly via **RecompLauncher**).
2. Make sure you have **Python 3** and a C compiler (**MinGW-w64 `gcc`** or **LLVM `clang`**) installed in `PATH` for the one-time first-run translation step.
3. Launch **`stw.exe`**, select your PAL `.iso` or extracted game folder, and click **Play**.
4. Your settings, saves, and compiled `lifted.dll` are stored in `%APPDATA%\Spartan Total Warrior Recomp\`.
