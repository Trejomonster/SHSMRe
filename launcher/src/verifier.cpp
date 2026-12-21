#include "verifier.h"
#include "iso9660.h"
#include "path_utf8.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace verifier
{
    namespace
    {
        std::string toUpperAscii(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return s;
        }

        std::string hexEncode(const uint8_t *bytes, size_t len)
        {
            static constexpr char kHex[] = "0123456789ABCDEF";
            std::string out;
            out.reserve(len * 2u);
            for (size_t i = 0u; i < len; ++i)
            {
                out.push_back(kHex[(bytes[i] >> 4u) & 0xFu]);
                out.push_back(kHex[bytes[i] & 0xFu]);
            }
            return out;
        }

        bool isValidPs2MipsElf(const uint8_t *data, size_t len)
        {
            if (!data || len < 52u)
                return false;
            if (data[0] != 0x7Fu || data[1] != 'E' || data[2] != 'L' || data[3] != 'F')
                return false;
            if (data[4] != 1u || data[5] != 1u)
                return false;
            const uint16_t eType = static_cast<uint16_t>(data[16]) | (static_cast<uint16_t>(data[17]) << 8u);
            const uint16_t eMachine = static_cast<uint16_t>(data[18]) | (static_cast<uint16_t>(data[19]) << 8u);
            return (eType == 2u && eMachine == 8u);
        }

        std::string parseBootIdFromSystemCnf(const std::string &cnfText)
        {
            const std::string upper = toUpperAscii(cnfText);
            const size_t pos = upper.find("CDROM0:");
            if (pos == std::string::npos)
                return "";
            size_t start = pos + 7u;
            while (start < upper.size() && (upper[start] == '\\' || upper[start] == '/'))
                ++start;
            size_t end = start;
            while (end < upper.size() && upper[end] != ';' && upper[end] != '\r' && upper[end] != '\n' && upper[end] != ' ')
                ++end;
            return upper.substr(start, end - start);
        }

        bool findFileCaseInsensitive(const std::filesystem::path &dir, const std::string &targetUpper, std::filesystem::path &outPath)
        {
            std::error_code ec;
            if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec))
                return false;
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (toUpperAscii(pathu::toUtf8(entry.path().filename())) == targetUpper)
                {
                    outPath = entry.path();
                    return true;
                }
            }
            return false;
        }
    }

    std::string sha256Bytes(const uint8_t *data, size_t len)
    {
        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        DWORD hashObjSize = 0, cbData = 0, hashLen = 0;
        std::string hex;

        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
            return hex;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(DWORD), &cbData, 0) == 0 &&
            BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(DWORD), &cbData, 0) == 0)
        {
            std::vector<uint8_t> hashObj(hashObjSize);
            std::vector<uint8_t> digest(hashLen);
            if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) == 0)
            {
                if (BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0 &&
                    BCryptFinishHash(hHash, digest.data(), hashLen, 0) == 0)
                {
                    hex = hexEncode(digest.data(), digest.size());
                }
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return hex;
    }

    std::string sha256File(const std::filesystem::path &path)
    {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs)
            return "";

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        DWORD hashObjSize = 0, cbData = 0, hashLen = 0;
        std::string hex;

        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
            return hex;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(DWORD), &cbData, 0) == 0 &&
            BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(DWORD), &cbData, 0) == 0)
        {
            std::vector<uint8_t> hashObj(hashObjSize);
            std::vector<uint8_t> digest(hashLen);
            std::vector<uint8_t> buf(256u * 1024u);
            if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) == 0)
            {
                bool readOk = true;
                while (ifs)
                {
                    ifs.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
                    const std::streamsize got = ifs.gcount();
                    if (got > 0)
                    {
                        if (BCryptHashData(hHash, buf.data(), static_cast<ULONG>(got), 0) != 0)
                        {
                            readOk = false;
                            break;
                        }
                    }
                }
                if (readOk && BCryptFinishHash(hHash, digest.data(), hashLen, 0) == 0)
                {
                    hex = hexEncode(digest.data(), digest.size());
                }
                BCryptDestroyHash(hHash);
            }
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return hex;
    }

    VerificationResult verifyExtractedFolder(const std::filesystem::path &folderPath)
    {
        VerificationResult res{};
        res.sourceKind = "folder";

        std::error_code ec;
        if (!std::filesystem::exists(folderPath, ec) || !std::filesystem::is_directory(folderPath, ec))
        {
            res.summary = "La carpeta seleccionada no existe.";
            return res;
        }

        std::filesystem::path cnfPath;
        bool cnfOk = false;
        if (findFileCaseInsensitive(folderPath, "SYSTEM.CNF", cnfPath))
        {
            std::ifstream ifs(cnfPath, std::ios::binary);
            std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            res.detectedId = parseBootIdFromSystemCnf(txt);
            cnfOk = (res.detectedId == kExpectedGameId);
            res.checks.push_back({"SYSTEM.CNF", cnfOk,
                cnfOk ? "BOOT2 = SLUS_218.99 (PS2 USA)"
                      : (res.detectedId.empty() ? "No se encontro BOOT2 valido" : ("ID detectado: " + res.detectedId + " (se requiere SLUS_218.99)"))});
        }
        else
        {
            res.checks.push_back({"SYSTEM.CNF", false, "Archivo SYSTEM.CNF faltante en la carpeta"});
        }

        std::filesystem::path elfPath;
        bool elfOk = false;
        if (findFileCaseInsensitive(folderPath, kExpectedGameId, elfPath))
        {
            res.elfSize = std::filesystem::file_size(elfPath, ec);
            std::ifstream ifs(elfPath, std::ios::binary);
            std::vector<uint8_t> elfBytes(static_cast<size_t>(std::min<uint64_t>(res.elfSize, 16ull * 1024ull * 1024ull)));
            if (ifs && !elfBytes.empty())
                ifs.read(reinterpret_cast<char *>(elfBytes.data()), static_cast<std::streamsize>(elfBytes.size()));

            const bool headerOk = isValidPs2MipsElf(elfBytes.data(), elfBytes.size());
            res.elfSha256 = sha256Bytes(elfBytes.data(), elfBytes.size());
            const bool hashMatch = (res.elfSha256 == kExpectedElfSha256);
            elfOk = headerOk && hashMatch && (res.elfSize == kExpectedElfSize);

            if (elfOk)
                res.checks.push_back({"SLUS_218.99 (ELF)", true, "SHA-256 oficial verificado (4.59 MB)"});
            else if (!headerOk)
                res.checks.push_back({"SLUS_218.99 (ELF)", false, "El archivo SLUS_218.99 no es un ELF MIPS32 valido"});
            else
                res.checks.push_back({"SLUS_218.99 (ELF)", false, "SHA-256 no coincide con SLUS_218.99 USA oficial (" + res.elfSha256.substr(0, 12) + "...)"});
        }
        else
        {
            res.checks.push_back({"SLUS_218.99 (ELF)", false, "Falta el ejecutable obligatorio SLUS_218.99"});
        }

        std::filesystem::path dataArc, igcArc;
        const bool dataOk = findFileCaseInsensitive(folderPath, "DATA.ARC", dataArc) && std::filesystem::file_size(dataArc, ec) > 100ull * 1024ull * 1024ull;
        const bool igcOk = findFileCaseInsensitive(folderPath, "IGC.ARC", igcArc) && std::filesystem::file_size(igcArc, ec) > 100ull * 1024ull * 1024ull;
        res.checks.push_back({"DATA.ARC", dataOk, dataOk ? "Presente y completo" : "Falta DATA.ARC o esta incompleto"});
        res.checks.push_back({"IGC.ARC", igcOk, igcOk ? "Presente y completo" : "Falta IGC.ARC o esta incompleto"});

        std::filesystem::path modDir, movDir;
        bool modOk = false, movOk = false;
        if (findFileCaseInsensitive(folderPath, "MODULES", modDir) && std::filesystem::is_directory(modDir, ec))
        {
            std::filesystem::path fmodIrx;
            modOk = findFileCaseInsensitive(modDir, "FMODEX.IRX", fmodIrx);
        }
        if (findFileCaseInsensitive(folderPath, "MOVIES", movDir) && std::filesystem::is_directory(movDir, ec))
        {
            std::filesystem::path introMov;
            movOk = findFileCaseInsensitive(movDir, "INTRO", introMov);
        }
        res.checks.push_back({"MODULES/*.IRX", modOk, modOk ? "Modulos IOP verificados" : "Falta carpeta MODULES/ o FMODEX.IRX"});
        res.checks.push_back({"MOVIES/*", movOk, movOk ? "Cinematicas del disco verificadas" : "Falta carpeta MOVIES/ o archivos de video"});

        uint64_t totalSz = 0u;
        for (const auto &e : std::filesystem::recursive_directory_iterator(folderPath, ec))
        {
            if (e.is_regular_file(ec))
                totalSz += e.file_size(ec);
        }
        res.totalSizeBytes = totalSz;

        res.ok = cnfOk && elfOk && dataOk && igcOk && modOk && movOk;
        if (res.ok)
            res.summary = "Copia legal de Silent Hill: Shattered Memories (SLUS_218.99 USA) verificada correctamente.";
        else if (!res.detectedId.empty() && res.detectedId != kExpectedGameId)
            res.summary = "Juego incompatible detectado (" + res.detectedId + "). Se requiere obligatoriamente SLUS_218.99 (PS2 USA).";
        else
            res.summary = "La carpeta no contiene un volcado completo y valido de SLUS_218.99.";

        return res;
    }

    VerificationResult verifyGameSource(const std::filesystem::path &sourcePath)
    {
        const DWORD attrs = GetFileAttributesW(sourcePath.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES)
        {
            std::error_code ec;
            if (!std::filesystem::exists(sourcePath, ec))
            {
                VerificationResult res{};
                res.sourceKind = "iso";
                res.summary = "El archivo seleccionado no existe.";
                return res;
            }
        }
        else if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u)
        {
            return verifyExtractedFolder(sourcePath);
        }

        std::error_code ec;
        if (std::filesystem::is_directory(sourcePath, ec))
            return verifyExtractedFolder(sourcePath);

        // If the user directly selected SLUS_218.99, SYSTEM.CNF, DATA.ARC, IGC.ARC,
        // or a raw PS2 ELF binary inside an extracted game folder, verify its parent folder.
        const std::string baseUpper = toUpperAscii(pathu::toUtf8(sourcePath.filename()));
        bool isExtractedGameMember =
            (baseUpper == "SLUS_218.99" || baseUpper == "SLUS_218.99;1" ||
             baseUpper == "SYSTEM.CNF" || baseUpper == "SYSTEM.CNF;1" ||
             baseUpper == "DATA.ARC" || baseUpper == "DATA.ARC;1" ||
             baseUpper == "IGC.ARC" || baseUpper == "IGC.ARC;1");
        if (!isExtractedGameMember)
        {
            std::ifstream hdrIfs(sourcePath, std::ios::binary);
            if (hdrIfs)
            {
                uint8_t hdr[52]{};
                hdrIfs.read(reinterpret_cast<char *>(hdr), sizeof(hdr));
                if (hdrIfs.gcount() == static_cast<std::streamsize>(sizeof(hdr)) && isValidPs2MipsElf(hdr, sizeof(hdr)))
                    isExtractedGameMember = true;
            }
        }
        if (isExtractedGameMember && sourcePath.has_parent_path())
            return verifyExtractedFolder(sourcePath.parent_path());

        VerificationResult res{};
        res.sourceKind = "iso";

        const iso9660::IsoIndex idx = iso9660::indexIso(sourcePath);
        if (!idx.valid)
        {
            res.summary = idx.error;
            res.checks.push_back({"Imagen ISO 9660", false, idx.error});
            return res;
        }
        res.totalSizeBytes = idx.totalFileBytes;

        std::vector<uint8_t> cnfBytes;
        std::string err;
        bool cnfOk = false;
        if (iso9660::readFileFromIso(sourcePath, idx, "SYSTEM.CNF", cnfBytes, err))
        {
            std::string txt(reinterpret_cast<const char *>(cnfBytes.data()), cnfBytes.size());
            res.detectedId = parseBootIdFromSystemCnf(txt);
            cnfOk = (res.detectedId == kExpectedGameId);
            res.checks.push_back({"SYSTEM.CNF", cnfOk,
                cnfOk ? "BOOT2 = SLUS_218.99 (PS2 USA)"
                      : (res.detectedId.empty() ? "No se encontro BOOT2 valido" : ("ID detectado: " + res.detectedId + " (se requiere SLUS_218.99)"))});
        }
        else
        {
            res.checks.push_back({"SYSTEM.CNF", false, "Falta SYSTEM.CNF dentro de la ISO"});
        }

        std::vector<uint8_t> elfBytes;
        bool elfOk = false;
        if (iso9660::readFileFromIso(sourcePath, idx, kExpectedGameId, elfBytes, err))
        {
            res.elfSize = elfBytes.size();
            const bool headerOk = isValidPs2MipsElf(elfBytes.data(), elfBytes.size());
            res.elfSha256 = sha256Bytes(elfBytes.data(), elfBytes.size());
            const bool hashMatch = (res.elfSha256 == kExpectedElfSha256);
            elfOk = headerOk && hashMatch && (res.elfSize == kExpectedElfSize);
            res.checks.push_back({"SLUS_218.99 (ELF)", elfOk,
                elfOk ? "SHA-256 oficial verificado (4.59 MB)"
                      : ("SHA-256 no coincide con SLUS_218.99 USA oficial (" + res.elfSha256.substr(0, 12) + "...)")});
        }
        else
        {
            res.checks.push_back({"SLUS_218.99 (ELF)", false, "No se encontro SLUS_218.99 dentro de la ISO"});
        }

        bool dataOk = false, igcOk = false, modOk = false, movOk = false;
        for (const auto &f : idx.files)
        {
            const std::string up = toUpperAscii(f.relativePath);
            if (up == "DATA.ARC" && f.size > 100ull * 1024ull * 1024ull) dataOk = true;
            if (up == "IGC.ARC" && f.size > 100ull * 1024ull * 1024ull) igcOk = true;
            if (up == "MODULES/FMODEX.IRX") modOk = true;
            if (up == "MOVIES/INTRO") movOk = true;
        }
        res.checks.push_back({"DATA.ARC", dataOk, dataOk ? "Presente en ISO" : "Falta DATA.ARC"});
        res.checks.push_back({"IGC.ARC", igcOk, igcOk ? "Presente en ISO" : "Falta IGC.ARC"});
        res.checks.push_back({"MODULES/*.IRX", modOk, modOk ? "Modulos IOP presentes" : "Falta MODULES/FMODEX.IRX"});
        res.checks.push_back({"MOVIES/*", movOk, movOk ? "Cinematicas presentes" : "Falta MOVIES/INTRO"});

        res.ok = cnfOk && elfOk && dataOk && igcOk && modOk && movOk;
        if (res.ok)
            res.summary = "ISO oficial de Silent Hill: Shattered Memories (SLUS_218.99 USA) verificada.";
        else if (!res.detectedId.empty() && res.detectedId != kExpectedGameId)
            res.summary = "ISO de otro titulo o region (" + res.detectedId + "). Se requiere forzosamente SLUS_218.99 (PS2 USA).";
        else
            res.summary = "La imagen ISO no corresponde a un volcado valido de SLUS_218.99.";

        return res;
    }
}
