#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace ps2x::iop::detail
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
}
