@echo off
cd /d "%~dp0"
if not exist "build\stw.exe" (
    echo Building Spartan: Total Warrior Recomp for Windows...
    call "%~dp0build.bat"
    if errorlevel 1 pause & exit /b 1
)
start "" /D "%~dp0build" "%~dp0build\stw.exe" %*
