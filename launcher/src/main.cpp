#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl.h>
#include <WebView2.h>

#include "json_util.h"
#include "path_utf8.h"
#include "pipeline.h"
#include "resource.h"
#include "settings_io.h"
#include "verifier.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

namespace
{
    constexpr UINT WM_APP_POST_JSON = WM_APP + 101;
    constexpr const wchar_t *kWindowClass = L"ShsmLauncherWndClass";
    constexpr const wchar_t *kWindowTitle = L"Silent Hill: Shattered Memories · PC Recomp Launcher";

    struct AppState
    {
        HWND hwnd = nullptr;
        ComPtr<ICoreWebView2Controller> webController;
        ComPtr<ICoreWebView2> webView;

        LauncherPaths paths;
        HardwareInfo hw;
        PcSettings pc;
        LauncherConfig cfg;

        std::atomic<bool> pipelineRunning{false};
        std::atomic<bool> pipelineCancel{false};
        std::atomic<bool> gameRunning{false};

        std::mutex msgMutex;
        std::queue<std::string> pendingToWeb;
    };

    AppState g_app;

    std::string wideToUtf8(const std::wstring &w)
    {
        if (w.empty()) return "";
        const int sz = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(sz), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), sz, nullptr, nullptr);
        return out;
    }

    std::wstring utf8ToWide(const std::string &s)
    {
        if (s.empty()) return L"";
        const int sz = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring out(static_cast<size_t>(sz), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), sz);
        return out;
    }

    void postJsonToWeb(const std::string &json)
    {
        {
            std::lock_guard<std::mutex> lock(g_app.msgMutex);
            g_app.pendingToWeb.push(json);
        }
        if (g_app.hwnd)
            PostMessageW(g_app.hwnd, WM_APP_POST_JSON, 0, 0);
    }

    bool loadEmbeddedResource(int resId, const void *&outPtr, DWORD &outSize)
    {
        HRSRC hRes = FindResourceW(nullptr, MAKEINTRESOURCEW(resId), RT_RCDATA);
        if (!hRes) return false;
        HGLOBAL hMem = LoadResource(nullptr, hRes);
        if (!hMem) return false;
        outSize = SizeofResource(nullptr, hRes);
        outPtr = LockResource(hMem);
        return (outPtr != nullptr && outSize > 0);
    }

    std::string verificationToJsonFields(const verifier::VerificationResult &vr)
    {
        std::ostringstream os;
        os << "\"ok\":" << (vr.ok ? "true" : "false")
           << ",\"sourceKind\":" << jsonu::quote(vr.sourceKind)
           << ",\"detectedId\":" << jsonu::quote(vr.detectedId)
           << ",\"elfSha256\":" << jsonu::quote(vr.elfSha256)
           << ",\"elfSize\":" << vr.elfSize
           << ",\"totalSizeBytes\":" << vr.totalSizeBytes
           << ",\"summary\":" << jsonu::quote(vr.summary)
           << ",\"checks\":[";
        for (size_t i = 0; i < vr.checks.size(); ++i)
        {
            if (i > 0) os << ",";
            os << "{\"name\":" << jsonu::quote(vr.checks[i].name)
               << ",\"ok\":" << (vr.checks[i].ok ? "true" : "false")
               << ",\"detail\":" << jsonu::quote(vr.checks[i].detail) << "}";
        }
        os << "]";
        return os.str();
    }

    std::string buildFullStateJson()
    {
        std::error_code ec;
        g_app.pc = loadPcSettings(g_app.paths.settingsIni);
        g_app.cfg = loadLauncherConfig(g_app.paths.launcherJson);

        verifier::VerificationResult vr{};
        bool gameDataReady = false;
        const std::filesystem::path gdPath = pathu::fromUtf8(g_app.cfg.gameDataDir);
        if (!g_app.cfg.gameDataDir.empty())
        {
            if (std::filesystem::exists(gdPath, ec))
            {
                vr = verifier::verifyExtractedFolder(gdPath);
                gameDataReady = vr.ok;
            }
            if (!gameDataReady)
            {
                // Game data was deleted or corrupted: clear stale saved paths so UI resets cleanly
                g_app.cfg.gameDataDir.clear();
                g_app.cfg.gameSourcePath.clear();
                g_app.cfg.gameSourceKind.clear();
                g_app.cfg.verifiedSha256.clear();
                saveLauncherConfig(g_app.paths.launcherJson, g_app.cfg);
                vr = verifier::VerificationResult{};
            }
        }

        const bool runnerExists = std::filesystem::exists(g_app.paths.runnerExe, ec);
        const auto slots = listSaveSlots(g_app.paths.runtimeDir);

        std::ostringstream os;
        os << "{\"type\":\"state\""
           << ",\"runnerExists\":" << (runnerExists ? "true" : "false")
           << ",\"gameDataReady\":" << (gameDataReady ? "true" : "false")
           << ",\"runnerPath\":" << jsonu::quote(pathu::toUtf8(g_app.paths.runnerExe))
           << ",\"runtimeDir\":" << jsonu::quote(pathu::toUtf8(g_app.paths.runtimeDir))
           << ",\"repoRoot\":" << jsonu::quote(pathu::toUtf8(g_app.paths.repoRoot))
           << ",\"pipelineRunning\":" << (g_app.pipelineRunning.load() ? "true" : "false")
           << ",\"gameRunning\":" << (g_app.gameRunning.load() ? "true" : "false")
           << ",\"hw\":{"
           << "\"gpuName\":" << jsonu::quote(g_app.hw.gpuName)
           << ",\"gpuVramMb\":" << g_app.hw.gpuVramMb
           << ",\"cpuName\":" << jsonu::quote(g_app.hw.cpuName)
           << ",\"hasAvx2\":" << (g_app.hw.hasAvx2 ? "true" : "false")
           << ",\"monitorW\":" << g_app.hw.monitorW
           << ",\"monitorH\":" << g_app.hw.monitorH
           << ",\"monitorHz\":" << g_app.hw.monitorHz
           << ",\"hasCmake\":" << (g_app.hw.hasCmake ? "true" : "false")
           << ",\"hasVs2022\":" << (g_app.hw.hasVs2022 ? "true" : "false")
           << "}"
           << ",\"cfg\":{"
           << "\"gameSourcePath\":" << jsonu::quote(g_app.cfg.gameSourcePath)
           << ",\"gameSourceKind\":" << jsonu::quote(g_app.cfg.gameSourceKind)
           << ",\"gameDataDir\":" << jsonu::quote(g_app.cfg.gameDataDir)
           << ",\"verifiedSha256\":" << jsonu::quote(g_app.cfg.verifiedSha256)
           << ",\"animatedBg\":" << (g_app.cfg.animatedBg ? "true" : "false")
           << ",\"showConsole\":" << (g_app.cfg.showConsole ? "true" : "false")
           << "}"
           << ",\"verification\":{" << verificationToJsonFields(vr) << "}"
           << ",\"pc\":{"
           << "\"fullscreen\":" << (g_app.pc.fullscreen ? "true" : "false")
           << ",\"windowResIdx\":" << g_app.pc.windowResIdx
           << ",\"internalResIdx\":" << g_app.pc.internalResIdx
           << ",\"vsync\":" << (g_app.pc.vsync ? "true" : "false")
           << ",\"aspectMode\":" << g_app.pc.aspectMode
           << ",\"texFilterMode\":" << g_app.pc.texFilterMode
           << ",\"anisoLevel\":" << g_app.pc.anisoLevel
           << ",\"fxaa\":" << (g_app.pc.fxaa ? "true" : "false")
           << ",\"casSharpness\":" << g_app.pc.casSharpness
           << ",\"gamma\":" << g_app.pc.gamma
           << ",\"contrast\":" << g_app.pc.contrast
           << ",\"saturation\":" << g_app.pc.saturation
           << ",\"colorTemp\":" << g_app.pc.colorTemp
           << ",\"bloomLevel\":" << g_app.pc.bloomLevel
           << ",\"shadowSoftness\":" << g_app.pc.shadowSoftness
           << ",\"staticFilter\":" << g_app.pc.staticFilter
           << ",\"gameplayFovOffset\":" << g_app.pc.gameplayFovOffset
           << ",\"targetFps\":" << g_app.pc.targetFps
           << ",\"showPerfHud\":" << (g_app.pc.showPerfHud ? "true" : "false")
           << ",\"phoneAudioDevice\":" << jsonu::quote(g_app.pc.phoneAudioDevice)
           << ",\"phoneCallVol\":" << g_app.pc.phoneCallVol
           << ",\"voiceNoteAudioDevice\":" << jsonu::quote(g_app.pc.voiceNoteAudioDevice)
           << ",\"voiceNoteVol\":" << g_app.pc.voiceNoteVol
           << ",\"masterVolume\":" << g_app.pc.masterVolume
           << ",\"dsLightbar\":" << (g_app.pc.dsLightbar ? "true" : "false")
           << ",\"enemyStaticDs\":" << (g_app.pc.enemyStaticDs ? "true" : "false")
           << ",\"mouseLook\":true"
           << ",\"mouseSens\":" << g_app.pc.mouseSens
           << ",\"mouseInvertY\":" << (g_app.pc.mouseInvertY ? "true" : "false")
           << ",\"skipIntro\":" << (g_app.pc.skipIntro ? "true" : "false")
           << ",\"kbMoveUp\":" << g_app.pc.kbMoveUp
           << ",\"kbMoveDown\":" << g_app.pc.kbMoveDown
           << ",\"kbMoveLeft\":" << g_app.pc.kbMoveLeft
           << ",\"kbMoveRight\":" << g_app.pc.kbMoveRight
           << ",\"kbSprint\":" << g_app.pc.kbSprint
           << ",\"kbSlowWalk\":" << g_app.pc.kbSlowWalk
           << ",\"kbInteract\":" << g_app.pc.kbInteract
           << ",\"kbInteractAlt\":" << g_app.pc.kbInteractAlt
           << ",\"kbInteractAlt2\":" << g_app.pc.kbInteractAlt2
           << ",\"kbFlashlight\":" << g_app.pc.kbFlashlight
           << ",\"kbLookBehind\":" << g_app.pc.kbLookBehind
           << ",\"kbPhone\":" << g_app.pc.kbPhone
           << ",\"kbZoom\":" << g_app.pc.kbZoom
           << ",\"kbPhoneUp\":" << g_app.pc.kbPhoneUp
           << ",\"kbPhoneDown\":" << g_app.pc.kbPhoneDown
           << ",\"kbPhoneLeft\":" << g_app.pc.kbPhoneLeft
           << ",\"kbPhoneRight\":" << g_app.pc.kbPhoneRight
           << ",\"kbPause\":" << g_app.pc.kbPause
           << ",\"kbCancel\":" << g_app.pc.kbCancel
           << ",\"gameLang\":" << jsonu::quote(g_app.pc.gameLang)
           << "}"
           << ",\"audioDevices\":[";
        {
            const auto audioDevs = listAudioOutputDevices();
            for (size_t i = 0; i < audioDevs.size(); ++i)
            {
                if (i > 0) os << ",";
                os << jsonu::quote(audioDevs[i]);
            }
        }
        os << "]"
           << ",\"defaultAudioDevice\":" << jsonu::quote(getDefaultAudioOutputDevice())
           << ",\"dualSenseConnected\":" << (isDualSenseAudioDeviceConnected() ? "true" : "false")
           << ",\"slots\":[";
        for (size_t i = 0; i < slots.size(); ++i)
        {
            if (i > 0) os << ",";
            os << "{\"index\":" << slots[i].index
               << ",\"exists\":" << (slots[i].exists ? "true" : "false")
               << ",\"label\":" << jsonu::quote(slots[i].label)
               << ",\"dateStr\":" << jsonu::quote(slots[i].dateStr)
               << ",\"sizeBytes\":" << slots[i].sizeBytes << "}";
        }
        os << "]}";
        return os.str();
    }

    std::string openNativeFileDialog(bool pickFolder)
    {
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
            return "";

        DWORD opts = 0;
        dlg->GetOptions(&opts);
        const std::string &gl = g_app.pc.gameLang;
        if (pickFolder)
        {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
            if (gl == "es") dlg->SetTitle(L"Selecciona la carpeta extraida del juego (con SLUS_218.99)");
            else if (gl == "pt") dlg->SetTitle(L"Selecione a pasta extraida do jogo (com SLUS_218.99)");
            else if (gl == "fr") dlg->SetTitle(L"Selectionnez le dossier extrait du jeu (avec SLUS_218.99)");
            else if (gl == "de") dlg->SetTitle(L"Entpackten Spielordner auswahlen (mit SLUS_218.99)");
            else if (gl == "ja") dlg->SetTitle(L"\u30b2\u30fc\u30e0\u306e\u5c55\u958b\u30d5\u30a9\u30eb\u30c0\u3092\u9078\u629e (SLUS_218.99)");
            else dlg->SetTitle(L"Select the extracted game folder (with SLUS_218.99)");
        }
        else
        {
            dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST);
            if (gl == "es") dlg->SetTitle(L"Selecciona tu copia ISO/BIN o SLUS_218.99 de Silent Hill: Shattered Memories");
            else if (gl == "pt") dlg->SetTitle(L"Selecione sua copia ISO/BIN ou SLUS_218.99 de Silent Hill: Shattered Memories");
            else if (gl == "fr") dlg->SetTitle(L"Selectionnez votre copie ISO/BIN ou SLUS_218.99 de Silent Hill: Shattered Memories");
            else if (gl == "de") dlg->SetTitle(L"Wahle deine ISO/BIN-Kopie oder SLUS_218.99 von Silent Hill: Shattered Memories");
            else if (gl == "ja") dlg->SetTitle(L"Silent Hill: Shattered Memories \u306e ISO/BIN \u307e\u305f\u306f SLUS_218.99 \u3092\u9078\u629e");
            else dlg->SetTitle(L"Select your ISO/BIN copy or SLUS_218.99 of Silent Hill: Shattered Memories");
            const wchar_t *lblIso = (gl == "es") ? L"Imagenes PS2 (*.iso;*.bin;*.img)"
                                  : (gl == "pt") ? L"Imagens PS2 (*.iso;*.bin;*.img)"
                                  : (gl == "fr") ? L"Images PS2 (*.iso;*.bin;*.img)"
                                  : (gl == "de") ? L"PS2-Abbilder (*.iso;*.bin;*.img)"
                                  : (gl == "ja") ? L"PS2 \u30a4\u30e1\u30fc\u30b8 (*.iso;*.bin;*.img)"
                                                 : L"PS2 Images (*.iso;*.bin;*.img)";
            const wchar_t *lblElf = (gl == "es") ? L"Ejecutable PS2 (SLUS_218.99;SYSTEM.CNF)"
                                  : (gl == "pt") ? L"Executavel PS2 (SLUS_218.99;SYSTEM.CNF)"
                                  : (gl == "fr") ? L"Executable PS2 (SLUS_218.99;SYSTEM.CNF)"
                                  : (gl == "de") ? L"PS2-Ausfuhrbar (SLUS_218.99;SYSTEM.CNF)"
                                  : (gl == "ja") ? L"PS2 \u5b9f\u884c\u30d5\u30a1\u30a4\u30eb (SLUS_218.99;SYSTEM.CNF)"
                                                 : L"PS2 Executable (SLUS_218.99;SYSTEM.CNF)";
            const wchar_t *lblAll = (gl == "es") ? L"Todos los archivos (*.*)"
                                  : (gl == "pt") ? L"Todos os arquivos (*.*)"
                                  : (gl == "fr") ? L"Tous les fichiers (*.*)"
                                  : (gl == "de") ? L"Alle Dateien (*.*)"
                                  : (gl == "ja") ? L"\u3059\u3079\u3066\u306e\u30d5\u30a1\u30a4\u30eb (*.*)"
                                                 : L"All files (*.*)";
            const COMDLG_FILTERSPEC filters[] = {
                {L"Silent Hill: Shattered Memories (*.iso;*.bin;*.img;SLUS_218.99;SYSTEM.CNF)", L"*.iso;*.bin;*.img;SLUS_218.99;SYSTEM.CNF"},
                {lblIso, L"*.iso;*.bin;*.img"},
                {lblElf, L"SLUS_218.99;SYSTEM.CNF"},
                {lblAll, L"*.*"}
            };
            dlg->SetFileTypes(4, filters);
        }

        if (FAILED(dlg->Show(g_app.hwnd)))
            return "";

        ComPtr<IShellItem> item;
        if (FAILED(dlg->GetResult(&item)) || !item)
            return "";

        PWSTR pszPath = nullptr;
        std::string result;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath)
        {
            result = wideToUtf8(pszPath);
            CoTaskMemFree(pszPath);
        }
        return result;
    }

    void verifyAndNotifyPath(const std::string &pathUtf8)
    {
        const std::filesystem::path fsPath = pathu::fromUtf8(pathUtf8);
        const verifier::VerificationResult vr = verifier::verifyGameSource(fsPath);
        std::string effectivePathUtf8 = pathUtf8;
        if (vr.sourceKind == "folder")
        {
            const DWORD attrs = GetFileAttributesW(fsPath.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u && fsPath.has_parent_path())
                effectivePathUtf8 = pathu::toUtf8(fsPath.parent_path());
        }
        std::ostringstream os;
        os << "{\"type\":\"verifyResult\",\"path\":" << jsonu::quote(effectivePathUtf8)
           << "," << verificationToJsonFields(vr) << "}";
        postJsonToWeb(os.str());
    }

    void handleWebMessage(const std::string &msg)
    {
        const std::string action = jsonu::extractString(msg, "action");
        if (action == "init" || action == "refresh")
        {
            postJsonToWeb(buildFullStateJson());
        }
        else if (action == "pickIso")
        {
            const std::string path = openNativeFileDialog(false);
            if (!path.empty())
                verifyAndNotifyPath(path);
        }
        else if (action == "pickFolder")
        {
            const std::string path = openNativeFileDialog(true);
            if (!path.empty())
                verifyAndNotifyPath(path);
        }
        else if (action == "verifyPath")
        {
            const std::string path = jsonu::extractString(msg, "path");
            if (!path.empty())
                verifyAndNotifyPath(path);
        }
        else if (action == "prepareGame")
        {
            if (g_app.pipelineRunning.load())
                return;
            const std::string path = jsonu::extractString(msg, "path");
            const bool forceRebuild = jsonu::extractBool(msg, "forceRebuild", false);
            if (path.empty())
                return;

            g_app.pipelineRunning.store(true);
            g_app.pipelineCancel.store(false);
            pipeline::runPreparePipelineAsync(
                g_app.paths, path, forceRebuild, g_app.pipelineCancel,
                [](const std::string &evtJson) {
                    if (evtJson.find("\"type\":\"pipelineDone\"") != std::string::npos)
                    {
                        g_app.pipelineRunning.store(false);
                        postJsonToWeb(evtJson);
                        postJsonToWeb(buildFullStateJson());
                    }
                    else
                    {
                        postJsonToWeb(evtJson);
                    }
                });
        }
        else if (action == "cancelPipeline")
        {
            g_app.pipelineCancel.store(true);
        }
        else if (action == "saveSettings")
        {
            g_app.pc.fullscreen = jsonu::extractBool(msg, "fullscreen", g_app.pc.fullscreen);
            g_app.pc.windowResIdx = jsonu::extractInt(msg, "windowResIdx", g_app.pc.windowResIdx);
            g_app.pc.internalResIdx = jsonu::extractInt(msg, "internalResIdx", g_app.pc.internalResIdx);
            g_app.pc.vsync = jsonu::extractBool(msg, "vsync", g_app.pc.vsync);
            g_app.pc.aspectMode = jsonu::extractInt(msg, "aspectMode", g_app.pc.aspectMode);
            g_app.pc.texFilterMode = jsonu::extractInt(msg, "texFilterMode", g_app.pc.texFilterMode);
            g_app.pc.anisoLevel = jsonu::extractInt(msg, "anisoLevel", g_app.pc.anisoLevel);
            g_app.pc.fxaa = jsonu::extractBool(msg, "fxaa", g_app.pc.fxaa);
            g_app.pc.casSharpness = static_cast<float>(jsonu::extractNumber(msg, "casSharpness", g_app.pc.casSharpness));
            g_app.pc.gamma = static_cast<float>(jsonu::extractNumber(msg, "gamma", g_app.pc.gamma));
            g_app.pc.contrast = static_cast<float>(jsonu::extractNumber(msg, "contrast", g_app.pc.contrast));
            g_app.pc.saturation = static_cast<float>(jsonu::extractNumber(msg, "saturation", g_app.pc.saturation));
            g_app.pc.colorTemp = static_cast<float>(jsonu::extractNumber(msg, "colorTemp", g_app.pc.colorTemp));
            g_app.pc.bloomLevel = 5;
            g_app.pc.shadowSoftness = jsonu::extractInt(msg, "shadowSoftness", g_app.pc.shadowSoftness);
            g_app.pc.staticFilter = jsonu::extractInt(msg, "staticFilter", g_app.pc.staticFilter);
            g_app.pc.gameplayFovOffset = jsonu::extractInt(msg, "gameplayFovOffset", g_app.pc.gameplayFovOffset);
            g_app.pc.targetFps = jsonu::extractInt(msg, "targetFps", g_app.pc.targetFps);
            g_app.pc.showPerfHud = jsonu::extractBool(msg, "showPerfHud", g_app.pc.showPerfHud);
            if (msg.find("\"phoneAudioDevice\"") != std::string::npos)
                g_app.pc.phoneAudioDevice = jsonu::extractString(msg, "phoneAudioDevice");
            g_app.pc.phoneCallVol = jsonu::extractInt(msg, "phoneCallVol", g_app.pc.phoneCallVol);
            if (msg.find("\"voiceNoteAudioDevice\"") != std::string::npos)
                g_app.pc.voiceNoteAudioDevice = jsonu::extractString(msg, "voiceNoteAudioDevice");
            g_app.pc.voiceNoteVol = jsonu::extractInt(msg, "voiceNoteVol", g_app.pc.voiceNoteVol);
            g_app.pc.masterVolume = jsonu::extractInt(msg, "masterVolume", g_app.pc.masterVolume);
            g_app.pc.dsLightbar = jsonu::extractBool(msg, "dsLightbar", g_app.pc.dsLightbar);
            g_app.pc.enemyStaticDs = jsonu::extractBool(msg, "enemyStaticDs", g_app.pc.enemyStaticDs);
            g_app.pc.mouseLook = true;
            g_app.pc.mouseSens = jsonu::extractInt(msg, "mouseSens", g_app.pc.mouseSens);
            g_app.pc.mouseInvertY = jsonu::extractBool(msg, "mouseInvertY", g_app.pc.mouseInvertY);
            g_app.pc.skipIntro = jsonu::extractBool(msg, "skipIntro", g_app.pc.skipIntro);
            g_app.pc.kbMoveUp = jsonu::extractInt(msg, "kbMoveUp", g_app.pc.kbMoveUp);
            g_app.pc.kbMoveDown = jsonu::extractInt(msg, "kbMoveDown", g_app.pc.kbMoveDown);
            g_app.pc.kbMoveLeft = jsonu::extractInt(msg, "kbMoveLeft", g_app.pc.kbMoveLeft);
            g_app.pc.kbMoveRight = jsonu::extractInt(msg, "kbMoveRight", g_app.pc.kbMoveRight);
            g_app.pc.kbSprint = jsonu::extractInt(msg, "kbSprint", g_app.pc.kbSprint);
            g_app.pc.kbSlowWalk = jsonu::extractInt(msg, "kbSlowWalk", g_app.pc.kbSlowWalk);
            g_app.pc.kbInteract = jsonu::extractInt(msg, "kbInteract", g_app.pc.kbInteract);
            g_app.pc.kbInteractAlt = jsonu::extractInt(msg, "kbInteractAlt", g_app.pc.kbInteractAlt);
            g_app.pc.kbInteractAlt2 = jsonu::extractInt(msg, "kbInteractAlt2", g_app.pc.kbInteractAlt2);
            g_app.pc.kbFlashlight = jsonu::extractInt(msg, "kbFlashlight", g_app.pc.kbFlashlight);
            g_app.pc.kbLookBehind = jsonu::extractInt(msg, "kbLookBehind", g_app.pc.kbLookBehind);
            g_app.pc.kbPhone = jsonu::extractInt(msg, "kbPhone", g_app.pc.kbPhone);
            g_app.pc.kbZoom = jsonu::extractInt(msg, "kbZoom", g_app.pc.kbZoom);
            g_app.pc.kbPhoneUp = jsonu::extractInt(msg, "kbPhoneUp", g_app.pc.kbPhoneUp);
            g_app.pc.kbPhoneDown = jsonu::extractInt(msg, "kbPhoneDown", g_app.pc.kbPhoneDown);
            g_app.pc.kbPhoneLeft = jsonu::extractInt(msg, "kbPhoneLeft", g_app.pc.kbPhoneLeft);
            g_app.pc.kbPhoneRight = jsonu::extractInt(msg, "kbPhoneRight", g_app.pc.kbPhoneRight);
            g_app.pc.kbPause = jsonu::extractInt(msg, "kbPause", g_app.pc.kbPause);
            g_app.pc.kbCancel = jsonu::extractInt(msg, "kbCancel", g_app.pc.kbCancel);
            if (msg.find("\"gameLang\"") != std::string::npos)
            {
                const std::string gl = jsonu::extractString(msg, "gameLang");
                if (gl == "es" || gl == "en" || gl == "pt" || gl == "fr" || gl == "de" || gl == "ja" || gl == "it")
                    g_app.pc.gameLang = gl;
            }
            savePcSettings(g_app.paths.settingsIni, g_app.pc);

            g_app.cfg.animatedBg = jsonu::extractBool(msg, "animatedBg", g_app.cfg.animatedBg);
            g_app.cfg.showConsole = jsonu::extractBool(msg, "showConsole", g_app.cfg.showConsole);
            saveLauncherConfig(g_app.paths.launcherJson, g_app.cfg);

            postJsonToWeb("{\"type\":\"toast\",\"ok\":true,\"text\":\"Ajustes guardados en pc_settings.ini\"}");
            postJsonToWeb(buildFullStateJson());
        }
        else if (action == "setLanguage")
        {
            const std::string gl = jsonu::extractString(msg, "lang");
            if (gl == "es" || gl == "en" || gl == "pt" || gl == "fr" || gl == "de" || gl == "ja" || gl == "it")
            {
                g_app.pc.gameLang = gl;
                savePcSettings(g_app.paths.settingsIni, g_app.pc);
            }
        }
        else if (action == "resetSettings")
        {
            const std::string savedLang = g_app.pc.gameLang;
            g_app.pc = PcSettings{};
            g_app.pc.gameLang = savedLang;
            savePcSettings(g_app.paths.settingsIni, g_app.pc);
            postJsonToWeb("{\"type\":\"toast\",\"ok\":true,\"text\":\"Ajustes restablecidos por defecto\"}");
            postJsonToWeb(buildFullStateJson());
        }
        else if (action == "launchGame")
        {
            if (g_app.gameRunning.load() || g_app.pipelineRunning.load())
                return;
            savePcSettings(g_app.paths.settingsIni, g_app.pc);
            g_app.cfg = loadLauncherConfig(g_app.paths.launcherJson);
            std::string err;
            g_app.gameRunning.store(true);
            const bool launched = pipeline::launchGameAsync(
                g_app.paths, g_app.cfg.gameDataDir, g_app.cfg.showConsole,
                [](const std::string &evtJson) {
                    if (evtJson.find("\"running\":false") != std::string::npos)
                    {
                        g_app.gameRunning.store(false);
                        postJsonToWeb(evtJson);
                        postJsonToWeb(buildFullStateJson());
                    }
                    else
                    {
                        postJsonToWeb(evtJson);
                    }
                },
                err);
            if (!launched)
            {
                g_app.gameRunning.store(false);
                postJsonToWeb("{\"type\":\"toast\",\"ok\":false,\"text\":" + jsonu::quote(err) + "}");
            }
        }
        else if (action == "deleteSlot")
        {
            const int idx = jsonu::extractInt(msg, "index", -1);
            deleteSaveSlot(g_app.paths.runtimeDir, idx);
            postJsonToWeb(buildFullStateJson());
        }
        else if (action == "renameSlot")
        {
            const int idx = jsonu::extractInt(msg, "index", -1);
            const std::string lbl = jsonu::extractString(msg, "label");
            renameSaveSlot(g_app.paths.runtimeDir, idx, lbl);
            postJsonToWeb(buildFullStateJson());
        }
        else if (action == "openFolder")
        {
            const std::string which = jsonu::extractString(msg, "which");
            std::filesystem::path target = g_app.paths.runtimeDir;
            if (which == "gameData" && !g_app.cfg.gameDataDir.empty())
                target = pathu::fromUtf8(g_app.cfg.gameDataDir);
            ShellExecuteW(g_app.hwnd, L"open", target.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        else if (action == "openFile")
        {
            const std::string which = jsonu::extractString(msg, "which");
            std::filesystem::path target = g_app.paths.settingsIni;
            if (which == "log") target = g_app.paths.lastRunLog;
            if (std::filesystem::exists(target))
                ShellExecuteW(g_app.hwnd, L"open", target.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else
                postJsonToWeb("{\"type\":\"toast\",\"ok\":false,\"text\":\"El archivo aun no existe.\"}");
        }
        else if (action == "createShortcut")
        {
            std::string err;
            if (createDesktopShortcut(g_app.paths.exePath, g_app.paths.exeDir, err))
                postJsonToWeb("{\"type\":\"toast\",\"ok\":true,\"text\":\"Acceso directo creado en el Escritorio.\"}");
            else
                postJsonToWeb("{\"type\":\"toast\",\"ok\":false,\"text\":" + jsonu::quote(err) + "}");
        }
    }

    void initWebView2(HWND hwnd)
    {
        wchar_t localApp[MAX_PATH]{};
        std::filesystem::path userDataDir;
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localApp)))
            userDataDir = std::filesystem::path(localApp) / L"ShatteredMemoriesLauncher" / L"WebView2";
        else
            userDataDir = g_app.paths.exeDir / L"WebView2Data";

        CreateCoreWebView2EnvironmentWithOptions(
            nullptr,
            userDataDir.wstring().c_str(),
            nullptr,
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [hwnd](HRESULT envHr, ICoreWebView2Environment *env) -> HRESULT {
                    if (FAILED(envHr) || !env)
                    {
                        MessageBoxW(hwnd,
                                    L"No se pudo inicializar Microsoft Edge WebView2 Runtime.\nInstala WebView2 Runtime para usar el launcher.",
                                    L"Error WebView2", MB_ICONERROR);
                        return envHr;
                    }
                    env->CreateCoreWebView2Controller(
                        hwnd,
                        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                            [hwnd, envPtr = ComPtr<ICoreWebView2Environment>(env)](HRESULT ctrlHr, ICoreWebView2Controller *ctrl) -> HRESULT {
                                if (FAILED(ctrlHr) || !ctrl)
                                    return ctrlHr;

                                g_app.webController = ctrl;
                                g_app.webController->get_CoreWebView2(&g_app.webView);

                                RECT rc{};
                                GetClientRect(hwnd, &rc);
                                g_app.webController->put_Bounds(rc);

                                ComPtr<ICoreWebView2Settings> settings;
                                if (SUCCEEDED(g_app.webView->get_Settings(&settings)) && settings)
                                {
                                    settings->put_AreDefaultContextMenusEnabled(FALSE);
                                    settings->put_IsStatusBarEnabled(FALSE);
                                    settings->put_AreDevToolsEnabled(FALSE);
                                    settings->put_IsZoomControlEnabled(FALSE);
                                }

                                g_app.webView->AddWebResourceRequestedFilter(L"https://shsm.launcher/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                                EventRegistrationToken tokRes{};
                                g_app.webView->add_WebResourceRequested(
                                    Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                                        [envPtr](ICoreWebView2 *, ICoreWebView2WebResourceRequestedEventArgs *args) -> HRESULT {
                                            ComPtr<ICoreWebView2WebResourceRequest> req;
                                            if (FAILED(args->get_Request(&req))) return S_OK;
                                            LPWSTR uri = nullptr;
                                            req->get_Uri(&uri);
                                            std::wstring wuri = uri ? uri : L"";
                                            if (uri) CoTaskMemFree(uri);

                                            const void *data = nullptr;
                                            DWORD size = 0;
                                            const wchar_t *headers = nullptr;
                                            if (wuri.find(L"hero_bg.jpg") != std::wstring::npos)
                                            {
                                                loadEmbeddedResource(IDR_HERO_JPG, data, size);
                                                headers = L"Content-Type: image/jpeg\r\nCache-Control: max-age=3600";
                                            }
                                            else if (wuri.find(L"game_logo.png") != std::wstring::npos)
                                            {
                                                loadEmbeddedResource(IDR_LOGO_PNG, data, size);
                                                headers = L"Content-Type: image/png\r\nCache-Control: max-age=3600";
                                            }
                                            else
                                            {
                                                loadEmbeddedResource(IDR_UI_HTML, data, size);
                                                headers = L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-cache";
                                            }
                                            if (data && size > 0)
                                            {
                                                ComPtr<IStream> stream;
                                                stream.Attach(SHCreateMemStream(static_cast<const BYTE *>(data), size));
                                                ComPtr<ICoreWebView2WebResourceResponse> resp;
                                                if (SUCCEEDED(envPtr->CreateWebResourceResponse(stream.Get(), 200, L"OK", headers, &resp)))
                                                    args->put_Response(resp.Get());
                                            }
                                            return S_OK;
                                        }).Get(),
                                    &tokRes);

                                EventRegistrationToken tokMsg{};
                                g_app.webView->add_WebMessageReceived(
                                    Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                        [](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *args) -> HRESULT {
                                            LPWSTR raw = nullptr;
                                            if (SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw)
                                            {
                                                const std::string json = wideToUtf8(raw);
                                                CoTaskMemFree(raw);
                                                handleWebMessage(json);
                                            }
                                            return S_OK;
                                        }).Get(),
                                    &tokMsg);

                                g_app.webView->Navigate(L"https://shsm.launcher/index.html");
                                return S_OK;
                            }).Get());
                    return S_OK;
                }).Get());
    }

    LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_SIZE:
            if (g_app.webController)
            {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                g_app.webController->put_Bounds(rc);
            }
            return 0;
        case WM_GETMINMAXINFO:
        {
            auto *mmi = reinterpret_cast<MINMAXINFO *>(lParam);
            mmi->ptMinTrackSize.x = 980;
            mmi->ptMinTrackSize.y = 640;
            return 0;
        }
        case WM_DROPFILES:
        {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            wchar_t pathBuf[4096]{};
            if (DragQueryFileW(hDrop, 0, pathBuf, 4096) > 0)
            {
                verifyAndNotifyPath(wideToUtf8(pathBuf));
            }
            DragFinish(hDrop);
            return 0;
        }
        case WM_APP_POST_JSON:
        {
            std::queue<std::string> q;
            {
                std::lock_guard<std::mutex> lock(g_app.msgMutex);
                q.swap(g_app.pendingToWeb);
            }
            while (!q.empty())
            {
                if (g_app.webView)
                {
                    const std::wstring wjson = utf8ToWide(q.front());
                    g_app.webView->PostWebMessageAsJson(wjson.c_str());
                }
                q.pop();
            }
            return 0;
        }
        case WM_ACTIVATE:
        {
            if (LOWORD(wParam) != WA_INACTIVE && g_app.webView && !g_app.pipelineRunning.load())
            {
                postJsonToWeb(buildFullStateJson());
            }
            return 0;
        }
        case WM_DESTROY:
            g_app.pipelineCancel.store(true);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow)
{
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 3 && std::wstring(argv[1]) == L"--selftest-verify")
    {
        const std::filesystem::path target(argv[2]);
        LocalFree(argv);
        const verifier::VerificationResult vr = verifier::verifyGameSource(target);
        std::cout << "{" << verificationToJsonFields(vr) << "}\n";
        return vr.ok ? 0 : 2;
    }
    if (argv) LocalFree(argv);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_app.paths = detectLauncherPaths();
    g_app.hw = detectHardwareInfo();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(10, 14, 20));
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);

    const int winW = 1240;
    const int winH = 780;
    const int scrW = GetSystemMetrics(SM_CXSCREEN);
    const int scrH = GetSystemMetrics(SM_CYSCREEN);
    const int posX = std::max(0, (scrW - winW) / 2);
    const int posY = std::max(0, (scrH - winH) / 2);

    HWND hwnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        kWindowClass,
        kWindowTitle,
        WS_OVERLAPPEDWINDOW,
        posX, posY, winW, winH,
        nullptr, nullptr, hInst, nullptr);
    if (!hwnd)
    {
        CoUninitialize();
        return 1;
    }

    g_app.hwnd = hwnd;
    const BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &darkMode, sizeof(darkMode));
    DragAcceptFiles(hwnd, TRUE);

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);
    initWebView2(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
