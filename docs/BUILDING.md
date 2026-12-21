# Building from Source (Windows x64)

## Zero-Setup Release Package (Recommended)

When you download **`SHSMRe-v0.1.0-Windows-x64.zip`** from GitHub Releases and open **`ShatteredMemoriesLauncher.exe`**, **no manual installation of Visual Studio, CMake, Git, or the Vulkan SDK is required**.

- `tools/ps2_recomp.exe` (open-source static recompiler, no game code) is pre-bundled.
- If Visual Studio 2022 + LunarG Vulkan SDK are already installed, the launcher uses them directly (`out/build/`).
- Otherwise, the launcher automatically downloads and caches a portable **`CMake 3.31.6 + Ninja 1.13.2 + llvm-mingw (Clang C++20)`** toolchain into `%LOCALAPPDATA%\SHSMRe\toolchain\`, fetches `Vulkan-Headers` / `raylib` / `imgui` as ZIP archives (no Git required), links against Windows' system `vulkan-1.dll`, and builds `ps2EntryRunner.exe` locally from your own `SLUS_218.99` dump (`out/build-mingw/`).

## Prerequisites (for Manual CLI Build)

- **Windows 10 (1903+)** or **Windows 11 (64-bit)**
- **Visual Studio 2022** with the **Desktop development with C++** workload (MSVC v143, Windows 10/11 SDK) — *or* the portable `llvm-mingw + Ninja` toolchain
- **CMake 3.21+** available in `PATH`
- **[LunarG Vulkan SDK](https://vulkan.lunarg.com/sdk/home)** (`VULKAN_SDK` environment variable set) when building with MSVC
- **Internet connection** on first configure (CMake fetches `raylib`, `imgui`, `Microsoft.Web.WebView2`, and prebuilt LGPL `FFmpeg` DLLs automatically)
- **Your own legal PS2 USA dump** of *Silent Hill: Shattered Memories* (`SLUS_218.99`, `4,812,944` bytes, SHA-256 `1F2A60A386E4A4550E5A3E30D0BF2C2F88B4BD81D29213914855C5CA8F9AC5A2`)

## Option A — Automated via `start-windows.bat` (Recommended)

1. Clone the repository:
   ```sh
   git clone https://github.com/Trejomonster/SHSMRe.git
   cd SHSMRe
   ```
2. Run **`start-windows.bat`**. It automatically configures and builds `ShatteredMemoriesLauncher.exe` under `launcher\build\Release\` and opens it.
3. In the launcher's **Configuration** tab, select your `.iso` / `.bin` image or extracted game folder containing `SLUS_218.99`.
4. Click **Prepare / Compile**. The launcher runs the full 4-stage pipeline:
   1. Verify `SLUS_218.99` SHA-256 and disc structure (`SYSTEM.CNF`, `DATA.ARC`, `IGC.ARC`, `MODULES/`, `MOVIES/`).
   2. Extract the disc into local `game_data/` (when an ISO is provided).
   3. Configure CMake, build `ps2_recomp.exe`, recompile `SLUS_218.99` into `ps2xRuntime/src/runner/`, and move generated headers into `ps2xRuntime/include/`.
   4. Re-configure CMake and compile `ps2EntryRunner.exe` (Release x64, AVX2, Vulkan).
5. Press **Play**.

## Option B — Manual CLI Build

```powershell
# 1. Configure root project
cmake -S . -B out/build -G "Visual Studio 17 2022" -A x64

# 2. Build the static recompiler
cmake --build out/build --config Release --target ps2_recomp -- /m

# 3. Copy launcher/recomp_config/config.toml to a working copy and replace:
#      __INPUT_ELF__     -> forward-slash path to your SLUS_218.99
#      __OUTPUT_DIR__    -> forward-slash path to ps2xRuntime/src/runner
#      __FUNCTIONS_CSV__ -> forward-slash path to launcher/recomp_config/functions.csv
./out/build/ps2xRecomp/Release/ps2_recomp.exe recomp_config_runtime.toml

# 4. Move generated headers into ps2xRuntime/include/
Move-Item -Force ps2xRuntime/src/runner/ps2_recompiled_functions.h ps2xRuntime/include/
Move-Item -Force ps2xRuntime/src/runner/ps2_recompiled_stubs.h ps2xRuntime/include/

# 5. Re-configure so CMake picks up the generated .cpp files, then build the game
cmake -S . -B out/build
cmake --build out/build --config Release --target ps2EntryRunner -- /m

# 6. Run with your verified SLUS_218.99
./out/build/ps2xRuntime/Release/ps2EntryRunner.exe "C:/path/to/game_data/SLUS_218.99"
```

## Troubleshooting

- **Missing `VULKAN_SDK`:** Install the LunarG Vulkan SDK and restart your terminal so `VULKAN_SDK` is visible.
- **Accented characters in Windows username / path:** Supported via UTF-8 wide-path conversion helpers (`launcher/src/path_utf8.h`). If CMake itself struggles with non-ASCII paths, clone the repo into a short ASCII path such as `C:\SHSMRe`.
- **SHA-256 mismatch during verification:** Ensure you are using an unmodified retail USA dump (`SLUS_218.99`). European (`SLES`) and Japanese builds use different code addresses and are not currently supported.
