#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct PcSettings
{
    bool fullscreen = false;
    int windowResIdx = 0;      // 0: 1280x720, 1: 1600x900, 2: 1920x1080, 3: 2560x1440
    int internalResIdx = 5;    // 0: Nativa, 1: 1366x768, 2: 1920x1080, 3: 2560x1440, 4: 3840x2160, 5: AUTO
    bool vsync = false;
    int aspectMode = 0;        // 0: 16:9 WIDE, 1: 4:3 CLASSIC, 2: STRETCH, 3: 21:9 ULTRA, 4: 32:9 SUPER
    int texFilterMode = 1;     // 0: PS2 NATIVE, 1: BILINEAR, 2: NEAREST
    int anisoLevel = 16;       // 1, 4, 8, 16
    bool fxaa = true;
    float casSharpness = 0.0f; // 0.0 .. 1.0
    float gamma = 1.0f;        // 0.80 .. 1.30
    float contrast = 1.0f;     // 0.80 .. 1.30
    float saturation = 1.0f;   // 0.50 .. 1.50
    float colorTemp = 0.0f;    // -1.0 .. +1.0
    int bloomLevel = 5;        // 0 .. 10 (5 = default)
    int shadowSoftness = 0;    // 0: OFF, 1: LOW, 2: HIGH
    int staticFilter = 10;     // 0 .. 10 (0=off, 10=default PS2)
    int gameplayFovOffset = 0; // -15 .. +35
    int targetFps = 0;         // 0 = AUTO (Monitor Hz), or 60, 90, 120, 144, 165, 240
    bool showPerfHud = false;
    std::string phoneAudioDevice;     // "" = AUTO (DualSense), "MAIN" = Main Speakers, or exact WASAPI device name
    int phoneCallVol = 5;             // 0..10 (5 = baseline, 6..10 = boost)
    std::string voiceNoteAudioDevice; // "" = AUTO (DualSense), "MAIN" = Main Speakers, or exact WASAPI device name
    int voiceNoteVol = 5;             // 0..10 (5 = baseline, 6..10 = boost)
    int masterVolume = 10;            // 0..10
    bool dsLightbar = true;
    bool enemyStaticDs = true;
    bool mouseLook = true;
    int mouseSens = 5;                // 1..10
    bool mouseInvertY = false;
    bool skipIntro = false;
    int kbMoveUp = 87;          // W
    int kbMoveDown = 83;        // S
    int kbMoveLeft = 65;        // A
    int kbMoveRight = 68;       // D
    int kbSprint = 340;         // L-Shift
    int kbSlowWalk = 341;       // L-Ctrl
    int kbInteract = 69;        // E
    int kbInteractAlt = 257;    // Enter
    int kbInteractAlt2 = 32;    // Space
    int kbFlashlight = 81;      // Q
    int kbLookBehind = 67;      // C
    int kbPhone = 258;          // Tab
    int kbZoom = -2;            // Mouse Right
    int kbPhoneUp = 265;        // Up Arrow
    int kbPhoneDown = 264;      // Down Arrow
    int kbPhoneLeft = 263;      // Left Arrow
    int kbPhoneRight = 262;     // Right Arrow
    int kbPause = 256;          // Esc
    int kbCancel = 259;         // Backspace
    std::string gameLang = "es";
    std::vector<std::pair<std::string, std::string>> preservedKeys;
};

struct LauncherConfig
{
    std::string gameSourcePath; // ISO or extracted folder chosen by user
    std::string gameSourceKind; // "iso" or "folder"
    std::string gameDataDir;    // Verified game_data folder passed to ps2EntryRunner.exe
    std::string verifiedSha256;
    bool animatedBg = true;
    bool showConsole = false;
};

struct LauncherPaths
{
    std::filesystem::path exePath;
    std::filesystem::path exeDir;
    std::filesystem::path repoRoot;        // Empty if portable standalone install
    std::filesystem::path runtimeDir;      // Directory containing ps2EntryRunner.exe & pc_settings.ini
    std::filesystem::path runnerExe;       // ps2EntryRunner.exe
    std::filesystem::path recompExe;       // ps2_recomp.exe
    std::filesystem::path recompConfigDir; // launcher/recomp_config
    std::filesystem::path gameDataDir;     // <runtimeDir>/game_data
    std::filesystem::path settingsIni;     // <runtimeDir>/pc_settings.ini
    std::filesystem::path launcherJson;    // <runtimeDir>/launcher_settings.json
    std::filesystem::path lastRunLog;      // <runtimeDir>/last_run.log
};

struct HardwareInfo
{
    std::string gpuName;
    uint32_t gpuVramMb = 0u;
    std::string cpuName;
    bool hasAvx2 = false;
    int monitorW = 1920;
    int monitorH = 1080;
    int monitorHz = 60;
    bool hasCmake = false;
    bool hasVs2022 = false;
};

struct SaveSlotInfo
{
    int index = 0;
    bool exists = false;
    std::string label;
    std::string dateStr;
    uint64_t sizeBytes = 0u;
};

LauncherPaths detectLauncherPaths();
HardwareInfo detectHardwareInfo();

PcSettings loadPcSettings(const std::filesystem::path &iniPath);
bool savePcSettings(const std::filesystem::path &iniPath, const PcSettings &s);

LauncherConfig loadLauncherConfig(const std::filesystem::path &jsonPath);
bool saveLauncherConfig(const std::filesystem::path &jsonPath, const LauncherConfig &cfg);

std::vector<SaveSlotInfo> listSaveSlots(const std::filesystem::path &runtimeDir);
bool deleteSaveSlot(const std::filesystem::path &runtimeDir, int idx);
bool renameSaveSlot(const std::filesystem::path &runtimeDir, int idx, const std::string &newLabel);

bool createDesktopShortcut(const std::filesystem::path &exePath,
                           const std::filesystem::path &workDir,
                           std::string &outError);

std::string findCmakeExecutable();
std::vector<std::string> listAudioOutputDevices();
std::string getDefaultAudioOutputDevice();
bool isDualSenseAudioDeviceConnected();
