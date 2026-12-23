# Builds a clean, portable Windows x64 release archive:
#   build\SpartanRecomp-Win-v<VERSION>-windows-x64.zip
#
# Contains ONLY the native Windows runtime, launcher, and translation tools (zero game assets or code).
# Users provide their own PAL Xbox disc image (.iso) or extracted game folder on first run.
param(
    [string]$Version = "",
    [string]$CC = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

if (-not $Version) {
    $Version = (Get-Content "VERSION" -Raw).Trim()
}
$Version = $Version.TrimStart("v")

if (-not $CC) {
    if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) {
        $cand = @(
            "C:\msys64\mingw64\bin",
            "C:\ProgramData\mingw64\mingw64\bin",
            "C:\Program Files (x86)\Simply Fortran 3\mingw-w64\bin"
        ) | Where-Object { Test-Path "$_\gcc.exe" } | Select-Object -First 1
        if ($cand) { $env:PATH = "$cand;$env:PATH" }
    }
    $cmd = Get-Command gcc -ErrorAction SilentlyContinue
    if (-not $cmd) { $cmd = Get-Command clang -ErrorAction SilentlyContinue }
    if (-not $cmd) { throw "No C compiler (gcc or clang) found in PATH." }
    $CC = $cmd.Source
}

Write-Host "== Building Windows x64 runtime (stw.exe + libstw.dll.a)"
& "$Root\build.ps1" -CC $CC
if ($LASTEXITCODE -ne 0) { throw "build.ps1 failed" }

Write-Host "== Fetching OOVPA signature database"
& "$Root\scripts\fetch_oovpa.ps1"
if ($LASTEXITCODE -ne 0) { throw "fetch_oovpa.ps1 failed" }

$StageRoot = Join-Path $Root "build\release_stage"
$PkgDir = Join-Path $StageRoot "SpartanRecomp-Win"
if (Test-Path $PkgDir) { Remove-Item -LiteralPath $PkgDir -Recurse -Force }
New-Item -ItemType Directory -Force -Path $PkgDir | Out-Null

Write-Host "== Staging portable Windows release folder -> $PkgDir"
Copy-Item -Force "build\stw.exe" "$PkgDir\stw.exe"
Copy-Item -Force "build\libstw.dll.a" "$PkgDir\libstw.dll.a"
Copy-Item -Force "LICENSE" "$PkgDir\LICENSE"
Copy-Item -Force "THIRD_PARTY.md" "$PkgDir\THIRD_PARTY.md"
Copy-Item -Force "README.md" "$PkgDir\README.md"

# Copy tools/ (excluding __pycache__ and *.pyc)
$ToolsDst = Join-Path $PkgDir "tools"
New-Item -ItemType Directory -Force -Path $ToolsDst | Out-Null
Get-ChildItem "tools" -Recurse | Where-Object {
    $_.FullName -notmatch '\\__pycache__(\\|$)' -and $_.Extension -ne '.pyc'
} | ForEach-Object {
    $rel = $_.FullName.Substring((Resolve-Path "tools").Path.Length).TrimStart('\')
    $dst = Join-Path $ToolsDst $rel
    if ($_.PSIsContainer) {
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
    } else {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        Copy-Item -Force $_.FullName $dst
    }
}

# Copy runtime/ (headers, data, gametables.c needed by first-run lifted.dll compiler; exclude harness.c)
$RtDst = Join-Path $PkgDir "runtime"
New-Item -ItemType Directory -Force -Path $RtDst | Out-Null
Get-ChildItem "runtime" -Recurse | Where-Object {
    $_.FullName -notmatch '\\__pycache__(\\|$)' -and $_.Name -ne 'harness.c' -and $_.Extension -ne '.pyc'
} | ForEach-Object {
    $rel = $_.FullName.Substring((Resolve-Path "runtime").Path.Length).TrimStart('\')
    $dst = Join-Path $RtDst $rel
    if ($_.PSIsContainer) {
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
    } else {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        Copy-Item -Force $_.FullName $dst
    }
}

# Include fetch_oovpa.ps1 as fallback
New-Item -ItemType Directory -Force -Path "$PkgDir\scripts" | Out-Null
Copy-Item -Force "scripts\fetch_oovpa.ps1" "$PkgDir\scripts\fetch_oovpa.ps1"

# Pre-bundle capstone wheel for offline first-run setup (best effort)
$Py = if (Test-Path ".venv\Scripts\python.exe") { ".venv\Scripts\python.exe" } else { "python" }
$VendorDst = Join-Path $PkgDir "vendor"
New-Item -ItemType Directory -Force -Path $VendorDst | Out-Null
$prevEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
& $Py -m pip download --quiet --disable-pip-version-check --no-deps --only-binary=:all: -d $VendorDst "capstone>=5.0" 2>$null
$ErrorActionPreference = $prevEap
if ((Get-ChildItem $VendorDst -ErrorAction SilentlyContinue).Count -eq 0) {
    Write-Host "Note: could not pre-download capstone wheel (first-run will install from PyPI)."
    Remove-Item -Force $VendorDst
}

# Compute deterministic 12-char build_id.txt from tools/ and runtime/
$sha = [System.Security.Cryptography.SHA256]::Create()
$sb = New-Object System.Text.StringBuilder
$files = Get-ChildItem $ToolsDst, $RtDst -File -Recurse | Sort-Object FullName
foreach ($f in $files) {
    $rel = $f.FullName.Substring($PkgDir.Length + 1).Replace('\', '/')
    $fh = (Get-FileHash -Algorithm SHA256 -Path $f.FullName).Hash.ToLowerInvariant()
    [void]$sb.Append("$fh  $rel`n")
}
$bytes = [System.Text.Encoding]::UTF8.GetBytes($sb.ToString())
$buildId = ([System.BitConverter]::ToString($sha.ComputeHash($bytes)).Replace("-", "").ToLowerInvariant()).Substring(0, 12)
Set-Content -Path "$PkgDir\build_id.txt" -Value $buildId -Encoding ASCII
Write-Host "Build ID: $buildId"

# Match stw_lifted_path() so losing the DLL or changing builds triggers setup again.
$manifest = Get-Content -LiteralPath "recomplauncher.json" -Raw -Encoding UTF8 | ConvertFrom-Json
$xbeId = (Get-Content "runtime\data\supported_xbe.sha256" -Raw).Trim().Substring(0, 8)
$manifest.prepare.done += "{data}/lifted/$xbeId-$buildId/lifted.dll"
[IO.File]::WriteAllText("$PkgDir\recomplauncher.json", ($manifest | ConvertTo-Json -Depth 16))

# Safety check: verify zero game-derived or stray files exist in the package
$Forbidden = Get-ChildItem $PkgDir -Recurse -File | Where-Object {
    $_.Name -like "lifted*" -or
    $_.Extension -in @(".xbe", ".iso", ".log", ".bak") -or
    $_.Name -eq "functions.json" -or
    $_.Name -like "ReShade*" -or
    $_.Name -like "dlss5*"
}
if ($Forbidden) {
    throw "Forbidden files found in release staging: $($Forbidden.FullName -join ', ')"
}

$OutZip = Join-Path $Root "build\SpartanRecomp-Win-v$Version-windows-x64.zip"
if (Test-Path $OutZip) { Remove-Item -Force $OutZip }
Write-Host "== Creating release archive -> $OutZip"
Compress-Archive -Path "$PkgDir\*" -DestinationPath $OutZip -CompressionLevel Optimal

# Check the archive itself, including the exact case and layout read by RecompLauncher.
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::OpenRead($OutZip)
try {
    foreach ($entry in @("recomplauncher.json", "stw.exe", "libstw.dll.a", "tools/lift.py", "build_id.txt")) {
        if (-not $archive.GetEntry($entry)) { throw "Missing release file: $entry" }
    }
} finally {
    $archive.Dispose()
}

$zipInfo = Get-Item $OutZip
Write-Host "Built: $($zipInfo.FullName) ($([math]::Round($zipInfo.Length / 1MB, 2)) MB)"
