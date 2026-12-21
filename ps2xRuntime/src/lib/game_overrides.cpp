#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "ps2_state_serialize.h"
#include "ps2_runtime_calls.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "ps2_log.h"
int32_t ps2GetShsmGameLanguage();
bool ps2GetShsmSkipIntroEnabled();
void ps2SetShsmTitleLoopReached(bool reached);
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#if defined(PS2X_USE_VULKAN)
#include "ps2_vk_host.h"
#endif
#include <cstring>
#include <ctime>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <vector>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
    std::mutex &registryMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::vector<ps2_game_overrides::Descriptor> &descriptorRegistry()
    {
        static std::vector<ps2_game_overrides::Descriptor> registry;
        return registry;
    }

    bool equalsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs)
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }

        for (size_t i = 0; i < lhs.size(); ++i)
        {
            const auto l = static_cast<unsigned char>(lhs[i]);
            const auto r = static_cast<unsigned char>(rhs[i]);
            if (std::tolower(l) != std::tolower(r))
            {
                return false;
            }
        }

        return true;
    }

    std::string fsPathToUtf8Safe(const std::filesystem::path &p)
    {
        const std::u8string u8 = p.u8string();
        return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
    }

    FILE *openHostFileUtf16(const std::filesystem::path &hostPath, const char *mode)
    {
#if defined(_WIN32)
        std::wstring wmode;
        for (const char *c = mode; *c; ++c)
            wmode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*c)));
        return _wfopen(hostPath.c_str(), wmode.c_str());
#else
        return std::fopen(hostPath.c_str(), mode);
#endif
    }

    std::string basenameFromPath(const std::string &path)
    {
        const size_t pos = path.find_last_of("/\\");
        if (pos != std::string::npos && pos + 1 < path.size())
        {
            return path.substr(pos + 1);
        }
        std::u8string u8(reinterpret_cast<const char8_t *>(path.data()), path.size());
        const std::filesystem::path fsPath(u8);
        const std::filesystem::path leaf = fsPath.filename();
        if (leaf.empty())
        {
            return path;
        }
        return fsPathToUtf8Safe(leaf);
    }

    std::optional<PS2Runtime::RecompiledFunction> resolveHandlerByName(std::string_view handlerName)
    {
        const std::string_view resolvedSyscall = ps2_runtime_calls::resolveSyscallName(handlerName);
        if (!resolvedSyscall.empty())
        {
#define PS2_RESOLVE_SYSCALL(name)                   \
    if (resolvedSyscall == std::string_view{#name}) \
    {                                               \
        return &ps2_syscalls::name;                 \
    }
            PS2_SYSCALL_LIST(PS2_RESOLVE_SYSCALL)
#undef PS2_RESOLVE_SYSCALL
        }

        const std::string_view resolvedStub = ps2_runtime_calls::resolveStubName(handlerName);
        if (!resolvedStub.empty())
        {
#define PS2_RESOLVE_STUB(name)                   \
    if (resolvedStub == std::string_view{#name}) \
    {                                            \
        return &ps2_stubs::name;                 \
    }
            PS2_STUB_LIST(PS2_RESOLVE_STUB)
#undef PS2_RESOLVE_STUB
        }

        return std::nullopt;
    }
}
namespace ps2_game_overrides
{
    AutoRegister::AutoRegister(const Descriptor &descriptor)
    {
        registerDescriptor(descriptor);
    }

    void registerDescriptor(const Descriptor &descriptor)
    {
        if (!descriptor.apply)
        {
            std::cerr << "[game_overrides] ignoring descriptor with null apply callback." << std::endl;
            return;
        }

        std::lock_guard<std::mutex> lock(registryMutex());
        descriptorRegistry().push_back(descriptor);
    }

    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName)
    {
        const auto resolved = resolveHandlerByName(handlerName);
        if (!resolved.has_value())
        {
            std::cerr << "[game_overrides] unresolved handler '" << handlerName
                      << "' for address 0x" << std::hex << address << std::dec << std::endl;
            return false;
        }

        return runtime.replaceFunction(address, resolved.value());
    }

    void applyMatching(PS2Runtime &runtime,
                       const std::string &elfPath,
                       uint32_t entry,
                       uint32_t fileCrc32,
                       bool fileCrcValid)
    {

        std::vector<Descriptor> descriptors;
        {
            std::lock_guard<std::mutex> lock(registryMutex());
            descriptors = descriptorRegistry();
        }

        if (descriptors.empty())
        {
            return;
        }

        const std::string elfName = basenameFromPath(elfPath);
        size_t appliedCount = 0;
        for (const Descriptor &descriptor : descriptors)
        {
            if (!descriptor.apply)
            {
                continue;
            }

            if (descriptor.elfName && descriptor.elfName[0] != '\0')
            {
                if (!equalsIgnoreCaseAscii(descriptor.elfName, elfName))
                {
                    continue;
                }
            }

            if (descriptor.entry != 0u && descriptor.entry != entry)
            {
                continue;
            }

            if (descriptor.crc32 != 0u)
            {
                if (!fileCrcValid || fileCrc32 != descriptor.crc32)
                {
                    continue;
                }
            }

            const char *name = (descriptor.name && descriptor.name[0] != '\0')
                                   ? descriptor.name
                                   : "unnamed";
            RUNTIME_LOG("[game_overrides] applying '" << name << "'");
            descriptor.apply(runtime);
            ++appliedCount;
        }

        if (appliedCount > 0)
        {
            RUNTIME_LOG("[game_overrides] applied " << appliedCount << " matching override(s).");
        }
    }
}

extern "C" void ps2NotifyShsmPhoneAudioEvent();
extern "C" void ps2NotifyShsmVoiceNoteAudioEvent();

void ps2SetShsmFlashlightOn(bool on);
namespace shsm
{
    namespace
    {
        constexpr int32_t kMc2Ok = 0;
        constexpr int32_t kMc2ErrNoEntry = static_cast<int32_t>(0x81010002u);
        constexpr int32_t kMc2ErrBusy = static_cast<int32_t>(0x81010010u);
        constexpr int32_t kMc2ErrExist = static_cast<int32_t>(0x81010011u);
        constexpr int32_t kMc2ErrNoCard = static_cast<int32_t>(0x81010013u);
        constexpr int32_t kMc2ErrInvalid = static_cast<int32_t>(0x81010016u);
        constexpr int32_t kMc2ErrBadName = static_cast<int32_t>(0x81010059u);

        constexpr int32_t kMc2CmdGetInfo = 2;
        constexpr int32_t kMc2CmdFormat = 3;
        constexpr int32_t kMc2CmdReadFile = 5;
        constexpr int32_t kMc2CmdWriteFile = 6;
        constexpr int32_t kMc2CmdCreateFile = 7;
        constexpr int32_t kMc2CmdDelete = 8;
        constexpr int32_t kMc2CmdGetDir = 10;
        constexpr int32_t kMc2CmdMkDir = 11;

        constexpr uint16_t kMc2AttrFile = 0x8417u;
        constexpr uint16_t kMc2AttrSubdir = 0x8427u;
        constexpr int32_t kMc2CardCapacityKb = 7900;

#pragma pack(push, 1)
        struct Mc2DateTime
        {
            uint8_t resv2 = 0;
            uint8_t sec = 0;
            uint8_t min = 0;
            uint8_t hour = 0;
            uint8_t day = 0;
            uint8_t month = 0;
            uint16_t year = 0;
        };

        struct Mc2DirEntry
        {
            Mc2DateTime created{};
            Mc2DateTime modified{};
            uint32_t fileSizeByte = 0;
            uint16_t attrFile = 0;
            uint16_t pad = 0;
            char entryName[32]{};
        };

        struct Mc2InfoParam
        {
            int32_t type = 2;
            int32_t format = 1;
            int32_t freeKb = kMc2CardCapacityKb;
        };
#pragma pack(pop)

        static_assert(sizeof(Mc2DateTime) == 8, "Mc2DateTime size mismatch");
        static_assert(sizeof(Mc2DirEntry) == 56, "Mc2DirEntry size mismatch");
        static_assert(sizeof(Mc2InfoParam) == 12, "Mc2InfoParam size mismatch");

        struct Mc2Socket
        {
            bool active = false;
            int32_t port = 2;
            int32_t slot = 0;
        };

        std::mutex g_mc2Mutex;
        Mc2Socket g_mc2Sockets[4]{};
        bool g_mc2HasAsync = false;
        int32_t g_mc2AsyncCmd = 0;
        int32_t g_mc2AsyncErr = 0;
        std::atomic<uint32_t> g_mc2LogCount{0u};

        void resetMc2State()
        {
            std::lock_guard<std::mutex> lock(g_mc2Mutex);
            for (Mc2Socket &s : g_mc2Sockets)
            {
                s = {};
            }
            g_mc2HasAsync = false;
            g_mc2AsyncCmd = 0;
            g_mc2AsyncErr = 0;
            g_mc2LogCount.store(0u, std::memory_order_relaxed);
        }

        template <typename Fn>
        void logMc2(const char *fnName, Fn &&builder)
        {
            constexpr uint32_t kLimit = 96u;
            const uint32_t n = g_mc2LogCount.fetch_add(1u, std::memory_order_relaxed);
            if (n >= kLimit)
            {
                return;
            }
            std::ostringstream oss;
            oss << "[MC2] #" << (n + 1u) << " " << fnName << " ";
            builder(oss);
            std::cout << oss.str() << std::endl;
        }

        std::string readGuestString(const uint8_t *rdram, uint32_t addr, size_t maxLen = 256u)
        {
            const char *ptr = reinterpret_cast<const char *>(getConstMemPtr(rdram, addr));
            if (!ptr)
            {
                return {};
            }
            const size_t len = strnlen(ptr, maxLen);
            return std::string(ptr, len);
        }

        std::filesystem::path mc2RootForPort(int32_t port)
        {
            const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
            std::filesystem::path root = paths.mcRoot;
            if (root.empty())
            {
                if (!paths.elfDirectory.empty())
                {
                    root = paths.elfDirectory / "mc0";
                }
                else
                {
                    std::error_code ec;
                    const auto cwd = std::filesystem::current_path(ec);
                    root = ec ? std::filesystem::path("mc0") : (cwd / "mc0");
                }
            }
            root = root.lexically_normal();
            if (port == 3)
            {
                const std::string leaf = fsPathToUtf8Safe(root.filename());
                std::string lower = leaf;
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lower == "mc0")
                {
                    return (root.parent_path() / "mc1").lexically_normal();
                }
                return (root.parent_path() / "mc1").lexically_normal();
            }
            return root;
        }

        const Mc2Socket *lookupSocketLocked(int32_t sock)
        {
            if (sock < 1 || sock > 4)
            {
                return nullptr;
            }
            const Mc2Socket &entry = g_mc2Sockets[sock - 1];
            return entry.active ? &entry : nullptr;
        }

        bool sanitizeMc2RelativePath(const std::string &guestPath, std::vector<std::string> &partsOut)
        {
            partsOut.clear();
            std::string normalized = guestPath;
            std::replace(normalized.begin(), normalized.end(), '\\', '/');

            // Strip optional mc0:/ or mc1:/ prefix if present.
            if (normalized.size() >= 3 &&
                (normalized[0] == 'm' || normalized[0] == 'M') &&
                (normalized[1] == 'c' || normalized[1] == 'C'))
            {
                const size_t colon = normalized.find(':');
                if (colon != std::string::npos && colon <= 4)
                {
                    normalized = normalized.substr(colon + 1);
                }
            }

            size_t i = 0;
            while (i < normalized.size())
            {
                while (i < normalized.size() && normalized[i] == '/')
                {
                    ++i;
                }
                if (i >= normalized.size())
                {
                    break;
                }
                size_t j = normalized.find('/', i);
                if (j == std::string::npos)
                {
                    j = normalized.size();
                }
                const std::string seg = normalized.substr(i, j - i);
                if (seg == "." || seg == "..")
                {
                    return false;
                }
                if (!seg.empty())
                {
                    partsOut.push_back(seg);
                }
                i = j;
            }
            return true;
        }

        bool resolveMc2HostPath(const Mc2Socket &sock, const std::string &guestPath, std::filesystem::path &outPath, bool allowEmptyRoot = false)
        {
            std::vector<std::string> parts;
            if (!sanitizeMc2RelativePath(guestPath, parts))
            {
                return false;
            }
            if (!allowEmptyRoot && parts.empty())
            {
                return false;
            }
            std::filesystem::path p = mc2RootForPort(sock.port);
            for (const std::string &part : parts)
            {
                p /= part;
            }
            outPath = p.lexically_normal();
            return true;
        }

        bool globMatch(const char *pattern, const char *text)
        {
            if (!pattern || pattern[0] == '\0')
            {
                return true;
            }
            const char *star = nullptr;
            const char *match = text;
            while (*text != '\0')
            {
                if (*pattern == '?' || *pattern == *text)
                {
                    ++pattern;
                    ++text;
                }
                else if (*pattern == '*')
                {
                    star = pattern++;
                    match = text;
                }
                else if (star != nullptr)
                {
                    pattern = star + 1;
                    text = ++match;
                }
                else
                {
                    return false;
                }
            }
            while (*pattern == '*')
            {
                ++pattern;
            }
            return *pattern == '\0';
        }

        Mc2DateTime encodeFileTime(std::filesystem::file_time_type ft)
        {
            Mc2DateTime out{};
            const auto sysTp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ft - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
            const std::time_t tt = std::chrono::system_clock::to_time_t(sysTp);
            std::tm tmLocal{};
#if defined(_WIN32)
            localtime_s(&tmLocal, &tt);
#else
            localtime_r(&tt, &tmLocal);
#endif
            out.resv2 = 0;
            out.sec = static_cast<uint8_t>(std::clamp(tmLocal.tm_sec, 0, 59));
            out.min = static_cast<uint8_t>(std::clamp(tmLocal.tm_min, 0, 59));
            out.hour = static_cast<uint8_t>(std::clamp(tmLocal.tm_hour, 0, 23));
            out.day = static_cast<uint8_t>(std::clamp(tmLocal.tm_mday, 1, 31));
            out.month = static_cast<uint8_t>(std::clamp(tmLocal.tm_mon + 1, 1, 12));
            out.year = static_cast<uint16_t>(tmLocal.tm_year + 1900);
            return out;
        }

#if defined(_WIN32)
        Mc2DateTime encodeWin32FileTime(const FILETIME &ftUtc)
        {
            Mc2DateTime out{};
            FILETIME ftLocal{};
            SYSTEMTIME st{};
            if (FileTimeToLocalFileTime(&ftUtc, &ftLocal) && FileTimeToSystemTime(&ftLocal, &st))
            {
                out.resv2 = 0;
                out.sec = static_cast<uint8_t>(std::clamp<WORD>(st.wSecond, 0, 59));
                out.min = static_cast<uint8_t>(std::clamp<WORD>(st.wMinute, 0, 59));
                out.hour = static_cast<uint8_t>(std::clamp<WORD>(st.wHour, 0, 23));
                out.day = static_cast<uint8_t>(std::clamp<WORD>(st.wDay, 1, 31));
                out.month = static_cast<uint8_t>(std::clamp<WORD>(st.wMonth, 1, 12));
                out.year = static_cast<uint16_t>(st.wYear);
            }
            return out;
        }
#endif

        int32_t computeFreeKb(const std::filesystem::path &root)
        {
            std::error_code ec;
            uint64_t usedBytes = 0u;
            for (const auto &entry : std::filesystem::recursive_directory_iterator(root, ec))
            {
                if (ec)
                {
                    break;
                }
                if (entry.is_regular_file(ec) && !ec)
                {
                    usedBytes += entry.file_size(ec);
                }
            }
            const int32_t usedKb = static_cast<int32_t>((usedBytes + 1023ull) / 1024ull);
            return std::max<int32_t>(0, kMc2CardCapacityKb - usedKb);
        }

        void queueAsyncResultLocked(int32_t cmd, int32_t err)
        {
            g_mc2HasAsync = true;
            g_mc2AsyncCmd = cmd;
            g_mc2AsyncErr = err;
        }

        void hleSceMc2Init(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            resetMc2State();
            std::error_code ec;
            const auto root = mc2RootForPort(2);
            std::filesystem::create_directories(root, ec);
            logMc2("sceMc2Init", [&](std::ostringstream &oss)
                   { oss << "mode=" << getRegU32(ctx, 4) << " mc0=" << fsPathToUtf8Safe(root) << " -> 0"; });
            setReturnS32(ctx, kMc2Ok);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2CreateSocket(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t paramAddr = getRegU32(ctx, 4);
            const uint8_t *paramPtr = getConstMemPtr(rdram, paramAddr);
            if (!paramPtr)
            {
                setReturnS32(ctx, kMc2ErrInvalid);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
            int32_t port = 0;
            int32_t slot = 0;
            std::memcpy(&port, paramPtr + 4, 4);
            std::memcpy(&slot, paramPtr + 8, 4);

            if ((port != 2 && port != 3) || slot != 0)
            {
                logMc2("sceMc2CreateSocket", [&](std::ostringstream &oss)
                       { oss << "port=" << port << " slot=" << slot << " -> EINVAL"; });
                setReturnS32(ctx, kMc2ErrInvalid);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }

            std::error_code ec;
            const auto root = mc2RootForPort(port);
            std::filesystem::create_directories(root, ec);

            int32_t sockId = 1;
            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                const int idx = (port == 3) ? 1 : 0;
                g_mc2Sockets[idx] = Mc2Socket{true, port, slot};
                sockId = idx + 1;
            }
            logMc2("sceMc2CreateSocket", [&](std::ostringstream &oss)
                   { oss << "port=" << port << " slot=" << slot << " -> sock=" << sockId; });
            setReturnS32(ctx, sockId);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2ChangeThreadPriority(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t prio = static_cast<int32_t>(getRegU32(ctx, 4));
            const int32_t ret = (prio > 0) ? kMc2Ok : kMc2ErrInvalid;
            logMc2("sceMc2ChangeThreadPriority", [&](std::ostringstream &oss)
                   { oss << "prio=" << prio << " -> " << ret; });
            setReturnS32(ctx, ret);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2GetInfoAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const uint32_t infoAddr = getRegU32(ctx, 5);

            int32_t freeKb = kMc2CardCapacityKb;
            int32_t asyncErr = kMc2Ok;
            int32_t syncRet = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else
                {
                    std::error_code ec;
                    const auto root = mc2RootForPort(s->port);
                    std::filesystem::create_directories(root, ec);
                    freeKb = computeFreeKb(root);
                    if (infoAddr != 0u)
                    {
                        if (uint8_t *infoPtr = getMemPtr(rdram, infoAddr))
                        {
                            Mc2InfoParam info{};
                            info.type = 2;
                            info.format = 1;
                            info.freeKb = freeKb;
                            std::memcpy(infoPtr, &info, sizeof(info));
                        }
                    }
                    queueAsyncResultLocked(kMc2CmdGetInfo, asyncErr);
                }
            }

            logMc2("sceMc2GetInfoAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " freeKb=" << freeKb << " syncRet=" << syncRet; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2GetInfoSync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const uint32_t infoAddr = getRegU32(ctx, 5);
            int32_t freeKb = kMc2CardCapacityKb;
            int32_t ret = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    ret = kMc2ErrBusy;
                }
                else if (const Mc2Socket *s = lookupSocketLocked(sock))
                {
                    std::error_code ec;
                    const auto root = mc2RootForPort(s->port);
                    std::filesystem::create_directories(root, ec);
                    freeKb = computeFreeKb(root);
                    if (infoAddr != 0u)
                    {
                        if (uint8_t *infoPtr = getMemPtr(rdram, infoAddr))
                        {
                            Mc2InfoParam info{};
                            info.type = 2;
                            info.format = 1;
                            info.freeKb = freeKb;
                            std::memcpy(infoPtr, &info, sizeof(info));
                        }
                    }
                }
                else
                {
                    ret = kMc2ErrNoCard;
                }
            }

            logMc2("sceMc2GetInfo", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " freeKb=" << freeKb << " -> " << ret; });
            setReturnS32(ctx, ret);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2FormatAsync(uint8_t *, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            int32_t syncRet = kMc2Ok;
            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    syncRet = kMc2ErrBusy;
                }
                else if (const Mc2Socket *s = lookupSocketLocked(sock))
                {
                    std::error_code ec;
                    std::filesystem::create_directories(mc2RootForPort(s->port), ec);
                    queueAsyncResultLocked(kMc2CmdFormat, kMc2Ok);
                }
                else
                {
                    syncRet = kMc2ErrNoCard;
                }
            }
            logMc2("sceMc2FormatAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " -> " << syncRet; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2MkDirAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            int32_t syncRet = kMc2Ok;
            int32_t asyncErr = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                std::filesystem::path hostPath;
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else if (!resolveMc2HostPath(*s, path, hostPath))
                {
                    syncRet = kMc2ErrBadName;
                }
                else
                {
                    std::error_code ec;
                    if (std::filesystem::exists(hostPath, ec))
                    {
                        asyncErr = std::filesystem::is_directory(hostPath, ec) ? kMc2ErrExist : kMc2ErrInvalid;
                    }
                    else
                    {
                        std::filesystem::create_directories(hostPath.parent_path(), ec);
                        const bool ok = std::filesystem::create_directory(hostPath, ec);
                        asyncErr = (ok && !ec) ? kMc2Ok : kMc2ErrNoEntry;
                    }
                    queueAsyncResultLocked(kMc2CmdMkDir, asyncErr);
                }
            }

            logMc2("sceMc2MkDirAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " path=\"" << path << "\" -> sync=" << syncRet
                         << " async=0x" << std::hex << asyncErr << std::dec; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2CreateFileAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            int32_t syncRet = kMc2Ok;
            int32_t asyncErr = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                std::filesystem::path hostPath;
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else if (!resolveMc2HostPath(*s, path, hostPath))
                {
                    syncRet = kMc2ErrBadName;
                }
                else
                {
                    std::error_code ec;
                    if (std::filesystem::exists(hostPath, ec))
                    {
                        asyncErr = kMc2ErrExist;
                    }
                    else if (!std::filesystem::exists(hostPath.parent_path(), ec))
                    {
                        asyncErr = kMc2ErrNoEntry;
                    }
                    else
                    {
                        FILE *fp = openHostFileUtf16(hostPath, "wb");
                        if (!fp)
                        {
                            asyncErr = kMc2ErrNoEntry;
                        }
                        else
                        {
                            std::fclose(fp);
                            asyncErr = kMc2Ok;
                        }
                    }
                    queueAsyncResultLocked(kMc2CmdCreateFile, asyncErr);
                }
            }

            logMc2("sceMc2CreateFileAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " path=\"" << path << "\" -> sync=" << syncRet
                         << " async=0x" << std::hex << asyncErr << std::dec; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2ReadFileAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            const uint32_t bufAddr = getRegU32(ctx, 6);
            const uint32_t offset = getRegU32(ctx, 7);
            const uint32_t size = getRegU32(ctx, 8);
            int32_t syncRet = kMc2Ok;
            int32_t asyncErr = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                uint8_t *dst = getMemPtr(rdram, bufAddr);
                std::filesystem::path hostPath;
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else if (!resolveMc2HostPath(*s, path, hostPath))
                {
                    syncRet = kMc2ErrBadName;
                }
                else if (!dst && size > 0u)
                {
                    syncRet = kMc2ErrInvalid;
                }
                else
                {
                    FILE *fp = openHostFileUtf16(hostPath, "rb");
                    if (!fp)
                    {
                        asyncErr = kMc2ErrNoEntry;
                    }
                    else
                    {
                        bool seekOk = true;
#if defined(_WIN32)
                        seekOk = (_fseeki64(fp, static_cast<int64_t>(offset), SEEK_SET) == 0);
#else
                        seekOk = (::fseeko(fp, static_cast<off_t>(offset), SEEK_SET) == 0);
#endif
                        if (!seekOk)
                        {
                            asyncErr = kMc2ErrNoEntry;
                        }
                        else if (size == 0u)
                        {
                            asyncErr = 0;
                        }
                        else
                        {
                            const size_t got = std::fread(dst, 1u, size, fp);
                            asyncErr = static_cast<int32_t>(got);
                        }
                        std::fclose(fp);
                    }
                    queueAsyncResultLocked(kMc2CmdReadFile, asyncErr);
                }
            }

            logMc2("sceMc2ReadFileAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " path=\"" << path << "\" off=" << offset << " size=" << size
                         << " -> sync=" << syncRet << " async=" << asyncErr; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2WriteFileAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            const uint32_t bufAddr = getRegU32(ctx, 6);
            const uint32_t offset = getRegU32(ctx, 7);
            const uint32_t size = getRegU32(ctx, 8);
            int32_t syncRet = kMc2Ok;
            int32_t asyncErr = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                const uint8_t *src = getConstMemPtr(rdram, bufAddr);
                std::filesystem::path hostPath;
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else if (!resolveMc2HostPath(*s, path, hostPath))
                {
                    syncRet = kMc2ErrBadName;
                }
                else if (!src && size > 0u)
                {
                    syncRet = kMc2ErrInvalid;
                }
                else
                {
                    FILE *fp = openHostFileUtf16(hostPath, "r+b");
                    if (!fp)
                    {
                        asyncErr = kMc2ErrNoEntry;
                    }
                    else
                    {
                        bool seekOk = true;
#if defined(_WIN32)
                        seekOk = (_fseeki64(fp, static_cast<int64_t>(offset), SEEK_SET) == 0);
#else
                        seekOk = (::fseeko(fp, static_cast<off_t>(offset), SEEK_SET) == 0);
#endif
                        if (!seekOk)
                        {
                            asyncErr = kMc2ErrNoEntry;
                        }
                        else if (size == 0u)
                        {
                            asyncErr = 0;
                        }
                        else
                        {
                            const size_t wrote = std::fwrite(src, 1u, size, fp);
                            std::fflush(fp);
                            asyncErr = static_cast<int32_t>(wrote);
                        }
                        std::fclose(fp);
                    }
                    queueAsyncResultLocked(kMc2CmdWriteFile, asyncErr);
                }
            }

            logMc2("sceMc2WriteFileAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " path=\"" << path << "\" off=" << offset << " size=" << size
                         << " -> sync=" << syncRet << " async=" << asyncErr; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2DeleteAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            int32_t syncRet = kMc2Ok;
            int32_t asyncErr = kMc2Ok;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                std::filesystem::path hostPath;
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else if (!resolveMc2HostPath(*s, path, hostPath))
                {
                    syncRet = kMc2ErrBadName;
                }
                else
                {
                    std::error_code ec;
                    if (!std::filesystem::exists(hostPath, ec))
                    {
                        asyncErr = kMc2ErrNoEntry;
                    }
                    else
                    {
                        const bool removed = std::filesystem::remove(hostPath, ec);
                        asyncErr = (removed && !ec) ? kMc2Ok : kMc2ErrNoEntry;
                    }
                    queueAsyncResultLocked(kMc2CmdDelete, asyncErr);
                }
            }

            logMc2("sceMc2DeleteAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " path=\"" << path << "\" -> sync=" << syncRet
                         << " async=0x" << std::hex << asyncErr << std::dec; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2GetDirAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const int32_t sock = static_cast<int32_t>(getRegU32(ctx, 4));
            const std::string path = readGuestString(rdram, getRegU32(ctx, 5));
            const int32_t offset = static_cast<int32_t>(getRegU32(ctx, 6));
            const int32_t maxEntries = static_cast<int32_t>(getRegU32(ctx, 7));
            const uint32_t tableAddr = getRegU32(ctx, 8);
            const uint32_t countOutAddr = getRegU32(ctx, 9);

            int32_t syncRet = kMc2Ok;
            int32_t asyncErr = kMc2Ok;
            int32_t writtenCount = 0;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (g_mc2HasAsync)
                {
                    setReturnS32(ctx, kMc2ErrBusy);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                const Mc2Socket *s = lookupSocketLocked(sock);
                std::vector<std::string> parts;
                if (!s)
                {
                    syncRet = kMc2ErrNoCard;
                }
                else if (!sanitizeMc2RelativePath(path, parts))
                {
                    syncRet = kMc2ErrBadName;
                }
                else
                {
                    std::filesystem::path dirPath = mc2RootForPort(s->port);
                    std::string pattern = "*";
                    const bool endsWithSlash = !path.empty() && (path.back() == '/' || path.back() == '\\');
                    if (endsWithSlash)
                    {
                        for (const std::string &part : parts)
                        {
                            dirPath /= part;
                        }
                    }
                    else if (!parts.empty())
                    {
                        for (size_t k = 0; k + 1 < parts.size(); ++k)
                        {
                            dirPath /= parts[k];
                        }
                        pattern = parts.back();
                    }

                    std::error_code ec;
                    if (!std::filesystem::exists(dirPath, ec) || !std::filesystem::is_directory(dirPath, ec))
                    {
                        asyncErr = kMc2ErrNoEntry;
                    }
                    else
                    {
                        std::vector<Mc2DirEntry> matches;
                        for (const auto &entry : std::filesystem::directory_iterator(dirPath, ec))
                        {
                            if (ec)
                            {
                                break;
                            }
                            const std::string name = fsPathToUtf8Safe(entry.path().filename());
                            if (!globMatch(pattern.c_str(), name.c_str()))
                            {
                                continue;
                            }
                            Mc2DirEntry item{};
                            std::error_code itemEc;
                            const bool isDir = entry.is_directory(itemEc);
                            item.attrFile = isDir ? kMc2AttrSubdir : kMc2AttrFile;
                            if (!isDir)
                            {
                                const uint64_t fsz = entry.file_size(itemEc);
                                item.fileSizeByte = itemEc ? 0u : static_cast<uint32_t>(std::min<uint64_t>(fsz, 0xFFFFFFFFull));
                            }
#if defined(_WIN32)
                            WIN32_FILE_ATTRIBUTE_DATA attrData{};
                            if (GetFileAttributesExW(entry.path().c_str(), GetFileExInfoStandard, &attrData))
                            {
                                item.created = encodeWin32FileTime(attrData.ftCreationTime);
                                item.modified = encodeWin32FileTime(attrData.ftLastWriteTime);
                            }
                            else
                            {
                                const auto mtime = entry.last_write_time(itemEc);
                                if (!itemEc)
                                {
                                    item.modified = encodeFileTime(mtime);
                                    item.created = item.modified;
                                }
                            }
#else
                            const auto mtime = entry.last_write_time(itemEc);
                            if (!itemEc)
                            {
                                item.modified = encodeFileTime(mtime);
                                item.created = item.modified;
                            }
#endif
                            const size_t copyLen = std::min<size_t>(name.size(), sizeof(item.entryName) - 1u);
                            std::memcpy(item.entryName, name.data(), copyLen);
                            matches.push_back(item);
                        }

                        std::sort(matches.begin(), matches.end(), [](const Mc2DirEntry &a, const Mc2DirEntry &b)
                                  { return std::strcmp(a.entryName, b.entryName) < 0; });

                        const int32_t start = std::max<int32_t>(0, offset);
                        const int32_t limit = std::max<int32_t>(0, maxEntries);
                        if (tableAddr != 0u && limit > 0 && static_cast<size_t>(start) < matches.size())
                        {
                            for (size_t idx = static_cast<size_t>(start); idx < matches.size() && writtenCount < limit; ++idx)
                            {
                                if (uint8_t *slotPtr = getMemPtr(rdram, tableAddr + static_cast<uint32_t>(writtenCount * sizeof(Mc2DirEntry))))
                                {
                                    std::memcpy(slotPtr, &matches[idx], sizeof(Mc2DirEntry));
                                    ++writtenCount;
                                }
                                else
                                {
                                    break;
                                }
                            }
                        }
                        asyncErr = kMc2Ok;
                    }

                    if (countOutAddr != 0u)
                    {
                        if (uint8_t *cntPtr = getMemPtr(rdram, countOutAddr))
                        {
                            std::memcpy(cntPtr, &writtenCount, sizeof(writtenCount));
                        }
                    }
                    queueAsyncResultLocked(kMc2CmdGetDir, asyncErr);
                }
            }

            logMc2("sceMc2GetDirAsync", [&](std::ostringstream &oss)
                   { oss << "sock=" << sock << " path=\"" << path << "\" off=" << offset << " max=" << maxEntries
                         << " -> sync=" << syncRet << " count=" << writtenCount
                         << " async=0x" << std::hex << asyncErr << std::dec; });
            setReturnS32(ctx, syncRet);
            ctx->pc = getRegU32(ctx, 31);
        }

        void hleSceMc2CheckAsync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t cmdOutAddr = getRegU32(ctx, 4);
            const uint32_t errOutAddr = getRegU32(ctx, 5);
            int32_t ret = -1;
            int32_t cmd = 0;
            int32_t err = 0;

            {
                std::lock_guard<std::mutex> lock(g_mc2Mutex);
                if (!g_mc2HasAsync)
                {
                    ret = -1;
                }
                else
                {
                    cmd = g_mc2AsyncCmd;
                    err = g_mc2AsyncErr;
                    if (cmdOutAddr != 0u)
                    {
                        if (uint8_t *cmdPtr = getMemPtr(rdram, cmdOutAddr))
                        {
                            std::memcpy(cmdPtr, &cmd, sizeof(cmd));
                        }
                    }
                    if (errOutAddr != 0u)
                    {
                        if (uint8_t *errPtr = getMemPtr(rdram, errOutAddr))
                        {
                            std::memcpy(errPtr, &err, sizeof(err));
                        }
                    }
                    g_mc2HasAsync = false;
                    ret = 1;
                }
            }

            if (ret > 0)
            {
                logMc2("sceMc2CheckAsync", [&](std::ostringstream &oss)
                       { oss << "cmd=" << cmd << " err=0x" << std::hex << static_cast<uint32_t>(err)
                             << std::dec << " -> 1"; });
            }
            setReturnS32(ctx, ret);
            ctx->pc = getRegU32(ctx, 31);
        }

        void applyShsmOverrides(PS2Runtime &runtime)
        {
            resetMc2State();

            // Coalesce split basic blocks inside FUN_002fcbf8 so its VSync spin loop
            // runs in native C++ between checkpoints instead of dispatching every 2 instructions.
            if (runtime.hasFunction(0x2fcbf8u))
            {
                const PS2Runtime::RecompiledFunction spinFn = runtime.lookupFunction(0x2fcbf8u);
                static constexpr uint32_t kSplitSpinSlots[] = {
                    0x2fcc4cu, 0x2fcc68u, 0x2fccc8u, 0x2fccf0u, 0x2fcd10u,
                    0x2fcd48u, 0x2fcd78u, 0x2fcd7cu, 0x2fcd8cu, 0x2fcd94u,
                    0x2fce90u,
                };
                for (uint32_t addr : kSplitSpinSlots)
                {
                    runtime.replaceFunction(addr, spinFn);
                }
            }

            // Portable GPR accessors (avoid MSVC-only __m128i union members under Clang/MinGW).
            struct ShsmGprHelper
            {
                static inline uint32_t u32(const R5900Context *c, int idx) { uint32_t v = 0u; std::memcpy(&v, &c->r[idx], sizeof(v)); return v; }
                static inline uint64_t u64(const R5900Context *c, int idx) { uint64_t v = 0u; std::memcpy(&v, &c->r[idx], sizeof(v)); return v; }
                static inline int64_t  i64(const R5900Context *c, int idx) { int64_t  v = 0;  std::memcpy(&v, &c->r[idx], sizeof(v)); return v; }
                static inline void setU64(R5900Context *c, int idx, uint64_t v) { std::memcpy(&c->r[idx], &v, sizeof(v)); }
                static inline void setI64(R5900Context *c, int idx, int64_t  v) { std::memcpy(&c->r[idx], &v, sizeof(v)); }
            };

            // Coalesce split 5-block 2D clip loop 0x2A19B8..0x2A1A08 (dispatched ~275k times/2s in 3D scenes).
            if (runtime.hasFunction(0x2A19B8u) && runtime.hasFunction(0x2A19FCu))
            {
                static PS2Runtime::RecompiledFunction s_orig2A19FC = nullptr;
                s_orig2A19FC = runtime.lookupFunction(0x2A19FCu);
                runtime.replaceFunction(0x2A19B8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    int32_t v1 = static_cast<int32_t>(getRegU32(ctx, 3));
                    const int64_t t1 = ShsmGprHelper::i64(ctx, 9);
                    uint64_t a0 = ShsmGprHelper::u64(ctx, 4);
                    const uint64_t a1 = ShsmGprHelper::u64(ctx, 5);
                    const uint64_t a2 = ShsmGprHelper::u64(ctx, 6);
                    const uint64_t a3 = ShsmGprHelper::u64(ctx, 7);
                    const uint64_t t0 = ShsmGprHelper::u64(ctx, 8);
                    const float f2 = ctx->f[2];
                    const float f29 = ctx->f[29];
                    const float f30 = ctx->f[30];
                    float f1 = ctx->f[1];
                    float f0 = ctx->f[0];
                    bool lastCond = false;
                    while (true)
                    {
                        if (f2 < f1) a0 &= t0;
                        const uint32_t addr4 = static_cast<uint32_t>(v1 + 4) & PS2_RAM_MASK;
                        std::memcpy(&f0, rdram + addr4, sizeof(float));
                        if (f2 < f0) a0 &= a3;
                        if (f1 < f29) a0 &= a2;
                        lastCond = (f0 < f30);
                        if (lastCond) a0 &= a1;
                        const int32_t nextV1 = v1 + 12;
                        if (static_cast<int64_t>(nextV1) < t1)
                        {
                            v1 = nextV1;
                            const uint32_t addr0 = static_cast<uint32_t>(v1) & PS2_RAM_MASK;
                            std::memcpy(&f1, rdram + addr0, sizeof(float));
                            continue;
                        }
                        break;
                    }
                    ShsmGprHelper::setI64(ctx, 3, static_cast<int64_t>(v1));
                    ShsmGprHelper::setU64(ctx, 4, a0);
                    ctx->f[0] = f0;
                    ctx->f[1] = f1;
                    ctx->fcr31 = lastCond ? (ctx->fcr31 | 0x800000u) : (ctx->fcr31 & ~0x800000u);
                    ctx->pc = 0x2A19FCu;
                    s_orig2A19FC(rdram, ctx, rt);
                });
            }

            // Coalesce split 2-block linear lookup loop 0x2A18B0..0x2A18D4 (~85k dispatches/2s in 3D/UI).
            if (runtime.hasFunction(0x2A18B0u) && runtime.hasFunction(0x2A18C8u))
            {
                runtime.replaceFunction(0x2A18B0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
                {
                    int32_t a0 = static_cast<int32_t>(ShsmGprHelper::u32(ctx, 4));
                    const int64_t a1 = ShsmGprHelper::i64(ctx, 5);
                    const uint64_t a2 = ShsmGprHelper::u64(ctx, 6);
                    const uint64_t s6 = ShsmGprHelper::u64(ctx, 22);
                    uint32_t v1 = ShsmGprHelper::u32(ctx, 3);
                    while (true)
                    {
                        uint16_t k0 = 0u;
                        std::memcpy(&k0, rdram + (v1 & PS2_RAM_MASK), sizeof(k0));
                        a0 = a0 + 1;
                        if (static_cast<uint64_t>(k0) == a2)
                        {
                            uint16_t k1 = 0u;
                            std::memcpy(&k1, rdram + ((v1 + 2u) & PS2_RAM_MASK), sizeof(k1));
                            if (static_cast<uint64_t>(k1) == s6)
                            {
                                int16_t val = 0;
                                std::memcpy(&val, rdram + ((v1 + 4u) & PS2_RAM_MASK), sizeof(val));
                                ShsmGprHelper::setI64(ctx, 2, static_cast<int64_t>(val));
                                ShsmGprHelper::setI64(ctx, 3, static_cast<int64_t>(static_cast<int32_t>(v1)));
                                ShsmGprHelper::setI64(ctx, 4, static_cast<int64_t>(a0));
                                ctx->pc = 0x2A1778u;
                                return;
                            }
                        }
                        const bool cont = static_cast<int64_t>(a0) < a1;
                        v1 += 6u;
                        if (!cont)
                        {
                            ShsmGprHelper::setU64(ctx, 2, 0u);
                            ShsmGprHelper::setI64(ctx, 3, static_cast<int64_t>(static_cast<int32_t>(v1)));
                            ShsmGprHelper::setI64(ctx, 4, static_cast<int64_t>(a0));
                            ctx->pc = 0x2A18D4u;
                            return;
                        }
                    }
                });
            }

            // Coalesce split 7-block stream compaction/index loop 0x1A2D10..0x1A2ED0 (~150k-320k dispatches/2s).
            if (runtime.hasFunction(0x1A2D10u) && runtime.hasFunction(0x1A2E2Cu))
            {
                static PS2Runtime::RecompiledFunction s_orig1A2D10 = nullptr;
                static PS2Runtime::RecompiledFunction s_orig1A2E2C = nullptr;
                s_orig1A2D10 = runtime.lookupFunction(0x1A2D10u);
                s_orig1A2E2C = runtime.lookupFunction(0x1A2E2Cu);
                runtime.replaceFunction(0x1A2D10u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc != 0x1A2D10u || ShsmGprHelper::u64(ctx, 2) != 0u)
                    {
                        s_orig1A2D10(rdram, ctx, rt);
                        return;
                    }
                    const uint32_t s1 = ShsmGprHelper::u32(ctx, 17);
                    uint32_t s3 = ShsmGprHelper::u32(ctx, 19);
                    uint32_t s4 = ShsmGprHelper::u32(ctx, 20);
                    uint64_t s5_64 = ShsmGprHelper::u64(ctx, 21);
                    const uint32_t s6 = ShsmGprHelper::u32(ctx, 22);
                    const uint64_t s7 = ShsmGprHelper::u64(ctx, 23);
                    constexpr uint64_t s0 = 0x1FFFFull;
                    uint64_t lastS2 = ShsmGprHelper::u64(ctx, 18);
                    while (true)
                    {
                        int32_t hdr32 = 0;
                        std::memcpy(&hdr32, rdram + (s3 & PS2_RAM_MASK), sizeof(hdr32));
                        const uint64_t a0 = static_cast<uint64_t>(static_cast<int64_t>(hdr32));
                        const uint32_t v0_size = static_cast<uint32_t>(a0 & s7) >> 17u;
                        const int32_t s2_i32 = static_cast<int32_t>(v0_size + 4u);
                        const uint64_t s2_64 = static_cast<uint64_t>(static_cast<int64_t>(s2_i32));
                        lastS2 = s2_64;
                        if (s5_64 < s2_64)
                        {
                            ShsmGprHelper::setI64(ctx, 4, static_cast<int64_t>(static_cast<int32_t>(s1)));
                            ShsmGprHelper::setI64(ctx, 19, static_cast<int64_t>(static_cast<int32_t>(s3)));
                            ShsmGprHelper::setI64(ctx, 20, static_cast<int64_t>(static_cast<int32_t>(s4)));
                            ShsmGprHelper::setU64(ctx, 21, s5_64);
                            ctx->pc = 0x1A2E2Cu;
                            s_orig1A2E2C(rdram, ctx, rt);
                            return;
                        }
                        const uint64_t id = a0 & s0;
                        if (id == s0)
                        {
                            s5_64 = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(s5_64) - static_cast<uint32_t>(s2_i32))));
                            s3 += static_cast<uint32_t>(s2_i32);
                        }
                        else
                        {
                            const uint32_t len = static_cast<uint32_t>(s2_i32);
                            if (s3 != s4 && len > 0u)
                            {
                                const uint32_t srcOff = s3 & PS2_RAM_MASK;
                                const uint32_t dstOff = s4 & PS2_RAM_MASK;
                                if (srcOff + len <= PS2_RAM_SIZE && dstOff + len <= PS2_RAM_SIZE)
                                {
                                    std::memmove(rdram + dstOff, rdram + srcOff, len);
                                }
                                else
                                {
                                    for (uint32_t ci = 0u; ci < len; ++ci)
                                        rdram[(dstOff + ci) & PS2_RAM_MASK] = rdram[(srcOff + ci) & PS2_RAM_MASK];
                                }
                            }
                            int32_t hdr2 = 0;
                            std::memcpy(&hdr2, rdram + (s3 & PS2_RAM_MASK), sizeof(hdr2));
                            const uint64_t id2 = static_cast<uint64_t>(static_cast<int64_t>(hdr2)) & s0;
                            if (id2 < 0x400ull)
                            {
                                const uint32_t slotAddr = (s6 + static_cast<uint32_t>(id2 << 2u)) & PS2_RAM_MASK;
                                uint32_t cur = 0u;
                                std::memcpy(&cur, rdram + slotAddr, sizeof(cur));
                                if (cur == 0u)
                                    std::memcpy(rdram + slotAddr, &s4, sizeof(s4));
                            }
                            const uint32_t off6f8 = (s1 + 0x6F8u) & PS2_RAM_MASK;
                            uint32_t totalSz = 0u;
                            std::memcpy(&totalSz, rdram + off6f8, sizeof(totalSz));
                            totalSz += len;
                            std::memcpy(rdram + off6f8, &totalSz, sizeof(totalSz));
                            s4 += len;
                            s5_64 = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(s5_64) - len)));
                            s3 += len;
                        }
                        const bool done = (s5_64 < 5ull);
                        const uint64_t nextV0 = static_cast<uint64_t>(s3 & 3u);
                        if (done)
                        {
                            ShsmGprHelper::setU64(ctx, 2, nextV0);
                            ShsmGprHelper::setI64(ctx, 4, static_cast<int64_t>(static_cast<int32_t>(s1)));
                            ShsmGprHelper::setU64(ctx, 16, s0);
                            ShsmGprHelper::setU64(ctx, 18, lastS2);
                            ShsmGprHelper::setI64(ctx, 19, static_cast<int64_t>(static_cast<int32_t>(s3)));
                            ShsmGprHelper::setI64(ctx, 20, static_cast<int64_t>(static_cast<int32_t>(s4)));
                            ShsmGprHelper::setU64(ctx, 21, s5_64);
                            ctx->pc = 0x1A2EDCu;
                            return;
                        }
                        if (nextV0 != 0u)
                        {
                            ShsmGprHelper::setU64(ctx, 2, nextV0);
                            ShsmGprHelper::setI64(ctx, 4, static_cast<int64_t>(static_cast<int32_t>(s1)));
                            ShsmGprHelper::setU64(ctx, 16, s0);
                            ShsmGprHelper::setU64(ctx, 18, lastS2);
                            ShsmGprHelper::setI64(ctx, 19, static_cast<int64_t>(static_cast<int32_t>(s3)));
                            ShsmGprHelper::setI64(ctx, 20, static_cast<int64_t>(static_cast<int32_t>(s4)));
                            ShsmGprHelper::setU64(ctx, 21, s5_64);
                            ctx->pc = 0x1A2D10u;
                            s_orig1A2D10(rdram, ctx, rt);
                            return;
                        }
                    }
                });
            }

            // Coalesce split 6-block float frustum clip tail 0x2C136C..0x2C13F8 (~120k dispatches/2s).
            if (runtime.hasFunction(0x2C136Cu) && runtime.hasFunction(0x2C13D0u))
            {
                runtime.replaceFunction(0x2C136Cu, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
                {
                    const uint32_t sp = ShsmGprHelper::u32(ctx, 29);
                    const uint32_t s0 = ShsmGprHelper::u32(ctx, 16);
                    int32_t s1 = static_cast<int32_t>(ShsmGprHelper::u32(ctx, 17));
                    uint64_t s2 = ShsmGprHelper::u64(ctx, 18);
                    uint32_t s3 = ShsmGprHelper::u32(ctx, 19);
                    uint64_t v0 = ShsmGprHelper::u64(ctx, 2);
                    float f3 = 0.0f, f2 = 0.0f, f1 = 0.0f, f0 = 0.0f;
                    std::memcpy(&f3, rdram + ((sp + 8u) & PS2_RAM_MASK), sizeof(f3));
                    std::memcpy(&f2, rdram + (sp & PS2_RAM_MASK), sizeof(f2));
                    const float negF3 = -f3;
                    if (f2 < negF3) v0 |= 0x04ull;
                    std::memcpy(&f1, rdram + ((sp + 4u) & PS2_RAM_MASK), sizeof(f1));
                    if (f1 < negF3) v0 |= 0x10ull;
                    if (f3 < f2) v0 |= 0x08ull;
                    if (f3 < f1) v0 |= 0x20ull;
                    std::memcpy(&f0, rdram + ((s0 + 12u) & PS2_RAM_MASK), sizeof(f0));
                    const bool eq = (f0 == ctx->f[20]);
                    if (!eq) v0 |= 0x40ull;
                    std::memcpy(rdram + (s3 & PS2_RAM_MASK), &f3, sizeof(f3));
                    s2 &= v0;
                    const uint32_t v0_32 = static_cast<uint32_t>(v0);
                    std::memcpy(rdram + ((s3 + 4u) & PS2_RAM_MASK), &v0_32, sizeof(v0_32));
                    s1 += 1;
                    s3 += 8u;
                    uint32_t v1Ptr = 0u;
                    std::memcpy(&v1Ptr, rdram + ((sp + 244u) & PS2_RAM_MASK), sizeof(v1Ptr));
                    int32_t limit = 0;
                    std::memcpy(&limit, rdram + ((v1Ptr + 12u) & PS2_RAM_MASK), sizeof(limit));
                    const bool cont = static_cast<int64_t>(s1) < static_cast<int64_t>(limit);
                    ctx->f[0] = f0;
                    ctx->f[1] = f1;
                    ctx->f[2] = f2;
                    ctx->f[3] = f3;
                    ctx->fcr31 = eq ? (ctx->fcr31 | 0x800000u) : (ctx->fcr31 & ~0x800000u);
                    ShsmGprHelper::setU64(ctx, 2, cont ? 1ull : 0ull);
                    ShsmGprHelper::setI64(ctx, 3, static_cast<int64_t>(static_cast<int32_t>(v1Ptr)));
                    ShsmGprHelper::setI64(ctx, 16, static_cast<int64_t>(static_cast<int32_t>(s0 + 16u)));
                    ShsmGprHelper::setI64(ctx, 17, static_cast<int64_t>(s1));
                    ShsmGprHelper::setU64(ctx, 18, s2);
                    ShsmGprHelper::setI64(ctx, 19, static_cast<int64_t>(static_cast<int32_t>(s3)));
                    ctx->pc = cont ? 0x2C1340u : 0x2C13F8u;
                });
            }

            // Hook 0x00133CC8 (Climax Audio PlayEvent(this, eventName, flags)) to detect
            // cell-phone calls & voicemails so their streamed Speech voices route to the DualSense speaker.
            static PS2Runtime::RecompiledFunction s_origShsm133CC8 = nullptr;
            if (runtime.hasFunction(0x00133CC8u))
            {
                s_origShsm133CC8 = runtime.lookupFunction(0x00133CC8u);
                runtime.replaceFunction(0x00133CC8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t nameAddr = getRegU32(ctx, 5); // $a1 = event name
                    if (rdram && nameAddr >= 0x100000u && nameAddr < PS2_RAM_SIZE)
                    {
                        std::string evName = readGuestString(rdram, nameAddr, 128u);
                        std::transform(evName.begin(), evName.end(), evName.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (evName.find("phonecall") != std::string::npos ||
                            evName.find("voicemail") != std::string::npos ||
                            evName.find("afx_vm_") != std::string::npos ||
                            evName.find("cellphoneringout") != std::string::npos ||
                            evName.find("cellphoneengaged") != std::string::npos ||
                            evName.find("cellphoneunrecognised") != std::string::npos ||
                            evName.find("cellphonehangup") != std::string::npos ||
                            evName.find("uicellvoicemail") != std::string::npos ||
                            evName.find("afx_cellring") != std::string::npos)
                        {
                            ps2NotifyShsmPhoneAudioEvent();
                        }
                        else if (evName.find("answer_be") != std::string::npos ||
                                 evName.find("answer_bt") != std::string::npos ||
                                 evName.find("answermachine") != std::string::npos ||
                                 evName.find("answering") != std::string::npos ||
                                 evName.find("radio_puzzle") != std::string::npos ||
                                 evName.find("afx_radio_") != std::string::npos ||
                                 evName.find("dictaphone") != std::string::npos ||
                                 evName.find("taperecorder") != std::string::npos ||
                                 evName.find("tape_play") != std::string::npos ||
                                 evName.find("tape_beep") != std::string::npos ||
                                 evName.find("cassette") != std::string::npos ||
                                 evName.find("voicenote") != std::string::npos ||
                                 evName.find("voice_note") != std::string::npos ||
                                 evName.find("audiolog") != std::string::npos ||
                                 evName.find("audio_log") != std::string::npos ||
                                 evName.find("recorder") != std::string::npos)
                        {
                            ps2NotifyShsmVoiceNoteAudioEvent();
                        }
                    }
                    if (s_origShsm133CC8)
                        s_origShsm133CC8(rdram, ctx, rt);
                });
            }

            runtime.replaceFunction(0x3804F0u, &hleSceMc2Init);
            runtime.replaceFunction(0x380770u, &hleSceMc2CreateSocket);
            runtime.replaceFunction(0x380810u, &hleSceMc2ChangeThreadPriority);
            runtime.replaceFunction(0x380848u, &hleSceMc2FormatAsync);
            runtime.replaceFunction(0x3808F8u, &hleSceMc2GetInfoAsync);
            runtime.replaceFunction(0x3809B8u, &hleSceMc2ReadFileAsync);
            runtime.replaceFunction(0x380AD8u, &hleSceMc2WriteFileAsync);
            runtime.replaceFunction(0x380BF8u, &hleSceMc2CreateFileAsync);
            runtime.replaceFunction(0x380CF0u, &hleSceMc2DeleteAsync);
            runtime.replaceFunction(0x380DD8u, &hleSceMc2GetDirAsync);
            runtime.replaceFunction(0x380F08u, &hleSceMc2MkDirAsync);
            runtime.replaceFunction(0x381310u, &hleSceMc2CheckAsync);
            runtime.replaceFunction(0x381360u, &hleSceMc2GetInfoSync);

#if defined(PS2X_USE_VULKAN)
            // Native PC Gameplay FOV hook on Camera::SetFOV (0x00202C60).
            // Applies user FOV offset ONLY to CPlayerCamera (third-person gameplay outside Dr. Kaufmann's clinic),
            // leaving CPOVCamera (clinic therapy), CAnimatedCamera (cutscenes), and PhoneCamera untouched.
            runtime.replaceFunction(0x00202C60u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t cam = getRegU32(ctx, 4);
                const uint32_t ra = getRegU32(ctx, 31);
                float fovDeg = ctx->f[12];
                if (rdram && cam >= 0x00100000u && (cam + 0x50u) < PS2_RAM_SIZE)
                {
                    uint32_t vt24 = 0u, vt2c = 0u;
                    std::memcpy(&vt24, rdram + cam + 0x24u, sizeof(vt24));
                    std::memcpy(&vt2c, rdram + cam + 0x2Cu, sizeof(vt2c));
                    const bool isPlayerCam = (vt2c == 0x0056CF08u || vt24 == 0x0056CF28u ||
                                              vt2c == 0x0056C8E0u || vt24 == 0x0056C900u ||
                                              ra == 0x0020B670u);
                    if (isPlayerCam)
                    {
                        float fovOff = ps2_vk_host::getGameplayFovOffset();
                        const int arMode = ps2_vk_host::getAspectMode();
                        if (arMode == 3) fovOff += 14.0f;      // 21:9 Ultrawide Hor+
                        else if (arMode == 4) fovOff += 24.0f; // 32:9 Superwide Hor+
                        if (std::fabs(fovOff) > 0.01f)
                        {
                            fovDeg = std::clamp(fovDeg + fovOff, 30.0f, 120.0f);
                        }
                    }
                    const float halfRad = fovDeg * 0.5f * 0.017453292519943295f;
                    const float tanHalf = std::tan(halfRad);
                    uint32_t fovBits = 0u, tanBits = 0u;
                    std::memcpy(&fovBits, &fovDeg, sizeof(fovBits));
                    std::memcpy(&tanBits, &tanHalf, sizeof(tanBits));
                    std::memcpy(rdram + cam + 0x4Cu, &fovBits, sizeof(fovBits));
                    std::memcpy(rdram + cam + 0x48u, &tanBits, sizeof(tanBits));
                    ctx->f[0] = tanHalf;
                }
                ctx->pc = ra;
            });

            // True 1:1 raw-mouse camera pipeline for Silent Hill: Shattered Memories.
            // Bypasses the full 4-stage 3rd-person lag/inertia chain identified from gameplay capture:
            //   1. FUN_001591A0 (free-control gate: tracks when Harry is unlocked)
            //   2. FUN_00156258 slew-rate clamp buffer at player+0x1420 / player+0x1428 (zeroed)
            //   3. FUN_00159338 quadratic squaring + intermediate slew clamp (replaced with direct Y-axis rotation)
            //   4. FUN_001596F0 facing slew clamp (bypassed by writing player+0x1550, +0x1540, and +0x0420 together)
            //   5. FUN_00207630 3rd-person vertical pitch deadzone + slew clamp (replaced with direct pitch write)
            // First-person / clinic camera (FUN_0020AF40) is only driven when 3rd-person hooks are inactive.
            static float g_shsmFrameDx = 0.0f;
            static float g_shsmFrameDy = 0.0f;
            static int g_shsmSensLevel = 5;
            static bool g_shsmInvertY = false;
            static float g_shsmHintVelX = 0.0f;
            static float g_shsmHintVelY = 0.0f;
            static bool g_shsmMouseActive = false;
            static bool g_shsmGamepadRightNeutral = true;
            static uint64_t g_shsmFrameSeq = 0u;
            static uint64_t g_shsmUnlockedFrame = 0u;
            static uint64_t g_shsmLast3pFrame = 0u;
            static uint64_t g_shsmCursorActiveSeq = 0u;
            static uint64_t g_shsmLastCursorMoveSeq = 0u;
            static bool g_shsmCursorMouseLatched = false;
            static uint32_t g_shsmLastPlayerPtr = 0u;
            static bool g_shsmYawPending = false;
            static bool g_shsmPitchPending = false;
            static bool g_shsmCamLookPending = false;

            static PS2Runtime::RecompiledFunction s_origShsm1028F0 = nullptr;
            s_origShsm1028F0 = runtime.lookupFunction(0x001028F0u);
            if (s_origShsm1028F0)
            {
                runtime.replaceFunction(0x001028F0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x001028F0u && rdram)
                    {
                        const uint32_t axisId = getRegU32(ctx, 5); // $a1: 2 = Right Stick X, 3 = Right Stick Y
                        if (axisId == 2u || axisId == 3u)
                        {
                            const bool padAxisNeutral = (std::fabs(ctx->f[12]) < 0.001f);
                            if (axisId == 2u)
                            {
                                ++g_shsmFrameSeq;
                                if ((g_shsmFrameSeq - g_shsmCursorActiveSeq) > 3u)
                                {
                                    ps2_vk_host::setShsmPointerCursorActive(false);
                                    g_shsmCursorMouseLatched = false;
                                }
                                g_shsmGamepadRightNeutral = padAxisNeutral;
                                float dx = 0.0f, dy = 0.0f;
                                int sensLevel = 5;
                                bool invertY = false;
                                if (ps2_vk_host::consumeRawMouseDelta(dx, dy, sensLevel, invertY))
                                {
                                    g_shsmFrameDx = dx;
                                    g_shsmFrameDy = dy;
                                    g_shsmSensLevel = std::clamp(sensLevel, 1, 10);
                                    g_shsmInvertY = invertY;
                                    g_shsmYawPending = (dx != 0.0f);
                                    g_shsmPitchPending = (dy != 0.0f);
                                    g_shsmCamLookPending = (dx != 0.0f || dy != 0.0f);
                                    g_shsmMouseActive = true;

                                    // Clean, bounded [-1, +1] hint for flashlight look-ahead (FUN_001685C8)
                                    // and minor minigames reading 0x596254/0x596250.
                                    float gameDt = 1.0f / 60.0f;
                                    std::memcpy(&gameDt, rdram + 0x5BE484u, sizeof(float));
                                    if (!std::isfinite(gameDt) || gameDt < 0.002f || gameDt > 0.10f)
                                        gameDt = 1.0f / 60.0f;
                                    gameDt = std::clamp(gameDt, 0.003f, 0.05f);

                                    const float hintScale = 0.00025f * static_cast<float>(g_shsmSensLevel);
                                    const float invY = invertY ? -1.0f : 1.0f;
                                    const float rawHx = std::clamp(-(dx * hintScale) / gameDt, -1.0f, 1.0f);
                                    const float rawHy = std::clamp(-(dy * hintScale * invY) / gameDt, -1.0f, 1.0f);

                                    const float alpha = 1.0f - std::exp(-gameDt * 45.0f);
                                    g_shsmHintVelX += (rawHx - g_shsmHintVelX) * alpha;
                                    g_shsmHintVelY += (rawHy - g_shsmHintVelY) * alpha;
                                    if (std::hypot(g_shsmHintVelX, g_shsmHintVelY) < 0.005f)
                                    {
                                        g_shsmHintVelX = 0.0f;
                                        g_shsmHintVelY = 0.0f;
                                    }
                                }
                                else
                                {
                                    g_shsmFrameDx = 0.0f;
                                    g_shsmFrameDy = 0.0f;
                                    g_shsmHintVelX = 0.0f;
                                    g_shsmHintVelY = 0.0f;
                                    g_shsmYawPending = false;
                                    g_shsmPitchPending = false;
                                    g_shsmCamLookPending = false;
                                    g_shsmMouseActive = false;
                                }
                            }
                            else
                            {
                                g_shsmGamepadRightNeutral = g_shsmGamepadRightNeutral && padAxisNeutral;
                            }

                            if (g_shsmMouseActive && padAxisNeutral)
                            {
                                ctx->f[12] = (axisId == 2u) ? g_shsmHintVelX : g_shsmHintVelY;
                            }
                        }
                    }
                    s_origShsm1028F0(rdram, ctx, rt);
                });
            }

            // Free-control gate: FUN_001591A0 is only called from FUN_00156258 when Harry's
            // controls are unlocked (free gameplay, not cutscenes/phone/doors).
            static PS2Runtime::RecompiledFunction s_origShsm1591A0 = nullptr;
            s_origShsm1591A0 = runtime.lookupFunction(0x001591A0u);
            if (s_origShsm1591A0)
            {
                runtime.replaceFunction(0x001591A0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x001591A0u)
                    {
                        g_shsmUnlockedFrame = g_shsmFrameSeq;
                        g_shsmLastPlayerPtr = getRegU32(ctx, 4);
                    }
                    s_origShsm1591A0(rdram, ctx, rt);
                });
            }

            // 3rd-person horizontal 360-degree yaw: directly rotate desired, intermediate, and
            // actual facing vectors around +Y with zero inertia, zero squaring, and zero slew clamp.
            static PS2Runtime::RecompiledFunction s_origShsm159338 = nullptr;
            s_origShsm159338 = runtime.lookupFunction(0x00159338u);
            if (s_origShsm159338)
            {
                runtime.replaceFunction(0x00159338u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x00159338u && rdram && g_shsmMouseActive && g_shsmGamepadRightNeutral)
                    {
                        g_shsmLast3pFrame = g_shsmFrameSeq;
                        const uint32_t player = getRegU32(ctx, 4);
                        if (player >= 0x00100000u && (player + 0x1600u) < PS2_RAM_SIZE)
                        {
                            // Kill FUN_00156258's slew-rate inertia buffer.
                            const float zeroF = 0.0f;
                            std::memcpy(rdram + player + 0x1420u, &zeroF, sizeof(float));
                            std::memcpy(rdram + player + 0x1428u, &zeroF, sizeof(float));

                            if (player == g_shsmLastPlayerPtr &&
                                (g_shsmFrameSeq - g_shsmUnlockedFrame) <= 2u &&
                                g_shsmYawPending &&
                                g_shsmFrameDx != 0.0f)
                            {
                                float fx = 0.0f, fy = 0.0f, fz = 0.0f;
                                std::memcpy(&fx, rdram + player + 0x1540u, sizeof(float));
                                std::memcpy(&fy, rdram + player + 0x1544u, sizeof(float));
                                std::memcpy(&fz, rdram + player + 0x1548u, sizeof(float));
                                float origXZ = std::hypot(fx, fz);
                                if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(fz) || origXZ < 1e-4f)
                                {
                                    std::memcpy(&fx, rdram + player + 0x0420u, sizeof(float));
                                    std::memcpy(&fy, rdram + player + 0x0424u, sizeof(float));
                                    std::memcpy(&fz, rdram + player + 0x0428u, sizeof(float));
                                    origXZ = std::hypot(fx, fz);
                                }
                                if (std::isfinite(fx) && std::isfinite(fy) && std::isfinite(fz) && origXZ > 1e-4f)
                                {
                                    const float yawRad = -g_shsmFrameDx * (0.00055f * static_cast<float>(g_shsmSensLevel));
                                    const float c = std::cos(yawRad);
                                    const float s = std::sin(yawRad);
                                    float nx = fx * c + fz * s;
                                    float nz = -fx * s + fz * c;
                                    const float newXZ = std::hypot(nx, nz);
                                    if (newXZ > 1e-6f)
                                    {
                                        const float k = origXZ / newXZ;
                                        nx *= k;
                                        nz *= k;
                                    }
                                    const float vec[3] = {nx, fy, nz};
                                    std::memcpy(rdram + player + 0x1550u, vec, sizeof(vec));
                                    std::memcpy(rdram + player + 0x1540u, vec, sizeof(vec));
                                    std::memcpy(rdram + player + 0x0420u, vec, sizeof(vec));
                                    g_shsmYawPending = false;
                                    ctx->pc = getRegU32(ctx, 31);
                                    return;
                                }
                            }
                        }
                    }
                    s_origShsm159338(rdram, ctx, rt);
                });
            }

            // 3rd-person vertical pitch: directly update cam+0xB9C and cam+0x90 with zero
            // deadzone and zero slew-rate clamp on the active camera.
            static PS2Runtime::RecompiledFunction s_origShsm207630 = nullptr;
            s_origShsm207630 = runtime.lookupFunction(0x00207630u);
            if (s_origShsm207630)
            {
                runtime.replaceFunction(0x00207630u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x00207630u && rdram && g_shsmMouseActive && g_shsmGamepadRightNeutral)
                    {
                        g_shsmLast3pFrame = g_shsmFrameSeq;
                        const uint32_t cam = getRegU32(ctx, 4);
                        const uint32_t tune = getRegU32(ctx, 5);
                        const uint32_t resetFlag = getRegU32(ctx, 7);
                        if (resetFlag == 0u &&
                            cam >= 0x00100000u && (cam + 0xBA4u) < PS2_RAM_SIZE &&
                            tune >= 0x00100000u && (tune + 0x40u) < PS2_RAM_SIZE)
                        {
                            uint32_t activeCam = 0u;
                            uint32_t camMgr = 0u;
                            std::memcpy(&camMgr, rdram + 0x00446E28u, sizeof(camMgr));
                            if (camMgr >= 0x00100000u && (camMgr + 0x2ECu) < PS2_RAM_SIZE)
                            {
                                uint32_t overridePtr = 0u;
                                std::memcpy(&overridePtr, rdram + camMgr + 0x2E4u, sizeof(overridePtr));
                                if (overridePtr >= 0x00100000u && (overridePtr + 4u) < PS2_RAM_SIZE)
                                {
                                    std::memcpy(&activeCam, rdram + overridePtr, sizeof(activeCam));
                                }
                                if (activeCam == 0u)
                                {
                                    uint32_t idx = 0u;
                                    std::memcpy(&idx, rdram + camMgr + 0x8u, sizeof(idx));
                                    if (idx < 64u)
                                    {
                                        const uint32_t slotAddr = camMgr + (idx << 2u) + 0xE0u;
                                        if ((slotAddr + 4u) < PS2_RAM_SIZE)
                                        {
                                            std::memcpy(&activeCam, rdram + slotAddr, sizeof(activeCam));
                                        }
                                    }
                                }
                            }

                            if (activeCam == cam)
                            {
                                float minLim = 0.0f, maxLim = 0.0f;
                                std::memcpy(&minLim, rdram + tune + 0x30u, sizeof(float));
                                std::memcpy(&maxLim, rdram + tune + 0x34u, sizeof(float));
                                if (std::isfinite(minLim) && std::isfinite(maxLim))
                                {
                                    float pitchNorm = 0.0f;
                                    std::memcpy(&pitchNorm, rdram + cam + 0xB9Cu, sizeof(float));
                                    if (!std::isfinite(pitchNorm))
                                        pitchNorm = 0.0f;
                                    float targetAngle = pitchNorm * ((pitchNorm < 0.0f) ? minLim : maxLim);
                                    if (g_shsmPitchPending && g_shsmFrameDy != 0.0f)
                                    {
                                        const float invY = g_shsmInvertY ? -1.0f : 1.0f;
                                        const float degPerPx = (0.00055f * static_cast<float>(g_shsmSensLevel)) * 57.2957795f;
                                        if (minLim > 1e-3f && maxLim > 1e-3f)
                                        {
                                            targetAngle = std::clamp(targetAngle + g_shsmFrameDy * degPerPx * invY, -minLim, maxLim);
                                            pitchNorm = std::clamp((targetAngle < 0.0f) ? (targetAngle / minLim) : (targetAngle / maxLim), -1.0f, 1.0f);
                                        }
                                        else
                                        {
                                            pitchNorm = std::clamp(pitchNorm + g_shsmFrameDy * (0.00110f * static_cast<float>(g_shsmSensLevel)) * invY, -1.0f, 1.0f);
                                            targetAngle = pitchNorm * ((pitchNorm < 0.0f) ? minLim : maxLim);
                                        }
                                        g_shsmPitchPending = false;
                                    }
                                    std::memcpy(rdram + cam + 0xB9Cu, &pitchNorm, sizeof(float));
                                    std::memcpy(rdram + cam + 0x90u, &targetAngle, sizeof(float));
                                    ctx->pc = getRegU32(ctx, 31);
                                    return;
                                }
                            }
                        }
                    }
                    s_origShsm207630(rdram, ctx, rt);
                });
            }

            // First-person / clinic camera look-around (CPlayerCamera::Update): only apply raw
            // pixel deltas when 3rd-person hooks did not run recently (avoids double-application).
            static PS2Runtime::RecompiledFunction s_origShsm20AF40 = nullptr;
            s_origShsm20AF40 = runtime.lookupFunction(0x0020AF40u);
            if (s_origShsm20AF40)
            {
                runtime.replaceFunction(0x0020AF40u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    bool bypassedCamInput = false;
                    uint32_t savedRxBits = 0u, savedRyBits = 0u;
                    if (ctx->pc == 0x0020AF40u && rdram && g_shsmMouseActive && g_shsmGamepadRightNeutral &&
                        (g_shsmFrameSeq - g_shsmLast3pFrame) > 2u)
                    {
                        const uint32_t cam = getRegU32(ctx, 4); // $a0 = CPlayerCamera*
                        if (cam >= 0x00100000u && (cam + 0x1C0u) < PS2_RAM_SIZE)
                        {
                            uint32_t lookEnabled = 0u;
                            std::memcpy(&lookEnabled, rdram + cam + 0xDCu, sizeof(lookEnabled));
                            if (lookEnabled != 0u)
                            {
                                if (g_shsmCamLookPending)
                                {
                                    float camLookSpeed = 0.0f, curX = 0.0f, curY = 0.0f;
                                    float negLimX = 0.0f, posLimX = 0.0f, negLimY = 0.0f, posLimY = 0.0f;
                                    std::memcpy(&camLookSpeed, rdram + cam + 0xBCu, sizeof(float));
                                    std::memcpy(&curX, rdram + cam + 0xC4u, sizeof(float));
                                    std::memcpy(&curY, rdram + cam + 0xC8u, sizeof(float));
                                    std::memcpy(&negLimX, rdram + cam + 0xA4u, sizeof(float));
                                    std::memcpy(&posLimX, rdram + cam + 0xA8u, sizeof(float));
                                    std::memcpy(&negLimY, rdram + cam + 0xA0u, sizeof(float));
                                    std::memcpy(&posLimY, rdram + cam + 0x9Cu, sizeof(float));
                                    if (std::isfinite(camLookSpeed) && std::isfinite(curX) && std::isfinite(curY))
                                    {
                                        const float loX = std::min(-negLimX, posLimX);
                                        const float hiX = std::max(-negLimX, posLimX);
                                        const float loY = std::min(-negLimY, posLimY);
                                        const float hiY = std::max(-negLimY, posLimY);
                                        const float radPerPx = 0.00055f * static_cast<float>(g_shsmSensLevel);
                                        const float invY = g_shsmInvertY ? -1.0f : 1.0f;
                                        const float newX = std::clamp(curX - g_shsmFrameDx * radPerPx * camLookSpeed, loX, hiX);
                                        const float newY = std::clamp(curY - g_shsmFrameDy * radPerPx * invY * camLookSpeed, loY, hiY);
                                        const float zeroF = 0.0f;
                                        std::memcpy(rdram + cam + 0xC4u, &newX, sizeof(float));
                                        std::memcpy(rdram + cam + 0xC8u, &newY, sizeof(float));
                                        std::memcpy(rdram + cam + 0x1A0u, &zeroF, sizeof(float));
                                        std::memcpy(rdram + cam + 0x1A4u, &zeroF, sizeof(float));
                                        g_shsmCamLookPending = false;
                                    }
                                }
                                // Temporarily zero 0x596254/0x596250 so FUN_0020af40 does not re-apply the hint velocity.
                                std::memcpy(&savedRxBits, rdram + 0x596254u, sizeof(savedRxBits));
                                std::memcpy(&savedRyBits, rdram + 0x596250u, sizeof(savedRyBits));
                                const uint32_t zeroBits = 0u;
                                std::memcpy(rdram + 0x596254u, &zeroBits, sizeof(zeroBits));
                                std::memcpy(rdram + 0x596250u, &zeroBits, sizeof(zeroBits));
                                bypassedCamInput = true;
                            }
                        }
                    }
                    s_origShsm20AF40(rdram, ctx, rt);
                    if (bypassedCamInput && rdram)
                    {
                        std::memcpy(rdram + 0x596254u, &savedRxBits, sizeof(savedRxBits));
                        std::memcpy(rdram + 0x596250u, &savedRyBits, sizeof(savedRyBits));
                    }
                });
            }

            // Native High-FPS (60..240 FPS) deltaTime unclamp hook.
            // FUN_002ce4b8 measures true real-time frame delta from EE Timer 0 (stored at 0x5BE480),
            // but clamps 0x5BE484/0x5BE488 up to >= 1/60s (0x3C888889 at 0x2CE78C & 0x2CE868),
            // which causes >60 FPS to run in fast-forward. Right after 0x2CEA54 writes the frame
            // timing struct, FUN_002ce4b8 calls 0x2840C8 (ra=0x2CEAA4) and 0x1BBAA0 (ra=0x2CEABC).
            // Restoring 0x5BE484/0x5BE488 from the true rawDt at 0x5BE480 keeps gameplay, camera,
            // physics, and animations at exact 1.0x real-world speed up to 240 FPS.
            {
                static PS2Runtime::RecompiledFunction s_orig2CE228 = nullptr;
                static PS2Runtime::RecompiledFunction s_orig2840C8 = nullptr;
                static PS2Runtime::RecompiledFunction s_orig1BBAA0 = nullptr;

                struct HighFpsDtHelper
                {
                    static bool &needFixFlag()
                    {
                        static bool s_needFix = false;
                        return s_needFix;
                    }

                    static void markNewFrame()
                    {
                        needFixFlag() = true;
                    }

                    static void apply(uint8_t *rdram, PS2Runtime *rt)
                    {
                        if (!needFixFlag())
                            return;
                        needFixFlag() = false;

                        if (!rdram || !rt)
                            return;
                        const int targetFps = std::clamp(rt->eeScheduler().targetFps(), 60, 240);

                        static std::chrono::steady_clock::time_point s_lastFrameTime{};
                        static float s_smoothedDt = 0.0f;
                        const auto now = std::chrono::steady_clock::now();
                        float hostWallDt = 0.0f;
                        if (s_lastFrameTime.time_since_epoch().count() != 0)
                        {
                            hostWallDt = std::chrono::duration<float>(now - s_lastFrameTime).count();
                        }
                        s_lastFrameTime = now;

                        float rawDt = 0.0f, clampedDt = 0.0f, scaledDt = 0.0f;
                        std::memcpy(&rawDt, rdram + 0x5BE480u, sizeof(float));
                        std::memcpy(&clampedDt, rdram + 0x5BE484u, sizeof(float));
                        std::memcpy(&scaledDt, rdram + 0x5BE488u, sizeof(float));
                        if (!std::isfinite(rawDt) || !std::isfinite(clampedDt) || !std::isfinite(scaledDt))
                            return;

                        int32_t speedPct = 100;
                        std::memcpy(&speedPct, rdram + 0x47B6D8u, sizeof(speedPct));
                        const float speedScale = static_cast<float>(std::clamp(speedPct, 5, 200)) / 100.0f;

                        // Use true wall-clock frame delta so both flashlight-ON (~120 FPS) and
                        // flashlight-OFF (~180-240 FPS) always run at exact 1.0x real-world speed.
                        // Light exponential smoothing eliminates micro-stutter in running & camera turns.
                        const float minDt = std::max(0.002f, 0.5f / static_cast<float>(targetFps));
                        float realDt = (hostWallDt > 0.0002f && hostWallDt < 0.15f) ? hostWallDt : rawDt;
                        realDt = std::clamp(realDt, minDt, 0.10f);
                        if (s_smoothedDt <= 0.0f || std::fabs(realDt - s_smoothedDt) > 0.03f)
                        {
                            s_smoothedDt = realDt;
                        }
                        else
                        {
                            s_smoothedDt = s_smoothedDt * 0.65f + realDt * 0.35f;
                        }

                        // Divide by substeps if FUN_002ce4b8 subdivided this frame (>1 only on >50ms spikes)
                        int32_t substeps = 1;
                        std::memcpy(&substeps, rdram + 0x5BE4A4u, sizeof(substeps));
                        const float substepDiv = (substeps > 1 && substeps <= 8) ? static_cast<float>(substeps) : 1.0f;

                        const float desiredClampedDt = (s_smoothedDt / substepDiv) * speedScale;
                        if (clampedDt > 1e-6f && std::fabs(desiredClampedDt - clampedDt) > 1e-6f)
                        {
                            const float ratio = desiredClampedDt / clampedDt;
                            const float fixedScaledDt = scaledDt * ratio;
                            std::memcpy(rdram + 0x5BE480u, &desiredClampedDt, sizeof(float));
                            std::memcpy(rdram + 0x5BE484u, &desiredClampedDt, sizeof(float));
                            std::memcpy(rdram + 0x5BE488u, &fixedScaledDt, sizeof(float));
                        }
                    }
                };

                if (!s_orig2CE228)
                    s_orig2CE228 = runtime.lookupFunction(0x002CE228u);
                if (s_orig2CE228)
                {
                    runtime.replaceFunction(0x002CE228u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                    {
                        if (getRegU32(ctx, 31) == 0x002CE710u)
                        {
                            HighFpsDtHelper::markNewFrame();
                        }
                        s_orig2CE228(rdram, ctx, rt);
                    });
                }

                if (!s_orig2840C8)
                    s_orig2840C8 = runtime.lookupFunction(0x002840C8u);
                if (s_orig2840C8)
                {
                    runtime.replaceFunction(0x002840C8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                    {
                        if (getRegU32(ctx, 31) == 0x002CEAA4u)
                        {
                            HighFpsDtHelper::apply(rdram, rt);
                        }
                        s_orig2840C8(rdram, ctx, rt);
                    });
                }

                if (!s_orig1BBAA0)
                    s_orig1BBAA0 = runtime.lookupFunction(0x001BBAA0u);
                if (s_orig1BBAA0)
                {
                    runtime.replaceFunction(0x001BBAA0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                    {
                        if (getRegU32(ctx, 31) == 0x002CEABCu)
                        {
                            HighFpsDtHelper::apply(rdram, rt);
                        }
                        s_orig1BBAA0(rdram, ctx, rt);
                    });
                }
            }
#endif

            // FUN_0042c668 is PS2 SDK sceGetstat (libfile, between sceIoctl@0x42C2B0 and sceSifInitIopHeap@0x42C848).
            runtime.replaceFunction(0x0042C668u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
            {
                ps2_syscalls::fioGetstat(rdram, ctx, rt);
                ctx->pc = getRegU32(ctx, 31);
            });

            // FUN_0042c940 (_sceSifFreeIopHeap) and FUN_0042c9b8 (sceSifFreeIopHeap) were not auto-stubbed;
            // without them, every FMV playback leaks 26 KB of IOP heap until allocation fails (black screen).
            runtime.replaceFunction(0x0042C940u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
            {
                ps2_stubs::sceSifFreeIopHeap(rdram, ctx, rt);
                ctx->pc = getRegU32(ctx, 31);
            });
            runtime.replaceFunction(0x0042C9B8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
            {
                ps2_stubs::sceSifFreeIopHeap(rdram, ctx, rt);
                ctx->pc = getRegU32(ctx, 31);
            });

            // FUN_0038a288 is PS2 SDK sceMpegIsEnd (libmpeg, between sceMpegReset@0x38A208 and sceMpegAddCallback@0x38A2A0).
            runtime.replaceFunction(0x0038A288u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
            {
                ps2_stubs::sceMpegIsEnd(rdram, ctx, rt);
                ctx->pc = getRegU32(ctx, 31);
            });

            // FMOD Ex virtual leaf methods that were missed/merged without case labels by the recompiler:
            // 0x3DEE98: EventSystemI::setEventTableEntry(EventSystemI* a0, uint32_t idx, EventI* ev)
            runtime.replaceFunction(0x003DEE98u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t evSys = getRegU32(ctx, 4);
                const uint32_t idx = getRegU32(ctx, 5);
                const uint32_t ev = getRegU32(ctx, 6);
                uint32_t tblSize = 0u, tbl = 0u;
                if (const uint8_t *p = getConstMemPtr(rdram, evSys + 0x38u)) std::memcpy(&tblSize, p, 4);
                if (idx < tblSize)
                {
                    if (const uint8_t *p = getConstMemPtr(rdram, evSys + 0x3Cu)) std::memcpy(&tbl, p, 4);
                    if (uint8_t *dst = getMemPtr(rdram, tbl + idx * 4u)) std::memcpy(dst, &ev, 4);
                }
                ctx->pc = getRegU32(ctx, 31);
            });
            // 0x3DEEC0: uint32_t EventSystemI::getNextSystemId(EventSystemI* a0)
            runtime.replaceFunction(0x003DEEC0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t evSys = getRegU32(ctx, 4);
                uint32_t tbl = 0u, tblSize = 0u;
                if (const uint8_t *p = getConstMemPtr(rdram, evSys + 0x3Cu)) std::memcpy(&tbl, p, 4);
                if (tbl != 0u)
                {
                    if (const uint8_t *p = getConstMemPtr(rdram, evSys + 0x38u)) std::memcpy(&tblSize, p, 4);
                    for (uint32_t i = 0u; i < tblSize; ++i)
                    {
                        uint32_t slot = 0u;
                        if (const uint8_t *p = getConstMemPtr(rdram, tbl + i * 4u)) std::memcpy(&slot, p, 4);
                        if (slot == 0u)
                        {
                            const uint32_t sentinel = 0x0FACE0FFu;
                            if (uint8_t *dst = getMemPtr(rdram, tbl + i * 4u)) std::memcpy(dst, &sentinel, 4);
                            setReturnU32(ctx, i);
                            ctx->pc = getRegU32(ctx, 31);
                            return;
                        }
                    }
                }
                uint32_t numEv = 0u;
                if (const uint8_t *p = getConstMemPtr(rdram, evSys + 0x30u)) std::memcpy(&numEv, p, 4);
                const uint32_t nextNum = numEv + 1u;
                if (uint8_t *dst = getMemPtr(rdram, evSys + 0x30u)) std::memcpy(dst, &nextNum, 4);
                setReturnU32(ctx, numEv);
                ctx->pc = getRegU32(ctx, 31);
            });
            // 0x3D4D48 / 0x3EEC20: FMOD virtual float getters *(a1) = *(a0 + off)
            runtime.replaceFunction(0x003D4D48u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t a0 = getRegU32(ctx, 4);
                const uint32_t a1 = getRegU32(ctx, 5);
                if (a1 == 0u) { setReturnU32(ctx, 37u); }
                else
                {
                    uint32_t v = 0u;
                    if (const uint8_t *p = getConstMemPtr(rdram, a0 + 0x2Cu)) std::memcpy(&v, p, 4);
                    if (uint8_t *dst = getMemPtr(rdram, a1)) std::memcpy(dst, &v, 4);
                    setReturnU32(ctx, 0u);
                }
                ctx->pc = getRegU32(ctx, 31);
            });
            runtime.replaceFunction(0x003EEC20u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t a0 = getRegU32(ctx, 4);
                const uint32_t a1 = getRegU32(ctx, 5);
                if (a1 == 0u) { setReturnU32(ctx, 37u); }
                else
                {
                    uint32_t v = 0u;
                    if (const uint8_t *p = getConstMemPtr(rdram, a0 + 0x20u)) std::memcpy(&v, p, 4);
                    if (uint8_t *dst = getMemPtr(rdram, a1)) std::memcpy(dst, &v, 4);
                    setReturnU32(ctx, 0u);
                }
                ctx->pc = getRegU32(ctx, 31);
            });
            // 0x401070 / 0x4010D8: FMOD MusicSystem virtual leaf methods
            runtime.replaceFunction(0x00401070u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t a0 = getRegU32(ctx, 4);
                uint32_t cnt = 0u, arr = 0u, ret = 0u;
                if (const uint8_t *p = getConstMemPtr(rdram, a0 + 8u)) std::memcpy(&cnt, p, 4);
                if (cnt != 0u)
                {
                    if (const uint8_t *p = getConstMemPtr(rdram, a0 + 0x10u)) std::memcpy(&arr, p, 4);
                    if (const uint8_t *p = getConstMemPtr(rdram, arr + (cnt - 1u) * 8u + 4u)) std::memcpy(&ret, p, 4);
                }
                setReturnU32(ctx, ret);
                ctx->pc = getRegU32(ctx, 31);
            });
            runtime.replaceFunction(0x004010D8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t a0 = getRegU32(ctx, 4);
                const uint32_t a1 = getRegU32(ctx, 5);
                uint32_t cur = 0u;
                if (const uint8_t *p = getConstMemPtr(rdram, a0 + 4u)) std::memcpy(&cur, p, 4);
                if (cur == a1)
                {
                    const uint32_t zero = 0u;
                    if (uint8_t *dst = getMemPtr(rdram, a0 + 4u)) std::memcpy(dst, &zero, 4);
                }
                setReturnU32(ctx, 0u);
                ctx->pc = getRegU32(ctx, 31);
            });
            // Native HLE memcpy (0x00418EA4) & memset (0x00418F50) for SHSM:
            // Unaligned room-streaming copies in the PS2 libc fall back to a
            // byte-by-byte loop that burns tens of millions of simulated EE
            // cycles during door transitions. Execute direct RDRAM copies
            // natively and fall back to the original code for scratchpad/MMIO
            // or forward-overlapping ranges.
            static PS2Runtime::RecompiledFunction s_origShsmMemcpy = nullptr;
            static PS2Runtime::RecompiledFunction s_origShsmMemset = nullptr;
            static PS2Runtime::RecompiledFunction s_origShsmVsyncSpin = nullptr;

            struct ShsmRdramHelper
            {
                static bool isDirectRdramRange(uint32_t addr, uint32_t len, uint32_t &physOut) noexcept
                {
                    const uint32_t prefix = addr & 0xF0000000u;
                    if (prefix != 0x00000000u && prefix != 0x20000000u && prefix != 0x30000000u &&
                        prefix != 0x80000000u && prefix != 0xA0000000u)
                    {
                        return false;
                    }
                    const uint32_t phys = addr & 0x0FFFFFFFu;
                    if (phys >= PS2_RAM_SIZE || len > PS2_RAM_SIZE - phys)
                    {
                        return false;
                    }
                    physOut = phys;
                    return true;
                }
            };

            if (runtime.hasFunction(0x00418EA4u))
            {
                s_origShsmMemcpy = runtime.lookupFunction(0x00418EA4u);
                runtime.replaceFunction(0x00418EA4u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t dst = getRegU32(ctx, 4);
                    const uint32_t src = getRegU32(ctx, 5);
                    const uint32_t len = getRegU32(ctx, 6);
                    if (len == 0u)
                    {
                        SET_GPR_U64(ctx, 2, GPR_U64(ctx, 4));
                        ctx->pc = getRegU32(ctx, 31);
                        return;
                    }
                    uint32_t dstPhys = 0u, srcPhys = 0u;
                    if (rdram &&
                        ShsmRdramHelper::isDirectRdramRange(dst, len, dstPhys) &&
                        ShsmRdramHelper::isDirectRdramRange(src, len, srcPhys) &&
                        !(dstPhys > srcPhys && dstPhys < srcPhys + len))
                    {
                        std::memmove(rdram + dstPhys, rdram + srcPhys, len);
                        SET_GPR_U64(ctx, 2, GPR_U64(ctx, 4));
                        ctx->pc = getRegU32(ctx, 31);
                        return;
                    }
                    if (s_origShsmMemcpy)
                    {
                        s_origShsmMemcpy(rdram, ctx, rt);
                    }
                });
            }

            if (runtime.hasFunction(0x00418F50u))
            {
                s_origShsmMemset = runtime.lookupFunction(0x00418F50u);
                runtime.replaceFunction(0x00418F50u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t dst = getRegU32(ctx, 4);
                    const uint8_t val = static_cast<uint8_t>(getRegU32(ctx, 5) & 0xFFu);
                    const uint32_t len = getRegU32(ctx, 6);
                    if (len == 0u)
                    {
                        SET_GPR_U64(ctx, 2, GPR_U64(ctx, 4));
                        ctx->pc = getRegU32(ctx, 31);
                        return;
                    }
                    uint32_t dstPhys = 0u;
                    if (rdram && ShsmRdramHelper::isDirectRdramRange(dst, len, dstPhys))
                    {
                        std::memset(rdram + dstPhys, val, len);
                        SET_GPR_U64(ctx, 2, GPR_U64(ctx, 4));
                        ctx->pc = getRegU32(ctx, 31);
                        return;
                    }
                    if (s_origShsmMemset)
                    {
                        s_origShsmMemset(rdram, ctx, rt);
                    }
                });
            }

            // VSync busy-wait loop (0x002FCD48): when waiting for the VBlank/GIF
            // completion flags with no idle callback registered, advance EE time
            // in 512-cycle (~1.7 us) steps instead of spinning 2M+ host blocks/frame.
            if (runtime.hasFunction(0x002FCD48u))
            {
                s_origShsmVsyncSpin = runtime.lookupFunction(0x002FCD48u);
                runtime.replaceFunction(0x002FCD48u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (rdram && rt)
                    {
                        uint32_t v0 = 0u, v1 = 0u, cb = 0u;
                        std::memcpy(&v1, rdram + 0x00595EC0u, 4u);
                        std::memcpy(&v0, rdram + 0x00595EC4u, 4u);
                        const uint8_t flag = rdram[0x00595EB8u];
                        const uint32_t cbAddr = getRegU32(ctx, 28) - 0x7C78u;
                        if (const uint8_t *p = getConstMemPtr(rdram, cbAddr))
                        {
                            std::memcpy(&cb, p, 4u);
                        }
                        if ((v1 != v0 || flag != 0u) && cb == 0u)
                        {
                            SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
                            SET_GPR_S32(ctx, 2, 0);
                            SET_GPR_S32(ctx, 16, 1 << 16);
                            (void)rt->eeScheduler().checkpointDue(512u);
                            ctx->pc = 0x002FCD48u;
                            return;
                        }
                    }
                    if (s_origShsmVsyncSpin)
                    {
                        s_origShsmVsyncSpin(rdram, ctx, rt);
                    }
                });
            }

            // Native HLE RenderWare scene/atomic list walk (0x003358B0..0x00335914):
            // Recompiler split the 2-instruction backedge 0x33590C into a separate function,
            // costing ~4.7 ms/frame in dense scenes. Walk inactive nodes natively in RDRAM.
            static PS2Runtime::RecompiledFunction s_origShsm3358B0 = nullptr;
            if (runtime.hasFunction(0x003358B0u))
            {
                s_origShsm3358B0 = runtime.lookupFunction(0x003358B0u);
                runtime.replaceFunction(0x003358B0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (rdram)
                    {
                        uint32_t a3 = getRegU32(ctx, 7);
                        uint32_t s0 = getRegU32(ctx, 16);
                        const uint32_t s2 = getRegU32(ctx, 18);
                        bool a1Written = false;
                        uint32_t a1Val = 0u;
                        for (uint32_t iter = 0u; iter < 0x100000u; ++iter)
                        {
                            const uint32_t pA3 = a3 & PS2_RAM_MASK;
                            const uint32_t pS0 = s0 & PS2_RAM_MASK;
                            if (pA3 + 24u > PS2_RAM_SIZE || pS0 + 4u > PS2_RAM_SIZE ||
                                (a3 >= 0x10000000u && a3 < 0x70000000u) ||
                                (s0 >= 0x10000000u && s0 < 0x70000000u))
                            {
                                SET_GPR_S32(ctx, 7, static_cast<int32_t>(a3));
                                SET_GPR_S32(ctx, 16, static_cast<int32_t>(s0));
                                if (a1Written)
                                    SET_GPR_S32(ctx, 5, static_cast<int32_t>(a1Val));
                                break;
                            }
                            uint32_t v0 = 0u;
                            std::memcpy(&v0, rdram + pA3 + 8u, 4u);
                            uint32_t nextS0 = 0u;
                            std::memcpy(&nextS0, rdram + pS0, 4u);
                            if (v0 != 0u)
                            {
                                uint32_t v0b = 0u;
                                std::memcpy(&v0b, rdram + pA3 + 20u, 4u);
                                if (v0b != 0u)
                                {
                                    // Delegate active node unlink + callback to original function
                                    SET_GPR_S32(ctx, 7, static_cast<int32_t>(a3));
                                    SET_GPR_S32(ctx, 16, static_cast<int32_t>(s0));
                                    if (a1Written)
                                        SET_GPR_S32(ctx, 5, static_cast<int32_t>(a1Val));
                                    s_origShsm3358B0(rdram, ctx, rt);
                                    return;
                                }
                                a1Written = true;
                                a1Val = a3;
                            }
                            s0 = nextS0;
                            const bool cont = (s0 != s2);
                            a3 = s0 - 12u;
                            if (!cont)
                            {
                                SET_GPR_S32(ctx, 2, 0);
                                SET_GPR_S32(ctx, 7, static_cast<int32_t>(a3));
                                SET_GPR_S32(ctx, 16, static_cast<int32_t>(s0));
                                if (a1Written)
                                    SET_GPR_S32(ctx, 5, static_cast<int32_t>(a1Val));
                                ctx->pc = 0x00335914u;
                                return;
                            }
                        }
                    }
                    if (s_origShsm3358B0)
                        s_origShsm3358B0(rdram, ctx, rt);
                });
            }

            // Native HLE RenderWare RwFreeListFree chunk search (0x002F65E8..0x002F66B4)
            // and bitmap byte-sum loop (0x002F6660..0x002F6678): eliminates ~4.0 ms/frame.
            static PS2Runtime::RecompiledFunction s_origShsm2F65E8 = nullptr;
            if (runtime.hasFunction(0x002F65E8u))
            {
                s_origShsm2F65E8 = runtime.lookupFunction(0x002F65E8u);
                runtime.replaceFunction(0x002F65E8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (rdram)
                    {
                        const uint32_t a0 = getRegU32(ctx, 4);
                        uint32_t v1 = getRegU32(ctx, 3);
                        uint32_t a2 = getRegU32(ctx, 6);
                        const uint32_t a3 = getRegU32(ctx, 7);
                        const uint32_t t1 = getRegU32(ctx, 9);
                        const uint32_t s0 = getRegU32(ctx, 16);
                        const uint32_t pS0 = s0 & PS2_RAM_MASK;
                        if (a0 < PS2_RAM_SIZE && s0 < PS2_RAM_SIZE && pS0 + 8u <= PS2_RAM_SIZE)
                        {
                            uint32_t stride = 0u, count = 0u;
                            std::memcpy(&stride, rdram + pS0, 4u);
                            std::memcpy(&count, rdram + pS0 + 4u, 4u);
                            const uint32_t span = static_cast<uint32_t>(static_cast<int32_t>(count) * static_cast<int32_t>(stride));
                            for (uint32_t iter = 0u; iter < 0x100000u; ++iter)
                            {
                                if (a0 >= v1 && (v1 + span) >= a0)
                                {
                                    // Found chunk: let original 0x2F65E8 clear the bitmap bit
                                    SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
                                    SET_GPR_S32(ctx, 6, static_cast<int32_t>(a2));
                                    s_origShsm2F65E8(rdram, ctx, rt);
                                    return;
                                }
                                const uint32_t pA2 = a2 & PS2_RAM_MASK;
                                if (a2 >= PS2_RAM_SIZE || pA2 + 4u > PS2_RAM_SIZE)
                                {
                                    SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
                                    SET_GPR_S32(ctx, 6, static_cast<int32_t>(a2));
                                    break;
                                }
                                std::memcpy(&a2, rdram + pA2, 4u);
                                const bool cont = (a2 != a3);
                                v1 = a2 + t1;
                                if (!cont)
                                {
                                    SET_GPR_S32(ctx, 2, 1);
                                    SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
                                    SET_GPR_S32(ctx, 6, static_cast<int32_t>(a2));
                                    ctx->pc = 0x002F66B4u;
                                    return;
                                }
                            }
                        }
                    }
                    if (s_origShsm2F65E8)
                        s_origShsm2F65E8(rdram, ctx, rt);
                });
            }

            static PS2Runtime::RecompiledFunction s_origShsm2F6660 = nullptr;
            if (runtime.hasFunction(0x002F6660u))
            {
                s_origShsm2F6660 = runtime.lookupFunction(0x002F6660u);
                runtime.replaceFunction(0x002F6660u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (rdram)
                    {
                        const uint32_t base = getRegU32(ctx, 7); // $a3
                        const uint32_t idx = getRegU32(ctx, 5);  // $a1
                        const uint32_t end = getRegU32(ctx, 8);  // $t0
                        uint32_t sum = getRegU32(ctx, 4);        // $a0
                        if (base < PS2_RAM_SIZE && idx < end && base + end <= PS2_RAM_SIZE)
                        {
                            const uint8_t *p = rdram + base;
                            uint8_t lastByte = 0u;
                            for (uint32_t i = idx; i < end; ++i)
                            {
                                lastByte = p[i];
                                sum += lastByte;
                            }
                            SET_GPR_S32(ctx, 2, 0);
                            SET_GPR_ZE32(ctx, 3, lastByte);
                            SET_GPR_S32(ctx, 4, static_cast<int32_t>(sum));
                            SET_GPR_S32(ctx, 5, static_cast<int32_t>(end));
                            ctx->pc = 0x002F6678u;
                            return;
                        }
                    }
                    if (s_origShsm2F6660)
                        s_origShsm2F6660(rdram, ctx, rt);
                });
            }

            // Native SSE HLE for RwV3dTransformPoint (0x0030A280) and its dispatch thunk (0x002F8A78):
            // Called tens of thousands of times/frame for frustum culling, lighting, and bone transforms.
            struct ShsmXformHelper
            {
                static inline bool transformPointFast(uint8_t *rdram, uint32_t outAddr, uint32_t inAddr, uint32_t matAddr)
                {
                    if (!rdram || outAddr >= PS2_RAM_SIZE || inAddr >= PS2_RAM_SIZE || matAddr >= PS2_RAM_SIZE)
                        return false;
                    if (outAddr + 12u > PS2_RAM_SIZE || inAddr + 12u > PS2_RAM_SIZE || matAddr + 64u > PS2_RAM_SIZE)
                        return false;
                    const __m128 m0 = _mm_loadu_ps(reinterpret_cast<const float *>(rdram + matAddr));
                    const __m128 m1 = _mm_loadu_ps(reinterpret_cast<const float *>(rdram + matAddr + 16u));
                    const __m128 m2 = _mm_loadu_ps(reinterpret_cast<const float *>(rdram + matAddr + 32u));
                    const __m128 m3 = _mm_loadu_ps(reinterpret_cast<const float *>(rdram + matAddr + 48u));
                    float inXYZ[3];
                    std::memcpy(inXYZ, rdram + inAddr, 12u);
                    const __m128 res = _mm_add_ps(
                        _mm_add_ps(_mm_mul_ps(m0, _mm_set1_ps(inXYZ[0])),
                                   _mm_mul_ps(m1, _mm_set1_ps(inXYZ[1]))),
                        _mm_add_ps(_mm_mul_ps(m2, _mm_set1_ps(inXYZ[2])), m3));
                    alignas(16) float outXYZW[4];
                    _mm_store_ps(outXYZW, res);
                    std::memcpy(rdram + outAddr, outXYZW, 12u);
                    return true;
                }
            };

            static PS2Runtime::RecompiledFunction s_origShsm30A280 = nullptr;
            if (runtime.hasFunction(0x0030A280u))
            {
                s_origShsm30A280 = runtime.lookupFunction(0x0030A280u);
                runtime.replaceFunction(0x0030A280u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x0030A280u)
                    {
                        const uint32_t outAddr = getRegU32(ctx, 4); // $a0
                        const uint32_t inAddr = getRegU32(ctx, 5);  // $a1
                        const uint32_t matAddr = getRegU32(ctx, 6); // $a2
                        if (ShsmXformHelper::transformPointFast(rdram, outAddr, inAddr, matAddr))
                        {
                            SET_GPR_U64(ctx, 2, GPR_U64(ctx, 4)); // $v0 = $a0
                            ctx->pc = GPR_U32(ctx, 31);
                            return;
                        }
                    }
                    if (s_origShsm30A280)
                        s_origShsm30A280(rdram, ctx, rt);
                });
            }

            static PS2Runtime::RecompiledFunction s_origShsm2F8A78 = nullptr;
            if (runtime.hasFunction(0x002F8A78u))
            {
                s_origShsm2F8A78 = runtime.lookupFunction(0x002F8A78u);
                runtime.replaceFunction(0x002F8A78u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (rdram && ctx->pc == 0x002F8A78u)
                    {
                        uint32_t basePtr = 0u;
                        std::memcpy(&basePtr, rdram + 0x00595E58u, 4u);
                        const uint32_t fnSlot = basePtr + 0x00606948u + 8u;
                        if (fnSlot + 4u <= PS2_RAM_SIZE)
                        {
                            uint32_t targetFn = 0u;
                            std::memcpy(&targetFn, rdram + fnSlot, 4u);
                            if (targetFn == 0x0030A280u)
                            {
                                const uint32_t outAddr = getRegU32(ctx, 4);
                                const uint32_t inAddr = getRegU32(ctx, 5);
                                const uint32_t matAddr = getRegU32(ctx, 6);
                                if (ShsmXformHelper::transformPointFast(rdram, outAddr, inAddr, matAddr))
                                {
                                    SET_GPR_U64(ctx, 2, GPR_U64(ctx, 4));
                                    ctx->pc = GPR_U32(ctx, 31);
                                    return;
                                }
                            }
                        }
                    }
                    if (s_origShsm2F8A78)
                        s_origShsm2F8A78(rdram, ctx, rt);
                });
            }

            // Native HLE for RwFreeListAlloc bitmap bit-scan (0x002F6218..0x002F6268):
            static PS2Runtime::RecompiledFunction s_origShsm2F6218 = nullptr;
            if (runtime.hasFunction(0x002F6218u))
            {
                s_origShsm2F6218 = runtime.lookupFunction(0x002F6218u);
                runtime.replaceFunction(0x002F6218u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (rdram)
                    {
                        const uint32_t t3 = getRegU32(ctx, 11); // $t3 = bitmap byte ptr
                        const uint32_t s0 = getRegU32(ctx, 16); // $s0 = 0xFF
                        uint32_t t1 = getRegU32(ctx, 9);        // $t1 = remaining bits
                        if (t3 < PS2_RAM_SIZE)
                        {
                            const uint8_t b = rdram[t3];
                            SET_GPR_ZE32(ctx, 10, b); // $t2
                            if (static_cast<uint32_t>(b) == s0)
                            {
                                SET_GPR_S32(ctx, 9, static_cast<int32_t>(t1 - 8u));
                                ctx->pc = 0x002F6298u;
                                return;
                            }
                            if (t1 == 0u)
                            {
                                SET_GPR_U64(ctx, 8, 0u);
                                ctx->pc = 0x002F6298u;
                                return;
                            }
                            for (uint32_t bit = 0u; bit < 8u; ++bit)
                            {
                                const uint32_t mask = (0x80u >> bit) & 0xFFu;
                                if ((b & mask) == 0u)
                                {
                                    SET_GPR_S32(ctx, 14, 128);
                                    SET_GPR_S32(ctx, 8, static_cast<int32_t>(bit));
                                    SET_GPR_U64(ctx, 7, mask);
                                    SET_GPR_U64(ctx, 3, 0u);
                                    SET_GPR_ZE32(ctx, 2, b);
                                    SET_GPR_S32(ctx, 9, static_cast<int32_t>(t1));
                                    ctx->pc = 0x002F6268u;
                                    return;
                                }
                                --t1;
                                if (bit == 7u || t1 == 0u)
                                {
                                    SET_GPR_S32(ctx, 14, 128);
                                    SET_GPR_S32(ctx, 8, static_cast<int32_t>(bit + 1u));
                                    SET_GPR_S32(ctx, 9, static_cast<int32_t>(t1));
                                    ctx->pc = 0x002F6298u;
                                    return;
                                }
                            }
                        }
                    }
                    if (s_origShsm2F6218)
                        s_origShsm2F6218(rdram, ctx, rt);
                });
            }

            // Native HLE zlib 1.2.3 inflate_fast (0x002DD300):
            // Room streaming on every door transition decompresses megabytes of
            // zlib-compressed assets; the recompiled split-block version spent
            // ~120-140 ms per door bouncing through EeScheduler. Execute the
            // exact zlib inflate_fast inner loop natively in RDRAM (~1 ms).
            static PS2Runtime::RecompiledFunction s_origShsmInflateFast = nullptr;
            if (runtime.hasFunction(0x002DD300u))
            {
                s_origShsmInflateFast = runtime.lookupFunction(0x002DD300u);
                runtime.replaceFunction(0x002DD300u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t strmAddr = getRegU32(ctx, 4);
                    const uint32_t start = getRegU32(ctx, 5);
                    uint32_t strmPhys = 0u;
                    if (!rdram || !ShsmRdramHelper::isDirectRdramRange(strmAddr, 0x28u, strmPhys))
                    {
                        if (s_origShsmInflateFast) s_origShsmInflateFast(rdram, ctx, rt);
                        return;
                    }
                    auto rd32 = [rdram](uint32_t phys) -> uint32_t {
                        uint32_t v = 0u;
                        std::memcpy(&v, rdram + phys, 4u);
                        return v;
                    };
                    auto wr32 = [rdram](uint32_t phys, uint32_t v) {
                        std::memcpy(rdram + phys, &v, 4u);
                    };

                    const uint32_t stateAddr = rd32(strmPhys + 0x24u);
                    uint32_t statePhys = 0u;
                    if (!ShsmRdramHelper::isDirectRdramRange(stateAddr, 0x68u, statePhys))
                    {
                        if (s_origShsmInflateFast) s_origShsmInflateFast(rdram, ctx, rt);
                        return;
                    }

                    const uint32_t nextInAddr = rd32(strmPhys + 0x00u);
                    const uint32_t availIn = rd32(strmPhys + 0x04u);
                    const uint32_t nextOutAddr = rd32(strmPhys + 0x10u);
                    const uint32_t availOut = rd32(strmPhys + 0x14u);

                    const uint32_t wsize = rd32(statePhys + 0x30u);
                    const uint32_t whave = rd32(statePhys + 0x34u);
                    const uint32_t write = rd32(statePhys + 0x38u);
                    const uint32_t winAddr = rd32(statePhys + 0x3Cu);
                    const uint32_t lcodeAddr = rd32(statePhys + 0x58u);
                    const uint32_t dcodeAddr = rd32(statePhys + 0x5Cu);
                    const uint32_t lenbits = rd32(statePhys + 0x60u);
                    const uint32_t distbits = rd32(statePhys + 0x64u);

                    uint32_t nextInPhys = 0u, nextOutPhys = 0u, lcodePhys = 0u, dcodePhys = 0u, winPhys = 0u;
                    const bool winValid = (wsize == 0u || winAddr == 0u)
                                              ? true
                                              : ShsmRdramHelper::isDirectRdramRange(winAddr, wsize, winPhys);
                    if (availIn < 6u || availOut < 258u || start < availOut ||
                        lenbits > 15u || distbits > 15u ||
                        !ShsmRdramHelper::isDirectRdramRange(nextInAddr, availIn, nextInPhys) ||
                        !ShsmRdramHelper::isDirectRdramRange(nextOutAddr, availOut, nextOutPhys) ||
                        nextOutPhys < (start - availOut) ||
                        !ShsmRdramHelper::isDirectRdramRange(lcodeAddr, (1u << lenbits) * 4u, lcodePhys) ||
                        !ShsmRdramHelper::isDirectRdramRange(dcodeAddr, (1u << distbits) * 4u, dcodePhys) ||
                        !winValid)
                    {
                        if (s_origShsmInflateFast) s_origShsmInflateFast(rdram, ctx, rt);
                        return;
                    }

                    struct ZCode { uint8_t op; uint8_t bits; uint16_t val; };
                    const ZCode *const lcode = reinterpret_cast<const ZCode *>(rdram + lcodePhys);
                    const ZCode *const dcode = reinterpret_cast<const ZCode *>(rdram + dcodePhys);
                    const uint8_t *const winPtr = (wsize != 0u && winAddr != 0u) ? (rdram + winPhys) : nullptr;

                    const uint8_t *const inBase = rdram + nextInPhys;
                    const uint8_t *inPtr = inBase;
                    const uint8_t *const lastPtr = inBase + (availIn - 5u);

                    uint8_t *const outBase = rdram + nextOutPhys;
                    uint8_t *outPtr = outBase;
                    const uint8_t *const begPtr = outBase - (start - availOut);
                    uint8_t *const endPtr = outBase + (availOut - 257u);

                    uint64_t hold = 0u;
                    std::memcpy(&hold, rdram + statePhys + 0x40u, 8u);
                    uint32_t bits = rd32(statePhys + 0x48u);
                    const uint32_t lmask = (1u << lenbits) - 1u;
                    const uint32_t dmask = (1u << distbits) - 1u;

                    do
                    {
                        if (bits < 15u)
                        {
                            hold += static_cast<uint64_t>(*inPtr++) << bits;
                            bits += 8u;
                            hold += static_cast<uint64_t>(*inPtr++) << bits;
                            bits += 8u;
                        }
                        ZCode here = lcode[static_cast<uint32_t>(hold) & lmask];
                    dolen:
                        uint32_t op = here.bits;
                        hold >>= op;
                        bits -= op;
                        op = here.op;
                        if (op == 0u)
                        {
                            *outPtr++ = static_cast<uint8_t>(here.val);
                        }
                        else if ((op & 16u) != 0u)
                        {
                            uint32_t len = here.val;
                            op &= 15u;
                            if (op != 0u)
                            {
                                if (bits < op)
                                {
                                    hold += static_cast<uint64_t>(*inPtr++) << bits;
                                    bits += 8u;
                                }
                                len += static_cast<uint32_t>(hold) & ((1u << op) - 1u);
                                hold >>= op;
                                bits -= op;
                            }
                            if (bits < 15u)
                            {
                                hold += static_cast<uint64_t>(*inPtr++) << bits;
                                bits += 8u;
                                hold += static_cast<uint64_t>(*inPtr++) << bits;
                                bits += 8u;
                            }
                            here = dcode[static_cast<uint32_t>(hold) & dmask];
                        dodist:
                            op = here.bits;
                            hold >>= op;
                            bits -= op;
                            op = here.op;
                            if ((op & 16u) != 0u)
                            {
                                uint32_t dist = here.val;
                                op &= 15u;
                                if (bits < op)
                                {
                                    hold += static_cast<uint64_t>(*inPtr++) << bits;
                                    bits += 8u;
                                    if (bits < op)
                                    {
                                        hold += static_cast<uint64_t>(*inPtr++) << bits;
                                        bits += 8u;
                                    }
                                }
                                dist += static_cast<uint32_t>(hold) & ((1u << op) - 1u);
                                hold >>= op;
                                bits -= op;
                                const uint32_t availBeg = static_cast<uint32_t>(outPtr - begPtr);
                                if (dist > availBeg)
                                {
                                    uint32_t back = dist - availBeg;
                                    if (back > whave || !winPtr)
                                    {
                                        wr32(strmPhys + 0x20u, 0x00589C10u);
                                        wr32(statePhys + 0x00u, 27u);
                                        break;
                                    }
                                    const uint8_t *from = nullptr;
                                    if (write == 0u)
                                    {
                                        from = winPtr + (wsize - back);
                                        if (back < len)
                                        {
                                            len -= back;
                                            while (back--) *outPtr++ = *from++;
                                            from = outPtr - dist;
                                        }
                                    }
                                    else if (write < back)
                                    {
                                        from = winPtr + (wsize + write - back);
                                        back -= write;
                                        if (back < len)
                                        {
                                            len -= back;
                                            while (back--) *outPtr++ = *from++;
                                            from = winPtr;
                                            if (write < len)
                                            {
                                                uint32_t w = write;
                                                len -= w;
                                                while (w--) *outPtr++ = *from++;
                                                from = outPtr - dist;
                                            }
                                        }
                                    }
                                    else
                                    {
                                        from = winPtr + (write - back);
                                        if (back < len)
                                        {
                                            len -= back;
                                            while (back--) *outPtr++ = *from++;
                                            from = outPtr - dist;
                                        }
                                    }
                                    while (len--) *outPtr++ = *from++;
                                }
                                else
                                {
                                    const uint8_t *from = outPtr - dist;
                                    if (dist >= len)
                                    {
                                        std::memcpy(outPtr, from, len);
                                        outPtr += len;
                                    }
                                    else
                                    {
                                        while (len--) *outPtr++ = *from++;
                                    }
                                }
                            }
                            else if ((op & 64u) == 0u)
                            {
                                here = dcode[here.val + (static_cast<uint32_t>(hold) & ((1u << op) - 1u))];
                                goto dodist;
                            }
                            else
                            {
                                wr32(strmPhys + 0x20u, 0x00589C30u);
                                wr32(statePhys + 0x00u, 27u);
                                break;
                            }
                        }
                        else if ((op & 64u) == 0u)
                        {
                            here = lcode[here.val + (static_cast<uint32_t>(hold) & ((1u << op) - 1u))];
                            goto dolen;
                        }
                        else if ((op & 32u) != 0u)
                        {
                            wr32(statePhys + 0x00u, 11u);
                            break;
                        }
                        else
                        {
                            wr32(strmPhys + 0x20u, 0x00589C48u);
                            wr32(statePhys + 0x00u, 27u);
                            break;
                        }
                    } while (inPtr < lastPtr && outPtr < endPtr);

                    const uint32_t extraBytes = bits >> 3u;
                    inPtr -= extraBytes;
                    bits -= extraBytes << 3u;
                    hold &= (1ULL << bits) - 1ULL;

                    const uint32_t consumedIn = static_cast<uint32_t>(inPtr - inBase);
                    const uint32_t producedOut = static_cast<uint32_t>(outPtr - outBase);
                    wr32(strmPhys + 0x00u, nextInAddr + consumedIn);
                    wr32(strmPhys + 0x04u, availIn - consumedIn);
                    wr32(strmPhys + 0x10u, nextOutAddr + producedOut);
                    wr32(strmPhys + 0x14u, availOut - producedOut);
                    std::memcpy(rdram + statePhys + 0x40u, &hold, 8u);
                    wr32(statePhys + 0x48u, bits);
                    ctx->pc = getRegU32(ctx, 31);
                });
            }

            // O(1) replacement for tight additive wrap loop at 0x003B4438:
            // while ((*(u32*)(s0 + 0x114) += a0) < 0x4001) {}
            static PS2Runtime::RecompiledFunction s_origShsm3b4438 = nullptr;
            if (runtime.hasFunction(0x003B4438u))
            {
                s_origShsm3b4438 = runtime.lookupFunction(0x003B4438u);
                runtime.replaceFunction(0x003B4438u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t s0 = getRegU32(ctx, 16);
                    const uint32_t step = getRegU32(ctx, 4);
                    uint32_t p114 = 0u, p104 = 0u;
                    if (rdram && step != 0u &&
                        ShsmRdramHelper::isDirectRdramRange(s0 + 0x114u, 4u, p114) &&
                        ShsmRdramHelper::isDirectRdramRange(s0 + 0x104u, 4u, p104))
                    {
                        uint32_t cur = 0u, stride = 0u;
                        std::memcpy(&cur, rdram + p114, 4u);
                        std::memcpy(&stride, rdram + p104, 4u);
                        uint32_t v1 = cur + step;
                        if (v1 < 0x4001u)
                        {
                            const uint32_t extra = (0x4000u - v1) / step + 1u;
                            v1 += extra * step;
                        }
                        const uint32_t v0 = v1 - (stride << 4u);
                        std::memcpy(rdram + p114, &v0, 4u);
                        SET_GPR_S32(ctx, 2, static_cast<int32_t>(v0));
                        SET_GPR_S32(ctx, 3, static_cast<int32_t>(v1));
                        ctx->pc = 0x003B4500u;
                        return;
                    }
                    if (s_origShsm3b4438)
                    {
                        s_origShsm3b4438(rdram, ctx, rt);
                    }
                });
            }

            // Native HLE zlib adler32 (0x002DCAE8): called over every decompressed
            // room chunk during door transitions (~30 ms -> <0.1 ms).
            static PS2Runtime::RecompiledFunction s_origShsmAdler32 = nullptr;
            if (runtime.hasFunction(0x002DCAE8u))
            {
                s_origShsmAdler32 = runtime.lookupFunction(0x002DCAE8u);
                runtime.replaceFunction(0x002DCAE8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t adler = getRegU32(ctx, 4);
                    const uint32_t bufAddr = getRegU32(ctx, 5);
                    uint32_t len = getRegU32(ctx, 6);
                    if (bufAddr == 0u)
                    {
                        SET_GPR_U64(ctx, 2, 1ULL);
                        ctx->pc = getRegU32(ctx, 31);
                        return;
                    }
                    uint32_t bufPhys = 0u;
                    if (!rdram || !ShsmRdramHelper::isDirectRdramRange(bufAddr, len, bufPhys))
                    {
                        if (s_origShsmAdler32) s_origShsmAdler32(rdram, ctx, rt);
                        return;
                    }
                    constexpr uint32_t kBase = 65521u;
                    constexpr uint32_t kNmax = 5552u;
                    uint32_t s1 = adler & 0xFFFFu;
                    uint32_t s2 = (adler >> 16u) & 0xFFFFu;
                    const uint8_t *p = rdram + bufPhys;
                    while (len > 0u)
                    {
                        uint32_t k = (len < kNmax) ? len : kNmax;
                        len -= k;
                        while (k >= 16u)
                        {
                            s1 += p[0];  s2 += s1; s1 += p[1];  s2 += s1;
                            s1 += p[2];  s2 += s1; s1 += p[3];  s2 += s1;
                            s1 += p[4];  s2 += s1; s1 += p[5];  s2 += s1;
                            s1 += p[6];  s2 += s1; s1 += p[7];  s2 += s1;
                            s1 += p[8];  s2 += s1; s1 += p[9];  s2 += s1;
                            s1 += p[10]; s2 += s1; s1 += p[11]; s2 += s1;
                            s1 += p[12]; s2 += s1; s1 += p[13]; s2 += s1;
                            s1 += p[14]; s2 += s1; s1 += p[15]; s2 += s1;
                            p += 16;
                            k -= 16u;
                        }
                        while (k-- > 0u)
                        {
                            s1 += *p++;
                            s2 += s1;
                        }
                        s1 %= kBase;
                        s2 %= kBase;
                    }
                    const uint32_t res = (s2 << 16u) | s1;
                    SET_GPR_U64(ctx, 2, static_cast<uint64_t>(res));
                    ctx->pc = getRegU32(ctx, 31);
                });
            }

            // Native HLE ASCII strcasecmp (0x0041CF88) used heavily during asset lookup.
            static PS2Runtime::RecompiledFunction s_origShsmStrcasecmp = nullptr;
            if (runtime.hasFunction(0x0041CF88u))
            {
                s_origShsmStrcasecmp = runtime.lookupFunction(0x0041CF88u);
                runtime.replaceFunction(0x0041CF88u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t a0 = getRegU32(ctx, 4);
                    const uint32_t a1 = getRegU32(ctx, 5);
                    uint32_t p0 = 0u, p1 = 0u;
                    if (rdram &&
                        ShsmRdramHelper::isDirectRdramRange(a0, 1u, p0) &&
                        ShsmRdramHelper::isDirectRdramRange(a1, 1u, p1))
                    {
                        auto toLowerAscii = [](uint8_t c) -> int {
                            return (c >= 'A' && c <= 'Z') ? static_cast<int>(c + ('a' - 'A')) : static_cast<int>(c);
                        };
                        while (p0 < PS2_RAM_SIZE && p1 < PS2_RAM_SIZE)
                        {
                            const uint8_t c0 = rdram[p0++];
                            const uint8_t c1 = rdram[p1++];
                            const int l0 = toLowerAscii(c0);
                            const int l1 = toLowerAscii(c1);
                            if (c0 == 0u || l0 != l1)
                            {
                                SET_GPR_S32(ctx, 2, l0 - l1);
                                ctx->pc = getRegU32(ctx, 31);
                                return;
                            }
                        }
                    }
                    if (s_origShsmStrcasecmp)
                    {
                        s_origShsmStrcasecmp(rdram, ctx, rt);
                    }
                });
            }

            // Epilogue branch target 0x3C4D70 is inside entry_003c4d6c (0x3C4D6C..0x3C4DA0).
            if (runtime.hasFunction(0x003C4D6Cu) && !runtime.hasFunction(0x003C4D70u))
            {
                runtime.registerFunction(0x003C4D70u, runtime.lookupFunction(0x003C4D6Cu));
            }

            // 0x00192AE8: float getMovieTimeSeconds() { return (float)(*(int32_t*)0x00597778) / 30.0f; }
            // Missed leaf function called via JALR from 0x1cd0a4 when CREDITS/FMV playback starts after Play Game.
            if (!runtime.hasFunction(0x00192AE8u))
            {
                runtime.registerFunction(0x00192AE8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
                {
                    int32_t frameCount = 0;
                    if (const uint8_t *p = getConstMemPtr(rdram, 0x00597778u))
                    {
                        std::memcpy(&frameCount, p, sizeof(frameCount));
                    }
                    ctx->f[0] = static_cast<float>(frameCount) / 30.0f;
                    ctx->pc = getRegU32(ctx, 31);
                });
            }

            // Generic 2-instruction `jr $ra; <delay>` virtual leaf thunk + scanner for
            // missed 8-byte leaf methods (e.g. 0x0010C410 called during Memory Card save).
            auto leafJrRaThunk = +[](uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
            {
                const uint32_t pc = ctx->pc;
                uint32_t delay = 0u;
                if (const uint8_t *p = getConstMemPtr(rdram, pc + 4u))
                {
                    std::memcpy(&delay, p, 4u);
                }
                const uint32_t op = delay >> 26u;
                const uint32_t rs = (delay >> 21u) & 31u;
                const uint32_t rt = (delay >> 16u) & 31u;
                const int16_t imm = static_cast<int16_t>(delay & 0xFFFFu);
                if (delay == 0u)
                {
                    // nop
                }
                else if (delay == 0x0000102Du || delay == 0x00001021u || delay == 0x00001025u)
                {
                    // daddu/addu/or $v0, $zero, $zero
                    setReturnU32(ctx, 0u);
                }
                else if (op == 0x09u && rs == 0u && rt == 2u)
                {
                    // addiu $v0, $zero, imm
                    setReturnS32(ctx, static_cast<int32_t>(imm));
                }
                else if (op == 0x0Du && rs == 0u && rt == 2u)
                {
                    // ori $v0, $zero, uimm
                    setReturnU32(ctx, static_cast<uint32_t>(delay & 0xFFFFu));
                }
                else if (op == 0x23u && rt == 2u)
                {
                    // lw $v0, imm($rs)
                    const uint32_t addr = getRegU32(ctx, rs) + static_cast<uint32_t>(static_cast<int32_t>(imm));
                    uint32_t val = 0u;
                    if (const uint8_t *p = getConstMemPtr(rdram, addr)) std::memcpy(&val, p, 4u);
                    setReturnU32(ctx, val);
                }
                else if (op == 0x24u && rt == 2u)
                {
                    // lbu $v0, imm($rs)
                    const uint32_t addr = getRegU32(ctx, rs) + static_cast<uint32_t>(static_cast<int32_t>(imm));
                    uint8_t val = 0u;
                    if (const uint8_t *p = getConstMemPtr(rdram, addr)) val = *p;
                    setReturnU32(ctx, val);
                }
                else if (op == 0x25u && rt == 2u)
                {
                    // lhu $v0, imm($rs)
                    const uint32_t addr = getRegU32(ctx, rs) + static_cast<uint32_t>(static_cast<int32_t>(imm));
                    uint16_t val = 0u;
                    if (const uint8_t *p = getConstMemPtr(rdram, addr)) std::memcpy(&val, p, 2u);
                    setReturnU32(ctx, val);
                }
                else if (op == 0x2Bu)
                {
                    // sw $rt, imm($rs)
                    const uint32_t addr = getRegU32(ctx, rs) + static_cast<uint32_t>(static_cast<int32_t>(imm));
                    const uint32_t val = (rt == 0u) ? 0u : getRegU32(ctx, rt);
                    if (uint8_t *dst = getMemPtr(rdram, addr)) std::memcpy(dst, &val, 4u);
                }
                else if (op == 0x28u)
                {
                    // sb $rt, imm($rs)
                    const uint32_t addr = getRegU32(ctx, rs) + static_cast<uint32_t>(static_cast<int32_t>(imm));
                    const uint8_t val = static_cast<uint8_t>((rt == 0u) ? 0u : getRegU32(ctx, rt));
                    if (uint8_t *dst = getMemPtr(rdram, addr)) *dst = val;
                }
                ctx->pc = getRegU32(ctx, 31);
            };
            if (!runtime.hasFunction(0x0010C410u))
            {
                runtime.registerFunction(0x0010C410u, leafJrRaThunk);
            }
            if (const uint8_t *rdram = runtime.memory().getRDRAM())
            {
                uint32_t registeredLeafCount = 0u;
                for (uint32_t va = 0x00100008u; va < 0x00460000u; va += 4u)
                {
                    uint32_t prev = 0u, w0 = 0u, w1 = 0u;
                    std::memcpy(&prev, rdram + (va - 8u), 4u);
                    std::memcpy(&w0, rdram + va, 4u);
                    if (prev != 0x03E00008u || w0 != 0x03E00008u)
                        continue;
                    if (runtime.hasFunction(va))
                        continue;
                    std::memcpy(&w1, rdram + (va + 4u), 4u);
                    const uint32_t op = w1 >> 26u;
                    const uint32_t rs = (w1 >> 21u) & 31u;
                    const uint32_t rt = (w1 >> 16u) & 31u;
                    const bool supported =
                        (w1 == 0u) ||
                        (w1 == 0x0000102Du || w1 == 0x00001021u || w1 == 0x00001025u) ||
                        ((op == 0x09u || op == 0x0Du) && rs == 0u && rt == 2u) ||
                        ((op == 0x23u || op == 0x24u || op == 0x25u) && rt == 2u) ||
                        (op == 0x2Bu || op == 0x28u);
                    if (supported)
                    {
                        runtime.registerFunction(va, leafJrRaThunk);
                        ++registeredLeafCount;
                    }
                }
                (void)registeredLeafCount;
            }

            // Apply Launcher-selected in-game language right after Config.xml initializes
            // the language/region tables (FUN_002a50f8), before BootStrings/Strings load.
            static PS2Runtime::RecompiledFunction s_origShsm2A50F8 = nullptr;
            if (runtime.hasFunction(0x002A50F8u))
            {
                s_origShsm2A50F8 = runtime.lookupFunction(0x002A50F8u);
                runtime.replaceFunction(0x002A50F8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (s_origShsm2A50F8)
                        s_origShsm2A50F8(rdram, ctx, rt);

                    const int32_t desired = ps2GetShsmGameLanguage();
                    if (rdram && desired >= 0 && desired <= 5)
                    {
                        const uint32_t one = 1u;
                        for (uint32_t i = 0u; i < 6u; ++i)
                        {
                            std::memcpy(rdram + 0x0047AA10u + i * 12u, &one, 4u);
                        }
                        const uint32_t langU32 = static_cast<uint32_t>(desired);
                        std::memcpy(rdram + 0x0047AA90u, &langU32, 4u);
                        if (desired == 5)
                        {
                            const uint32_t regionJap = 2u;
                            std::memcpy(rdram + 0x0047AA98u, &regionJap, 4u);
                        }
                        static bool s_logged = false;
                        if (!s_logged)
                        {
                            s_logged = true;
                            std::cout << "[SHSM:LANG] Applied language id=" << desired << std::endl;
                        }
                    }
                });
            }

            // Skip intro FMVs (PUBDEV = Konami, INTRO = Climax) when skip_intro=1.
            // Also record when the Title Screen LOOP movie starts so boot-splash Cross+Start pulsing stops.
            static PS2Runtime::RecompiledFunction s_origShsm190310 = nullptr;
            if (runtime.hasFunction(0x00190310u))
            {
                s_origShsm190310 = runtime.lookupFunction(0x00190310u);
                runtime.replaceFunction(0x00190310u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x00190310u && rdram)
                    {
                        const uint32_t thisPtr = getRegU32(ctx, 4) & 0x01FFFFFFu;
                        const uint32_t namePtr = getRegU32(ctx, 5) & 0x01FFFFFFu;
                        if (namePtr >= 0x00100000u && (namePtr + 64u) < PS2_RAM_SIZE)
                        {
                            char movieName[64]{};
                            for (size_t i = 0; i < 63u; ++i)
                            {
                                const char ch = static_cast<char>(rdram[namePtr + i]);
                                movieName[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                                if (ch == '\0')
                                    break;
                            }
                            if (std::strcmp(movieName, "LOOP") == 0)
                            {
                                ::ps2SetShsmTitleLoopReached(true);
                            }
                            else if (::ps2GetShsmSkipIntroEnabled() &&
                                     (std::strcmp(movieName, "PUBDEV") == 0 || std::strcmp(movieName, "INTRO") == 0))
                            {
                                if (thisPtr >= 0x00100000u && (thisPtr + 0x48u) < PS2_RAM_SIZE)
                                {
                                    const uint32_t zero = 0u;
                                    std::memcpy(rdram + thisPtr + 0x08u, &zero, sizeof(zero));
                                    std::memcpy(rdram + thisPtr + 0x40u, &zero, sizeof(zero));
                                }
                                static bool s_loggedPubdev = false;
                                static bool s_loggedIntro = false;
                                if (std::strcmp(movieName, "PUBDEV") == 0 && !s_loggedPubdev)
                                {
                                    s_loggedPubdev = true;
                                    std::cout << "[SHSM:SKIP_INTRO] Skipped intro movie: PUBDEV" << std::endl;
                                }
                                else if (std::strcmp(movieName, "INTRO") == 0 && !s_loggedIntro)
                                {
                                    s_loggedIntro = true;
                                    std::cout << "[SHSM:SKIP_INTRO] Skipped intro movie: INTRO" << std::endl;
                                }
                                SET_GPR_S32(ctx, 2, 0);
                                ctx->pc = getRegU32(ctx, 31);
                                return;
                            }
                        }
                    }
                    s_origShsm190310(rdram, ctx, rt);
                });
            }

            // Detect active on-screen pointer cursor (Ranura 2 questionnaire / hand pointer).
            static PS2Runtime::RecompiledFunction s_origShsmCursorDraw = nullptr;
            if (runtime.hasFunction(0x001C74A8u))
            {
                s_origShsmCursorDraw = runtime.lookupFunction(0x001C74A8u);
                runtime.replaceFunction(0x001C74A8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (ctx->pc == 0x001C74A8u && rdram)
                    {
                        const uint32_t cursorObj = getRegU32(ctx, 4) & 0x01FFFFFFu;
                        if (cursorObj >= 0x00100000u && (cursorObj + 0x98u) < PS2_RAM_SIZE)
                        {
                            uint32_t visible = 0u;
                            uint32_t node = 0u;
                            std::memcpy(&visible, rdram + cursorObj + 0x10u, sizeof(visible));
                            std::memcpy(&node, rdram + cursorObj + 0x04u, sizeof(node));
                            node &= 0x01FFFFFFu;
                            if (visible != 0u && node >= 0x00100000u && (node + 0x08u) < PS2_RAM_SIZE)
                            {
                                int32_t cursorType = 99;
                                std::memcpy(&cursorType, rdram + node + 0x04u, sizeof(cursorType));
                                if (cursorType < 12)
                                {
                                    g_shsmCursorActiveSeq = g_shsmFrameSeq;
                                    ps2_vk_host::setShsmPointerCursorActive(true);
                                }
                            }
                        }
                    }
                    s_origShsmCursorDraw(rdram, ctx, rt);
                });
            }

            // Helper lambda to map PC mouse cursor directly onto SH:SM's pointer coordinates.
            auto applyShsmPcPointer = [](uint8_t *rdram, uint32_t cursorObj) {
                if (!rdram || !ps2_vk_host::isShsmPointerCursorActive())
                    return;
                float nx = 0.0f, ny = 0.0f;
                uint64_t moveSeq = 0u;
                if (!ps2_vk_host::getWindowMouseNormalized(nx, ny, moveSeq))
                    return;
                if (moveSeq != g_shsmLastCursorMoveSeq)
                {
                    g_shsmLastCursorMoveSeq = moveSeq;
                    g_shsmCursorMouseLatched = true;
                }
                if (ps2_vk_host::isGamepadAvailable(0))
                {
                    const float glx = ps2_vk_host::getGamepadAxis(0, ps2_vk_host::GP_AXIS_LEFT_X);
                    const float gly = ps2_vk_host::getGamepadAxis(0, ps2_vk_host::GP_AXIS_LEFT_Y);
                    const float grx = ps2_vk_host::getGamepadAxis(0, ps2_vk_host::GP_AXIS_RIGHT_X);
                    const float gry = ps2_vk_host::getGamepadAxis(0, ps2_vk_host::GP_AXIS_RIGHT_Y);
                    if (std::fabs(glx) > 0.25f || std::fabs(gly) > 0.25f || std::fabs(grx) > 0.25f || std::fabs(gry) > 0.25f)
                        g_shsmCursorMouseLatched = false;
                }
                if (!g_shsmCursorMouseLatched)
                    return;

                const float gx = std::clamp(nx * 512.0f, 10.0f, 502.0f);
                const float gy = std::clamp(ny * 448.0f, 8.0f, 440.0f);
                const uint32_t one = 1u;
                const uint32_t zero = 0u;
                std::memcpy(rdram + 0x005962ACu, &gx, sizeof(float));
                std::memcpy(rdram + 0x005962B0u, &gy, sizeof(float));
                std::memcpy(rdram + 0x005962B4u, &one, sizeof(uint32_t));
                std::memcpy(rdram + 0x005962B8u, &zero, sizeof(uint32_t));
                if (cursorObj >= 0x00100000u && (cursorObj + 0x34u) < PS2_RAM_SIZE)
                {
                    std::memcpy(rdram + cursorObj + 0x1Cu, &gx, sizeof(float));
                    std::memcpy(rdram + cursorObj + 0x20u, &gy, sizeof(float));
                    std::memcpy(rdram + cursorObj + 0x28u, &gx, sizeof(float));
                    std::memcpy(rdram + cursorObj + 0x2Cu, &gy, sizeof(float));
                }
            };
            static auto s_applyShsmPcPointer = applyShsmPcPointer;

            static PS2Runtime::RecompiledFunction s_origShsmInputUpdate = nullptr;
            if (runtime.hasFunction(0x00101EE8u))
            {
                s_origShsmInputUpdate = runtime.lookupFunction(0x00101EE8u);
                runtime.replaceFunction(0x00101EE8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    s_origShsmInputUpdate(rdram, ctx, rt);
                    s_applyShsmPcPointer(rdram, 0u);
                });
            }

            static PS2Runtime::RecompiledFunction s_origShsmCursorUpdate = nullptr;
            if (runtime.hasFunction(0x001C71B8u))
            {
                s_origShsmCursorUpdate = runtime.lookupFunction(0x001C71B8u);
                runtime.replaceFunction(0x001C71B8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    const uint32_t cursorObj = getRegU32(ctx, 4) & 0x01FFFFFFu;
                    s_origShsmCursorUpdate(rdram, ctx, rt);
                    s_applyShsmPcPointer(rdram, cursorObj);
                });
            }

            // Track Harry's live flashlight (cTorch) ON/OFF state every frame via cTorch::Update (0x002456D8)
            // so the DualSense Lightbar can turn OFF when flashlight is OFF and ON when flashlight is ON.
            static PS2Runtime::RecompiledFunction s_origShsmTorchUpdate = nullptr;
            if (runtime.hasFunction(0x002456D8u))
            {
                s_origShsmTorchUpdate = runtime.lookupFunction(0x002456D8u);
                runtime.replaceFunction(0x002456D8u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
                {
                    if (s_origShsmTorchUpdate)
                        s_origShsmTorchUpdate(rdram, ctx, rt);

                    if (rdram && ctx)
                    {
                        const uint32_t thisPtr = GPR_U32(ctx, 4) & 0x01FFFFFFu;
                        if (thisPtr >= 0x00100000u && (thisPtr + 0x2D0u) < PS2_RAM_SIZE)
                        {
                            uint32_t rpLight = 0u;
                            std::memcpy(&rpLight, rdram + thisPtr + 0x2C8u, sizeof(rpLight));
                            rpLight &= 0x01FFFFFFu;
                            if (rpLight >= 0x00100000u && (rpLight + 0x10u) < PS2_RAM_SIZE)
                            {
                                const bool isOn = (rdram[rpLight + 2u] & 0x18u) != 0u;
                                ::ps2SetShsmFlashlightOn(isOn);
                            }
                        }
                    }
                });
            }
        }
    }
}

static std::atomic<int32_t> g_shsmGameLang{-1};
static std::atomic<bool> g_shsmFlashlightOn{false};
static std::atomic<bool> g_shsmSkipIntroEnabled{false};
static std::atomic<bool> g_shsmTitleLoopReached{false};

void ps2SetShsmSkipIntroEnabled(bool enabled)
{
    g_shsmSkipIntroEnabled.store(enabled, std::memory_order_relaxed);
}

bool ps2GetShsmSkipIntroEnabled()
{
    return g_shsmSkipIntroEnabled.load(std::memory_order_relaxed);
}

void ps2SetShsmTitleLoopReached(bool reached)
{
    g_shsmTitleLoopReached.store(reached, std::memory_order_relaxed);
}

bool ps2HasShsmReachedTitleLoop()
{
    return g_shsmTitleLoopReached.load(std::memory_order_relaxed);
}

void ps2SetShsmFlashlightOn(bool on)
{
    g_shsmFlashlightOn.store(on, std::memory_order_relaxed);
}

bool ps2IsShsmFlashlightOn()
{
    return g_shsmFlashlightOn.load(std::memory_order_relaxed);
}

void ps2SetShsmGameLanguage(int32_t shsmLangId)
{
    g_shsmGameLang.store(shsmLangId, std::memory_order_relaxed);
}

int32_t ps2GetShsmGameLanguage()
{
    return g_shsmGameLang.load(std::memory_order_relaxed);
}

PS2_REGISTER_GAME_OVERRIDE("Silent Hill: Shattered Memories (SLUS_218.99)",
                           "SLUS_218.99",
                           0x00100008u,
                           0xE1BFD1D8u,
                           shsm::applyShsmOverrides)

namespace ps2_state
{
    static constexpr uint32_t kMc2StateMagic = 0x32434D50u; // "PMC2"
    static constexpr uint32_t kMc2StateVersion = 1u;

    void saveMc2State(std::vector<uint8_t> &out)
    {
        BinWriter w{out};
        std::lock_guard<std::mutex> lock(shsm::g_mc2Mutex);
        w.writePod(kMc2StateMagic);
        w.writePod(kMc2StateVersion);
        w.writePod(shsm::g_mc2Sockets);
        const uint8_t hasAsyncB = shsm::g_mc2HasAsync ? 1u : 0u;
        w.writePod(hasAsyncB);
        w.writePod(shsm::g_mc2AsyncCmd);
        w.writePod(shsm::g_mc2AsyncErr);
    }

    bool loadMc2State(const uint8_t *&cur, const uint8_t *end)
    {
        if (static_cast<size_t>(end - cur) < sizeof(uint32_t) * 2u)
            return true;
        uint32_t magic = 0u;
        std::memcpy(&magic, cur, sizeof(magic));
        if (magic != kMc2StateMagic)
            return true;

        BinReader r{cur, end};
        uint32_t version = 0u;
        shsm::Mc2Socket sockets[4]{};
        uint8_t hasAsyncB = 0u;
        int32_t cmd = 0, err = 0;
        if (!r.readPod(magic) || !r.readPod(version) || version != kMc2StateVersion ||
            !r.readPod(sockets) || !r.readPod(hasAsyncB) || !r.readPod(cmd) || !r.readPod(err))
            return false;

        {
            std::lock_guard<std::mutex> lock(shsm::g_mc2Mutex);
            std::memcpy(shsm::g_mc2Sockets, sockets, sizeof(sockets));
            shsm::g_mc2HasAsync = (hasAsyncB != 0u);
            shsm::g_mc2AsyncCmd = cmd;
            shsm::g_mc2AsyncErr = err;
        }
        cur = r.cur;
        return r.ok;
    }
}
