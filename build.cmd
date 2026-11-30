@echo off
rem Builds VidBox (Release): the engine (VidBoxCore.dll, CMake) and the app (Avalonia, .NET) into build\app\VidBox.exe
rem   build.cmd            normal build (uses this checkout's SDK at run time; needs .NET 10 installed to run)
rem   build.cmd --release  standalone build in build-release\, packaged to dist\VidBox-<version>-win64.zip
rem Works from any checkout location: Visual Studio, vcpkg, CUDA and .NET are located at run time.
setlocal
cd /d "%~dp0"

set "BUILD_DIR=build"
set "CMAKE_EXTRA="
set "PACKAGE="
set "SELF_CONTAINED=false"
if /i "%~1"=="--release" (
  set "BUILD_DIR=build-release"
  set "CMAKE_EXTRA=-DVIDBOX_USE_LOCAL_SDK=OFF"
  set "PACKAGE=1"
  set "SELF_CONTAINED=true"
) else if not "%~1"=="" (
  echo Usage: build.cmd [--release]
  exit /b 1
)

rem --- .NET SDK (the app is an Avalonia UI): checked first so a missing SDK fails fast ---
set "DOTNET="
for /f "delims=" %%i in ('where dotnet 2^>nul') do if not defined DOTNET set "DOTNET=%%i"
if not defined DOTNET if exist "%ProgramFiles%\dotnet\dotnet.exe" set "DOTNET=%ProgramFiles%\dotnet\dotnet.exe"
if not defined DOTNET (
  echo ERROR: .NET SDK not found. Install the .NET 10 SDK: winget install Microsoft.DotNet.SDK.10
  exit /b 1
)
"%DOTNET%" --list-sdks | findstr /b "10." >nul || (
  echo ERROR: The .NET 10 SDK is required. Install it: winget install Microsoft.DotNet.SDK.10
  exit /b 1
)

rem --- Visual Studio (any edition: Community/Professional/Enterprise/BuildTools) ---
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo ERROR: vswhere.exe not found. Install Visual Studio 2022 or the VS 2022 Build Tools with the C++ workload.
  exit /b 1
)
set "VSROOT="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT (
  echo ERROR: No Visual Studio install with the C++ x64 tools was found.
  exit /b 1
)
rem vcvars/vcpkg call vswhere by bare name, so put it on PATH.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

rem --- CUDA: prefer the machine-wide value (a stale per-shell value can point at an old toolkit) ---
for /f "delims=" %%i in ('powershell -NoProfile -Command "[Environment]::GetEnvironmentVariable('CUDA_PATH','Machine')"') do if not "%%i"=="" set "CUDA_PATH=%%i"
if not exist "%CUDA_PATH%\bin\nvcc.exe" (
  echo ERROR: CUDA Toolkit not found. Install it, or set CUDA_PATH to its folder.
  exit /b 1
)
set "PATH=%CUDA_PATH%\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%ProgramFiles%\CMake\bin;%PATH%"

rem --- vcpkg: VCPKG_ROOT if set (vcvars sets it for the VS-bundled copy), else the VS-bundled one ---
set "VCPKG_EXE="
if defined VCPKG_ROOT if exist "%VCPKG_ROOT%\vcpkg.exe" set "VCPKG_EXE=%VCPKG_ROOT%\vcpkg.exe"
if not defined VCPKG_EXE if exist "%VSROOT%\VC\vcpkg\vcpkg.exe" set "VCPKG_EXE=%VSROOT%\VC\vcpkg\vcpkg.exe"
if not defined VCPKG_EXE (
  echo ERROR: vcpkg not found. Add the "vcpkg package manager" component in the VS Installer, or set VCPKG_ROOT.
  exit /b 1
)

rem libdatachannel (WebRTC audio from the GLKVM). The first run builds OpenSSL and takes a while.
if not exist vcpkg_installed\x64-windows-static-md\share\libdatachannel (
  "%VCPKG_EXE%" install --triplet x64-windows-static-md --x-install-root="%~dp0vcpkg_installed" || exit /b 1
)

rem A build folder copied from another checkout/machine keeps that location's absolute paths
rem in CMakeCache.txt. Throw it away if it was configured for a different source folder.
if exist %BUILD_DIR%\CMakeCache.txt (
  powershell -NoProfile -Command "$m = Select-String -Path '%BUILD_DIR%\CMakeCache.txt' -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$'; if (-not $m) { exit 1 }; $a = [IO.Path]::GetFullPath($m.Matches[0].Groups[1].Value).TrimEnd('\'); $b = [IO.Path]::GetFullPath('.').TrimEnd('\'); if ($a -ine $b) { exit 1 }"
  if errorlevel 1 (
    echo Build folder was configured for a different location; reconfiguring from scratch.
    rmdir /s /q %BUILD_DIR%
  )
)

if not exist %BUILD_DIR%\build.ninja (
  cmake -S . -B %BUILD_DIR% -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CUDA_COMPILER="%CUDA_PATH%\bin\nvcc.exe" %CMAKE_EXTRA% || exit /b 1
)
cmake --build %BUILD_DIR% || exit /b 1

rem --- The app: published next to a copy of VidBoxCore.dll and the FFmpeg DLLs ---
rem Release builds are self-contained (users need no .NET install); a stale folder is cleared first.
if defined PACKAGE if exist %BUILD_DIR%\app rmdir /s /q %BUILD_DIR%\app
set "DOTNET_CLI_TELEMETRY_OPTOUT=1"
set "DOTNET_NOLOGO=1"
"%DOTNET%" publish ui\VidBox.UI\VidBox.UI.csproj -c Release -r win-x64 --self-contained %SELF_CONTAINED% ^
  -p:NativeBuildDir="%~dp0%BUILD_DIR%" -p:DebugType=None -o %BUILD_DIR%\app -v q || exit /b 1
echo.
echo Built: %~dp0%BUILD_DIR%\app\VidBox.exe

if defined PACKAGE (
  echo Packaging...
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\package.ps1" -BuildDir "%~dp0%BUILD_DIR%" -OutDir "%~dp0dist" || exit /b 1
)
