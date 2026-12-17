# Sets up the Python environment (.venv) and verifies the Windows C toolchain.
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

$cc = Get-Command gcc -ErrorAction SilentlyContinue
if (-not $cc) { $cc = Get-Command clang -ErrorAction SilentlyContinue }
if (-not $cc) {
    throw "Neither gcc nor clang was found in PATH. Install MinGW-w64 (x86_64) or LLVM/Clang."
}

$py = Get-Command python -ErrorAction SilentlyContinue
if (-not $py) { throw "Python 3 not found in PATH." }

if (-not (Test-Path ".venv\Scripts\python.exe")) {
    python -m venv .venv
}
& ".venv\Scripts\python.exe" -m pip install --quiet "capstone>=5.0"
Write-Host "ok: .venv ready ($(& '.venv\Scripts\python.exe' --version)), compiler: $($cc.Source)"
