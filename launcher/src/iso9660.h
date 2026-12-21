#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace iso9660
{
    struct FileEntry
    {
        std::string relativePath; // e.g. "SLUS_218.99", "MODULES/FMODEX.IRX"
        uint32_t lba = 0u;
        uint64_t size = 0u;
        bool isDir = false;
    };

    struct IsoIndex
    {
        bool valid = false;
        uint32_t sectorSize = 2048u;
        uint32_t dataOffset = 0u; // 0 for 2048-byte ISO, 24 for 2352-byte Mode2/Form1 BIN
        std::string volumeId;
        std::string error;
        std::vector<FileEntry> files;
        uint64_t totalFileBytes = 0u;
    };

    IsoIndex indexIso(const std::filesystem::path &isoPath);

    bool readFileFromIso(const std::filesystem::path &isoPath,
                         const IsoIndex &index,
                         const std::string &relativePathUpper,
                         std::vector<uint8_t> &outBytes,
                         std::string &outError);

    using ExtractProgressFn = std::function<void(const std::string &currentFile,
                                                 uint64_t bytesDone,
                                                 uint64_t bytesTotal,
                                                 double mbPerSec)>;

    bool extractIso(const std::filesystem::path &isoPath,
                    const IsoIndex &index,
                    const std::filesystem::path &destDir,
                    const ExtractProgressFn &progressCb,
                    const std::atomic<bool> &cancelFlag,
                    std::string &outError);
}
