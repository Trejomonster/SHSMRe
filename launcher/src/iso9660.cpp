#include "iso9660.h"
#include "path_utf8.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <fstream>

namespace iso9660
{
    namespace
    {
        uint32_t readLe32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) |
                   (static_cast<uint32_t>(p[3]) << 24u);
        }

        bool readSector(std::ifstream &ifs, uint32_t lba, uint32_t sectorSize, uint32_t dataOffset, uint8_t out2048[2048])
        {
            const uint64_t fileOff = static_cast<uint64_t>(lba) * static_cast<uint64_t>(sectorSize) + static_cast<uint64_t>(dataOffset);
            ifs.seekg(static_cast<std::streamoff>(fileOff), std::ios::beg);
            if (!ifs)
                return false;
            ifs.read(reinterpret_cast<char *>(out2048), 2048);
            return ifs.gcount() == 2048;
        }

        std::string cleanIsoName(const uint8_t *raw, size_t len)
        {
            std::string s(reinterpret_cast<const char *>(raw), len);
            const size_t semi = s.find(';');
            if (semi != std::string::npos)
                s.resize(semi);
            while (!s.empty() && s.back() == '.')
                s.pop_back();
            return s;
        }

        std::string toUpperAscii(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return s;
        }

        bool walkDirectory(std::ifstream &ifs,
                           const IsoIndex &idx,
                           uint32_t dirLba,
                           uint32_t dirSize,
                           const std::string &prefix,
                           std::vector<FileEntry> &outFiles,
                           int depth)
        {
            if (depth > 16 || dirSize == 0u || dirSize > 64u * 1024u * 1024u)
                return false;

            const uint32_t numSectors = (dirSize + 2047u) / 2048u;
            std::vector<uint8_t> dirBuf(static_cast<size_t>(numSectors) * 2048u);
            for (uint32_t s = 0u; s < numSectors; ++s)
            {
                if (!readSector(ifs, dirLba + s, idx.sectorSize, idx.dataOffset, dirBuf.data() + static_cast<size_t>(s) * 2048u))
                    return false;
            }

            size_t pos = 0u;
            while (pos < dirSize)
            {
                const uint8_t recLen = dirBuf[pos];
                if (recLen == 0u)
                {
                    const size_t nextSec = ((pos / 2048u) + 1u) * 2048u;
                    if (nextSec <= pos || nextSec >= dirSize)
                        break;
                    pos = nextSec;
                    continue;
                }
                if (pos + recLen > dirBuf.size() || recLen < 34u)
                    break;

                const uint8_t *rec = dirBuf.data() + pos;
                const uint32_t extentLba = readLe32(rec + 2u);
                const uint32_t dataLen = readLe32(rec + 10u);
                const uint8_t flags = rec[25u];
                const uint8_t nameLen = rec[32u];
                const bool isDir = (flags & 0x02u) != 0u;

                if (nameLen > 0u && pos + 33u + nameLen <= dirBuf.size())
                {
                    const bool isDot = (nameLen == 1u && (rec[33u] == 0x00u || rec[33u] == 0x01u));
                    if (!isDot)
                    {
                        const std::string name = cleanIsoName(rec + 33u, nameLen);
                        if (!name.empty())
                        {
                            const std::string relPath = prefix.empty() ? name : (prefix + "/" + name);
                            if (isDir)
                            {
                                walkDirectory(ifs, idx, extentLba, dataLen, relPath, outFiles, depth + 1);
                            }
                            else
                            {
                                FileEntry fe{};
                                fe.relativePath = relPath;
                                fe.lba = extentLba;
                                fe.size = dataLen;
                                fe.isDir = false;
                                outFiles.push_back(std::move(fe));
                            }
                        }
                    }
                }
                pos += recLen;
            }
            return true;
        }
    }

    IsoIndex indexIso(const std::filesystem::path &isoPath)
    {
        IsoIndex idx{};
        std::ifstream ifs(isoPath, std::ios::binary);
        if (!ifs)
        {
            idx.error = "No se pudo abrir el archivo ISO.";
            return idx;
        }

        struct LayoutCandidate { uint32_t secSize; uint32_t dataOff; };
        constexpr LayoutCandidate kCandidates[3] = {
            {2048u, 0u},
            {2352u, 24u},
            {2352u, 16u},
        };

        uint8_t pvd[2048]{};
        bool foundPvd = false;
        for (const auto &c : kCandidates)
        {
            ifs.clear();
            if (readSector(ifs, 16u, c.secSize, c.dataOff, pvd))
            {
                if (pvd[0] == 0x01u && std::memcmp(pvd + 1u, "CD001", 5u) == 0)
                {
                    idx.sectorSize = c.secSize;
                    idx.dataOffset = c.dataOff;
                    foundPvd = true;
                    break;
                }
            }
        }

        if (!foundPvd)
        {
            idx.error = "El archivo no es una imagen ISO 9660 de PlayStation 2 valida (falta firma CD001).";
            return idx;
        }

        std::string volId(reinterpret_cast<const char *>(pvd + 40u), 32u);
        while (!volId.empty() && (volId.back() == ' ' || volId.back() == '\0'))
            volId.pop_back();
        idx.volumeId = volId;

        const uint8_t *rootRec = pvd + 156u;
        const uint32_t rootLba = readLe32(rootRec + 2u);
        const uint32_t rootSize = readLe32(rootRec + 10u);

        if (!walkDirectory(ifs, idx, rootLba, rootSize, "", idx.files, 0))
        {
            idx.error = "Error al leer el arbol de directorios ISO 9660.";
            return idx;
        }

        uint64_t total = 0u;
        for (const auto &f : idx.files)
            total += f.size;
        idx.totalFileBytes = total;
        idx.valid = true;
        return idx;
    }

    bool readFileFromIso(const std::filesystem::path &isoPath,
                         const IsoIndex &index,
                         const std::string &relativePathUpper,
                         std::vector<uint8_t> &outBytes,
                         std::string &outError)
    {
        if (!index.valid)
        {
            outError = "Indice ISO invalido.";
            return false;
        }
        const std::string target = toUpperAscii(relativePathUpper);
        const FileEntry *found = nullptr;
        for (const auto &f : index.files)
        {
            if (toUpperAscii(f.relativePath) == target)
            {
                found = &f;
                break;
            }
        }
        if (!found)
        {
            outError = "Archivo no encontrado en la ISO: " + relativePathUpper;
            return false;
        }

        std::ifstream ifs(isoPath, std::ios::binary);
        if (!ifs)
        {
            outError = "No se pudo abrir la ISO para lectura.";
            return false;
        }

        outBytes.resize(static_cast<size_t>(found->size));
        uint64_t remaining = found->size;
        uint32_t curLba = found->lba;
        size_t dstOff = 0u;
        uint8_t secBuf[2048]{};
        while (remaining > 0u)
        {
            if (!readSector(ifs, curLba, index.sectorSize, index.dataOffset, secBuf))
            {
                outError = "Error leyendo sector de la ISO para " + found->relativePath;
                return false;
            }
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, 2048u));
            std::memcpy(outBytes.data() + dstOff, secBuf, chunk);
            dstOff += chunk;
            remaining -= chunk;
            ++curLba;
        }
        return true;
    }

    bool extractIso(const std::filesystem::path &isoPath,
                    const IsoIndex &index,
                    const std::filesystem::path &destDir,
                    const ExtractProgressFn &progressCb,
                    const std::atomic<bool> &cancelFlag,
                    std::string &outError)
    {
        if (!index.valid)
        {
            outError = "Indice ISO invalido.";
            return false;
        }

        std::ifstream ifs(isoPath, std::ios::binary);
        if (!ifs)
        {
            outError = "No se pudo abrir la ISO para extraer.";
            return false;
        }

        std::error_code ec;
        std::filesystem::create_directories(destDir, ec);
        if (ec)
        {
            outError = "No se pudo crear la carpeta destino: " + ec.message();
            return false;
        }

        constexpr size_t kChunkSectors = 512u; // 1 MB contiguous fast path for 2048-byte ISOs
        std::vector<uint8_t> bulkBuf(kChunkSectors * 2048u);
        uint8_t secBuf[2048]{};

        uint64_t bytesDone = 0u;
        const auto startTime = std::chrono::steady_clock::now();
        auto lastEmit = startTime;

        for (const FileEntry &fe : index.files)
        {
            if (cancelFlag.load(std::memory_order_acquire))
            {
                outError = "Extraccion cancelada por el usuario.";
                return false;
            }

            std::filesystem::path outPath = destDir / pathu::fromUtf8(fe.relativePath);
            std::filesystem::create_directories(outPath.parent_path(), ec);

            std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                outError = "No se pudo escribir el archivo extraido: " + fe.relativePath;
                return false;
            }

            uint64_t remaining = fe.size;
            uint32_t curLba = fe.lba;

            while (remaining > 0u)
            {
                if (cancelFlag.load(std::memory_order_acquire))
                {
                    outError = "Extraccion cancelada por el usuario.";
                    return false;
                }

                if (index.sectorSize == 2048u && index.dataOffset == 0u)
                {
                    const uint64_t wantBytes = std::min<uint64_t>(remaining, bulkBuf.size());
                    const uint64_t fileOff = static_cast<uint64_t>(curLba) * 2048ull;
                    ifs.seekg(static_cast<std::streamoff>(fileOff), std::ios::beg);
                    ifs.read(reinterpret_cast<char *>(bulkBuf.data()), static_cast<std::streamsize>(wantBytes));
                    if (static_cast<uint64_t>(ifs.gcount()) != wantBytes)
                    {
                        outError = "Error de lectura en ISO extrayendo " + fe.relativePath;
                        return false;
                    }
                    ofs.write(reinterpret_cast<const char *>(bulkBuf.data()), static_cast<std::streamsize>(wantBytes));
                    if (!ofs)
                    {
                        outError = "Error de escritura extrayendo " + fe.relativePath;
                        return false;
                    }
                    const uint32_t advSectors = static_cast<uint32_t>((wantBytes + 2047ull) / 2048ull);
                    curLba += advSectors;
                    remaining -= wantBytes;
                    bytesDone += wantBytes;
                }
                else
                {
                    if (!readSector(ifs, curLba, index.sectorSize, index.dataOffset, secBuf))
                    {
                        outError = "Error leyendo sector RAW de la ISO en " + fe.relativePath;
                        return false;
                    }
                    const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, 2048u));
                    ofs.write(reinterpret_cast<const char *>(secBuf), static_cast<std::streamsize>(chunk));
                    if (!ofs)
                    {
                        outError = "Error de escritura extrayendo " + fe.relativePath;
                        return false;
                    }
                    ++curLba;
                    remaining -= chunk;
                    bytesDone += chunk;
                }

                const auto now = std::chrono::steady_clock::now();
                if (progressCb && std::chrono::duration_cast<std::chrono::milliseconds>(now - lastEmit).count() >= 60)
                {
                    const double sec = std::max(0.001, std::chrono::duration<double>(now - startTime).count());
                    const double mbps = (static_cast<double>(bytesDone) / (1024.0 * 1024.0)) / sec;
                    progressCb(fe.relativePath, bytesDone, index.totalFileBytes, mbps);
                    lastEmit = now;
                }
            }
        }

        if (progressCb)
        {
            const double sec = std::max(0.001, std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count());
            const double mbps = (static_cast<double>(bytesDone) / (1024.0 * 1024.0)) / sec;
            progressCb("Completado", bytesDone, index.totalFileBytes, mbps);
        }
        return true;
    }
}
