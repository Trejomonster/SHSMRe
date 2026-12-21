#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace verifier
{
    inline constexpr const char *kExpectedGameId = "SLUS_218.99";
    inline constexpr uint64_t kExpectedElfSize = 4812944ull;
    inline constexpr const char *kExpectedElfSha256 =
        "1F2A60A386E4A4550E5A3E30D0BF2C2F88B4BD81D29213914855C5CA8F9AC5A2";

    struct CheckItem
    {
        std::string name;
        bool ok = false;
        std::string detail;
    };

    struct VerificationResult
    {
        bool ok = false;
        std::string sourceKind; // "iso" or "folder"
        std::string detectedId;
        std::string elfSha256;
        uint64_t elfSize = 0u;
        uint64_t totalSizeBytes = 0u;
        std::string summary;
        std::vector<CheckItem> checks;
    };

    std::string sha256Bytes(const uint8_t *data, size_t len);
    std::string sha256File(const std::filesystem::path &path);

    VerificationResult verifyGameSource(const std::filesystem::path &sourcePath);
    VerificationResult verifyExtractedFolder(const std::filesystem::path &folderPath);
}
