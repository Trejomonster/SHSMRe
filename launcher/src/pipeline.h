#pragma once

#include "settings_io.h"
#include "verifier.h"

#include <atomic>
#include <functional>
#include <string>

namespace pipeline
{
    using EventCallback = std::function<void(const std::string &jsonEvent)>;

    // Runs the full 4-stage pipeline on a background thread:
    // 1) Strict SLUS_218.99 verification
    // 2) ISO extraction (if ISO) or direct folder validation
    // 3) Static recompilation via ps2_recomp.exe (if forceRebuild or runner missing)
    // 4) Native C++/Vulkan compilation via CMake/MSVC (if forceRebuild or runner missing)
    void runPreparePipelineAsync(const LauncherPaths &paths,
                                 const std::string &sourcePath,
                                 bool forceRebuild,
                                 const std::atomic<bool> &cancelFlag,
                                 const EventCallback &emit);

    // Launches ps2EntryRunner.exe with the verified SLUS_218.99 ELF and monitors it.
    bool launchGameAsync(const LauncherPaths &paths,
                         const std::string &verifiedGameDir,
                         bool showConsole,
                         const EventCallback &emit,
                         std::string &outError);
}
