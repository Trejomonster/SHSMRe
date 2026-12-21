#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <fstream>
#include <string>
#include <filesystem>
#include <exception>
#include <algorithm>
#include <cstdlib>
#if defined(_WIN32)
#include <process.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::string extractJsonStrSimple(const std::string &txt, const std::string &key)
    {
        const std::string needle = "\"" + key + "\"";
        size_t pos = txt.find(needle);
        if (pos == std::string::npos) return "";
        pos = txt.find(':', pos + needle.size());
        if (pos == std::string::npos) return "";
        pos = txt.find('"', pos + 1);
        if (pos == std::string::npos) return "";
        ++pos;
        std::string out;
        while (pos < txt.size())
        {
            char c = txt[pos++];
            if (c == '"') break;
            if (c == '\\' && pos < txt.size())
            {
                char esc = txt[pos++];
                if (esc == '\\' || esc == '"' || esc == '/') out.push_back(esc);
                else out.push_back(esc);
            }
            else out.push_back(c);
        }
        return out;
    }

    std::filesystem::path fsPathFromUtf8OrAcp(const std::string &s)
    {
        if (s.empty())
            return {};
        std::error_code ec;
        std::u8string u8(reinterpret_cast<const char8_t *>(s.data()), s.size());
        std::filesystem::path pUtf8(u8);
        if (std::filesystem::exists(pUtf8, ec))
            return pUtf8;
        return std::filesystem::path(s);
    }

    std::string fsPathToUtf8(const std::filesystem::path &p)
    {
        const std::u8string u8 = p.u8string();
        return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
#if defined(_WIN32)
        if (const wchar_t *wBoot = _wgetenv(L"PS2X_BOOT_ELF"))
        {
            if (wBoot[0] != L'\0')
            {
                std::cout << "Using PS2X_BOOT_ELF boot path" << std::endl;
                return std::filesystem::path(wBoot);
            }
        }
#endif
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return fsPathFromUtf8OrAcp(argv[1]);
        }
#if defined(PLATFORM_VITA) && defined(PS2X_DEFAULT_BOOT_ELF)
        return std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#else
        std::error_code ec;
        std::filesystem::path baseDir = std::filesystem::current_path(ec);
        if (argc >= 1 && argv[0] && argv[0][0] != '\0')
        {
            std::filesystem::path exeP = std::filesystem::absolute(fsPathFromUtf8OrAcp(argv[0]), ec);
            if (!exeP.empty() && exeP.has_parent_path())
                baseDir = exeP.parent_path();
        }

        const std::filesystem::path localGameDataElf = baseDir / "game_data" / "SLUS_218.99";
        if (std::filesystem::exists(localGameDataElf, ec))
            return localGameDataElf;

        const std::filesystem::path cfgJson = baseDir / "launcher_settings.json";
        if (std::filesystem::exists(cfgJson, ec))
        {
            std::ifstream ifs(cfgJson, std::ios::binary);
            std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            const std::string gd = extractJsonStrSimple(txt, "gameDataDir");
            if (!gd.empty())
            {
                const std::filesystem::path cfgElf = fsPathFromUtf8OrAcp(gd) / "SLUS_218.99";
                if (std::filesystem::exists(cfgElf, ec))
                    return cfgElf;
            }
        }

#if defined(_WIN32)
        const std::filesystem::path launcherExe = baseDir / "ShatteredMemoriesLauncher.exe";
        if (std::filesystem::exists(launcherExe, ec))
        {
            const std::wstring wLauncher = launcherExe.wstring();
            _wspawnl(_P_NOWAIT, wLauncher.c_str(), wLauncher.c_str(), nullptr);
            std::_Exit(0);
        }
#endif
        throw std::runtime_error("Copia de SLUS_218.99 requerida. Abre ShatteredMemoriesLauncher.exe para seleccionar tu juego.");
#endif
    }
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();

    try
    {
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

        std::string filePathStr = fsPathToUtf8(pathObj);
        std::string elfName = fsPathToUtf8(pathObj.filename());
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        PS2DebugPanel debugPanel;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
        std::_Exit(0);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
