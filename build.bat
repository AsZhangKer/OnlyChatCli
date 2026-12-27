@echo off
rem Mistcraft Client - build script
rem Usage: build.bat              -> release (MinGW if present, otherwise MSVC)
rem        build.bat debug        -> debug with symbols
rem        build.bat msvc         -> force MSVC (Visual Studio C++ toolset)
rem        build.bat msvc debug   -> MSVC debug
rem        build.bat release      -> standalone release without diagnostics or chat export
rem        build.bat release upx  -> release, then compress the final exe with UPX
rem        build.bat noembed      -> do not embed the Go bridge (old two-file layout)
rem
rem Release build needs the Microsoft OAuth Client ID injected at build time,
rem not stored in source: set MISTCRAFT_CLIENT_ID in the environment, or put it
rem in build\client-id.local (git-ignored). The value is embedded into the
rem release binary and is never written back to source files.
rem
rem Single-file release: the Go protocol backend (bridge-go) is built with
rem -trimpath -ldflags "-s -w", wrapped into an RCDATA resource (BRIDGE_EXE) and
rem linked into build\mistcraft.exe. At runtime the frontend extracts it to
rem %LOCALAPPDATA%\Mistcraft\bin\bridge-<size>\mistcraft-bridge.exe (cached).
rem If an external res\bridge-777.exe or bridge\mistcraft-bridge.exe exists next
rem to the exe, that one is used instead (useful for development).
rem
rem Note: a running client keeps build\mistcraft.exe locked, so we build to a
rem temp file, rename the old exe to .old, then move the new one into place.
rem (Windows allows renaming a running exe, just not overwriting it.)
setlocal

cd /d "%~dp0"
if not exist build mkdir build

set "CFG=release"
set "FORCE_MSVC="
set "NOEMBED="
set "PUBLIC_RELEASE="
set "USE_UPX="
for %%A in (%*) do (
  if /i "%%A"=="debug" set "CFG=debug"
  if /i "%%A"=="msvc" set "FORCE_MSVC=1"
  if /i "%%A"=="noembed" set "NOEMBED=1"
  if /i "%%A"=="release" set "PUBLIC_RELEASE=1"
  if /i "%%A"=="upx" set "USE_UPX=1"
)

set "SRCS=src\main.cpp src\app.cpp src\app_mcp.cpp src\mcp.cpp src\config.cpp"
set "OUT=build\mistcraft.exe"
set "TMPOUT=build\mistcraft.tmp.exe"

set "RES_DIR=build"
set "DEFINE="
if defined PUBLIC_RELEASE (
  if defined NOEMBED (
    echo [ERROR] release requires the embedded backend.
    exit /b 1
  )
  set "CFG=release"
  set "FORCE_MSVC=1"
  set "RES_DIR=build\release-work"
  set "OUT=build\release\mistcraft.exe"
  set "TMPOUT=build\release-work\mistcraft.tmp.exe"
  set "DEFINE=/DMISTCRAFT_NO_LOG"
  if not exist "build\release" mkdir "build\release"
  if not exist "build\release-work" mkdir "build\release-work"
  if not defined MISTCRAFT_CLIENT_ID if exist "build\client-id.local" (
    for /f "usebackq delims=" %%I in ("build\client-id.local") do if not defined MISTCRAFT_CLIENT_ID set "MISTCRAFT_CLIENT_ID=%%I"
  )
  if not defined MISTCRAFT_CLIENT_ID (
    echo [ERROR] release build requires MISTCRAFT_CLIENT_ID.
    echo         set MISTCRAFT_CLIENT_ID=... or store it in build\client-id.local ^(git-ignored^).
    exit /b 1
  )
)
set "OLD=%OUT:.exe=.old.exe%"

rem ---------- build Go bridge (embedded payload) ----------
if defined NOEMBED goto SKIP_BRIDGE
set "GOEXE=C:\Program Files\Go\bin\go.exe"
if defined PUBLIC_RELEASE (
  if not exist "%GOEXE%" (
    where go >nul 2>nul || (echo [ERROR] Go is required for release. & exit /b 1)
    set "GOEXE=go.exe"
  )
  goto PUBLIC_BRIDGE
)
if exist "%GOEXE%" if exist "bridge-go\go.mod" (
  echo [BRIDGE] building Go backend ...
  pushd bridge-go
  "%GOEXE%" build -trimpath -ldflags "-s -w" -o "..\build\bridge-embed.exe" .
  if errorlevel 1 (
    popd
    exit /b 1
  )
  popd
  if exist "build\bridge-embed.exe" copy /y "build\bridge-embed.exe" "bridge\mistcraft-bridge.exe" >nul
)
if not exist "build\bridge-embed.exe" if exist "bridge\mistcraft-bridge.exe" copy /y "bridge\mistcraft-bridge.exe" "build\bridge-embed.exe" >nul
goto SKIP_BRIDGE

:PUBLIC_BRIDGE
pushd bridge-go || exit /b 1
"%GOEXE%" build -tags mistcraft_nolog -trimpath -ldflags "-s -w -X main.msaClientIDBuiltin=%MISTCRAFT_CLIENT_ID%" -o "..\%RES_DIR%\bridge-embed.exe" .
if errorlevel 1 (
  popd
  exit /b 1
)
popd
:SKIP_BRIDGE

if defined FORCE_MSVC goto MSVC
if not exist "C:\mingw64\bin\g++.exe" goto MSVC

rem ---------- MinGW-w64 (g++) ----------
set "MINGW=C:\mingw64\bin"
set "PATH=%MINGW%;%PATH%"

set "CXXFLAGS=-std=c++20 -Wall -Wextra -Wno-unused-parameter -Isrc -I."

if /i "%CFG%"=="debug" goto MINGW_DBG

echo [BUILD] MinGW release ...
g++ %CXXFLAGS% -O2 -DNDEBUG -ffunction-sections -fdata-sections -Wl,--gc-sections -static -s -o "%TMPOUT%" %SRCS% -lbcrypt -ladvapi32
goto MINGW_CHECK

:MINGW_DBG
echo [BUILD] MinGW debug ...
g++ %CXXFLAGS% -g -O0 -o "%TMPOUT%" %SRCS% -lbcrypt -ladvapi32

:MINGW_CHECK
if errorlevel 1 (
  echo.
  echo [FAILED] compile error
  if exist "%TMPOUT%" del /f /q "%TMPOUT%" >nul 2>nul
  exit /b 1
)
goto INSTALL

rem ---------- MSVC (Visual Studio C++ toolset) ----------
:MSVC
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo [ERROR] vswhere.exe not found. Install Visual Studio Build Tools
  echo         with the "Desktop development with C++" workload.
  exit /b 1
)
set "VSDIR="
for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%I"
if not defined VSDIR (
  echo [ERROR] no Visual Studio installation with C++ toolset found
  exit /b 1
)
echo [BUILD] MSVC toolchain: %VSDIR%
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
  echo [ERROR] vcvars64.bat failed
  exit /b 1
)

set "OBJ=%RES_DIR%\obj"
if not exist "%OBJ%" mkdir "%OBJ%"

rem ---------- embed Go bridge (RCDATA) and application icon ----------
set "RESARG="
set "ICON_SRC=%CD%\assets\mistcraft.ico"
set "HAS_BRIDGE_RES="
if defined NOEMBED goto CHECK_RES
if not exist "%RES_DIR%\bridge-embed.exe" goto CHECK_RES
set "HAS_BRIDGE_RES=1"
:CHECK_RES
if not defined HAS_BRIDGE_RES if not exist "%ICON_SRC%" goto SKIP_RES
set "RC=rc"
where rc >nul 2>nul
if errorlevel 1 if exist "%WindowsSdkVerBinPath%x64\rc.exe" set "RC=%WindowsSdkVerBinPath%x64\rc.exe"
if errorlevel 1 if exist "%WindowsSdkBinPath%x64\rc.exe" set "RC=%WindowsSdkBinPath%x64\rc.exe"
if exist "C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\rc.exe" set "RC=C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\rc.exe"
if exist "%ICON_SRC%" copy /y "%ICON_SRC%" "%RES_DIR%\app.ico" >nul
pushd "%RES_DIR%" || exit /b 1
if exist "bridge_res.rc" del /f /q "bridge_res.rc" >nul 2>nul
if defined HAS_BRIDGE_RES echo BRIDGE_EXE RCDATA "bridge-embed.exe" > bridge_res.rc
if exist "app.ico" echo 1 ICON "app.ico" >> bridge_res.rc
"%RC%" /nologo /fo "bridge_res.res" "bridge_res.rc"
if errorlevel 1 (
  popd
  echo [ERROR] Failed to build resource file.
  exit /b 1
)
popd
(
  set "RESARG=%RES_DIR%\bridge_res.res"
  echo [RES] backend and icon embedded into exe
)
:SKIP_RES

set "MSVCFLAGS=/nologo /std:c++20 /utf-8 /EHsc /MT /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS %DEFINE% /Isrc /I."
if /i "%CFG%"=="debug" goto MSVC_DBG

set "MSVCFLAGS=%MSVCFLAGS% /O2 /DNDEBUG"
set "MSVCLINK=/OPT:REF /OPT:ICF"
echo [BUILD] MSVC release ...
goto MSVC_BUILD

:MSVC_DBG
set "MSVCFLAGS=%MSVCFLAGS% /Od /Zi"
set "MSVCLINK=/DEBUG"
echo [BUILD] MSVC debug ...

:MSVC_BUILD
cl %MSVCFLAGS% /Fe:"%TMPOUT%" /Fo:"%OBJ%\\" %SRCS% /link %MSVCLINK% /SUBSYSTEM:CONSOLE user32.lib bcrypt.lib advapi32.lib %RESARG%
if errorlevel 1 (
  echo.
  echo [FAILED] compile error
  if exist "%TMPOUT%" del /f /q "%TMPOUT%" >nul 2>nul
  exit /b 1
)

rem ---------- put the exe in place ----------
:INSTALL
if exist "%OLD%" del /f /q "%OLD%" >nul 2>nul
if exist "%OUT%" move /y "%OUT%" "%OLD%" >nul 2>nul
move /y "%TMPOUT%" "%OUT%" >nul
if errorlevel 1 (
  echo.
  echo [ERROR] cannot replace %OUT%
  echo         close the running client and run build.bat again
  exit /b 1
)

echo.
echo [OK] %OUT%
for %%F in ("%OUT%") do echo      size: %%~zF bytes

if not defined USE_UPX goto CLEANUP
set "UPX_EXE="
if exist "build\tools\upx\upx.exe" set "UPX_EXE=build\tools\upx\upx.exe"
if defined UPX_EXE goto RUN_UPX
where upx >nul 2>nul
if errorlevel 1 (
  echo [ERROR] upx not found in PATH or build\tools\upx\upx.exe
  exit /b 1
)
set "UPX_EXE=upx"
:RUN_UPX
echo [UPX] compressing %OUT% ...
"%UPX_EXE%" --best --lzma "%OUT%"
if errorlevel 1 (
  echo [ERROR] UPX compression failed
  exit /b 1
)
for %%F in ("%OUT%") do echo      packed size: %%~zF bytes

:CLEANUP
del /f /q "%OLD%" >nul 2>nul
endlocal
