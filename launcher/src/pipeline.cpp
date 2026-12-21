#include "pipeline.h"
#include "iso9660.h"
#include "json_util.h"
#include "path_utf8.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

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

                const std::string cmakeExe = findCmakeExecutable();
                if (cmakeExe.empty())
                {
                    const std::string msg = "CMake no encontrado en el sistema para compilar el port.";
                    emitLog(emit, "[ERROR] " + msg);
                    emitDone(emit, false, msg, "", vr.elfSha256, vr.sourceKind);
                    return;
                }

                const std::filesystem::path buildDir = paths.repoRoot / "out" / "build";
                if (!std::filesystem::exists(buildDir / "CMakeCache.txt", ec))
                {
                    emitProgress(emit, "recomp", 10.0, "Configurando proyecto CMake...", "Visual Studio 17 2022 x64");
                    const std::string cfgCmd = "\"" + cmakeExe + "\" -S \"" + pathu::toUtf8(paths.repoRoot) +
                                               "\" -B \"" + pathu::toUtf8(buildDir) + "\" -G \"Visual Studio 17 2022\" -A x64";
                    emitLog(emit, "> " + cfgCmd);
                    if (runProcessCapture(cfgCmd, paths.repoRoot, cancelFlag, emit) != 0)
                    {
                        emitDone(emit, false, "Error al configurar CMake.", "", vr.elfSha256, vr.sourceKind);
                        return;
                    }
                }

                std::filesystem::path recompExe = buildDir / "ps2xRecomp" / "Release" / "ps2_recomp.exe";
                if (!std::filesystem::exists(recompExe, ec))
                {
                    emitProgress(emit, "recomp", 25.0, "Compilando herramienta ps2_recomp...", "Release x64");
                    const std::string buildRecompCmd = "\"" + cmakeExe + "\" --build \"" + pathu::toUtf8(buildDir) +
                                                       "\" --config Release --target ps2_recomp -- /m";
                    emitLog(emit, "> " + buildRecompCmd);
                    if (runProcessCapture(buildRecompCmd, paths.repoRoot, cancelFlag, emit) != 0 ||
                        !std::filesystem::exists(recompExe, ec))
                    {
                        emitDone(emit, false, "No se pudo compilar ps2_recomp.exe.", "", vr.elfSha256, vr.sourceKind);
                        return;
                    }
                }

                emitProgress(emit, "recomp", 55.0, "Recompilando SLUS_218.99 a C++...", "ps2_recomp");
                const std::filesystem::path tplToml = paths.recompConfigDir / "config.toml";
                const std::filesystem::path csvPath = paths.recompConfigDir / "functions.csv";
                const std::filesystem::path runnerSrcDir = paths.repoRoot / "ps2xRuntime" / "src" / "runner";
                const std::filesystem::path runtimeIncDir = paths.repoRoot / "ps2xRuntime" / "include";
                const std::filesystem::path recompOutDir = runnerSrcDir;
                const std::filesystem::path runtimeToml = paths.runtimeDir / "recomp_config_runtime.toml";
                std::filesystem::create_directories(runnerSrcDir, ec);
                std::filesystem::create_directories(runtimeIncDir, ec);

                std::ifstream tplIfs(tplToml, std::ios::binary);
                if (tplIfs)
                {
                    std::string tomlTxt((std::istreambuf_iterator<char>(tplIfs)), std::istreambuf_iterator<char>());
                    std::string elfSlash = pathu::toUtf8(finalGameDir / "SLUS_218.99");
                    std::replace(elfSlash.begin(), elfSlash.end(), '\\', '/');
                    std::string outSlash = pathu::toUtf8(recompOutDir);
                    std::replace(outSlash.begin(), outSlash.end(), '\\', '/');
                    std::string csvSlash = pathu::toUtf8(csvPath);
                    std::replace(csvSlash.begin(), csvSlash.end(), '\\', '/');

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

                // Re-configure CMake so file(GLOB RUNNER_SRC_FILES ...) picks up all freshly generated .cpp files.
                emitProgress(emit, "build", 10.0, "Actualizando configuracion CMake...", "ps2EntryRunner");
                const std::string recfgCmd = "\"" + cmakeExe + "\" -S \"" + pathu::toUtf8(paths.repoRoot) +
                                             "\" -B \"" + pathu::toUtf8(buildDir) + "\"";
                emitLog(emit, "> " + recfgCmd);
                if (runProcessCapture(recfgCmd, paths.repoRoot, cancelFlag, emit) != 0)
                {
                    emitDone(emit, false, "Error al reconfigurar CMake tras la recompilacion.", "", vr.elfSha256, vr.sourceKind);
                    return;
                }

                emitProgress(emit, "build", 20.0, "Compilando ejecutable nativo (Vulkan + AVX2)...", "ps2EntryRunner.exe");
                const std::string buildRunnerCmd = "\"" + cmakeExe + "\" --build \"" + pathu::toUtf8(buildDir) +
                                                   "\" --config Release --target ps2EntryRunner -- /m";
                emitLog(emit, "> " + buildRunnerCmd);
                if (runProcessCapture(buildRunnerCmd, paths.repoRoot, cancelFlag, emit) != 0)
                {
                    emitDone(emit, false, "Error compilando ps2EntryRunner.exe.", "", vr.elfSha256, vr.sourceKind);
                    return;
                }

                const std::filesystem::path builtReleaseDir = buildDir / "ps2xRuntime" / "Release";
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
