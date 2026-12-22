#include "settings_io.h"
#include "json_util.h"
#include "path_utf8.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#include <intrin.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace
{
    std::filesystem::path getCurrentExePath()
    {
        std::wstring buf(4096, L'\0');
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        buf.resize(len);
        return std::filesystem::path(buf);
    }

    int sanitizeTargetFps(int fps)
    {
        if (fps <= 0) return 0;
        if (fps <= 60) return 60;
        if (fps <= 90) return 90;
        if (fps <= 120) return 120;
        if (fps <= 144) return 144;
        if (fps <= 165) return 165;
        return 240;
    }

    std::string wideToUtf8(const std::wstring &w)
    {
        if (w.empty())
            return "";
        const int sz = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(sz), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), sz, nullptr, nullptr);
        return out;
    }

    std::wstring utf8ToWide(const std::string &s)
    {
        if (s.empty())
            return L"";
        const int sz = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring out(static_cast<size_t>(sz), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), sz);
        return out;
    }
}

std::string findCmakeExecutable()
{
    wchar_t found[4096]{};
    if (SearchPathW(nullptr, L"cmake.exe", nullptr, 4096, found, nullptr) > 0)
        return pathu::wideToUtf8(found);

    const wchar_t *candidates[] = {
        L"C:\\Program Files\\CMake\\bin\\cmake.exe",
        L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\Common7\\IDE\\CommonExtensions\\Microsoft\\CMake\\CMake\\bin\\cmake.exe",
    };
    std::error_code ec;
    for (const wchar_t *p : candidates)
    {
        if (std::filesystem::exists(p, ec))
            return pathu::wideToUtf8(p);
    }

    // Check WinGet Kitware CMake location
    wchar_t localApp[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localApp)))
    {
        std::filesystem::path wg = std::filesystem::path(localApp) / "Microsoft" / "WinGet" / "Packages";
        if (std::filesystem::exists(wg, ec))
        {
            for (const auto &entry : std::filesystem::directory_iterator(wg, ec))
            {
                if (pathu::toUtf8(entry.path().filename()).find("Kitware.CMake") != std::string::npos)
                {
                    for (const auto &sub : std::filesystem::recursive_directory_iterator(entry.path(), ec))
                    {
                        if (sub.path().filename() == L"cmake.exe")
                            return pathu::toUtf8(sub.path());
                    }
                }
            }
        }
    }
    return "";
}

LauncherPaths detectLauncherPaths()
{
    LauncherPaths p{};
    p.exePath = getCurrentExePath();
    p.exeDir = p.exePath.parent_path();

    std::error_code ec;
    // Search upward from exeDir for repo root containing ps2xRuntime & ps2xRecomp
    std::filesystem::path cur = p.exeDir;
    for (int i = 0; i < 6; ++i)
    {
        if (std::filesystem::exists(cur / "ps2xRuntime" / "CMakeLists.txt", ec) &&
            std::filesystem::exists(cur / "ps2xRecomp" / "CMakeLists.txt", ec))
        {
            p.repoRoot = cur;
            break;
        }
        if (!cur.has_parent_path() || cur.parent_path() == cur)
            break;
        cur = cur.parent_path();
    }

    // Determine runtimeDir
    if (std::filesystem::exists(p.exeDir / "ps2EntryRunner.exe", ec) ||
        std::filesystem::exists(p.exeDir / "SDL2.dll", ec))
    {
        p.runtimeDir = p.exeDir;
        // If running from a self-contained portable package (not out/build/.../Release), run in end-user mode
        if (p.exeDir.filename() != "Release")
            p.repoRoot.clear();
    }
    else if (!p.repoRoot.empty() &&
             std::filesystem::exists(p.repoRoot / "out" / "build" / "ps2xRuntime" / "Release", ec))
    {
        p.runtimeDir = p.repoRoot / "out" / "build" / "ps2xRuntime" / "Release";
    }
    else if (!p.repoRoot.empty())
    {
        p.runtimeDir = p.repoRoot / "out" / "build" / "ps2xRuntime" / "Release";
    }
    else
    {
        p.runtimeDir = p.exeDir;
    }

    p.runnerExe = p.runtimeDir / "ps2EntryRunner.exe";
    if (!p.repoRoot.empty())
    {
        p.recompExe = p.repoRoot / "out" / "build" / "ps2xRecomp" / "Release" / "ps2_recomp.exe";
        if (!std::filesystem::exists(p.recompExe, ec))
            p.recompExe = p.exeDir / "ps2_recomp.exe";
        p.recompConfigDir = p.repoRoot / "launcher" / "recomp_config";
    }
    else
    {
        p.recompExe = p.exeDir / "ps2_recomp.exe";
        p.recompConfigDir = p.exeDir / "recomp_config";
    }

    p.gameDataDir = p.runtimeDir / "game_data";
    p.settingsIni = p.runtimeDir / "pc_settings.ini";
    p.launcherJson = p.runtimeDir / "launcher_settings.json";
    p.lastRunLog = p.runtimeDir / "last_run.log";
    return p;
}

HardwareInfo detectHardwareInfo()
{
    HardwareInfo hw{};
    hw.monitorW = GetSystemMetrics(SM_CXSCREEN);
    hw.monitorH = GetSystemMetrics(SM_CYSCREEN);
    if (hw.monitorW <= 0) hw.monitorW = 1920;
    if (hw.monitorH <= 0) hw.monitorH = 1080;
    hw.monitorHz = 60;
    {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 500)
        {
            hw.monitorHz = std::clamp(static_cast<int>(dm.dmDisplayFrequency), 60, 240);
        }
    }

    // CPU brand & AVX2 via __cpuid
    int regs[4]{};
    __cpuid(regs, 0x80000000);
    if (static_cast<unsigned>(regs[0]) >= 0x80000004u)
    {
        char brand[49]{};
        __cpuid(reinterpret_cast<int *>(brand + 0), 0x80000002);
        __cpuid(reinterpret_cast<int *>(brand + 16), 0x80000003);
        __cpuid(reinterpret_cast<int *>(brand + 32), 0x80000004);
        std::string b(brand);
        while (!b.empty() && b.front() == ' ') b.erase(b.begin());
        while (!b.empty() && b.back() == ' ') b.pop_back();
        hw.cpuName = b;
    }
    __cpuid(regs, 0);
    if (regs[0] >= 7)
    {
        int ext[4]{};
        __cpuidex(ext, 7, 0);
        hw.hasAvx2 = (ext[1] & (1 << 5)) != 0;
    }

    // DXGI GPU enumeration
    IDXGIFactory1 *factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))) && factory)
    {
        IDXGIAdapter1 *adapter = nullptr;
        SIZE_T bestVram = 0;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)))
            {
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 && desc.DedicatedVideoMemory >= bestVram)
                {
                    bestVram = desc.DedicatedVideoMemory;
                    hw.gpuName = wideToUtf8(desc.Description);
                    hw.gpuVramMb = static_cast<uint32_t>(desc.DedicatedVideoMemory / (1024ull * 1024ull));
                }
            }
            adapter->Release();
        }
        factory->Release();
    }
    if (hw.gpuName.empty())
        hw.gpuName = "GPU Vulkan";

    hw.hasCmake = !findCmakeExecutable().empty();
    std::error_code ec;
    hw.hasVs2022 = std::filesystem::exists("C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\MSBuild\\Current\\Bin\\MSBuild.exe", ec) ||
                   std::filesystem::exists("C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\MSBuild\\Current\\Bin\\MSBuild.exe", ec) ||
                   std::filesystem::exists("C:\\Program Files\\Microsoft Visual Studio\\2022\\Enterprise\\MSBuild\\Current\\Bin\\MSBuild.exe", ec);
    return hw;
}

PcSettings loadPcSettings(const std::filesystem::path &iniPath)
{
    PcSettings s{};
    std::ifstream ifs(iniPath);
    if (!ifs)
    {
        switch (PRIMARYLANGID(GetUserDefaultUILanguage()))
        {
        case LANG_SPANISH:    s.gameLang = "es"; break;
        case LANG_PORTUGUESE: s.gameLang = "pt"; break;
        case LANG_FRENCH:     s.gameLang = "fr"; break;
        case LANG_GERMAN:     s.gameLang = "de"; break;
        case LANG_JAPANESE:   s.gameLang = "ja"; break;
        default:              s.gameLang = "en"; break;
        }
        return s;
    }

    std::string line;
    while (std::getline(ifs, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        if (key == "fullscreen") s.fullscreen = (std::atoi(val.c_str()) != 0);
        else if (key == "window_res_idx") s.windowResIdx = std::clamp(std::atoi(val.c_str()), 0, 3);
        else if (key == "internal_res_idx") s.internalResIdx = std::clamp(std::atoi(val.c_str()), 0, 5);
        else if (key == "vsync") s.vsync = (std::atoi(val.c_str()) != 0);
        else if (key == "aspect_mode") s.aspectMode = std::clamp(std::atoi(val.c_str()), 0, 4);
        else if (key == "tex_filter_mode") s.texFilterMode = std::clamp(std::atoi(val.c_str()), 0, 2);
        else if (key == "aniso_level")
        {
            const int a = std::atoi(val.c_str());
            s.anisoLevel = (a == 1 || a == 4 || a == 8 || a == 16) ? a : 4;
        }
        else if (key == "fxaa") s.fxaa = (std::atoi(val.c_str()) != 0);
        else if (key == "cas_sharpness") s.casSharpness = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.0f, 1.0f);
        else if (key == "gamma") s.gamma = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.80f, 1.30f);
        else if (key == "contrast") s.contrast = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.80f, 1.30f);
        else if (key == "saturation") s.saturation = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.50f, 1.50f);
        else if (key == "color_temp") s.colorTemp = std::clamp(static_cast<float>(std::atof(val.c_str())), -1.0f, 1.0f);
        else if (key == "bloom_level") s.bloomLevel = 5;
        else if (key == "shadow_softness") s.shadowSoftness = std::clamp(std::atoi(val.c_str()), 0, 2);
        else if (key == "static_filter") s.staticFilter = std::clamp(std::atoi(val.c_str()), 0, 10);
        else if (key == "gameplay_fov_offset") s.gameplayFovOffset = std::clamp(std::atoi(val.c_str()), -15, 35);
        else if (key == "target_fps") s.targetFps = sanitizeTargetFps(std::atoi(val.c_str()));
        else if (key == "show_perf_hud") s.showPerfHud = (std::atoi(val.c_str()) != 0);
        else if (key == "phone_audio_device") s.phoneAudioDevice = val;
        else if (key == "phone_call_vol") s.phoneCallVol = std::clamp(std::atoi(val.c_str()), 0, 10);
        else if (key == "voicenote_audio_device") s.voiceNoteAudioDevice = val;
        else if (key == "voicenote_vol") s.voiceNoteVol = std::clamp(std::atoi(val.c_str()), 0, 10);
        else if (key == "master_volume") s.masterVolume = std::clamp(std::atoi(val.c_str()), 0, 10);
        else if (key == "ds_lightbar") s.dsLightbar = (std::atoi(val.c_str()) != 0);
        else if (key == "enemy_static_ds") s.enemyStaticDs = (std::atoi(val.c_str()) != 0);
        else if (key == "mouse_look") s.mouseLook = true;
        else if (key == "mouse_sens") s.mouseSens = std::clamp(std::atoi(val.c_str()), 1, 10);
        else if (key == "mouse_invert_y") s.mouseInvertY = (std::atoi(val.c_str()) != 0);
        else if (key == "skip_intro") s.skipIntro = (std::atoi(val.c_str()) != 0);
        else if (key == "kb_move_up") s.kbMoveUp = std::atoi(val.c_str());
        else if (key == "kb_move_down") s.kbMoveDown = std::atoi(val.c_str());
        else if (key == "kb_move_left") s.kbMoveLeft = std::atoi(val.c_str());
        else if (key == "kb_move_right") s.kbMoveRight = std::atoi(val.c_str());
        else if (key == "kb_sprint") s.kbSprint = std::atoi(val.c_str());
        else if (key == "kb_slow_walk") s.kbSlowWalk = std::atoi(val.c_str());
        else if (key == "kb_interact") s.kbInteract = std::atoi(val.c_str());
        else if (key == "kb_interact_alt") s.kbInteractAlt = std::atoi(val.c_str());
        else if (key == "kb_interact_alt2") s.kbInteractAlt2 = std::atoi(val.c_str());
        else if (key == "kb_flashlight") s.kbFlashlight = std::atoi(val.c_str());
        else if (key == "kb_look_behind") s.kbLookBehind = std::atoi(val.c_str());
        else if (key == "kb_phone") s.kbPhone = std::atoi(val.c_str());
        else if (key == "kb_zoom") s.kbZoom = std::atoi(val.c_str());
        else if (key == "kb_phone_up") s.kbPhoneUp = std::atoi(val.c_str());
        else if (key == "kb_phone_down") s.kbPhoneDown = std::atoi(val.c_str());
        else if (key == "kb_phone_left") s.kbPhoneLeft = std::atoi(val.c_str());
        else if (key == "kb_phone_right") s.kbPhoneRight = std::atoi(val.c_str());
        else if (key == "kb_pause") s.kbPause = std::atoi(val.c_str());
        else if (key == "kb_cancel") s.kbCancel = std::atoi(val.c_str());
        else if (key == "game_lang")
        {
            std::string low = val;
            for (char &ch : low)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (!low.empty())
                s.gameLang = low;
        }
        else if (!key.empty())
        {
            s.preservedKeys.emplace_back(key, val);
        }
    }
    return s;
}

bool savePcSettings(const std::filesystem::path &iniPath, const PcSettings &s)
{
    std::vector<std::pair<std::string, std::string>> extraKeys = s.preservedKeys;

    std::error_code ec;
    std::filesystem::create_directories(iniPath.parent_path(), ec);
    std::ofstream ofs(iniPath, std::ios::trunc);
    if (!ofs)
        return false;
    ofs << "fullscreen=" << (s.fullscreen ? 1 : 0) << "\n";
    ofs << "window_res_idx=" << std::clamp(s.windowResIdx, 0, 3) << "\n";
    ofs << "internal_res_idx=" << std::clamp(s.internalResIdx, 0, 5) << "\n";
    ofs << "vsync=" << (s.vsync ? 1 : 0) << "\n";
    ofs << "aspect_mode=" << std::clamp(s.aspectMode, 0, 4) << "\n";
    ofs << "tex_filter_mode=" << std::clamp(s.texFilterMode, 0, 2) << "\n";
    ofs << "aniso_level=" << s.anisoLevel << "\n";
    ofs << "fxaa=" << (s.fxaa ? 1 : 0) << "\n";
    ofs << "cas_sharpness=" << std::clamp(s.casSharpness, 0.0f, 1.0f) << "\n";
    ofs << "gamma=" << std::clamp(s.gamma, 0.80f, 1.30f) << "\n";
    ofs << "contrast=" << std::clamp(s.contrast, 0.80f, 1.30f) << "\n";
    ofs << "saturation=" << std::clamp(s.saturation, 0.50f, 1.50f) << "\n";
    ofs << "color_temp=" << std::clamp(s.colorTemp, -1.0f, 1.0f) << "\n";
    ofs << "bloom_level=5\n";
    ofs << "shadow_softness=" << std::clamp(s.shadowSoftness, 0, 2) << "\n";
    ofs << "static_filter=" << std::clamp(s.staticFilter, 0, 10) << "\n";
    ofs << "gameplay_fov_offset=" << std::clamp(s.gameplayFovOffset, -15, 35) << "\n";
    ofs << "target_fps=" << sanitizeTargetFps(s.targetFps) << "\n";
    ofs << "show_perf_hud=" << (s.showPerfHud ? 1 : 0) << "\n";
    ofs << "phone_audio_device=" << s.phoneAudioDevice << "\n";
    ofs << "phone_call_vol=" << std::clamp(s.phoneCallVol, 0, 10) << "\n";
    ofs << "voicenote_audio_device=" << s.voiceNoteAudioDevice << "\n";
    ofs << "voicenote_vol=" << std::clamp(s.voiceNoteVol, 0, 10) << "\n";
    ofs << "master_volume=" << std::clamp(s.masterVolume, 0, 10) << "\n";
    ofs << "ds_lightbar=" << (s.dsLightbar ? 1 : 0) << "\n";
    ofs << "enemy_static_ds=" << (s.enemyStaticDs ? 1 : 0) << "\n";
    ofs << "mouse_look=1\n";
    ofs << "mouse_sens=" << std::clamp(s.mouseSens, 1, 10) << "\n";
    ofs << "mouse_invert_y=" << (s.mouseInvertY ? 1 : 0) << "\n";
    ofs << "skip_intro=" << (s.skipIntro ? 1 : 0) << "\n";
    ofs << "kb_move_up=" << s.kbMoveUp << "\n";
    ofs << "kb_move_down=" << s.kbMoveDown << "\n";
    ofs << "kb_move_left=" << s.kbMoveLeft << "\n";
    ofs << "kb_move_right=" << s.kbMoveRight << "\n";
    ofs << "kb_sprint=" << s.kbSprint << "\n";
    ofs << "kb_slow_walk=" << s.kbSlowWalk << "\n";
    ofs << "kb_interact=" << s.kbInteract << "\n";
    ofs << "kb_interact_alt=" << s.kbInteractAlt << "\n";
    ofs << "kb_interact_alt2=" << s.kbInteractAlt2 << "\n";
    ofs << "kb_flashlight=" << s.kbFlashlight << "\n";
    ofs << "kb_look_behind=" << s.kbLookBehind << "\n";
    ofs << "kb_phone=" << s.kbPhone << "\n";
    ofs << "kb_zoom=" << s.kbZoom << "\n";
    ofs << "kb_phone_up=" << s.kbPhoneUp << "\n";
    ofs << "kb_phone_down=" << s.kbPhoneDown << "\n";
    ofs << "kb_phone_left=" << s.kbPhoneLeft << "\n";
    ofs << "kb_phone_right=" << s.kbPhoneRight << "\n";
    ofs << "kb_pause=" << s.kbPause << "\n";
    ofs << "kb_cancel=" << s.kbCancel << "\n";
    ofs << "game_lang=" << (s.gameLang.empty() ? "es" : s.gameLang) << "\n";
    for (const auto &kv : extraKeys)
    {
        if (!kv.first.empty())
            ofs << kv.first << "=" << kv.second << "\n";
    }
    return static_cast<bool>(ofs);
}

std::vector<std::string> listAudioOutputDevices()
{
    std::vector<std::string> out;
    IMMDeviceEnumerator *enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator));
    if (FAILED(hr) || !enumerator)
        return out;

    IMMDeviceCollection *collection = nullptr;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) && collection)
    {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i)
        {
            IMMDevice *dev = nullptr;
            if (FAILED(collection->Item(i, &dev)) || !dev)
                continue;
            IPropertyStore *props = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props)
            {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) &&
                    pv.vt == VT_LPWSTR && pv.pwszVal != nullptr)
                {
                    const std::string name = wideToUtf8(pv.pwszVal);
                    if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end())
                        out.push_back(name);
                }
                PropVariantClear(&pv);
                props->Release();
            }
            dev->Release();
        }
        collection->Release();
    }
    enumerator->Release();
    return out;
}

std::string getDefaultAudioOutputDevice()
{
    std::string out;
    IMMDeviceEnumerator *enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator));
    if (FAILED(hr) || !enumerator)
        return out;

    IMMDevice *dev = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev)
    {
        IPropertyStore *props = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props)
        {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) &&
                pv.vt == VT_LPWSTR && pv.pwszVal != nullptr)
            {
                out = wideToUtf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
            props->Release();
        }
        dev->Release();
    }
    enumerator->Release();
    return out;
}

bool isDualSenseAudioDeviceConnected()
{
    const auto devs = listAudioOutputDevices();
    for (const auto &d : devs)
    {
        std::string low = d;
        for (char &c : low)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low.find("dualsense") != std::string::npos ||
            low.find("wireless controller") != std::string::npos)
            return true;
    }
    return false;
}

LauncherConfig loadLauncherConfig(const std::filesystem::path &jsonPath)
{
    LauncherConfig cfg{};
    std::ifstream ifs(jsonPath, std::ios::binary);
    if (!ifs)
        return cfg;
    std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    cfg.gameSourcePath = jsonu::extractString(txt, "gameSourcePath");
    cfg.gameSourceKind = jsonu::extractString(txt, "gameSourceKind");
    cfg.gameDataDir = jsonu::extractString(txt, "gameDataDir");
    cfg.verifiedSha256 = jsonu::extractString(txt, "verifiedSha256");
    cfg.animatedBg = jsonu::extractBool(txt, "animatedBg", true);
    cfg.showConsole = jsonu::extractBool(txt, "showConsole", false);

    if (!cfg.gameDataDir.empty())
    {
        std::error_code ec;
        const std::filesystem::path gd = pathu::fromUtf8(cfg.gameDataDir);
        if (!std::filesystem::exists(gd, ec) && jsonPath.has_parent_path())
        {
            const std::filesystem::path localGd = jsonPath.parent_path() / "game_data";
            if (std::filesystem::exists(localGd, ec))
                cfg.gameDataDir = pathu::toUtf8(localGd);
        }
    }
    return cfg;
}

bool saveLauncherConfig(const std::filesystem::path &jsonPath, const LauncherConfig &cfg)
{
    std::error_code ec;
    std::filesystem::create_directories(jsonPath.parent_path(), ec);
    std::ofstream ofs(jsonPath, std::ios::binary | std::ios::trunc);
    if (!ofs)
        return false;
    ofs << "{\n";
    ofs << "  \"gameSourcePath\": " << jsonu::quote(cfg.gameSourcePath) << ",\n";
    ofs << "  \"gameSourceKind\": " << jsonu::quote(cfg.gameSourceKind) << ",\n";
    ofs << "  \"gameDataDir\": " << jsonu::quote(cfg.gameDataDir) << ",\n";
    ofs << "  \"verifiedSha256\": " << jsonu::quote(cfg.verifiedSha256) << ",\n";
    ofs << "  \"animatedBg\": " << (cfg.animatedBg ? "true" : "false") << ",\n";
    ofs << "  \"showConsole\": " << (cfg.showConsole ? "true" : "false") << "\n";
    ofs << "}\n";
    return static_cast<bool>(ofs);
}

namespace
{
    std::filesystem::path slotBinPath(const std::filesystem::path &dir, int idx)
    {
        if (idx == 0)
            return dir / "savestate.bin";
        return dir / ("savestate_slot" + std::to_string(idx) + ".bin");
    }
}

std::vector<SaveSlotInfo> listSaveSlots(const std::filesystem::path &runtimeDir)
{
    std::vector<SaveSlotInfo> out;
    out.reserve(10u);
    std::error_code ec;
    for (int i = 0; i < 10; ++i)
    {
        SaveSlotInfo s{};
        s.index = i;
        std::filesystem::path bin = slotBinPath(runtimeDir, i);
        // Also check savestate_slot0.bin if savestate.bin doesn't exist
        if (i == 0 && !std::filesystem::exists(bin, ec))
        {
            std::filesystem::path alt = runtimeDir / "savestate_slot0.bin";
            if (std::filesystem::exists(alt, ec))
                bin = alt;
        }
        s.exists = std::filesystem::exists(bin, ec) && std::filesystem::is_regular_file(bin, ec);
        if (s.exists)
        {
            s.sizeBytes = static_cast<uint64_t>(std::filesystem::file_size(bin, ec));
            const auto ftime = std::filesystem::last_write_time(bin, ec);
            if (!ec)
            {
                const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                    ftime - decltype(ftime)::clock::now() + std::chrono::system_clock::now());
                const std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
                std::tm tmLocal{};
                if (localtime_s(&tmLocal, &tt) == 0)
                {
                    char buf[32]{};
                    std::snprintf(buf, sizeof(buf), "%02d/%02d/%04d %02d:%02d",
                                  tmLocal.tm_mday, tmLocal.tm_mon + 1, tmLocal.tm_year + 1900,
                                  tmLocal.tm_hour, tmLocal.tm_min);
                    s.dateStr = buf;
                }
            }
        }
        std::filesystem::path txtPath = bin;
        txtPath += L".txt";
        std::ifstream ifs(txtPath, std::ios::binary);
        if (ifs)
        {
            std::getline(ifs, s.label);
            if (!s.label.empty() && s.label.back() == '\r')
                s.label.pop_back();
        }
        if (s.label.empty())
            s.label = "Ranura " + std::to_string(i + 1);
        out.push_back(std::move(s));
    }
    return out;
}

bool deleteSaveSlot(const std::filesystem::path &runtimeDir, int idx)
{
    if (idx < 0 || idx >= 10)
        return false;
    std::error_code ec;
    std::filesystem::path bin = slotBinPath(runtimeDir, idx);
    if (idx == 0 && !std::filesystem::exists(bin, ec))
        bin = runtimeDir / "savestate_slot0.bin";
    std::filesystem::remove(bin, ec);
    std::filesystem::path txtPath = bin;
    txtPath += L".txt";
    std::filesystem::remove(txtPath, ec);
    return true;
}

bool renameSaveSlot(const std::filesystem::path &runtimeDir, int idx, const std::string &newLabel)
{
    if (idx < 0 || idx >= 10)
        return false;
    std::error_code ec;
    std::filesystem::path bin = slotBinPath(runtimeDir, idx);
    if (idx == 0 && !std::filesystem::exists(bin, ec))
        bin = runtimeDir / "savestate_slot0.bin";
    std::filesystem::path txt = bin;
    txt += L".txt";
    std::ofstream ofs(txt, std::ios::binary | std::ios::trunc);
    if (!ofs)
        return false;
    ofs.write(newLabel.data(), static_cast<std::streamsize>(newLabel.size()));
    return static_cast<bool>(ofs);
}

bool createDesktopShortcut(const std::filesystem::path &exePath,
                           const std::filesystem::path &workDir,
                           std::string &outError)
{
    wchar_t desktopDir[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desktopDir)))
    {
        outError = "No se pudo obtener la ruta del Escritorio.";
        return false;
    }

    std::filesystem::path lnkPath = std::filesystem::path(desktopDir) / L"Silent Hill Shattered Memories (PC).lnk";
    IShellLinkW *psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void **>(&psl));
    if (FAILED(hr) || !psl)
    {
        outError = "No se pudo crear IShellLinkW.";
        return false;
    }

    psl->SetPath(exePath.wstring().c_str());
    psl->SetWorkingDirectory(workDir.wstring().c_str());
    psl->SetDescription(L"Silent Hill: Shattered Memories - Recompilacion Nativa PC (Vulkan)");
    psl->SetIconLocation(exePath.wstring().c_str(), 0);

    IPersistFile *ppf = nullptr;
    hr = psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void **>(&ppf));
    if (SUCCEEDED(hr) && ppf)
    {
        hr = ppf->Save(lnkPath.wstring().c_str(), TRUE);
        ppf->Release();
    }
    psl->Release();
    if (FAILED(hr))
    {
        outError = "No se pudo guardar el acceso directo en el Escritorio.";
        return false;
    }
    return true;
}
