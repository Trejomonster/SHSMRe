#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

class GS;
class VU1Interpreter;
class PS2Vfs;
struct PS2VfsMounts;
class PS2RomDevice;

namespace ps2_state
{
    struct BinWriter
    {
        std::vector<uint8_t> &buf;

        void writeBytes(const void *src, size_t n)
        {
            if (n == 0u)
                return;
            const auto *p = static_cast<const uint8_t *>(src);
            buf.insert(buf.end(), p, p + n);
        }

        template <typename T>
        void writePod(const T &v)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            writeBytes(&v, sizeof(T));
        }

        void writeString(const std::string &s)
        {
            const uint32_t len = static_cast<uint32_t>(s.size());
            writePod(len);
            writeBytes(s.data(), len);
        }
    };

    struct BinReader
    {
        const uint8_t *cur = nullptr;
        const uint8_t *end = nullptr;
        bool ok = true;

        bool readBytes(void *dst, size_t n)
        {
            if (!ok || n > static_cast<size_t>(end - cur))
            {
                ok = false;
                return false;
            }
            if (n > 0u)
            {
                std::memcpy(dst, cur, n);
                cur += n;
            }
            return true;
        }

        template <typename T>
        bool readPod(T &v)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            return readBytes(&v, sizeof(T));
        }

        bool readString(std::string &s)
        {
            uint32_t len = 0u;
            if (!readPod(len) || len > 1024u * 1024u)
            {
                ok = false;
                return false;
            }
            s.resize(len);
            return readBytes(s.data(), len);
        }
    };

    void saveGsFrontendState(GS &gs, std::vector<uint8_t> &out);
    bool loadGsFrontendState(GS &gs, const uint8_t *&cur, const uint8_t *end);

    void saveVuState(const VU1Interpreter &vu, std::vector<uint8_t> &out);
    bool loadVuState(VU1Interpreter &vu, const uint8_t *&cur, const uint8_t *end);
    void invalidateVuCaches();

    void saveSifState(std::vector<uint8_t> &out);
    bool loadSifState(const uint8_t *&cur, const uint8_t *end);

    void savePadState(std::vector<uint8_t> &out);
    bool loadPadState(const uint8_t *&cur, const uint8_t *end);

    void saveAudioStubState(std::vector<uint8_t> &out);
    bool loadAudioStubState(const uint8_t *&cur, const uint8_t *end);

    void saveSyscallState(std::vector<uint8_t> &out);
    bool loadSyscallState(const uint8_t *&cur, const uint8_t *end);

    void saveVfsState(PS2Vfs &vfs, std::vector<uint8_t> &out);
    bool loadVfsState(PS2Vfs &vfs, const PS2VfsMounts &mounts, const PS2RomDevice &rom, const uint8_t *&cur, const uint8_t *end);

    void saveMc2State(std::vector<uint8_t> &out);
    bool loadMc2State(const uint8_t *&cur, const uint8_t *end);
}
