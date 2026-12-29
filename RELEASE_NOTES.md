# SpartanRecomp-Win v1.0.3

Native **Windows x64** static recompilation of **Spartan: Total Warrior** (Original Xbox, PAL/Europe), based on [ze-castro/spartan-total-warrior-recomp](https://github.com/ze-castro/spartan-total-warrior-recomp).

## New in 1.0.3

* **Screen-space ray tracing (F8)** adds contact shadows and indirect light using visible surfaces. Enable it under **Quality** or in RecompLauncher. It can reduce frame rates and show artifacts near edges or HUD elements. No DXR hardware or ReShade installation is required.
* **Player cheats** let you refill health while alive (Ctrl+1), refill power (Ctrl+2) and keep 30 arrows (Ctrl+3). A lethal hit can still kill the player. Open **Cheats** in the native launcher or use RecompLauncher to select each option.
* All four options start off and persist in the active profile. Disabling a cheat stops future refills.
* Setup rebuilds the translated library once after updating. Keep your existing data and saves. The Chapter 2 loading fix from v1.0.2 is included.

## RecompLauncher support

* The Windows ZIP includes **recomplauncher.json** beside **stw.exe**. RecompLauncher can prepare the game from your Xbox ISO or extracted folder and launch it directly.
* Change the resolution, aspect ratio, display mode, V-Sync and language in RecompLauncher. Enable the native launcher for more settings.
* RecompLauncher keeps its own data and saves under **recompdata**. Existing standalone saves stay in their original location.

> **No copyrighted game files are included.** You must supply your own PAL/Europe Xbox `.iso` or extracted game folder (`default.xbe`). On first run, the launcher translates your game executable into a native Windows DLL locally on your PC.

## What's included

* **Native Direct3D 11 renderer (`gpu_d3d11.c`)** with resolution scaling up to 4K (`480p / 720p / 1080p / 1440p / 2160p`), 4:3 and 16:9 widescreen, FXAA 3.11 / MSAA 2x–8x, anisotropic filtering (up to 16x), CAS sharpening, HQ bicubic bloom, color profiles, vibrance, gamma, debanding, vignette, and V-Sync.
* **Native Win32 launcher & input**: XInput controller support (with rumble, dead zones, and button remapping), full keyboard & mouse rebinding, and in-game language selector (English, German, French, Spanish, Italian).
* **Native WinMM audio mixer** for Xbox ADPCM / PCM game audio.
* **Portable Windows x64 package**: zero external MinGW runtime DLL dependencies.

## How to run

1. Install **Python 3.9+** and **MinGW-w64 GCC** or **LLVM Clang** in `PATH`. Allow about 12 GB of free space for setup.
2. In **RecompLauncher**, select your PAL Xbox ISO or extracted folder, wait for setup to finish, then press **Play**.
3. For standalone use, extract `SpartanRecomp-Win-v1.0.3-windows-x64.zip` into a new folder and run **stw.exe**. Standalone data normally lives in `%APPDATA%\Spartan Total Warrior Recomp`.
