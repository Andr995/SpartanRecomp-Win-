# Prepares your own copy of Spartan: Total Warrior (PAL .iso or extracted folder) on Windows:
#   game/            extracted disc files
#   analysis/        function map and library symbols of default.xbe
#   build/lifted.c   x86 machine code translated to C
#
# Usage: .\scripts\prepare.ps1 "C:\path\to\Spartan - Total Warrior (Europe).iso"
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Source
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

& "$PSScriptRoot\setup.ps1"
& "$PSScriptRoot\fetch_oovpa.ps1"

$Py = ".venv\Scripts\python.exe"
if (-not (Test-Path "game\default.xbe")) {
    New-Item -ItemType Directory -Force -Path "game" | Out-Null
    if (Test-Path $Source -PathType Container) {
        Write-Host "Copying $Source -> game/"
        Copy-Item -Recurse -Force "$Source\*" "game\"
    } else {
        Write-Host "Extracting disc image -> game/"
        & $Py -I tools/xiso_extract.py $Source game
        if ($LASTEXITCODE -ne 0) { throw "xiso_extract.py failed" }
    }
}
if (-not (Test-Path "game\default.xbe")) {
    throw "No default.xbe found in game/: verify that you selected the Xbox PAL disc."
}

New-Item -ItemType Directory -Force -Path "analysis", "build" | Out-Null
Write-Host "== Finding functions in default.xbe"
& $Py -I tools/discover.py game/default.xbe analysis
if ($LASTEXITCODE -ne 0) { throw "discover.py failed" }

Write-Host "== Naming Xbox library functions"
& $Py tools/oovpa_match.py game/default.xbe analysis/libsyms.json
if ($LASTEXITCODE -ne 0) { throw "oovpa_match.py failed" }

Write-Host "== Translating x86 to C (a few minutes)"
& $Py -I tools/lift.py game/default.xbe analysis/functions.json build/lifted.c
if ($LASTEXITCODE -ne 0) { throw "lift.py failed" }

Write-Host "== Generating XDK library and kernel tables"
& $Py tools/gen_libstubs.py game/default.xbe build/lifted.c.json build/libstubs.c
if ($LASTEXITCODE -ne 0) { throw "gen_libstubs.py failed" }
& $Py tools/gen_kernel.py game/default.xbe build/ktable.c
if ($LASTEXITCODE -ne 0) { throw "gen_kernel.py failed" }

Write-Host ""
Write-Host "Prepared! Now run:  .\build.ps1 -Static   (or launch .\build\stw.exe directly)"
