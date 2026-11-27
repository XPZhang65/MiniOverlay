@echo off
setlocal
cd /d "%~dp0"

set "LOCAL_ZIG=tools\zig-x86_64-windows-0.17.1\zig.exe"
set "COMMON_FLAGS=-Os -s -Wall -Wextra -Wl,--subsystem,windows"
set "LIBS=-ladvapi32 -lpdh -luser32 -lgdi32 -lshell32"

if exist "%LOCAL_ZIG%" (
    "%LOCAL_ZIG%" cc -target x86_64-windows-gnu %COMMON_FLAGS% overlay.c -o MiniOverlay.exe %LIBS%
    exit /b
)

where zig >nul 2>&1
if not errorlevel 1 (
    zig cc -target x86_64-windows-gnu %COMMON_FLAGS% overlay.c -o MiniOverlay.exe %LIBS%
    exit /b
)

where gcc >nul 2>&1
if not errorlevel 1 (
    gcc -U_WIN32_WINNT -D_WIN32_WINNT=0x0A00 -UWINVER -DWINVER=0x0A00 -static-libgcc %COMMON_FLAGS% overlay.c -o MiniOverlay.exe %LIBS%
    exit /b
)

where cl >nul 2>&1
if not errorlevel 1 (
    cl /nologo /O1 /W3 /std:c11 /utf-8 /DUNICODE /D_UNICODE overlay.c /Fe:MiniOverlay.exe ^
        /link /SUBSYSTEM:WINDOWS advapi32.lib pdh.lib user32.lib gdi32.lib shell32.lib
    exit /b
)

echo No supported C compiler found. Install Zig, MinGW-w64 (gcc), or Visual Studio Build Tools (cl).
exit /b 1
