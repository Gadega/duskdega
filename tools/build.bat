@echo off
rem Duskdega build (Windows). Expects, next to this repo's root:
rem   .ps3-sdk\ps3-sdk-v0.28.8-windows-x86_64\   (PS3DK release zip, extracted)
rem   .ps3-sdk\cmake-*\bin\cmake.exe or cmake on PATH, ninja on PATH
rem   sources from tools\setup.sh
rem Output: Duskdega.pkg and EBOOT.BIN in the repo root.
setlocal
cd /D "%~dp0.."
set "ROOT=%CD%"
set "PS3DK=%ROOT%\.ps3-sdk\ps3-sdk-v0.28.8-windows-x86_64"
set "PS3DEV=%PS3DK%"
set "PATH=%PS3DK%\bin;%PS3DK%\ppu\bin;%PS3DK%\spu\bin;%PATH%"

if not exist build-ps3-rsx\build.ninja (
    cmake -S ps3 -B build-ps3-rsx -G Ninja -DCMAKE_BUILD_TYPE=Release -DDUSKLIGHT_BOOTSTRAP_FRAMES=1800 ^
        "-DCMAKE_TOOLCHAIN_FILE=%PS3DK%/cmake/ps3-ppu-toolchain.cmake" || exit /b 1
)
cmake --build build-ps3-rsx --target dusklight_ps3_bootstrap dusklight_ps3_bootstrap_pkg --parallel || exit /b 1
copy /Y "build-ps3-rsx\dusklight_ps3_bootstrap.pkg" "Duskdega.pkg" >nul
copy /Y "build-ps3-rsx\pkg\USRDIR\EBOOT.BIN" "EBOOT.BIN" >nul
echo Built Duskdega.pkg
