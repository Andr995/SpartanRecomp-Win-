# Downloads the Xbox library signature database (OOVPA) from Cxbx-Reloaded's XbSymbolDatabase into tools/oovpa/.
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

$Commit = "e0034721ef1bcb683917f70ccbce9d2a80ccc9ae"
if ((Test-Path "tools\oovpa\OOVPA.h") -and (Test-Path "tools\oovpa\D3D8")) {
    Write-Host "tools/oovpa already present"
    exit 0
}

$Tmp = Join-Path $env:TEMP ("stw_oovpa_" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path "$Tmp\x" | Out-Null
try {
    git init --quiet "$Tmp\x"
    git -C "$Tmp\x" fetch --quiet --depth 1 https://github.com/Cxbx-Reloaded/XbSymbolDatabase.git $Commit
    git -C "$Tmp\x" checkout --quiet FETCH_HEAD
    New-Item -ItemType Directory -Force -Path "tools\oovpa" | Out-Null
    foreach ($d in @("D3D8", "DSound", "Xapi", "XGraphic")) {
        Copy-Item -Recurse -Force "$Tmp\x\src\OOVPADatabase\$d" "tools\oovpa\"
    }
    Copy-Item -Force "$Tmp\x\src\OOVPADatabase\OOVPA.h", "$Tmp\x\src\OOVPADatabase\D3D8_OOVPA.c" "tools\oovpa\"
    Copy-Item -Force "$Tmp\x\LICENSE" "tools\oovpa\LICENSE-XbSymbolDatabase"
    Write-Host "ok: tools/oovpa fetched (XbSymbolDatabase $Commit)"
} finally {
    if (Test-Path $Tmp) { Remove-Item -Recurse -Force $Tmp }
}
