@echo off
setlocal EnableExtensions

title SHSMRe — Silent Hill: Shattered Memories PC Recomp
cd /d "%~dp0"

if exist "ShatteredMemoriesLauncher.exe" (
    echo [OK] Launching SHSMRe Launcher...
    start "" "ShatteredMemoriesLauncher.exe"
    exit /b 0
)

echo ============================================================
echo   SHSMRe — Silent Hill: Shattered Memories PC Recomp
echo   Bring Your Own Game: SLUS_218.99 (PS2 USA)
echo ============================================================
echo.

where cmake >nul 2>&1
if errorlevel 1 (
    echo [ERROR] CMake was not found in PATH.
    echo Please install CMake 3.21+ from https://cmake.org/download/
    echo and Visual Studio 2022 ^(Desktop development with C++^).
    echo.
    pause
    exit /b 1
)

if "%VULKAN_SDK%"=="" (
    echo [WARNING] VULKAN_SDK environment variable is not set.
    echo If building the runtime from source, please install the LunarG Vulkan SDK:
    echo   https://vulkan.lunarg.com/sdk/home
    echo.
)

if exist "out\build\ps2xRuntime\Release\ShatteredMemoriesLauncher.exe" (
    echo [OK] Launching SHSMRe Launcher...
    start "" "out\build\ps2xRuntime\Release\ShatteredMemoriesLauncher.exe"
    exit /b 0
)

if not exist "launcher\build\Release\ShatteredMemoriesLauncher.exe" (
    echo [1/2] Configuring ShatteredMemoriesLauncher with CMake...
    cmake -S launcher -B launcher\build -G "Visual Studio 17 2022" -A x64
    if errorlevel 1 (
        echo [ERROR] CMake configuration failed.
        pause
        exit /b 1
    )

    echo [2/2] Building ShatteredMemoriesLauncher ^(Release x64^)...
    cmake --build launcher\build --config Release
    if errorlevel 1 (
        echo [ERROR] Launcher build failed.
        pause
        exit /b 1
    )
)

echo [OK] Launching SHSMRe Launcher...
start "" "launcher\build\Release\ShatteredMemoriesLauncher.exe"
exit /b 0
