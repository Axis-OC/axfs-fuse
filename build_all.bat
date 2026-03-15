@echo off
setlocal EnableDelayedExpansion
REM ═══════════════════════════════════════════════════════════════
REM  AxisOS AXFS FUSE Driver — Windows Build Script
REM
REM  Prerequisites:
REM    1. Visual Studio 2019+ (or Build Tools) with C++ workload
REM    2. WinFsp installed: https://winfsp.dev/rel/
REM       Default: C:\Program Files (x86)\WinFsp
REM    3. Run from "Developer Command Prompt for VS"
REM       (or x64 Native Tools Command Prompt)
REM
REM  Usage:
REM    build.bat              Build everything
REM    build.bat clean        Remove build artifacts
REM    build.bat fuse         Build only the FUSE driver
REM    build.bat tool         Build only the CLI tool
REM    build.bat release      Optimized build
REM    build.bat debug        Debug build with checked iterators
REM    build.bat help         Show this message
REM ═══════════════════════════════════════════════════════════════

REM ── Configuration ──────────────────────────────────────────────

set "SRC_DIR=."
set "BUILD_DIR=build"
set "BIN_DIR=bin"

set "LIB_SRC=%SRC_DIR%\axfs_lib.c"
set "FUSE_SRC=%SRC_DIR%\axfs_fuse.c"
set "TOOL_SRC=%SRC_DIR%\axfs_tool.c"

set "FUSE_BIN=%BIN_DIR%\axfs_mount.exe"
set "TOOL_BIN=%BIN_DIR%\axfs_tool.exe"
set "LIB_OBJ=%BUILD_DIR%\axfs_lib.obj"

REM ── WinFsp Detection ───────────────────────────────────────────

set "WINFSP_DIR="

for %%D in (
    "C:\Program Files (x86)\WinFsp"
    "C:\Program Files\WinFsp"
) do (
    if exist "%%~D\inc\fuse\fuse.h" (
        set "WINFSP_DIR=%%~D"
        goto :winfsp_found
    )
)

for /f "tokens=2*" %%A in (
    'reg query "HKLM\SOFTWARE\WOW6432Node\WinFsp" /v InstallDir 2^>nul'
) do (
    if exist "%%B\inc\fuse\fuse.h" (
        set "WINFSP_DIR=%%B"
        goto :winfsp_found
    )
)

echo [FAIL] WinFsp not found.
echo        Download from: https://winfsp.dev/rel/
exit /b 1

:winfsp_found

REM Detect architecture
set "ARCH=x64"
if "%VSCMD_ARG_TGT_ARCH%"=="x86" set "ARCH=x86"
if "%Platform%"=="x86" set "ARCH=x86"

if "%ARCH%"=="x64" (
    set "WINFSP_LIBFILE=winfsp-x64.lib"
) else (
    set "WINFSP_LIBFILE=winfsp-x86.lib"
)

REM ── Parse Target ───────────────────────────────────────────────

set "TARGET=%~1"
if "%TARGET%"=="" set "TARGET=all"

if /i "%TARGET%"=="help"   goto :show_help
if /i "%TARGET%"=="--help" goto :show_help
if /i "%TARGET%"=="-h"     goto :show_help
if /i "%TARGET%"=="clean"  goto :do_clean

REM ── Profile Selection (NO quotes in values yet) ────────────────

set "OPT_FLAGS=/O2 /DNDEBUG"
set "EXTRA_LINK="
set "PROFILE=default"

if /i "%TARGET%"=="release" (
    set "OPT_FLAGS=/O2 /DNDEBUG /GL"
    set "EXTRA_LINK=/LTCG"
    set "PROFILE=release"
)
if /i "%TARGET%"=="debug" (
    set "OPT_FLAGS=/Od /Zi /DDEBUG /RTC1 /MDd"
    set "EXTRA_LINK=/DEBUG"
    set "PROFILE=debug"
)

REM ── Assemble Final Flags (quotes applied ONCE, at the end) ─────

set CC=cl
set BASE_CFLAGS=/nologo /std:c11 /Zc:preprocessor /W3 /wd4996 /wd4244 /wd4305 /wd4267

goto :main

REM ── Help ───────────────────────────────────────────────────────

:show_help
echo.
echo   AxisOS AXFS Build System (Windows)
echo.
echo   Usage: build.bat [target]
echo.
echo   Targets:
echo     all       Build FUSE driver + CLI tool (default)
echo     fuse      Build only the FUSE driver
echo     tool      Build only the CLI tool
echo     release   Optimized build with LTO
echo     debug     Debug build with runtime checks
echo     clean     Remove build artifacts
echo     help      Show this message
echo.
echo   Prerequisites:
echo     - Visual Studio Developer Command Prompt
echo     - WinFsp: https://winfsp.dev/rel/
echo.
exit /b 0

REM ── Clean ──────────────────────────────────────────────────────

:do_clean
echo [INFO] Cleaning build artifacts...
if exist "%BUILD_DIR%" rd /s /q "%BUILD_DIR%"
if exist "%BIN_DIR%" rd /s /q "%BIN_DIR%"
echo [  OK] Clean complete
exit /b 0

REM ── Main Build ─────────────────────────────────────────────────

:main
echo.
echo   AxisOS AXFS Build System (Windows)
echo   ==================================
echo.

REM ── Check compiler ──
where %CC% >nul 2>nul
if errorlevel 1 (
    echo [FAIL] '%CC%' not found.
    echo        Run from "Developer Command Prompt for VS"
    exit /b 1
)

echo [  OK] Compiler:  %CC%
echo [  OK] WinFsp:    %WINFSP_DIR%
echo [  OK] Arch:      %ARCH% (%WINFSP_LIBFILE%)
echo [  OK] Profile:   %PROFILE%
echo.

REM ── Check source files ──
set "MISSING=0"
for %%F in (ctemplates.h axfs_lib.h axfs_lib.c axfs_fuse.c) do (
    if not exist "%SRC_DIR%\%%F" (
        echo [WARN] Missing: %%F
        set "MISSING=1"
    )
)
if "%MISSING%"=="1" (
    echo [FAIL] Source files missing.
    exit /b 1
)
echo [  OK] All source files present
echo.

REM ── Create directories ──
if not exist "%BUILD_DIR%" mkdir "%BUILD_DIR%"
if not exist "%BIN_DIR%" mkdir "%BIN_DIR%"

REM ── Build library object ──
echo [INFO] Compiling axfs_lib.c ...
%CC% %BASE_CFLAGS% %OPT_FLAGS% /I"%WINFSP_DIR%\inc\fuse" /c "%LIB_SRC%" /Fo"%LIB_OBJ%"
if errorlevel 1 (
    echo [FAIL] axfs_lib.c compilation failed
    exit /b 1
)
echo [  OK] Library object built

REM ── Build FUSE driver ──
if /i "%TARGET%"=="tool" goto :skip_fuse

echo [INFO] Compiling axfs_fuse.c ...
%CC% %BASE_CFLAGS% %OPT_FLAGS% /I"%WINFSP_DIR%\inc\fuse" "%FUSE_SRC%" "%LIB_OBJ%" /Fe"%FUSE_BIN%" /Fo"%BUILD_DIR%\axfs_fuse.obj" /link /LIBPATH:"%WINFSP_DIR%\lib" %WINFSP_LIBFILE% %EXTRA_LINK%
if errorlevel 1 (
    echo [FAIL] axfs_fuse.c compilation failed
    exit /b 1
)
echo [  OK] FUSE driver built: %FUSE_BIN%

:skip_fuse

REM ── Build CLI tool ──
if /i "%TARGET%"=="fuse" goto :skip_tool

if not exist "%TOOL_SRC%" (
    echo [WARN] axfs_tool.c not found — skipping CLI tool
    goto :skip_tool
)

echo [INFO] Compiling axfs_tool.c ...
%CC% %BASE_CFLAGS% %OPT_FLAGS% "%TOOL_SRC%" "%LIB_OBJ%" /Fe"%TOOL_BIN%" /Fo"%BUILD_DIR%\axfs_tool.obj" /link %EXTRA_LINK%
if errorlevel 1 (
    echo [FAIL] axfs_tool.c compilation failed
    exit /b 1
)
echo [  OK] CLI tool built: %TOOL_BIN%

:skip_tool

REM ── Clean up intermediate files ──
if exist *.obj del *.obj 2>nul
if exist "%BIN_DIR%\*.pdb" if /i not "%PROFILE%"=="debug" del "%BIN_DIR%\*.pdb" 2>nul

REM ── Summary ────────────────────────────────────────────────────

echo.
echo   =========================================
echo    Build Complete
echo   =========================================

if exist "%FUSE_BIN%" (
    for %%A in ("%FUSE_BIN%") do echo    FUSE driver:  %FUSE_BIN%  ^(%%~zA bytes^)
)
if exist "%TOOL_BIN%" (
    for %%A in ("%TOOL_BIN%") do echo    CLI tool:     %TOOL_BIN%  ^(%%~zA bytes^)
)

echo.
echo    Usage:
echo      %FUSE_BIN% disk.bin                   Mount all AXFS partitions
echo      %FUSE_BIN% disk.bin Z:                Mount first AXFS on Z:
if exist "%TOOL_BIN%" (
    echo      %TOOL_BIN% disk.bin info              Show volume info
    echo      %TOOL_BIN% disk.bin ls /               List root directory
)
echo.
echo    Unmount: Ctrl+C in the terminal, or close the window
echo.

exit /b 0