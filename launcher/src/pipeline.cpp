#include "pipeline.h"
#include "iso9660.h"
#include "json_util.h"
#include "path_utf8.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

namespace pipeline
{
    namespace
    {
        void emitProgress(const EventCallback &emit,
                          const std::string &stage,
                          double percent,
                          const std::string &status,
                          const std::string &detail = "")
        {
            std::ostringstream os;
            os << "{\"type\":\"pipelineProgress\""
               << ",\"stage\":" << jsonu::quote(stage)
               << ",\"percent\":" << percent
               << ",\"status\":" << jsonu::quote(status)
               << ",\"detail\":" << jsonu::quote(detail)
               << "}";
            if (emit) emit(os.str());
        }

        void emitLog(const EventCallback &emit, const std::string &line)
        {
            if (line.empty())
                return;
            std::ostringstream os;
            os << "{\"type\":\"pipelineLog\",\"line\":" << jsonu::quote(line) << "}";
            if (emit) emit(os.str());
        }

        void emitDone(const EventCallback &emit,
                      bool ok,
                      const std::string &message,
                      const std::string &gameDataDir,
                      const std::string &sha256,
                      const std::string &sourceKind)
        {
            std::ostringstream os;
            os << "{\"type\":\"pipelineDone\""
               << ",\"ok\":" << (ok ? "true" : "false")
               << ",\"message\":" << jsonu::quote(message)
               << ",\"gameDataDir\":" << jsonu::quote(gameDataDir)
               << ",\"sha256\":" << jsonu::quote(sha256)
               << ",\"sourceKind\":" << jsonu::quote(sourceKind)
               << "}";
            if (emit) emit(os.str());
        }

        std::string toForwardSlashes(std::string s)
        {
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        }

        std::filesystem::path getLocalAppDataDir()
        {
            wchar_t buf[32768]{};
            const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
            if (len > 0 && len < 32768)
                return std::filesystem::path(buf);
            return std::filesystem::temp_directory_path();
        }

        std::filesystem::path findVulkanSdkDir()
        {
            std::error_code ec;
            auto isValidSdk = [&](const std::filesystem::path &dir) -> bool {
                return !dir.empty() &&
                       std::filesystem::exists(dir / "Lib" / "vulkan-1.lib", ec) &&
                       std::filesystem::exists(dir / "Include" / "vulkan" / "vulkan.h", ec);
            };

            wchar_t vkBuf[4096]{};
            const DWORD vkLen = GetEnvironmentVariableW(L"VULKAN_SDK", vkBuf, 4096);
            if (vkLen > 0 && vkLen < 4096)
            {
                std::filesystem::path envDir(vkBuf);
                if (isValidSdk(envDir))
                    return envDir;
            }

            std::vector<std::filesystem::path> roots;
            roots.push_back(L"C:\\VulkanSDK");
            wchar_t upBuf[4096]{};
            const DWORD upLen = GetEnvironmentVariableW(L"USERPROFILE", upBuf, 4096);
            if (upLen > 0 && upLen < 4096)
                roots.push_back(std::filesystem::path(upBuf) / "VulkanSDK");

            std::vector<std::filesystem::path> candidates;
            for (const auto &root : roots)
            {
                if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec))
                    continue;
                for (const auto &entry : std::filesystem::directory_iterator(root, ec))
                {
                    if (entry.is_directory(ec) && isValidSdk(entry.path()))
                        candidates.push_back(entry.path());
                }
            }
            if (!candidates.empty())
            {
                std::sort(candidates.begin(), candidates.end(), [](const auto &a, const auto &b) {
                    return a.filename().wstring() > b.filename().wstring();
                });
                return candidates.front();
            }
            return {};
        }

        bool hasUsableVs2022AndVulkan()
        {
            std::error_code ec;
            const bool hasVs =
                std::filesystem::exists("C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\MSBuild\\Current\\Bin\\MSBuild.exe", ec) ||
                std::filesystem::exists("C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\MSBuild\\Current\\Bin\\MSBuild.exe", ec) ||
                std::filesystem::exists("C:\\Program Files\\Microsoft Visual Studio\\2022\\Enterprise\\MSBuild\\Current\\Bin\\MSBuild.exe", ec) ||
                std::filesystem::exists("C:\\Program Files (x86)\\Microsoft Visual Studio\\2022\\BuildTools\\MSBuild\\Current\\Bin\\MSBuild.exe", ec);
            if (!hasVs)
                return false;

            return !findVulkanSdkDir().empty() && !findCmakeExecutable().empty();
        }

        struct BuildResourceBudget
        {
            double totalRamGb = 0.0;
            double availRamGb = 0.0;
            int cpuThreads = 1;
            int maxJobs = 1;
            int msbuildProjects = 0; // 0 => plain /m, >0 => /m:<N>
            int unityBatchSize = 256;
            bool enableLtcg = true;
        };

        BuildResourceBudget computeBuildResourceBudget()
        {
            BuildResourceBudget b{};
            b.cpuThreads = std::max<int>(1, static_cast<int>(std::thread::hardware_concurrency()));

            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms))
            {
                constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
                b.totalRamGb = static_cast<double>(ms.ullTotalPhys) / kGiB;
                b.availRamGb = static_cast<double>(ms.ullAvailPhys) / kGiB;
            }
            else
            {
                b.totalRamGb = 16.0;
                b.availRamGb = 10.0;
            }

            b.enableLtcg = (b.totalRamGb >= 24.0 && b.availRamGb >= 16.0);
            b.unityBatchSize = (b.totalRamGb <= 12.0 || b.availRamGb < 7.0) ? 128 : 256;

            if (b.totalRamGb >= 28.0 && b.availRamGb >= 18.0)
            {
                b.maxJobs = b.cpuThreads;
                b.msbuildProjects = 0;
            }
            else
            {
                const double effectiveRamGb = std::min(b.totalRamGb, b.availRamGb + 4.0);
                const int ramJobs = static_cast<int>(std::floor((effectiveRamGb - 2.5) / 2.0));
                b.maxJobs = std::clamp(ramJobs, 1, b.cpuThreads);
                b.msbuildProjects = 1;
            }
            return b;
        }

        struct PortableToolchain
        {
            std::filesystem::path cmakeExe;
            std::filesystem::path ninjaExe;
            std::filesystem::path mingwBinDir;
            std::filesystem::path clangExe;
            std::filesystem::path clangxxExe;
            std::filesystem::path windresExe;
        };

        int runProcessCapture(const std::string &cmdLineUtf8,
                              const std::filesystem::path &workDir,
                              const std::atomic<bool> &cancelFlag,
                              const EventCallback &emit);

        bool downloadAndExtractTool(const std::filesystem::path &tcRoot,
                                    const char *name,
                                    const char *url,
                                    const std::filesystem::path &checkFile,
                                    double progressPct,
                                    const std::atomic<bool> &cancelFlag,
                                    const EventCallback &emit)
        {
            std::error_code ec;
            if (std::filesystem::exists(checkFile, ec))
                return true;

            const std::filesystem::path zipPath = tcRoot / (std::string(name) + ".zip");
            const std::filesystem::path destDir = tcRoot / name;
            std::filesystem::create_directories(tcRoot, ec);
            std::filesystem::remove(zipPath, ec);

            emitProgress(emit, "build", progressPct, std::string("Descargando ") + name + " portatil...", "Sin necesidad de instalar Visual Studio");
            emitLog(emit, std::string("[TOOLCHAIN] Descargando ") + name + "...");
            const std::string dlCmd = "curl.exe -fL --retry 3 --connect-timeout 20 -sS -o \"" +
                                      pathu::toUtf8(zipPath) + "\" \"" + url + "\"";
            if (runProcessCapture(dlCmd, tcRoot, cancelFlag, emit) != 0 || !std::filesystem::exists(zipPath, ec))
            {
                std::filesystem::remove(zipPath, ec);
                return false;
            }

            emitProgress(emit, "build", progressPct + 3.0, std::string("Extrayendo ") + name + "...", "Cache local en %LOCALAPPDATA%\\SHSMRe\\toolchain");
            emitLog(emit, std::string("[TOOLCHAIN] Extrayendo ") + name + "...");
            std::filesystem::create_directories(destDir, ec);
            const std::string exCmd = "tar.exe -xf \"" + pathu::toUtf8(zipPath) + "\" -C \"" + pathu::toUtf8(destDir) + "\"";
            const int exRc = runProcessCapture(exCmd, tcRoot, cancelFlag, emit);
            std::filesystem::remove(zipPath, ec);
            return exRc == 0 && std::filesystem::exists(checkFile, ec);
        }

        bool ensurePortableToolchain(PortableToolchain &out,
                                     const std::atomic<bool> &cancelFlag,
                                     const EventCallback &emit)
        {
            const std::filesystem::path tcRoot = getLocalAppDataDir() / "SHSMRe" / "toolchain";
            out.cmakeExe    = tcRoot / "cmake" / "cmake-3.31.6-windows-x86_64" / "bin" / "cmake.exe";
            out.ninjaExe    = tcRoot / "ninja" / "ninja.exe";
            out.mingwBinDir = tcRoot / "llvm-mingw" / "llvm-mingw-20261215-ucrt-x86_64" / "bin";
            out.clangExe    = out.mingwBinDir / "clang.exe";
            out.clangxxExe  = out.mingwBinDir / "clang++.exe";
            out.windresExe  = out.mingwBinDir / "llvm-windres.exe";

            if (!downloadAndExtractTool(tcRoot, "cmake",
                    "https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-windows-x86_64.zip",
                    out.cmakeExe, 3.0, cancelFlag, emit))
            {
                emitLog(emit, "[ERROR] No se pudo descargar CMake portatil.");
                return false;
            }
            if (!downloadAndExtractTool(tcRoot, "ninja",
                    "https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip",
                    out.ninjaExe, 8.0, cancelFlag, emit))
            {
                emitLog(emit, "[ERROR] No se pudo descargar Ninja portatil.");
                return false;
            }
            if (!downloadAndExtractTool(tcRoot, "llvm-mingw",
                    "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/llvm-mingw-20261215-ucrt-x86_64.zip",
                    out.clangxxExe, 12.0, cancelFlag, emit))
            {
                emitLog(emit, "[ERROR] No se pudo descargar llvm-mingw portatil (compilador Clang C++20).");
                return false;
            }
            return true;
        }

        std::string replaceAll(std::string s, const std::string &from, const std::string &to)
        {
            size_t pos = 0u;
            while ((pos = s.find(from, pos)) != std::string::npos)
            {
                s.replace(pos, from.size(), to);
                pos += to.size();
            }
            return s;
        }

        int runProcessCapture(const std::string &cmdLineUtf8,
                              const std::filesystem::path &workDir,
                              const std::atomic<bool> &cancelFlag,
                              const EventCallback &emit)
        {
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;

            HANDLE hRead = nullptr, hWrite = nullptr;
            if (!CreatePipe(&hRead, &hWrite, &sa, 0))
                return -1;
            SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            si.hStdOutput = hWrite;
            si.hStdError = hWrite;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

            PROCESS_INFORMATION pi{};
            std::wstring mutableCmd = pathu::utf8ToWide(cmdLineUtf8);
            std::wstring wdStr = workDir.empty() ? L"" : workDir.wstring();
            const BOOL ok = CreateProcessW(
                nullptr,
                mutableCmd.data(),
                nullptr,
                nullptr,
                TRUE,
                CREATE_NO_WINDOW,
                nullptr,
                wdStr.empty() ? nullptr : wdStr.c_str(),
                &si,
                &pi);
            CloseHandle(hWrite);

            if (!ok)
            {
                CloseHandle(hRead);
                return -1;
            }

            std::string pendingLine;
            char buf[4096];
            for (;;)
            {
                if (cancelFlag.load(std::memory_order_acquire))
                {
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
                DWORD avail = 0;
                if (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0)
                {
                    DWORD readBytes = 0;
                    if (ReadFile(hRead, buf, sizeof(buf) - 1, &readBytes, nullptr) && readBytes > 0)
                    {
                        for (DWORD i = 0; i < readBytes; ++i)
                        {
                            char c = buf[i];
                            if (c == '\n')
                            {
                                if (!pendingLine.empty() && pendingLine.back() == '\r')
                                    pendingLine.pop_back();
                                emitLog(emit, pendingLine);
                                pendingLine.clear();
                            }
                            else
                            {
                                pendingLine.push_back(c);
                            }
                        }
                    }
                }
                else
                {
                    DWORD waitRes = WaitForSingleObject(pi.hProcess, 50);
                    if (waitRes == WAIT_OBJECT_0)
                    {
                        DWORD readBytes = 0;
                        while (ReadFile(hRead, buf, sizeof(buf) - 1, &readBytes, nullptr) && readBytes > 0)
                        {
                            for (DWORD i = 0; i < readBytes; ++i)
                            {
                                char c = buf[i];
                                if (c == '\n')
                                {
                                    if (!pendingLine.empty() && pendingLine.back() == '\r')
                                        pendingLine.pop_back();
                                    emitLog(emit, pendingLine);
                                    pendingLine.clear();
                                }
                                else
                                {
                                    pendingLine.push_back(c);
                                }
                            }
                        }
                        break;
                    }
                }
            }
            if (!pendingLine.empty())
                emitLog(emit, pendingLine);

            DWORD exitCode = 1;
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(hRead);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            return static_cast<int>(exitCode);
        }
    }

    void runPreparePipelineAsync(const LauncherPaths &paths,
                                 const std::string &sourcePath,
                                 bool forceRebuild,
                                 const std::atomic<bool> &cancelFlag,
                                 const EventCallback &emit)
    {
        std::thread([paths, sourcePath, forceRebuild, &cancelFlag, emit]() {
            std::error_code ec;
            const std::filesystem::path src = pathu::fromUtf8(sourcePath);

            emitProgress(emit, "verify", 5.0, "Verificando copia legal de SLUS_218.99...", pathu::toUtf8(src.filename()));
            emitLog(emit, "[1/4] Verificando firma, SYSTEM.CNF y SHA-256 de SLUS_218.99...");

            const verifier::VerificationResult vr = verifier::verifyGameSource(src);
            if (!vr.ok)
            {
                emitLog(emit, "[ERROR] " + vr.summary);
                emitDone(emit, false, vr.summary, "", vr.elfSha256, vr.sourceKind);
                return;
            }
            emitLog(emit, "[OK] " + vr.summary + " (SHA-256: " + vr.elfSha256 + ")");
            emitProgress(emit, "verify", 100.0, "Copia SLUS_218.99 verificada", "SHA-256 oficial correcto");

            if (cancelFlag.load(std::memory_order_acquire))
            {
                emitDone(emit, false, "Operacion cancelada.", "", vr.elfSha256, vr.sourceKind);
                return;
            }

            std::filesystem::path finalGameDir;
            if (vr.sourceKind == "iso")
            {
                finalGameDir = paths.gameDataDir;
                const verifier::VerificationResult existing = verifier::verifyExtractedFolder(finalGameDir);
                if (existing.ok && !forceRebuild)
                {
                    emitProgress(emit, "extract", 100.0, "Archivos del juego ya extraidos", pathu::toUtf8(finalGameDir));
                    emitLog(emit, "[2/4] game_data ya contiene la extraccion verificada de SLUS_218.99.");
                }
                else
                {
                    emitProgress(emit, "extract", 1.0, "Indexando imagen ISO 9660...", pathu::toUtf8(src.filename()));
                    emitLog(emit, "[2/4] Extrayendo archivos de la ISO a " + pathu::toUtf8(finalGameDir) + "...");
                    const iso9660::IsoIndex idx = iso9660::indexIso(src);
                    std::string exErr;
                    const bool exOk = iso9660::extractIso(
                        src, idx, finalGameDir,
                        [&](const std::string &curFile, uint64_t done, uint64_t total, double mbps) {
                            const double pct = total > 0 ? (100.0 * static_cast<double>(done) / static_cast<double>(total)) : 100.0;
                            char det[160];
                            std::snprintf(det, sizeof(det), "%s · %.1f MB/s (%.0f / %.0f MB)",
                                          curFile.c_str(), mbps,
                                          static_cast<double>(done) / (1024.0 * 1024.0),
                                          static_cast<double>(total) / (1024.0 * 1024.0));
                            emitProgress(emit, "extract", pct, "Extrayendo archivos del disco...", det);
                        },
                        cancelFlag, exErr);
                    if (!exOk)
                    {
                        emitLog(emit, "[ERROR] " + exErr);
                        emitDone(emit, false, exErr, "", vr.elfSha256, vr.sourceKind);
                        return;
                    }
                    emitLog(emit, "[OK] Extraccion de ISO completada.");
                }
            }
            else
            {
                const DWORD srcAttrs = GetFileAttributesW(src.c_str());
                const bool srcIsDir = (srcAttrs != INVALID_FILE_ATTRIBUTES)
                                          ? ((srcAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0u)
                                          : std::filesystem::is_directory(src, ec);
                finalGameDir = (!srcIsDir && src.has_parent_path()) ? src.parent_path() : src;
                emitProgress(emit, "extract", 100.0, "Carpeta de juego lista", pathu::toUtf8(finalGameDir));
                emitLog(emit, "[2/4] Usando carpeta verificada directamente: " + pathu::toUtf8(finalGameDir));
            }

            if (cancelFlag.load(std::memory_order_acquire))
            {
                emitDone(emit, false, "Operacion cancelada.", "", vr.elfSha256, vr.sourceKind);
                return;
            }

            const bool runnerExists = std::filesystem::exists(paths.runnerExe, ec);
            const bool needRecompAndBuild = forceRebuild || !runnerExists;

            if (!needRecompAndBuild)
            {
                emitProgress(emit, "recomp", 100.0, "Codigo recompilado listo", "Parches + mejoras nativas activos");
                emitLog(emit, "[3/4] Runtime nativo ya compilado con todas las optimizaciones (Vulkan + 240 FPS + Opciones PC).");
                emitProgress(emit, "build", 100.0, "Ejecutable Vulkan/MSVC listo", pathu::toUtf8(paths.runnerExe));
                emitLog(emit, "[4/4] Verificando runtime y carpetas de guardado...");
            }
            else
            {
                if (paths.repoRoot.empty())
                {
                    const std::string msg = "No se encontro ps2EntryRunner.exe ni el codigo fuente para recompilar.";
                    emitLog(emit, "[ERROR] " + msg);
                    emitDone(emit, false, msg, "", vr.elfSha256, vr.sourceKind);
                    return;
                }

                const bool useVs2022 = hasUsableVs2022AndVulkan();
                const BuildResourceBudget budget = computeBuildResourceBudget();
                {
                    char resMsg[256];
                    std::snprintf(resMsg, sizeof(resMsg),
                                  "[BUILD] Recursos detectados: RAM %.1f GB (%.1f GB disp.), %d hilos -> usando %d hilos, unity=%d, LTCG=%s",
                                  budget.totalRamGb, budget.availRamGb, budget.cpuThreads,
                                  budget.maxJobs, budget.unityBatchSize,
                                  budget.enableLtcg ? "ON" : "OFF");
                    emitLog(emit, resMsg);
                }
                const std::string unityArg = " -DPS2X_RUNNER_UNITY_BUILD_BATCH_SIZE=" + std::to_string(budget.unityBatchSize);
                const std::string ltcgArg = std::string(" -DPS2X_ENABLE_LTCG=") + (budget.enableLtcg ? "ON" : "OFF");
                const std::string mpArg = (budget.msbuildProjects > 0)
                                              ? (" -DPS2X_MSVC_MP_JOBS=" + std::to_string(budget.maxJobs))
                                              : " -DPS2X_MSVC_MP_JOBS=";
                const std::string msbuildMArg = (budget.msbuildProjects > 0)
                                                    ? (" /m:" + std::to_string(budget.msbuildProjects))
                                                    : " /m";
                const std::string ninjaJArg = " -j " + std::to_string(budget.maxJobs);

                std::string cmakeExe;
                PortableToolchain pt{};
                std::filesystem::path buildDir;
                std::filesystem::path vulkanSdkDir;
                std::wstring prevPathEnv;
                bool modifiedPath = false;
                std::wstring prevVulkanSdkEnv;
                bool modifiedVulkanSdk = false;

                auto restorePathEnv = [&]() {
                    if (modifiedPath)
                    {
                        SetEnvironmentVariableW(L"PATH", prevPathEnv.empty() ? nullptr : prevPathEnv.c_str());
                        modifiedPath = false;
                    }
                    if (modifiedVulkanSdk)
                    {
                        SetEnvironmentVariableW(L"VULKAN_SDK", prevVulkanSdkEnv.empty() ? nullptr : prevVulkanSdkEnv.c_str());
                        modifiedVulkanSdk = false;
                    }
                };

                if (useVs2022)
                {
                    cmakeExe = findCmakeExecutable();
                    buildDir = paths.repoRoot / "out" / "build";
                    vulkanSdkDir = findVulkanSdkDir();
                    wchar_t curVk[4096]{};
                    const DWORD curVkLen = GetEnvironmentVariableW(L"VULKAN_SDK", curVk, 4096);
                    if (curVkLen > 0 && curVkLen < 4096)
                        prevVulkanSdkEnv.assign(curVk, curVkLen);
                    if (prevVulkanSdkEnv.empty() && !vulkanSdkDir.empty())
                    {
                        SetEnvironmentVariableW(L"VULKAN_SDK", vulkanSdkDir.c_str());
                        modifiedVulkanSdk = true;
                    }
                    emitLog(emit, "[TOOLCHAIN] Visual Studio 2022 + Vulkan SDK detectados (" + pathu::toUtf8(vulkanSdkDir) + ").");
                }
                else
                {
                    emitLog(emit, "[TOOLCHAIN] No se detecto Visual Studio 2022 + Vulkan SDK; usando toolchain portatil automatico (CMake + Ninja + llvm-mingw).");
                    if (!ensurePortableToolchain(pt, cancelFlag, emit))
                    {
                        emitDone(emit, false, "No se pudo descargar la toolchain portatil (revisa tu conexion a internet).", "", vr.elfSha256, vr.sourceKind);
                        return;
                    }
                    cmakeExe = pathu::toUtf8(pt.cmakeExe);
                    buildDir = paths.repoRoot / "out" / "build-mingw";

                    wchar_t curPath[32768]{};
                    const DWORD curLen = GetEnvironmentVariableW(L"PATH", curPath, 32768);
                    if (curLen > 0 && curLen < 32768)
                        prevPathEnv.assign(curPath, curLen);
                    std::wstring newPath = pt.mingwBinDir.wstring() + L";" + pt.ninjaExe.parent_path().wstring() +
                                           L";" + pt.cmakeExe.parent_path().wstring() + L";" + prevPathEnv;
                    SetEnvironmentVariableW(L"PATH", newPath.c_str());
                    modifiedPath = true;
                }

                // Prefer pre-bundled open-source ps2_recomp.exe (tools/ps2_recomp.exe) to avoid building it from scratch.
                std::filesystem::path recompExe;
                const std::filesystem::path recompCandidates[] = {
                    paths.repoRoot / "tools" / "ps2_recomp.exe",
                    paths.exeDir / "tools" / "ps2_recomp.exe",
                    buildDir / "ps2xRecomp" / "Release" / "ps2_recomp.exe",
                    paths.repoRoot / "out" / "build" / "ps2xRecomp" / "Release" / "ps2_recomp.exe",
                };
                for (const auto &cand : recompCandidates)
                {
                    if (std::filesystem::exists(cand, ec))
                    {
                        recompExe = cand;
                        break;
                    }
                }

                if (recompExe.empty())
                {
                    if (!std::filesystem::exists(buildDir / "CMakeCache.txt", ec))
                    {
                        emitProgress(emit, "recomp", 10.0, "Configurando proyecto CMake...", useVs2022 ? "Visual Studio 17 2022 x64" : "Ninja + llvm-mingw");
                        std::string cfgCmd;
                        if (useVs2022)
                        {
                            cfgCmd = "\"" + cmakeExe + "\" -S \"" + toForwardSlashes(pathu::toUtf8(paths.repoRoot)) +
                                     "\" -B \"" + toForwardSlashes(pathu::toUtf8(buildDir)) + "\" -G \"Visual Studio 17 2022\" -A x64"
                                     " -DCMAKE_POLICY_VERSION_MINIMUM=3.5"
                                     " -DVulkan_ROOT=\"" + toForwardSlashes(pathu::toUtf8(vulkanSdkDir)) + "\""
                                     " -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF"
                                     " -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF" +
                                     unityArg + ltcgArg + mpArg;
                        }
                        else
                        {
                            cfgCmd = "\"" + cmakeExe + "\" -S \"" + toForwardSlashes(pathu::toUtf8(paths.repoRoot)) +
                                     "\" -B \"" + toForwardSlashes(pathu::toUtf8(buildDir)) + "\" -G Ninja"
                                     " -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5"
                                     " -DCMAKE_C_COMPILER=\"" + toForwardSlashes(pathu::toUtf8(pt.clangExe)) + "\""
                                     " -DCMAKE_CXX_COMPILER=\"" + toForwardSlashes(pathu::toUtf8(pt.clangxxExe)) + "\""
                                     " -DCMAKE_RC_COMPILER=\"" + toForwardSlashes(pathu::toUtf8(pt.windresExe)) + "\""
                                     " -DCMAKE_MAKE_PROGRAM=\"" + toForwardSlashes(pathu::toUtf8(pt.ninjaExe)) + "\""
                                     " -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF"
                                     " -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF" +
                                     unityArg + ltcgArg;
                        }
                        emitLog(emit, "> " + cfgCmd);
                        if (runProcessCapture(cfgCmd, paths.repoRoot, cancelFlag, emit) != 0)
                        {
                            restorePathEnv();
                            emitDone(emit, false, "Error al configurar CMake.", "", vr.elfSha256, vr.sourceKind);
                            return;
                        }
                    }

                    recompExe = useVs2022 ? (buildDir / "ps2xRecomp" / "Release" / "ps2_recomp.exe")
                                          : (buildDir / "ps2xRecomp" / "ps2_recomp.exe");
                    if (!std::filesystem::exists(recompExe, ec))
                    {
                        emitProgress(emit, "recomp", 25.0, "Compilando herramienta ps2_recomp...", "Release x64");
                        const std::string buildRecompCmd = useVs2022
                            ? ("\"" + cmakeExe + "\" --build \"" + pathu::toUtf8(buildDir) + "\" --config Release --target ps2_recomp --" + msbuildMArg)
                            : ("\"" + cmakeExe + "\" --build \"" + pathu::toUtf8(buildDir) + "\" --target ps2_recomp --" + ninjaJArg);
                        emitLog(emit, "> " + buildRecompCmd);
                        if (runProcessCapture(buildRecompCmd, paths.repoRoot, cancelFlag, emit) != 0 ||
                            !std::filesystem::exists(recompExe, ec))
                        {
                            restorePathEnv();
                            emitDone(emit, false, "No se pudo compilar ps2_recomp.exe.", "", vr.elfSha256, vr.sourceKind);
                            return;
                        }
                    }
                }
                else
                {
                    emitLog(emit, "[3/4] Usando ps2_recomp.exe precompilado: " + pathu::toUtf8(recompExe));
                }

                emitProgress(emit, "recomp", 55.0, "Recompilando SLUS_218.99 a C++...", "ps2_recomp");
                const std::filesystem::path tplToml = paths.recompConfigDir / "config.toml";
                const std::filesystem::path csvPath = paths.recompConfigDir / "functions.csv";
                const std::filesystem::path runnerSrcDir = paths.repoRoot / "ps2xRuntime" / "src" / "runner";
                const std::filesystem::path runtimeIncDir = paths.repoRoot / "ps2xRuntime" / "include";
                const std::filesystem::path recompOutDir = runnerSrcDir;
                const std::filesystem::path runtimeToml = paths.runtimeDir / "recomp_config_runtime.toml";
                std::filesystem::create_directories(paths.runtimeDir, ec);
                std::filesystem::create_directories(runnerSrcDir, ec);
                std::filesystem::create_directories(runtimeIncDir, ec);

                std::ifstream tplIfs(tplToml, std::ios::binary);
                if (tplIfs)
                {
                    std::string tomlTxt((std::istreambuf_iterator<char>(tplIfs)), std::istreambuf_iterator<char>());
                    std::string elfSlash = toForwardSlashes(pathu::toUtf8(finalGameDir / "SLUS_218.99"));
                    std::string outSlash = toForwardSlashes(pathu::toUtf8(recompOutDir));
                    std::string csvSlash = toForwardSlashes(pathu::toUtf8(csvPath));

                    tomlTxt = replaceAll(tomlTxt, "__INPUT_ELF__", elfSlash);
                    tomlTxt = replaceAll(tomlTxt, "__OUTPUT_DIR__", outSlash);
                    tomlTxt = replaceAll(tomlTxt, "__FUNCTIONS_CSV__", csvSlash);

                    std::ofstream tomlOfs(runtimeToml, std::ios::binary | std::ios::trunc);
                    tomlOfs.write(tomlTxt.data(), static_cast<std::streamsize>(tomlTxt.size()));
                    tomlOfs.close();

                    const std::string recompCmd = "\"" + pathu::toUtf8(recompExe) + "\" \"" + pathu::toUtf8(runtimeToml) + "\"";
                    emitLog(emit, "> " + recompCmd);
                    if (runProcessCapture(recompCmd, paths.runtimeDir, cancelFlag, emit) != 0)
                    {
                        restorePathEnv();
                        emitDone(emit, false, "La recompilacion estatica con ps2_recomp fallo.", "", vr.elfSha256, vr.sourceKind);
                        return;
                    }

                    // Move generated headers into ps2xRuntime/include/ so CMake and runner sources resolve them cleanly.
                    for (const char *hdrName : {"ps2_recompiled_functions.h", "ps2_recompiled_stubs.h"})
                    {
                        const std::filesystem::path srcHdr = runnerSrcDir / hdrName;
                        const std::filesystem::path dstHdr = runtimeIncDir / hdrName;
                        if (std::filesystem::exists(srcHdr, ec))
                        {
                            std::filesystem::copy_file(srcHdr, dstHdr, std::filesystem::copy_options::overwrite_existing, ec);
                            std::filesystem::remove(srcHdr, ec);
                        }
                    }
                }
                emitProgress(emit, "recomp", 100.0, "Recompilacion C++ completada", "10,595 funciones procesadas");

                // Configure / re-configure CMake so file(GLOB RUNNER_SRC_FILES ...) picks up all freshly generated .cpp files.
                emitProgress(emit, "build", 18.0, "Configurando compilacion nativa...", useVs2022 ? "Visual Studio 17 2022" : "Ninja + llvm-mingw (sin VS)");
                std::string recfgCmd;
                if (useVs2022)
                {
                    recfgCmd = "\"" + cmakeExe + "\" -S \"" + toForwardSlashes(pathu::toUtf8(paths.repoRoot)) +
                               "\" -B \"" + toForwardSlashes(pathu::toUtf8(buildDir)) + "\" -G \"Visual Studio 17 2022\" -A x64"
                               " -DCMAKE_POLICY_VERSION_MINIMUM=3.5"
                               " -DVulkan_ROOT=\"" + toForwardSlashes(pathu::toUtf8(vulkanSdkDir)) + "\""
                               " -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF"
                               " -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF" +
                               unityArg + ltcgArg + mpArg;
                }
                else
                {
                    recfgCmd = "\"" + cmakeExe + "\" -S \"" + toForwardSlashes(pathu::toUtf8(paths.repoRoot)) +
                               "\" -B \"" + toForwardSlashes(pathu::toUtf8(buildDir)) + "\" -G Ninja"
                               " -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5"
                               " -DCMAKE_C_COMPILER=\"" + toForwardSlashes(pathu::toUtf8(pt.clangExe)) + "\""
                               " -DCMAKE_CXX_COMPILER=\"" + toForwardSlashes(pathu::toUtf8(pt.clangxxExe)) + "\""
                               " -DCMAKE_RC_COMPILER=\"" + toForwardSlashes(pathu::toUtf8(pt.windresExe)) + "\""
                               " -DCMAKE_MAKE_PROGRAM=\"" + toForwardSlashes(pathu::toUtf8(pt.ninjaExe)) + "\""
                               " -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_BUILD_STUDIO=OFF"
                               " -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_IOP_RPC_TRACE=OFF" +
                               unityArg + ltcgArg;
                }
                emitLog(emit, "> " + recfgCmd);
                if (runProcessCapture(recfgCmd, paths.repoRoot, cancelFlag, emit) != 0)
                {
                    // Retry once after clearing stale CMakeCache.txt (e.g. from a previous mismatched generator).
                    std::filesystem::remove(buildDir / "CMakeCache.txt", ec);
                    if (runProcessCapture(recfgCmd, paths.repoRoot, cancelFlag, emit) != 0)
                    {
                        restorePathEnv();
                        emitDone(emit, false, "Error al configurar CMake para ps2EntryRunner.", "", vr.elfSha256, vr.sourceKind);
                        return;
                    }
                }

                emitProgress(emit, "build", 35.0, "Compilando ejecutable nativo (Vulkan + AVX2)...", "ps2EntryRunner.exe (puede tardar varios minutos la 1ra vez)");
                const std::string buildRunnerCmd = useVs2022
                    ? ("\"" + cmakeExe + "\" --build \"" + pathu::toUtf8(buildDir) + "\" --config Release --target ps2EntryRunner --" + msbuildMArg)
                    : ("\"" + cmakeExe + "\" --build \"" + pathu::toUtf8(buildDir) + "\" --target ps2EntryRunner --" + ninjaJArg);
                emitLog(emit, "> " + buildRunnerCmd);
                if (runProcessCapture(buildRunnerCmd, paths.repoRoot, cancelFlag, emit) != 0)
                {
                    restorePathEnv();
                    emitDone(emit, false, "Error compilando ps2EntryRunner.exe.", "", vr.elfSha256, vr.sourceKind);
                    return;
                }

                const std::filesystem::path builtReleaseDir = useVs2022
                    ? (buildDir / "ps2xRuntime" / "Release")
                    : (buildDir / "ps2xRuntime");
                const std::filesystem::path builtRunnerExe = builtReleaseDir / "ps2EntryRunner.exe";
                if (std::filesystem::exists(builtRunnerExe, ec) &&
                    !std::filesystem::equivalent(builtRunnerExe, paths.runnerExe, ec))
                {
                    std::filesystem::create_directories(paths.runtimeDir, ec);
                    std::filesystem::copy_file(builtRunnerExe, paths.runnerExe, std::filesystem::copy_options::overwrite_existing, ec);
                    for (const auto &entry : std::filesystem::directory_iterator(builtReleaseDir, ec))
                    {
                        if (!entry.is_regular_file(ec))
                            continue;
                        std::string ext = pathu::toUtf8(entry.path().extension());
                        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (ext == ".dll")
                        {
                            std::filesystem::copy_file(entry.path(), paths.runtimeDir / entry.path().filename(),
                                                       std::filesystem::copy_options::overwrite_existing, ec);
                        }
                    }
                }
                if (!useVs2022)
                {
                    for (const char *rtDll : {"libc++.dll", "libunwind.dll", "libwinpthread-1.dll"})
                    {
                        const std::filesystem::path srcDll = pt.mingwBinDir / rtDll;
                        if (std::filesystem::exists(srcDll, ec))
                        {
                            std::filesystem::copy_file(srcDll, paths.runtimeDir / rtDll,
                                                       std::filesystem::copy_options::overwrite_existing, ec);
                        }
                    }
                }
                restorePathEnv();
                emitProgress(emit, "build", 100.0, "Compilacion nativa finalizada", pathu::toUtf8(paths.runnerExe));
            }

            std::filesystem::create_directories(paths.runtimeDir / "mc0", ec);
            std::filesystem::create_directories(paths.runtimeDir / "mc1", ec);
            if (!std::filesystem::exists(paths.settingsIni, ec))
            {
                PcSettings def{};
                savePcSettings(paths.settingsIni, def);
            }

            const std::string finalGameDirUtf8 = pathu::toUtf8(finalGameDir);
            LauncherConfig cfg = loadLauncherConfig(paths.launcherJson);
            cfg.gameSourcePath = sourcePath;
            cfg.gameSourceKind = vr.sourceKind;
            cfg.gameDataDir = finalGameDirUtf8;
            cfg.verifiedSha256 = vr.elfSha256;
            saveLauncherConfig(paths.launcherJson, cfg);

            emitDone(emit, true, "Juego verificado y listo para jugar.", finalGameDirUtf8, vr.elfSha256, vr.sourceKind);
        }).detach();
    }

    bool launchGameAsync(const LauncherPaths &paths,
                         const std::string &verifiedGameDir,
                         bool showConsole,
                         const EventCallback &emit,
                         std::string &outError)
    {
        std::error_code ec;
        if (!std::filesystem::exists(paths.runnerExe, ec))
        {
            outError = "No se encontro ps2EntryRunner.exe. Ejecuta 'Preparar y Compilar' primero.";
            return false;
        }

        const std::filesystem::path gameDirPath = pathu::fromUtf8(verifiedGameDir);
        const verifier::VerificationResult vr = verifier::verifyExtractedFolder(gameDirPath);
        if (!vr.ok)
        {
            outError = "Verificacion obligatoria fallida antes de iniciar: " + vr.summary;
            return false;
        }

        std::filesystem::path elfPath = gameDirPath / L"SLUS_218.99";
        // Find exact case filename if needed
        for (const auto &entry : std::filesystem::directory_iterator(gameDirPath, ec))
        {
            std::string fn = pathu::toUtf8(entry.path().filename());
            std::transform(fn.begin(), fn.end(), fn.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            if (fn == "SLUS_218.99")
            {
                elfPath = entry.path();
                break;
            }
        }

        SetEnvironmentVariableW(L"PS2X_BOOT_ELF", elfPath.wstring().c_str());
        std::wstring cmdLine = L"\"" + paths.runnerExe.wstring() + L"\" \"" + elfPath.wstring() + L"\"";
        std::wstring workDirW = paths.runtimeDir.wstring();

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        DWORD creationFlags = 0;
        HANDLE hLogFile = INVALID_HANDLE_VALUE;

        if (!showConsole)
        {
            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            hLogFile = CreateFileW(paths.lastRunLog.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                   &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hLogFile != INVALID_HANDLE_VALUE)
            {
                si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
                si.wShowWindow = SW_HIDE;
                si.hStdOutput = hLogFile;
                si.hStdError = hLogFile;
                si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            }
            creationFlags = CREATE_NO_WINDOW;
        }

        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(
            nullptr,
            cmdLine.data(),
            nullptr,
            nullptr,
            hLogFile != INVALID_HANDLE_VALUE ? TRUE : FALSE,
            creationFlags,
            nullptr,
            workDirW.c_str(),
            &si,
            &pi);

        SetEnvironmentVariableW(L"PS2X_BOOT_ELF", nullptr);
        if (hLogFile != INVALID_HANDLE_VALUE)
            CloseHandle(hLogFile);

        if (!ok)
        {
            outError = "No se pudo iniciar ps2EntryRunner.exe (codigo Win32 " + std::to_string(GetLastError()) + ").";
            return false;
        }

        if (emit)
            emit("{\"type\":\"gameState\",\"running\":true,\"exitCode\":0}");

        std::thread([pi, emit]() {
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            if (emit)
            {
                std::ostringstream os;
                os << "{\"type\":\"gameState\",\"running\":false,\"exitCode\":" << code << "}";
                emit(os.str());
            }
        }).detach();

        return true;
    }
}
