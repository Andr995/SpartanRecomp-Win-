# Native Windows build script for Spartan: Total Warrior Recomp (Direct3D 11 + Win32 + XInput + WinMM).
#
# Usage:
#   .\build.ps1            Builds build\stw.exe (launcher + runtime, prepares & loads lifted.dll from your ISO on first run)
#   .\build.ps1 -Static    Developer build: links build\lifted.c directly into build\stw.exe (after scripts\prepare.ps1)
param(
    [switch]$Static,
    [string]$CC = ""
)

$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

if (-not $CC) {
    $cmd = Get-Command gcc -ErrorAction SilentlyContinue
    if (-not $cmd) { $cmd = Get-Command clang -ErrorAction SilentlyContinue }
    if (-not $cmd) { throw "No C compiler (gcc or clang) found in PATH." }
    $CC = $cmd.Source
}

$Build = "build"
New-Item -ItemType Directory -Force -Path $Build | Out-Null

$TargetExe = (Resolve-Path (Join-Path $PSScriptRoot "$Build\stw.exe") -ErrorAction SilentlyContinue).Path
if ($TargetExe) {
    Get-Process stw -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $TargetExe } | ForEach-Object {
        Write-Host "Stopping running build\stw.exe (PID $($_.Id)) before rebuilding..."
        Stop-Process -Id $_.Id -Force
        Start-Sleep -Milliseconds 300
    }
}

$Sha = (Get-Content "runtime\data\supported_xbe.sha256" -Raw).Trim()
Set-Content -Path "$Build\xbe_id.h" -Value "#define STW_XBE_SHA256 `"$Sha`"" -Encoding ASCII
# A checkout has no packaged build_id.txt. Invalidate the local DLL after lifter changes.
$LiftId = (Get-FileHash "tools\lift.py" -Algorithm SHA256).Hash.Substring(0, 8).ToLowerInvariant()
Add-Content -Path "$Build\xbe_id.h" -Value "#define STW_DEV_BUILD_ID `"dev-$LiftId`"" -Encoding ASCII

$RtSrcs = @(
    "runtime/main.c",
    "runtime/kernel.c",
    "runtime/kobj.c",
    "runtime/kfile.c",
    "runtime/lib.c",
    "runtime/nv2a.c",
    "runtime/xapi.c",
    "runtime/audio.c",
    "runtime/display.c",
    "runtime/display_win32.c",
    "runtime/input_win32.c",
    "runtime/pad_win32.c",
    "runtime/gpu_d3d11.c",
    "runtime/vsh_hlsl.c",
    "runtime/psh_hlsl.c",
    "runtime/xiso.c",
    "runtime/paths.c",
    "runtime/gamelib.c",
    "runtime/prepare_win32.c"
)

$CFlags = @("-w", "-ffp-contract=off", "-D_FILE_OFFSET_BITS=64", "-I", "runtime", "-I", $Build, "-O2", "-g")
$Libs = @("-mwindows", "-static", "-Wl,--stack,16777216", "-ld3d11", "-ldxgi", "-ld3dcompiler_47", "-lwinmm", "-lgdi32", "-lcomctl32", "-lcomdlg32", "-lshell32", "-lole32", "-luuid")

$ResObjs = @()
if ((Test-Path "runtime\stw.rc") -and (Test-Path "assets\stw.ico")) {
    $wr = Get-Command windres -ErrorAction SilentlyContinue
    if (-not $wr) { $wr = Get-Command llvm-windres -ErrorAction SilentlyContinue }
    if ($wr) {
        & $wr.Source -I . "runtime/stw.rc" -O coff -o "$Build\stw_res.o"
        if ($LASTEXITCODE -ne 0) { throw "Failed compiling runtime/stw.rc" }
        $ResObjs = @("$Build\stw_res.o")
    }
}

if ($Static) {
    if (-not (Test-Path "$Build\lifted.c")) {
        throw "build\lifted.c not found. Run .\scripts\prepare.ps1 <disc.iso> first, or omit -Static to build the standalone app."
    }
    $Py = ".venv\Scripts\python.exe"
    if (-not (Test-Path $Py)) {
        $pyCmd = Get-Command python -ErrorAction SilentlyContinue
        if (-not $pyCmd) { throw "Python 3 not found." }
        $Py = $pyCmd.Source
    }
    Write-Host "== Compiling build/lifted.c in chunks -> $Build\lifted_chunks"
    & $Py -u "tools/compile_lifted.py" `
        --cc $CC `
        --lifted "$Build\lifted.c" `
        --out-dir "$Build\lifted_chunks" `
        --include "runtime" `
        --include $Build `
        --static `
        --out-rsp "$Build\lifted_chunks\objs.rsp"
    if ($LASTEXITCODE -ne 0) { throw "Failed compiling lifted.c chunks" }

    Write-Host "== Compiling runtime/gametables.c -> build/gametables.o"
    & $CC -w -ffp-contract=off -DSTW_STATIC -I runtime -I $Build -O1 -c "runtime/gametables.c" -o "$Build\gametables.o"
    if ($LASTEXITCODE -ne 0) { throw "Failed compiling gametables.c" }

    Write-Host "== Linking static developer build -> $Build\stw.exe"
    & $CC @CFlags -DSTW_RUNTIME -DSTW_STATIC -o "$Build\stw.exe" @RtSrcs @ResObjs "$Build\ktable.c" "$Build\libstubs.c" "@$Build/lifted_chunks/objs.rsp" "$Build\gametables.o" @Libs
    if ($LASTEXITCODE -ne 0) { throw "Failed linking static stw.exe" }
} else {
    Write-Host "== Building standalone Windows runtime -> $Build\stw.exe (+ $Build\libstw.dll.a)"
    & $CC @CFlags -DSTW_RUNTIME `
        "-Wl,--export-all-symbols" `
        "-Wl,--out-implib,$Build/libstw.dll.a" `
        -o "$Build\stw.exe" @RtSrcs @ResObjs @Libs
    if ($LASTEXITCODE -ne 0) { throw "Failed building stw.exe" }
}

Write-Host "Built: $Build\stw.exe"
