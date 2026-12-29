<p align="center">
  <img src="assets/logo-win.jpg" alt="SpartanRecomp-Win" width="360">
</p>

<p align="center">
  <b>The original Xbox game, running natively on Windows x86_64.</b><br>
  Not an emulator: the game's own x86 code is statically recompiled into native machine code on your PC.
</p>

<p align="center">
  <img alt="Windows x86_64" src="https://img.shields.io/badge/Windows-x86__64-0078D6?style=for-the-badge&logo=windows&logoColor=white">
  <img alt="Direct3D 11" src="https://img.shields.io/badge/graphics-Direct3D%2011-107C10?style=for-the-badge">
  <a href="LICENSE"><img alt="License: Unlicense" src="https://img.shields.io/badge/license-Unlicense-2ea44f?style=for-the-badge"></a>
</p>

<p align="center">
  <a href="#-credits--upstream">Credits & Upstream</a> ·
  <a href="#-whats-different-on-windows">What's Different</a> ·
  <a href="#-build--play-on-windows">Build & Play</a> ·
  <a href="#-controls--hotkeys">Controls & Hotkeys</a> ·
  <a href="#-how-it-works">How it works</a> ·
  <a href="#-documentation">Docs</a>
</p>

---

> [!IMPORTANT]
> **You need your own copy of the game.** This repository contains **zero game code, zero assets, zero binaries, and nothing generated from them**.
> You must supply your own **Xbox PAL / Europe** disc image (`.iso`) or extracted folder (`default.xbe`), and the launcher will extract, translate, and compile it locally on your machine.
> Not affiliated with or endorsed by SEGA, Creative Assembly, Microsoft, or anyone else. *Spartan: Total Warrior* is a trademark of its owners.

## 🙏 Credits & Upstream

This repository (`Andr995/SpartanRecomp-Win-`) is a **native Windows x86_64 port and enhancement fork** of the original macOS Apple Silicon / Metal project created by [**ze-castro**](https://github.com/ze-castro):

- **Original repository:** [**ze-castro/spartan-total-warrior-recomp**](https://github.com/ze-castro/spartan-total-warrior-recomp)
- All core x86 static lifting (`tools/lift.py`, `tools/discover.py`), Xbox kernel & NV2A hardware modeling (`runtime/kernel.c`, `runtime/nv2a.c`), DirectSound software mixer (`runtime/audio.c`), and macOS Metal backend belong to [**ze-castro**](https://github.com/ze-castro).

## ✨ What's Different on Windows

Compared to the upstream macOS-only repository (`Metal` + `Cocoa`), this fork adds a **complete native Windows x64 port** with zero external runtime DLL dependencies plus several visual and usability upgrades:

| Area | Additions in this fork |
| :--- | :--- |
| **Native D3D11 Renderer** | Ported NV2A GPU pipeline (`runtime/gpu_d3d11.c`), vertex shader translator (`runtime/vsh_hlsl.c`), and register-combiner pixel shader translator (`runtime/psh_hlsl.c`) to **Direct3D 11 / HLSL SM 5.0** with async `D3D11_QUERY_EVENT` fences, target aliasing, and z-fail shadow volume depth clamping. |
| **Win32 Launcher & Input** | Native 5-tab Win32 Launcher (`Display and mouse`, `Controls`, `Controller`, `Quality`, `Cheats`) in `runtime/display_win32.c`, Raw Input mouse look (`runtime/input_win32.c` using `VK_*` keycodes), dynamic **XInput** (up to 4 controllers + rumble) in `runtime/pad_win32.c`, and 48 kHz IEEE float **WinMM** audio in `runtime/audio.c`. |
| **Win32 4 GB Guest Mapping** | Native `CreateFileMappingA` 256 MB RAM aliasing (`G+0`, `G+0x80000000`, `G+0xF0000000`) + `VirtualAlloc` + `AddVectoredExceptionHandler` demand-commit (`runtime/main.c`), plus self-contained SHA-1 / HMAC-SHA1 / SHA-256 and `SRWLOCK` pthreads shim (`runtime/win_compat.h`). |
| **Chunked `lifted.c` Compiler** | Added `tools/compile_lifted.py` integrated into `runtime/prepare_win32.c` and `build.ps1`. Automatically splits the ~80 MB / ~28,300-function `lifted.c` into parallel cached chunks and links via `@objs.rsp`, preventing 32-bit `cc1.exe` MinGW out-of-memory crashes during first-run preparation. |
| **Upgraded AA & Texture Filters** | Added **FXAA 3.11 Quality**, **MSAA 2x / 4x / 8x**, hybrid **MSAA 4x + FXAA 3.11** / **MSAA 8x + FXAA 3.11**, configurable **Anisotropic Filtering up to 16x**, **AMD FidelityFX CAS** sharpening, and **Catmull-Rom 5-tap** presentation scaling. |
| **Color Grading & Post-FX** | Added 4 tone profiles (`Original`, `Enhanced`, `Cinematic ACES`, `Vivid`), **Smart Vibrance**, **Gamma**, **Gradient Debanding**, **Subtle Vignette**, optional **VSync**, plus 1-click **Recommended Enhanced** / **Reset to Original** presets. |
| **PAL Language Selector** | Added a **Language** dropdown in the Launcher (`Italiano`, `English`, `Français`, `Deutsch`, `Español`) wired to Xbox `ExQueryNonVolatileSetting(XC_LANGUAGE)` with automatic Windows UI language detection (or `STW_LANG` env override). |
| **Live In-Game Hotkeys** | `F4` cycle color profile, `F5` instant A/B toggle for all post-processing filters, `F6` live AA cycle, `F7` sharpening cycle, `F9` cursor release/capture (in addition to `F1`/`F2` resolution, `F3` HUD, `F10`/`Alt+Enter` fullscreen). |
| **DX11 / ReShade Hook Ready** | Explicit `dxgi.dll` + `d3d11.dll` imports, `DXGI_USAGE_SHADER_INPUT` swapchain, non-MSAA depth buffers created as `DXGI_FORMAT_R32G8X24_TYPELESS` (`D3D11_BIND_SHADER_RESOURCE`), and `Play.bat` starting from `build\`. |

## 🛠️ Build & Play on Windows

### Prerequisites
- **Windows 10 / 11 (64-bit)** and a Direct3D 11 GPU.
- **C compiler in `PATH`:** [MinGW-w64 GCC](https://www.mingw-w64.org/) (e.g. WinLibs / MSYS2) or LLVM Clang. *(Even if your MinGW host binary is 32-bit, `tools/compile_lifted.py` splits the lifted C output automatically so compilation succeeds without running out of memory.)*
- **Python 3.9+** (`python` in `PATH`) and **Git** (used automatically on first run to fetch the open-source OOVPA database into `tools/oovpa/`).
- Your own **Xbox PAL / Europe** copy of *Spartan: Total Warrior* (`.iso` image or extracted folder containing `default.xbe`) and ~12 GB of free disk space.

### RecompLauncher (Windows x64)

Install the Windows release through RecompLauncher. Select the PAL Xbox ISO or extracted game folder in Easy Setup. The first run copies the game into `recompdata/game_disc` and compiles the library locally. Keep Python and your compiler available for updates.

RecompLauncher stores settings, saves and builds under `RECOMPLAUNCHER_DATA` (normally `recompdata` in the installation). Standalone saves stay separate. To remap controls or change advanced graphics settings, enable **Show the native launcher** or hold Alt when starting the game.

### Quick Start (Standalone Launcher Mode — Recommended)

```bat
git clone https://github.com/Andr995/SpartanRecomp-Win-.git
cd SpartanRecomp-Win-
build.bat
Play.bat
```

1. `build.bat` (or `powershell -ExecutionPolicy Bypass -File build.ps1`) compiles **`build\stw.exe`** and **`build\libstw.dll.a`** in ~15 seconds.
2. `Play.bat` opens the **Windows Launcher**:
   - Click **Choose disc image (.iso)...** (or **Choose game folder...**) and point it at your PAL copy.
   - Choose your **Language**, **Resolution** (`Original` up to `2160p`), **Aspect ratio** (`4:3` or `16:9` widescreen), and **Quality** preset.
   - On the first run, the Launcher automatically extracts the disc, creates a Python venv with `capstone`, downloads the XbSymbolDatabase OOVPA signatures, translates the ~28,300 x86 functions to C, and compiles **`lifted.dll`** into `%APPDATA%\Spartan Total Warrior Recomp\lifted\`.
   - Once preparation finishes (once only), click **Play**!

Extracted game files, `lifted.dll`, settings, logs, and Xbox saves (`TDATA`/`UDATA`) are all stored outside the repository under `%APPDATA%\Spartan Total Warrior Recomp\`.

### Optional: Static Developer Build (`-Static`)

If you prefer a single static executable without `lifted.dll`:

```powershell
.\scripts\prepare.ps1 "C:\path\to\Spartan - Total Warrior (Europe).iso"
.\build.ps1 -Static
.\build\stw.exe
```

## 🎮 Controls & Hotkeys

All keyboard, mouse, and Xbox/XInput controller bindings can be customized in the Launcher. Default Windows controls:

| Action   | Default         |     | Action       | Default                                            |
| -------- | --------------- | --- | ------------ | -------------------------------------------------- |
| Move     | `W` `A` `S` `D` |     | Attack 1     | Left click                                         |
| Walk     | hold `Shift`    |     | Attack 2     | `Shift` + Left click                               |
| Jump     | `Space`         |     | Shield       | Right click                                        |
| Interact | `E`             |     | Rage moves   | `Ctrl` + Left click, `Ctrl` + `Shift` + Left click |
| Camera   | Mouse           |     | Zoom         | Scroll wheel                                       |
| Accept   | `Enter`         |     | Pause / back | `Esc`                                              |

**Live In-Game Hotkeys (Windows):**

- `F1` / `F2` — lower / raise internal resolution (`480p` / `720p` / `1080p` / `1440p` / `2160p`)
- `F3` — toggle FPS & adapter HUD in the title bar
- `F4` — cycle color & tone profile (`Original` → `Enhanced` → `Cinematic ACES` → `Vivid`)
- `F5` — toggle all post-processing filters ON/OFF (instant A/B comparison)
- `F6` — cycle anti-aliasing (`Off` → `FXAA 3.11` → `MSAA 2x/4x/8x` → hybrid combinations)
- `F7` — cycle AMD FidelityFX CAS sharpening (`Off` / `25%` / `50%` / `75%`)
- `F8` — toggle screen-space ray tracing
- `Ctrl+1` — toggle automatic health refill while alive
- `Ctrl+2` — toggle automatic power refill
- `Ctrl+3` — toggle unlimited arrows
- `F9` — release / recapture mouse cursor
- `F10` / `Alt+Enter` — toggle borderless fullscreen
- `Ctrl+Q` / `Alt+F4` — quit

**Optional graphics and cheats on Windows**

Open **Quality** for screen-space ray tracing or **Cheats** for individual refills. RecompLauncher also exposes these four switches. All start off and persist in the active profile. Hold Alt at startup to open the native launcher.

The Direct3D 11 shader traces short rays against the frame's depth buffer to add contact shadows and bounced light. It only sees on-screen geometry. Edges and HUD elements may show artifacts. High resolutions can reduce the frame rate. No DXR hardware or ReShade installation is required. F5 suspends the effect with the other filters.

Refills apply to the player during controller polls. Lethal hits and scripted deaths can still end a run. Turning a cheat off stops future refills and leaves current amounts intact. Normal game saves may retain resources acquired during play.

Full controller and input documentation: [docs/CONTROLS.md](docs/CONTROLS.md).

## ⚙️ How it works

```mermaid
flowchart LR
    A["Your PAL .iso"] --> B["discover & oovpa_match<br/>find ~28,300 functions"]
    B --> C["lift<br/>x86 to C"]
    C --> D["compile_lifted.py<br/>chunked parallel GCC/Clang -> lifted.dll"]
    E["Windows runtime<br/>Win32 · D3D11/HLSL · XInput · WinMM"] --> F(("Spartan<br/>Total Warrior"))
    D --> F
```

1. `tools/discover.py` identifies functions and jump tables inside `default.xbe`, and `tools/oovpa_match.py` matches Xbox XDK library symbols using OOVPA signatures.
2. `tools/lift.py` statically translates x86 instructions (integer, x87, SSE, MMX) into portable C, replacing hardware-facing XDK calls with HLE handlers (`runtime/`).
3. `tools/compile_lifted.py` splits the generated C source into manageable chunks and compiles/links `lifted.dll` (or static objects).
4. `runtime/` implements the Xbox kernel, flat 4 GB memory map + aliasing, NV2A → Direct3D 11 / HLSL SM 5.0 graphics, software DirectSound mixer, Win32 Raw Input, and XInput controllers.

## 📚 Documentation

- [docs/BUILDING.md](docs/BUILDING.md) — build system, preparation pipeline, troubleshooting
- [docs/CONTROLS.md](docs/CONTROLS.md) — keyboard, mouse, and controller guide
- [docs/WIDESCREEN.md](docs/WIDESCREEN.md) — 16:9 projection & HUD aspect handling
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — lifter & runtime internals
- [docs/DEBUGGING.md](docs/DEBUGGING.md) — environment variables, logs, and diagnostics
- [docs/STATUS.md](docs/STATUS.md) — game compatibility status

## 🤝 Contributing

Contributions are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md) first: **never commit any copyrighted game file, `.iso`, `.xbe`, lifted C output, or compiled game DLL**.

## 📄 License

This repository's code is released into the **public domain** under the [Unlicense](LICENSE) (covering only this repository's code, never the game). Third-party material (Capstone, XbSymbolDatabase OOVPA) keeps its own licenses; see [THIRD_PARTY.md](THIRD_PARTY.md).

---

<p align="center"><sub>Original macOS project by <a href="https://github.com/ze-castro">ze-castro</a> (<a href="https://github.com/ze-castro/spartan-total-warrior-recomp">upstream repo</a>) · Windows x86_64 port & enhancements · Fan project, not affiliated with the game's owners.</sub></p>
