#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"
#if defined(PS2X_USE_VULKAN)
#include "ps2_vk_host.h"
#include "gs/gs_vk_backend.inl"
#include "ps2_host_backend.h"
#else
#include "ps2_host_backend.h"
#include "gs/gs_gl_backend.inl"
#endif
#include "ps2_state_serialize.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <ctime>
#include <filesystem>
#include <thread>
#include <unordered_map>
#include <sstream>
#if defined(_WIN32)
#include "ps2_dualsense_rumble.h"
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int uPeriod);
extern "C" __declspec(dllimport) unsigned int __stdcall timeEndPeriod(unsigned int uPeriod);
#pragma comment(lib, "winmm.lib")
#endif

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = 1280;
static constexpr int HOST_WINDOW_HEIGHT = 720;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};


namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::filesystem::path &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

#if !defined(PS2X_USE_VULKAN)
static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}
#endif

namespace
{
    struct IopBridgeEntry
    {
        ps2x::iop::IopSubsystem *subsystem = nullptr;
        PS2IopHostAdapter *host = nullptr;
    };
    std::mutex g_iopBridgeMutex;
    std::unordered_map<PS2Runtime *, IopBridgeEntry> g_iopBridges;
}

namespace ps2_syscalls
{
    bool ps2RuntimeSendSifCommandToIop(PS2Runtime *runtime,
                                       uint8_t *rdram,
                                       uint32_t cid,
                                       const void *packet,
                                       uint32_t packetSize)
    {
        if (!runtime || !packet || packetSize < 16u || packetSize > 112u)
            return false;
        IopBridgeEntry entry{};
        {
            std::lock_guard<std::mutex> lock(g_iopBridgeMutex);
            const auto it = g_iopBridges.find(runtime);
            if (it == g_iopBridges.end() || !it->second.subsystem || !it->second.host)
                return false;
            entry = it->second;
        }
        auto scope = entry.host->enterCall(nullptr, rdram ? rdram : runtime->memory().getRDRAM());
        return entry.subsystem->sendSifCommand(cid, packet, packetSize);
    }
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);
    {
        std::lock_guard<std::mutex> lock(g_iopBridgeMutex);
        g_iopBridges[this] = IopBridgeEntry{m_iopSubsystem.get(), m_iopHost.get()};
    }

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        {
            std::lock_guard<std::mutex> lock(g_iopBridgeMutex);
            g_iopBridges.erase(this);
        }
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

#if defined(PS2X_USE_VULKAN)
        if (ps2_vk_host::isWindowReady())
        {
            ps2_vk_host::shutdownWindow();
        }
#else
        if (IsWindowReady())
        {
            CloseWindow();
        }
#endif

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    static thread_local uint64_t s_pendingIopEeCycles = 0u;
    s_pendingIopEeCycles += eeCycles;
    if (s_pendingIopEeCycles >= 4096u)
    {
        m_iopSubsystem->runEeCycles(s_pendingIopEeCycles);
        s_pendingIopEeCycles = 0u;
    }
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

extern void ps2DrainVu1Worker(PS2Memory *mem);
extern void ps2ShutdownVu1Worker(PS2Memory *mem);
extern void ps2SetMtvuProfiling(bool enabled);
extern void ps2ConsumeMtvuProfile(uint64_t &vif1Ns, uint64_t &gif3Ns, uint64_t &eeWaitNs, uint64_t &flips);
extern void ps2ConsumeSubProfile(uint64_t &vu1Ns, uint64_t &gif1Ns, uint64_t &jitBlocks, uint64_t &interpSteps);
namespace ps2_syscalls
{
    void setDefaultOsdLanguage(uint32_t osdLang);
}
extern void ps2SetShsmGameLanguage(int32_t shsmLangId);
extern void ps2SetShsmSkipIntroEnabled(bool enabled);
extern bool ps2HasShsmReachedTitleLoop();
bool ps2IsShsmFlashlightOn();
extern void ps2SetSyntheticPadMask(uint16_t mask);
extern void ps2SetGsFrontendAsyncHandler(std::function<void(const uint8_t *, uint32_t)> fn);
extern void ps2SetVu1WorkerBinder(std::function<void(PS2Memory &workerMem)> fn);

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    constexpr uint32_t kVu1MaxCycles = 2000000u;
    ps2SetGsFrontendAsyncHandler([this](const uint8_t *data, uint32_t size)
                                 { m_gs.processGIFPacket(data, size); });
    ps2SetVu1WorkerBinder([this](PS2Memory &workerMem)
                          {
                              static thread_local std::unique_ptr<VU1Interpreter> t_workerVu1;
                              if (!t_workerVu1)
                                  t_workerVu1 = std::make_unique<VU1Interpreter>(VU1Interpreter::Unit::VU1);
                              VU1Interpreter *vu = t_workerVu1.get();
                              PS2Memory *wm = &workerMem;
                              workerMem.setVu1MscalCallback([this, vu, wm](uint32_t startPC, uint32_t top, uint32_t itop)
                                                            {
                                                                vu->state().dBitEnabled = false;
                                                                vu->state().tBitEnabled = false;
                                                                vu->execute(wm->getVU1Code(), PS2_VU1_CODE_SIZE,
                                                                            wm->getVU1Data(), PS2_VU1_DATA_SIZE,
                                                                            m_gs, wm, startPC, top, itop, 2000000u);
                                                            });
                              workerMem.setVu1MscntCallback([this, vu, wm](uint32_t top, uint32_t itop)
                                                            {
                                                                vu->state().dBitEnabled = false;
                                                                vu->state().tBitEnabled = false;
                                                                vu->resume(wm->getVU1Code(), PS2_VU1_CODE_SIZE,
                                                                           wm->getVU1Data(), PS2_VU1_DATA_SIZE,
                                                                           m_gs, wm, top, itop, 2000000u);
                                                            });
                          });
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     m_vu1.state().dBitEnabled = false;
                                     m_vu1.state().tBitEnabled = false;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, kVu1MaxCycles); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     m_vu1.state().dBitEnabled = false;
                                     m_vu1.state().tBitEnabled = false;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, kVu1MaxCycles); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
        SetTargetFPS(60);
#elif defined(PS2X_USE_VULKAN)
        const std::string vkTitle = std::string(title) + " [Vulkan]";
        if (!ps2_vk_host::initWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, vkTitle.c_str()))
        {
            std::cerr << "Failed to initialize Vulkan GLFW window" << std::endl;
            return false;
        }
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        if (IsAudioDeviceReady())
        {
            static constexpr int16_t kZeroFrame[2] = {0, 0};
            m_audioBackend.pushPcmStereo(kZeroFrame, 1u, 48000u);
        }
#else
        SetConfigFlags(FLAG_WINDOW_RESIZABLE);
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        if (IsAudioDeviceReady())
        {
            static constexpr int16_t kZeroFrame[2] = {0, 0};
            m_audioBackend.pushPcmStereo(kZeroFrame, 1u, 48000u);
        }
        SetTargetFPS(60);
#endif
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::filesystem::path resolvedElfPath;
    {
        std::error_code ec;
        std::u8string u8(reinterpret_cast<const char8_t *>(elfPath.data()), elfPath.size());
        std::filesystem::path pUtf8(u8);
        resolvedElfPath = std::filesystem::exists(pUtf8, ec) ? pUtf8 : std::filesystem::path(elfPath);
    }

    std::ifstream file(resolvedElfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = std::min(std::max(hardLimit, suggestedHeapBase), PS2_RAM_SIZE);
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    {
        const std::u8string u8Name = resolvedElfPath.filename().u8string();
        module.name = u8Name.empty()
                          ? elfPath.substr(elfPath.find_last_of("/\\") + 1)
                          : std::string(reinterpret_cast<const char *>(u8Name.data()), u8Name.size());
    }
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(resolvedElfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      module.name,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    std::filesystem::path rawElfPath;
    {
        std::error_code ec;
        std::u8string u8(reinterpret_cast<const char8_t *>(elfPath.data()), elfPath.size());
        std::filesystem::path pUtf8(u8);
        rawElfPath = std::filesystem::exists(pUtf8, ec) ? pUtf8 : std::filesystem::path(elfPath);
    }
    paths.elfPath = normalizeAbsolutePath(rawElfPath);
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        std::error_code ec;
        const std::filesystem::path elfMc0 = paths.elfDirectory / "mc0";
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        const std::filesystem::path cwdMc0 = ec ? std::filesystem::path{} : (cwd / "mc0");
        if (std::filesystem::exists(elfMc0, ec))
        {
            paths.mcRoot = elfMc0;
        }
        else if (!cwdMc0.empty() && std::filesystem::exists(cwdMc0, ec))
        {
            paths.mcRoot = cwdMc0;
        }
        else
        {
            paths.mcRoot = elfMc0;
        }
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

namespace
{
    // Bit-exact R5900 fallback interpreter for code-region functions that were not
    // statically discovered (e.g. RenderWare plugin callbacks / C++ vtable leaf methods
    // only ever invoked via JALR / JR, such as 0x2ae6a0). Zero overhead on recompiled code.
    static uint64_t s_eeProfInterp = 0u;
    static uint64_t s_eeProfVu0 = 0u;

    void interpretMissingR5900Function(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++s_eeProfInterp;
        if (!rdram || !ctx || !runtime)
            return;

        PS2Memory &mem = runtime->memory();
        auto getU64 = [&](uint32_t reg) -> uint64_t {
            if (reg == 0u) return 0ull;
            uint64_t v = 0ull;
            std::memcpy(&v, &ctx->r[reg], sizeof(v));
            return v;
        };
        auto getS64 = [&](uint32_t reg) -> int64_t { return static_cast<int64_t>(getU64(reg)); };
        auto getU32 = [&](uint32_t reg) -> uint32_t { return static_cast<uint32_t>(getU64(reg)); };
        auto getS32 = [&](uint32_t reg) -> int32_t { return static_cast<int32_t>(getU32(reg)); };
        auto setU64 = [&](uint32_t reg, uint64_t val) {
            if (reg == 0u) return;
            const int64_t s = static_cast<int64_t>(val);
            ctx->r[reg] = _mm_set_epi64x(0, s);
        };
        auto setS32 = [&](uint32_t reg, int32_t val) {
            if (reg == 0u) return;
            ctx->r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(val));
        };
        auto setU128 = [&](uint32_t reg, __m128i val) {
            if (reg == 0u) return;
            ctx->r[reg] = val;
        };
        auto fastRamPtr = [&](uint32_t addr, uint32_t size) -> uint8_t * {
            const uint32_t phys = addr & 0x1FFFFFFFu;
            if ((addr < 0x20000000u || (addr >= 0x80000000u && addr < 0xC0000000u)) &&
                phys + size <= PS2_RAM_SIZE)
                return rdram + phys;
            return nullptr;
        };
        auto read8 = [&](uint32_t addr) -> uint8_t {
            if (uint8_t *p = fastRamPtr(addr, 1u)) return *p;
            return mem.read8(addr);
        };
        auto read16 = [&](uint32_t addr) -> uint16_t {
            if (uint8_t *p = fastRamPtr(addr, 2u)) { uint16_t v; std::memcpy(&v, p, 2u); return v; }
            return mem.read16(addr);
        };
        auto read32 = [&](uint32_t addr) -> uint32_t {
            if (uint8_t *p = fastRamPtr(addr, 4u)) { uint32_t v; std::memcpy(&v, p, 4u); return v; }
            return mem.read32(addr);
        };
        auto read64 = [&](uint32_t addr) -> uint64_t {
            if (uint8_t *p = fastRamPtr(addr, 8u)) { uint64_t v; std::memcpy(&v, p, 8u); return v; }
            return mem.read64(addr);
        };
        auto write8 = [&](uint32_t addr, uint8_t v) {
            if (uint8_t *p = fastRamPtr(addr, 1u)) { *p = v; return; }
            mem.write8(addr, v);
        };
        auto write16 = [&](uint32_t addr, uint16_t v) {
            if (uint8_t *p = fastRamPtr(addr, 2u)) { std::memcpy(p, &v, 2u); return; }
            mem.write16(addr, v);
        };
        auto write32 = [&](uint32_t addr, uint32_t v) {
            if (uint8_t *p = fastRamPtr(addr, 4u)) { std::memcpy(p, &v, 4u); return; }
            mem.write32(addr, v);
        };
        auto write64 = [&](uint32_t addr, uint64_t v) {
            if (uint8_t *p = fastRamPtr(addr, 8u)) { std::memcpy(p, &v, 8u); return; }
            mem.write64(addr, v);
        };

        auto execNonBranch = [&](uint32_t w) -> bool {
            if (w == 0u) return true;
            const uint32_t op = w >> 26u;
            const uint32_t rs = (w >> 21u) & 31u;
            const uint32_t rt = (w >> 16u) & 31u;
            const uint32_t rd = (w >> 11u) & 31u;
            const uint32_t sa = (w >> 6u) & 31u;
            const uint32_t fn = w & 63u;
            const uint32_t imm = w & 0xFFFFu;
            const int32_t simm = static_cast<int16_t>(imm);

            switch (op)
            {
            case 0x00u: // SPECIAL
                switch (fn)
                {
                case 0x00u: setS32(rd, static_cast<int32_t>(getU32(rt) << sa)); return true;
                case 0x02u: setS32(rd, static_cast<int32_t>(getU32(rt) >> sa)); return true;
                case 0x03u: setS32(rd, getS32(rt) >> sa); return true;
                case 0x04u: setS32(rd, static_cast<int32_t>(getU32(rt) << (getU32(rs) & 31u))); return true;
                case 0x06u: setS32(rd, static_cast<int32_t>(getU32(rt) >> (getU32(rs) & 31u))); return true;
                case 0x07u: setS32(rd, getS32(rt) >> (getU32(rs) & 31u)); return true;
                case 0x0Au: if (getU64(rt) == 0ull) setU64(rd, getU64(rs)); return true;
                case 0x0Bu: if (getU64(rt) != 0ull) setU64(rd, getU64(rs)); return true;
                case 0x0Fu: return true; // SYNC
                case 0x10u: setU64(rd, ctx->hi); return true;
                case 0x11u: ctx->hi = getU64(rs); return true;
                case 0x12u: setU64(rd, ctx->lo); return true;
                case 0x13u: ctx->lo = getU64(rs); return true;
                case 0x18u: {
                    const int64_t p = static_cast<int64_t>(getS32(rs)) * static_cast<int64_t>(getS32(rt));
                    ctx->lo = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(p)));
                    ctx->hi = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(p >> 32)));
                    if (rd != 0u) setS32(rd, static_cast<int32_t>(p));
                    return true;
                }
                case 0x19u: {
                    const uint64_t p = static_cast<uint64_t>(getU32(rs)) * static_cast<uint64_t>(getU32(rt));
                    ctx->lo = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(p)));
                    ctx->hi = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(p >> 32)));
                    if (rd != 0u) setS32(rd, static_cast<int32_t>(p));
                    return true;
                }
                case 0x1Au: {
                    const int32_t a = getS32(rs), b = getS32(rt);
                    if (b != 0 && !(a == INT32_MIN && b == -1)) {
                        ctx->lo = static_cast<uint64_t>(static_cast<int64_t>(a / b));
                        ctx->hi = static_cast<uint64_t>(static_cast<int64_t>(a % b));
                    }
                    return true;
                }
                case 0x1Bu: {
                    const uint32_t a = getU32(rs), b = getU32(rt);
                    if (b != 0u) {
                        ctx->lo = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a / b)));
                        ctx->hi = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(a % b)));
                    }
                    return true;
                }
                case 0x20u: case 0x21u: setS32(rd, static_cast<int32_t>(getU32(rs) + getU32(rt))); return true;
                case 0x22u: case 0x23u: setS32(rd, static_cast<int32_t>(getU32(rs) - getU32(rt))); return true;
                case 0x24u: setU64(rd, getU64(rs) & getU64(rt)); return true;
                case 0x25u: setU64(rd, getU64(rs) | getU64(rt)); return true;
                case 0x26u: setU64(rd, getU64(rs) ^ getU64(rt)); return true;
                case 0x27u: setU64(rd, ~(getU64(rs) | getU64(rt))); return true;
                case 0x2Au: setS32(rd, (getS64(rs) < getS64(rt)) ? 1 : 0); return true;
                case 0x2Bu: setS32(rd, (getU64(rs) < getU64(rt)) ? 1 : 0); return true;
                case 0x2Cu: case 0x2Du: setU64(rd, getU64(rs) + getU64(rt)); return true;
                case 0x2Eu: case 0x2Fu: setU64(rd, getU64(rs) - getU64(rt)); return true;
                case 0x38u: setU64(rd, getU64(rt) << sa); return true;
                case 0x3Au: setU64(rd, getU64(rt) >> sa); return true;
                case 0x3Bu: setU64(rd, static_cast<uint64_t>(getS64(rt) >> sa)); return true;
                case 0x3Cu: setU64(rd, getU64(rt) << (sa + 32u)); return true;
                case 0x3Eu: setU64(rd, getU64(rt) >> (sa + 32u)); return true;
                case 0x3Fu: setU64(rd, static_cast<uint64_t>(getS64(rt) >> (sa + 32u))); return true;
                default: return false;
                }
            case 0x08u: case 0x09u: setS32(rt, static_cast<int32_t>(getU32(rs) + static_cast<uint32_t>(simm))); return true;
            case 0x0Au: setS32(rt, (getS64(rs) < static_cast<int64_t>(simm)) ? 1 : 0); return true;
            case 0x0Bu: setS32(rt, (getU64(rs) < static_cast<uint64_t>(static_cast<int64_t>(simm))) ? 1 : 0); return true;
            case 0x0Cu: setU64(rt, getU64(rs) & static_cast<uint64_t>(imm)); return true;
            case 0x0Du: setU64(rt, getU64(rs) | static_cast<uint64_t>(imm)); return true;
            case 0x0Eu: setU64(rt, getU64(rs) ^ static_cast<uint64_t>(imm)); return true;
            case 0x0Fu: setS32(rt, static_cast<int32_t>(imm << 16u)); return true;
            case 0x18u: case 0x19u: setU64(rt, getU64(rs) + static_cast<uint64_t>(static_cast<int64_t>(simm))); return true;
            case 0x11u: { // COP1
                const uint32_t fs = rd, ft = rt, fd = sa;
                if (rs == 0x00u) { int32_t bits; std::memcpy(&bits, &ctx->f[fs], 4u); setS32(rt, bits); return true; }
                if (rs == 0x04u) { const uint32_t bits = getU32(rt); std::memcpy(&ctx->f[fs], &bits, 4u); return true; }
                if (rs == 0x10u) { // S-format
                    switch (fn)
                    {
                    case 0x00u: ctx->f[fd] = ctx->f[fs] + ctx->f[ft]; return true;
                    case 0x01u: ctx->f[fd] = ctx->f[fs] - ctx->f[ft]; return true;
                    case 0x02u: ctx->f[fd] = ctx->f[fs] * ctx->f[ft]; return true;
                    case 0x03u: ctx->f[fd] = ctx->f[fs] / ctx->f[ft]; return true;
                    case 0x04u: ctx->f[fd] = std::sqrt(std::fabs(ctx->f[ft])); return true;
                    case 0x05u: ctx->f[fd] = std::fabs(ctx->f[fs]); return true;
                    case 0x06u: ctx->f[fd] = ctx->f[fs]; return true;
                    case 0x07u: ctx->f[fd] = -ctx->f[fs]; return true;
                    case 0x24u: { int32_t iv = static_cast<int32_t>(ctx->f[fs]); std::memcpy(&ctx->f[fd], &iv, 4u); return true; }
                    case 0x32u: case 0x3Au:
                        if (ctx->f[fs] == ctx->f[ft]) ctx->fcr31 |= 0x00800000u; else ctx->fcr31 &= ~0x00800000u; return true;
                    case 0x34u: case 0x3Cu:
                        if (ctx->f[fs] < ctx->f[ft]) ctx->fcr31 |= 0x00800000u; else ctx->fcr31 &= ~0x00800000u; return true;
                    case 0x36u: case 0x3Eu:
                        if (ctx->f[fs] <= ctx->f[ft]) ctx->fcr31 |= 0x00800000u; else ctx->fcr31 &= ~0x00800000u; return true;
                    default: return false;
                    }
                }
                if (rs == 0x14u && fn == 0x20u) { // CVT.S.W
                    int32_t iv = 0; std::memcpy(&iv, &ctx->f[fs], 4u);
                    ctx->f[fd] = static_cast<float>(iv);
                    return true;
                }
                return false;
            }
            case 0x1Au: { // LDL
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (7u - (addr & 7u)) * 8u;
                const uint64_t aligned = read64(addr & ~7u);
                const uint64_t mask = (shift == 0u) ? 0ull : ((1ull << shift) - 1ull);
                setU64(rt, (getU64(rt) & mask) | (aligned << shift));
                return true;
            }
            case 0x1Bu: { // LDR
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (addr & 7u) * 8u;
                const uint64_t aligned = read64(addr & ~7u);
                const uint64_t mask = (shift == 0u) ? 0ull : (~0ull << (64u - shift));
                setU64(rt, (getU64(rt) & mask) | (aligned >> shift));
                return true;
            }
            case 0x1Eu: { // LQ
                const uint32_t addr = (getU32(rs) + static_cast<uint32_t>(simm)) & ~15u;
                if (uint8_t *p = fastRamPtr(addr, 16u)) {
                    setU128(rt, _mm_loadu_si128(reinterpret_cast<const __m128i *>(p)));
                } else {
                    const uint64_t lo = mem.read64(addr), hi = mem.read64(addr + 8u);
                    setU128(rt, _mm_set_epi64x(static_cast<int64_t>(hi), static_cast<int64_t>(lo)));
                }
                return true;
            }
            case 0x1Fu: { // SQ
                const uint32_t addr = (getU32(rs) + static_cast<uint32_t>(simm)) & ~15u;
                if (uint8_t *p = fastRamPtr(addr, 16u)) {
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(p), ctx->r[rt]);
                } else {
                    uint64_t tmp[2]; std::memcpy(tmp, &ctx->r[rt], 16u);
                    mem.write64(addr, tmp[0]); mem.write64(addr + 8u, tmp[1]);
                }
                return true;
            }
            case 0x20u: setS32(rt, static_cast<int8_t>(read8(getU32(rs) + static_cast<uint32_t>(simm)))); return true;
            case 0x21u: setS32(rt, static_cast<int16_t>(read16(getU32(rs) + static_cast<uint32_t>(simm)))); return true;
            case 0x22u: { // LWL
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (3u - (addr & 3u)) * 8u;
                const uint32_t aligned = read32(addr & ~3u);
                const uint32_t mask = (shift == 0u) ? 0u : ((1u << shift) - 1u);
                setS32(rt, static_cast<int32_t>((getU32(rt) & mask) | (aligned << shift)));
                return true;
            }
            case 0x23u: setS32(rt, static_cast<int32_t>(read32(getU32(rs) + static_cast<uint32_t>(simm)))); return true;
            case 0x24u: setU64(rt, read8(getU32(rs) + static_cast<uint32_t>(simm))); return true;
            case 0x25u: setU64(rt, read16(getU32(rs) + static_cast<uint32_t>(simm))); return true;
            case 0x26u: { // LWR
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (addr & 3u) * 8u;
                const uint32_t aligned = read32(addr & ~3u);
                const uint32_t mask = (shift == 0u) ? 0u : (~0u << (32u - shift));
                setS32(rt, static_cast<int32_t>((getU32(rt) & mask) | (aligned >> shift)));
                return true;
            }
            case 0x27u: setU64(rt, read32(getU32(rs) + static_cast<uint32_t>(simm))); return true;
            case 0x28u: write8(getU32(rs) + static_cast<uint32_t>(simm), static_cast<uint8_t>(getU32(rt))); return true;
            case 0x29u: write16(getU32(rs) + static_cast<uint32_t>(simm), static_cast<uint16_t>(getU32(rt))); return true;
            case 0x2Au: { // SWL
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (3u - (addr & 3u)) * 8u;
                const uint32_t aligned = read32(addr & ~3u);
                const uint32_t mask = (shift == 0u) ? 0u : (~0u << (32u - shift));
                write32(addr & ~3u, (aligned & mask) | (getU32(rt) >> shift));
                return true;
            }
            case 0x2Bu: write32(getU32(rs) + static_cast<uint32_t>(simm), getU32(rt)); return true;
            case 0x2Cu: { // SDL
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (7u - (addr & 7u)) * 8u;
                const uint64_t aligned = read64(addr & ~7u);
                const uint64_t mask = (shift == 0u) ? 0ull : (~0ull << (64u - shift));
                write64(addr & ~7u, (aligned & mask) | (getU64(rt) >> shift));
                return true;
            }
            case 0x2Du: { // SDR
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (addr & 7u) * 8u;
                const uint64_t aligned = read64(addr & ~7u);
                const uint64_t mask = (shift == 0u) ? 0ull : ((1ull << shift) - 1ull);
                write64(addr & ~7u, (aligned & mask) | (getU64(rt) << shift));
                return true;
            }
            case 0x2Eu: { // SWR
                const uint32_t addr = getU32(rs) + static_cast<uint32_t>(simm);
                const uint32_t shift = (addr & 3u) * 8u;
                const uint32_t aligned = read32(addr & ~3u);
                const uint32_t mask = (shift == 0u) ? 0u : ((1u << shift) - 1u);
                write32(addr & ~3u, (aligned & mask) | (getU32(rt) << shift));
                return true;
            }
            case 0x31u: { const uint32_t bits = read32(getU32(rs) + static_cast<uint32_t>(simm)); std::memcpy(&ctx->f[rt], &bits, 4u); return true; }
            case 0x37u: setU64(rt, read64(getU32(rs) + static_cast<uint32_t>(simm))); return true;
            case 0x39u: { uint32_t bits; std::memcpy(&bits, &ctx->f[rt], 4u); write32(getU32(rs) + static_cast<uint32_t>(simm), bits); return true; }
            case 0x3Fu: write64(getU32(rs) + static_cast<uint32_t>(simm), getU64(rt)); return true;
            default: return false;
            }
        };

        uint32_t pc = ctx->pc;
        const uint32_t returnRa = getU32(31u);
        static uint64_t s_fbCalls = 0u;
        static uint64_t s_fbSteps = 0u;
        ++s_fbCalls;
        if ((s_fbCalls % 10000u) == 0u)
        {
            std::printf("[R5900_FALLBACK_PROF] calls=%llu steps=%llu lastPc=0x%08x\n",
                        static_cast<unsigned long long>(s_fbCalls), static_cast<unsigned long long>(s_fbSteps), pc);
        }
        {
            static std::unordered_set<uint32_t> s_seenFallbackPcs;
            if (s_seenFallbackPcs.insert(pc).second)
            {
                std::printf("[R5900_FALLBACK] first call pc=0x%08x ra=0x%08x\n", pc, returnRa);
                std::fflush(stdout);
            }
        }
        for (uint32_t steps = 0u; steps < 65536u; ++steps)
        {
            ++s_fbSteps;
            const uint32_t w = read32(pc);
            const uint32_t op = w >> 26u;
            const uint32_t rs = (w >> 21u) & 31u;
            const uint32_t rt = (w >> 16u) & 31u;
            const uint32_t rd = (w >> 11u) & 31u;
            const uint32_t fn = w & 63u;
            const int32_t simm = static_cast<int16_t>(w & 0xFFFFu);

            if (op == 0x00u && (fn == 0x08u || fn == 0x09u)) // JR / JALR
            {
                const uint32_t target = getU32(rs);
                if (fn == 0x09u && rd != 0u) setS32(rd, static_cast<int32_t>(pc + 8u));
                execNonBranch(read32(pc + 4u));
                if (fn == 0x08u)
                {
                    if (rs == 31u && target == returnRa)
                    {
                        ctx->pc = returnRa;
                        return;
                    }
                    if (runtime->hasFunction(target))
                    {
                        ctx->pc = target;
                        runtime->lookupFunction(target)(rdram, ctx, runtime);
                        return;
                    }
                    pc = target;
                    continue;
                }
                else
                {
                    if (!runtime->dispatchGuestBranch(rdram, ctx, target, pc, pc + 8u,
                                                      PS2Runtime::GuestBranchKind::IndirectCall, "r5900-fallback"))
                        return;
                    pc += 8u;
                    continue;
                }
            }
            if (op == 0x02u || op == 0x03u) // J / JAL
            {
                const uint32_t target = ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2u);
                if (op == 0x03u) setS32(31u, static_cast<int32_t>(pc + 8u));
                execNonBranch(read32(pc + 4u));
                if (op == 0x02u)
                {
                    if (runtime->hasFunction(target))
                    {
                        ctx->pc = target;
                        runtime->lookupFunction(target)(rdram, ctx, runtime);
                        return;
                    }
                    pc = target;
                    continue;
                }
                else
                {
                    if (!runtime->dispatchGuestBranch(rdram, ctx, target, pc, pc + 8u,
                                                      PS2Runtime::GuestBranchKind::DirectCall, "r5900-fallback"))
                        return;
                    pc += 8u;
                    continue;
                }
            }
            if (op == 0x01u || (op >= 0x04u && op <= 0x07u) || (op >= 0x14u && op <= 0x17u) ||
                (op == 0x11u && rs == 0x08u))
            {
                bool cond = false;
                bool likely = false;
                if (op == 0x01u)
                {
                    likely = (rt == 0x02u || rt == 0x03u);
                    cond = (rt == 0x00u || rt == 0x02u) ? (getS64(rs) < 0) : (getS64(rs) >= 0);
                }
                else if (op == 0x04u || op == 0x14u) { likely = (op == 0x14u); cond = (getU64(rs) == getU64(rt)); }
                else if (op == 0x05u || op == 0x15u) { likely = (op == 0x15u); cond = (getU64(rs) != getU64(rt)); }
                else if (op == 0x06u || op == 0x16u) { likely = (op == 0x16u); cond = (getS64(rs) <= 0); }
                else if (op == 0x07u || op == 0x17u) { likely = (op == 0x17u); cond = (getS64(rs) > 0); }
                else // BC1F / BC1T / BC1FL / BC1TL
                {
                    const bool cc = (ctx->fcr31 & 0x00800000u) != 0u;
                    likely = (rt == 0x02u || rt == 0x03u);
                    cond = ((rt & 1u) != 0u) ? cc : !cc;
                }
                const uint32_t target = pc + 4u + static_cast<uint32_t>(simm << 2);
                if (cond || !likely)
                    execNonBranch(read32(pc + 4u));
                pc = cond ? target : (pc + 8u);
                continue;
            }
            if (!execNonBranch(w))
            {
                std::fprintf(stderr, "[r5900-fallback] unsupported opcode 0x%08x at pc=0x%08x\n", w, pc);
                ctx->pc = returnRa;
                return;
            }
            pc += 4u;
        }
        ctx->pc = returnRa;
    }
}

static std::atomic<uint32_t> g_missingLookupLogCount{0u};

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    if ((address & 3u) == 0u && m_memory.isCodeAddress(address))
    {
        return &interpretMissingR5900Function;
    }

    const uint32_t logIdx = g_missingLookupLogCount.fetch_add(1u, std::memory_order_relaxed);
    if (logIdx < 16u)
    {
        std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
                  << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
                  << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
                  << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
                  << " trace=" << formatDispatchHistory()
                  << std::dec << std::endl;
    }
    else if (logIdx == 16u)
    {
        std::cerr << "Error: Suppressing further missing-PC dispatch logs to prevent runaway log growth."
                  << std::endl;
    }

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
        if (g_missingLookupLogCount.load(std::memory_order_relaxed) > 16u)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
    g_missingLookupLogCount.store(0u, std::memory_order_relaxed);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    m_fastPendingCycles += 4u;
    if (m_fastPendingCycles >= 32768u)
    {
        if (eeCheckpointDueSlow())
        {
            return false;
        }
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc) && !((targetPc & 3u) == 0u && m_memory.isCodeAddress(targetPc)))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        m_guestBranchYielded = true;
        ctx->pc = targetPc;
        return false;
    }

    uint32_t targetSlot = 0u;
    RecompiledFunction targetFn = nullptr;
    if (generatedFunctionTableSlot(targetPc, targetSlot))
    {
        targetFn = g_ps2RecompiledFunctionTable[targetSlot];
    }
    if (targetFn == nullptr && (targetPc & 3u) == 0u && m_memory.isCodeAddress(targetPc))
    {
        targetFn = &interpretMissingR5900Function;
    }
    if (targetFn == nullptr)
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            m_guestBranchYielded = true;
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        m_guestBranchYielded = true;
        return false;
    }

    const uint32_t entryPc = ctx->pc;
    const bool prevYielded = m_guestBranchYielded;
    m_guestBranchYielded = false;
    targetFn(rdram, ctx, this);
    const bool childYielded = m_guestBranchYielded;
    m_guestBranchYielded = prevYielded || childYielded;

    if (ctx->pc == 0u || childYielded)
    {
        m_guestBranchYielded = true;
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    const bool returnedToFallthrough = (ctx->pc == fallthroughPc);
    if (!returnedToFallthrough)
    {
        m_guestBranchYielded = true;
    }
    return returnedToFallthrough;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    ++s_eeProfVu0;
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 65536);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

static inline bool ps2IsFastRdramAlias(uint32_t vaddr) noexcept
{
    const uint32_t hi = vaddr >> 25u;
    // 0x00000000 (0), 0x20000000 (16), 0x30000000 (24), 0x80000000 (64), 0xA0000000 (80)
    return hi == 0u || hi == 16u || hi == 24u || hi == 64u || hi == 80u;
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if ((vaddr & 1u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            uint16_t val;
            std::memcpy(&val, m_memory.getScratchpad() + (vaddr & 0x3FFFu), 2u);
            return val;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            uint16_t val;
            std::memcpy(&val, rdram + (vaddr & PS2_RAM_MASK), 2u);
            return val;
        }
    }
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if ((vaddr & 3u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            uint32_t val;
            std::memcpy(&val, m_memory.getScratchpad() + (vaddr & 0x3FFFu), 4u);
            return val;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            uint32_t val;
            std::memcpy(&val, rdram + (vaddr & PS2_RAM_MASK), 4u);
            return val;
        }
    }
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if ((vaddr & 7u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            uint64_t val;
            std::memcpy(&val, m_memory.getScratchpad() + (vaddr & 0x3FFFu), 8u);
            return val;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            uint64_t val;
            std::memcpy(&val, rdram + (vaddr & PS2_RAM_MASK), 8u);
            return val;
        }
    }
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if ((vaddr & 15u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            return _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_memory.getScratchpad() + (vaddr & 0x3FFFu)));
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            return _mm_loadu_si128(reinterpret_cast<const __m128i *>(rdram + (vaddr & PS2_RAM_MASK)));
        }
    }
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    if ((vaddr & 0xFFFFC000u) == 0x70000000u)
    {
        m_memory.getScratchpad()[vaddr & 0x3FFFu] = value;
        return;
    }
    if (ps2IsFastRdramAlias(vaddr))
    {
        rdram[vaddr & PS2_RAM_MASK] = value;
        return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    if ((vaddr & 1u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            std::memcpy(m_memory.getScratchpad() + (vaddr & 0x3FFFu), &value, 2u);
            return;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            std::memcpy(rdram + (vaddr & PS2_RAM_MASK), &value, 2u);
            return;
        }
    }
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    if ((vaddr & 3u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            std::memcpy(m_memory.getScratchpad() + (vaddr & 0x3FFFu), &value, 4u);
            return;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            const uint32_t off = vaddr & PS2_RAM_MASK;
            std::memcpy(rdram + off, &value, 4u);
            return;
        }
    }
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        const uint32_t phys = vaddr & 0x1FFFFFFFu;
        if (phys >= 0x10008000u && phys < 0x1000F000u)
            drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    if ((vaddr & 7u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            std::memcpy(m_memory.getScratchpad() + (vaddr & 0x3FFFu), &value, 8u);
            return;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            std::memcpy(rdram + (vaddr & PS2_RAM_MASK), &value, 8u);
            return;
        }
    }
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    if ((vaddr & 15u) == 0u)
    {
        if ((vaddr & 0xFFFFC000u) == 0x70000000u)
        {
            _mm_storeu_si128(reinterpret_cast<__m128i *>(m_memory.getScratchpad() + (vaddr & 0x3FFFu)), value);
            return;
        }
        if (ps2IsFastRdramAlias(vaddr))
        {
            _mm_storeu_si128(reinterpret_cast<__m128i *>(rdram + (vaddr & PS2_RAM_MASK)), value);
            return;
        }
    }
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDueSlow() noexcept
{
    const uint32_t batch = m_fastPendingCycles;
    m_fastPendingCycles = 0u;
    const bool due = m_eeScheduler ? m_eeScheduler->checkpointDue(batch) : false;
    if (due)
    {
        m_guestBranchYielded = true;
    }
    return due;
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

#if defined(PS2X_USE_VULKAN)
static std::atomic<ps2_vk::GSVkBackend *> g_activeVkBackend{nullptr};
#elif defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
static std::atomic<ps2_gl::GSGlBackend *> g_activeGlBackend{nullptr};
#endif

namespace
{
    constexpr uint32_t kSaveStateMagic = 0x53545350u; // "PSTS"
    constexpr uint32_t kSaveStateVersion = 1u;

    void serializeMemoryState(PS2Memory &mem, std::vector<uint8_t> &out)
    {
        ps2_state::BinWriter w{out};
        w.writeBytes(mem.m_rdram, PS2_RAM_SIZE);
        w.writeBytes(mem.m_scratchpad, PS2_SCRATCHPAD_SIZE);
        w.writeBytes(mem.iop_ram, 2u * 1024u * 1024u);
        w.writeBytes(mem.m_vu0Code, PS2_VU0_CODE_SIZE);
        w.writeBytes(mem.m_vu0Data, PS2_VU0_DATA_SIZE);
        w.writeBytes(mem.m_vu1Code, PS2_VU1_CODE_SIZE);
        w.writeBytes(mem.m_vu1Data, PS2_VU1_DATA_SIZE);

        const GSRegisters &g = mem.gs_regs;
        w.writePod(g.pmode);
        w.writePod(g.smode1);
        w.writePod(g.smode2);
        w.writePod(g.srfsh);
        w.writePod(g.synch1);
        w.writePod(g.synch2);
        w.writePod(g.syncv);
        w.writePod(g.dispfb1);
        w.writePod(g.display1);
        w.writePod(g.dispfb2);
        w.writePod(g.display2);
        w.writePod(g.extbuf);
        w.writePod(g.extdata);
        w.writePod(g.extwrite);
        w.writePod(g.bgcolor);
        const uint64_t csrVal = g.csr.load(std::memory_order_acquire);
        const uint64_t vsVal = g.vsyncTick.load(std::memory_order_acquire);
        w.writePod(csrVal);
        w.writePod(vsVal);
        w.writePod(g.imr);
        w.writePod(g.busdir);
        w.writePod(g.siglblid);

        w.writePod(mem.vif0_regs);
        w.writePod(mem.vif1_regs);
        w.writeBytes(mem.dma_regs, sizeof(mem.dma_regs));
        w.writePod(mem.m_eeTimers);

        const uint32_t ioN = static_cast<uint32_t>(mem.m_ioRegisters.size());
        w.writePod(ioN);
        for (const auto &[k, v] : mem.m_ioRegisters)
        {
            w.writePod(k);
            w.writePod(v);
        }

        const uint32_t tlbN = static_cast<uint32_t>(mem.m_tlbEntries.size());
        w.writePod(tlbN);
        for (const auto &e : mem.m_tlbEntries)
            w.writePod(e);

        const uint8_t flags = (mem.m_path3Masked ? 1u : 0u) |
                              (mem.m_vif1PendingPath2DirectHl ? 2u : 0u) |
                              (mem.m_seenGifCopy ? 4u : 0u);
        w.writePod(flags);
        w.writePod(mem.m_vif1PendingPath2ImageQwc);

        const uint32_t p3N = static_cast<uint32_t>(mem.m_path3MaskedFifo.size());
        w.writePod(p3N);
        for (const auto &v : mem.m_path3MaskedFifo)
        {
            const uint32_t sz = static_cast<uint32_t>(v.size());
            w.writePod(sz);
            w.writeBytes(v.data(), sz);
        }

        auto writePending = [&](const std::vector<PS2Memory::PendingTransfer> &vec)
        {
            const uint32_t n = static_cast<uint32_t>(vec.size());
            w.writePod(n);
            for (const auto &t : vec)
            {
                const uint8_t spr = t.fromScratchpad ? 1u : 0u;
                w.writePod(spr);
                w.writePod(t.srcAddr);
                w.writePod(t.qwc);
                const uint32_t sz = static_cast<uint32_t>(t.chainData.size());
                w.writePod(sz);
                w.writeBytes(t.chainData.data(), sz);
            }
        };
        writePending(mem.m_pendingGifTransfers);
        writePending(mem.m_pendingVif0Transfers);
        writePending(mem.m_pendingVif1Transfers);

        std::lock_guard<std::mutex> lock(mem.m_completedDmacMutex);
        const uint32_t dmacN = static_cast<uint32_t>(mem.m_completedDmacCauses.size());
        w.writePod(dmacN);
        for (uint32_t c : mem.m_completedDmacCauses)
            w.writePod(c);
    }

    bool deserializeMemoryState(PS2Memory &mem, const uint8_t *&cur, const uint8_t *end)
    {
        ps2_state::BinReader r{cur, end};
        if (!r.readBytes(mem.m_rdram, PS2_RAM_SIZE) ||
            !r.readBytes(mem.m_scratchpad, PS2_SCRATCHPAD_SIZE) ||
            !r.readBytes(mem.iop_ram, 2u * 1024u * 1024u) ||
            !r.readBytes(mem.m_vu0Code, PS2_VU0_CODE_SIZE) ||
            !r.readBytes(mem.m_vu0Data, PS2_VU0_DATA_SIZE) ||
            !r.readBytes(mem.m_vu1Code, PS2_VU1_CODE_SIZE) ||
            !r.readBytes(mem.m_vu1Data, PS2_VU1_DATA_SIZE))
            return false;

        GSRegisters &g = mem.gs_regs;
        uint64_t csrVal = 0u, vsVal = 0u;
        if (!r.readPod(g.pmode) || !r.readPod(g.smode1) || !r.readPod(g.smode2) ||
            !r.readPod(g.srfsh) || !r.readPod(g.synch1) || !r.readPod(g.synch2) ||
            !r.readPod(g.syncv) || !r.readPod(g.dispfb1) || !r.readPod(g.display1) ||
            !r.readPod(g.dispfb2) || !r.readPod(g.display2) || !r.readPod(g.extbuf) ||
            !r.readPod(g.extdata) || !r.readPod(g.extwrite) || !r.readPod(g.bgcolor) ||
            !r.readPod(csrVal) || !r.readPod(vsVal) || !r.readPod(g.imr) ||
            !r.readPod(g.busdir) || !r.readPod(g.siglblid))
            return false;
        g.csr.store(csrVal, std::memory_order_release);
        g.vsyncTick.store(vsVal, std::memory_order_release);

        if (!r.readPod(mem.vif0_regs) || !r.readPod(mem.vif1_regs) ||
            !r.readBytes(mem.dma_regs, sizeof(mem.dma_regs)) ||
            !r.readPod(mem.m_eeTimers))
            return false;

        uint32_t ioN = 0u;
        if (!r.readPod(ioN) || ioN > 65536u) return false;
        mem.m_ioRegisters.clear();
        for (uint32_t i = 0u; i < ioN; ++i)
        {
            uint32_t k = 0u, v = 0u;
            if (!r.readPod(k) || !r.readPod(v)) return false;
            mem.m_ioRegisters[k] = v;
        }

        uint32_t tlbN = 0u;
        if (!r.readPod(tlbN) || tlbN > 256u) return false;
        mem.m_tlbEntries.resize(tlbN);
        for (uint32_t i = 0u; i < tlbN; ++i)
            if (!r.readPod(mem.m_tlbEntries[i])) return false;

        uint8_t flags = 0u;
        if (!r.readPod(flags) || !r.readPod(mem.m_vif1PendingPath2ImageQwc)) return false;
        mem.m_path3Masked = (flags & 1u) != 0u;
        mem.m_vif1PendingPath2DirectHl = (flags & 2u) != 0u;
        mem.m_seenGifCopy = (flags & 4u) != 0u;

        uint32_t p3N = 0u;
        if (!r.readPod(p3N) || p3N > 4096u) return false;
        mem.m_path3MaskedFifo.resize(p3N);
        for (uint32_t i = 0u; i < p3N; ++i)
        {
            uint32_t sz = 0u;
            if (!r.readPod(sz) || sz > 4u * 1024u * 1024u) return false;
            mem.m_path3MaskedFifo[i].resize(sz);
            if (!r.readBytes(mem.m_path3MaskedFifo[i].data(), sz)) return false;
        }

        auto readPending = [&](std::vector<PS2Memory::PendingTransfer> &vec) -> bool
        {
            uint32_t n = 0u;
            if (!r.readPod(n) || n > 4096u) return false;
            vec.resize(n);
            for (uint32_t i = 0u; i < n; ++i)
            {
                uint8_t spr = 0u;
                uint32_t sz = 0u;
                if (!r.readPod(spr) || !r.readPod(vec[i].srcAddr) || !r.readPod(vec[i].qwc) ||
                    !r.readPod(sz) || sz > 8u * 1024u * 1024u)
                    return false;
                vec[i].fromScratchpad = (spr != 0u);
                vec[i].chainData.resize(sz);
                if (!r.readBytes(vec[i].chainData.data(), sz)) return false;
            }
            return true;
        };
        if (!readPending(mem.m_pendingGifTransfers) ||
            !readPending(mem.m_pendingVif0Transfers) ||
            !readPending(mem.m_pendingVif1Transfers))
            return false;

        uint32_t dmacN = 0u;
        if (!r.readPod(dmacN) || dmacN > 1024u) return false;
        {
            std::lock_guard<std::mutex> lock(mem.m_completedDmacMutex);
            mem.m_completedDmacCauses.resize(dmacN);
            for (uint32_t i = 0u; i < dmacN; ++i)
                if (!r.readPod(mem.m_completedDmacCauses[i])) return false;
        }

        mem.m_vu0CodeGeneration.fetch_add(1u, std::memory_order_release);
        mem.m_vu1CodeGeneration.fetch_add(1u, std::memory_order_release);
        cur = r.cur;
        return r.ok;
    }

    bool saveFullStateOnMainThread(PS2Runtime &runtime,
#if defined(PS2X_USE_VULKAN)
                                   ps2_vk::GSVkBackend *vkBackendPtr,
#elif defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                                   ps2_gl::GSGlBackend *glBackendPtr,
#endif
                                   const std::string &path,
                                   std::string &errorOut)
    {
        ::ps2DrainVu1Worker(&runtime.memory());
        std::vector<uint8_t> blob;
        blob.reserve(48u * 1024u * 1024u);
        ps2_state::BinWriter w{blob};
        w.writePod(kSaveStateMagic);
        w.writePod(kSaveStateVersion);

        serializeMemoryState(runtime.memory(), blob);

#if defined(PS2X_USE_VULKAN)
        ps2_vk::GSVkBackend::VkSavedState vkState{};
        if (vkBackendPtr)
        {
            vkBackendPtr->saveStateOnVkThread(vkState);
        }
        else
        {
            const uint8_t *vram = runtime.memory().getGSVRAM();
            vkState.vram.assign(vram, vram + PS2_GS_VRAM_SIZE);
        }
        if (vkState.vram.size() < PS2_GS_VRAM_SIZE)
            vkState.vram.resize(PS2_GS_VRAM_SIZE, 0u);
        w.writeBytes(vkState.vram.data(), PS2_GS_VRAM_SIZE);
        w.writePod(vkState.clut);
        w.writePod(vkState.clutCbp);
        const uint8_t latchB = vkState.hasLatchedFlipRegs ? 1u : 0u;
        w.writePod(latchB);
        w.writePod(vkState.latchedPmode);
        w.writePod(vkState.latchedDispfb1);
        w.writePod(vkState.latchedDisplay1);
        w.writePod(vkState.latchedDispfb2);
        w.writePod(vkState.latchedDisplay2);
        w.writePod(vkState.lastVsyncTick);
#elif defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        ps2_gl::GSGlBackend::GlSavedState glState{};
        if (glBackendPtr)
        {
            glBackendPtr->saveStateOnGlThread(glState);
        }
        else
        {
            const uint8_t *vram = runtime.memory().getGSVRAM();
            glState.vram.assign(vram, vram + PS2_GS_VRAM_SIZE);
        }
        if (glState.vram.size() < PS2_GS_VRAM_SIZE)
            glState.vram.resize(PS2_GS_VRAM_SIZE, 0u);
        w.writeBytes(glState.vram.data(), PS2_GS_VRAM_SIZE);
        w.writePod(glState.clut);
        w.writePod(glState.clutCbp);
        const uint8_t latchB = glState.hasLatchedFlipRegs ? 1u : 0u;
        w.writePod(latchB);
        w.writePod(glState.latchedPmode);
        w.writePod(glState.latchedDispfb1);
        w.writePod(glState.latchedDisplay1);
        w.writePod(glState.latchedDispfb2);
        w.writePod(glState.latchedDisplay2);
        w.writePod(glState.lastVsyncTick);
#else
        w.writeBytes(runtime.memory().getGSVRAM(), PS2_GS_VRAM_SIZE);
        std::array<uint16_t, 512> emptyClut{};
        std::array<uint32_t, 2> emptyCbp{};
        w.writePod(emptyClut);
        w.writePod(emptyCbp);
        const uint8_t latchB = 0u;
        w.writePod(latchB);
        const uint64_t z64 = 0u;
        for (int i = 0; i < 6; ++i) w.writePod(z64);
#endif

        ps2_state::saveGsFrontendState(runtime.gs(), blob);
        runtime.eeScheduler().serializeState(blob);
        runtime.eeScheduler().saveRuntimeExtraState(blob);
        ps2_state::saveSifState(blob);
        ps2_state::savePadState(blob);
        ps2_state::saveAudioStubState(blob);
        ps2_state::saveSyscallState(blob);
        ps2_state::saveVfsState(runtime.vfs(), blob);
        ps2_state::saveMc2State(blob);

        const std::string tmpPath = path + ".tmp";
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (!ofs)
            {
                errorOut = "No se pudo abrir archivo temporal";
                return false;
            }
            ofs.write(reinterpret_cast<const char *>(blob.data()), static_cast<std::streamsize>(blob.size()));
            if (!ofs.good())
            {
                errorOut = "Error al escribir savestate";
                return false;
            }
        }
        std::error_code ec;
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, path, ec);
        if (ec)
        {
            errorOut = "Error al renombrar savestate";
            return false;
        }
        std::cout << "[SaveState] Saved " << (blob.size() / (1024u * 1024u)) << " MB to " << path
                  << " (vsyncTick=" << runtime.eeScheduler().currentVSyncTick() << ")" << std::endl;
        return true;
    }

    bool loadFullStateOnMainThread(PS2Runtime &runtime,
#if defined(PS2X_USE_VULKAN)
                                   ps2_vk::GSVkBackend *vkBackendPtr,
#elif defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                                   ps2_gl::GSGlBackend *glBackendPtr,
#endif
                                   const std::string &path,
                                   std::string &errorOut)
    {
        ::ps2DrainVu1Worker(&runtime.memory());
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs)
        {
            errorOut = "No existe estado guardado";
            return false;
        }
        const std::streamoff sz = ifs.tellg();
        if (sz < 16 || sz > 256ll * 1024ll * 1024ll)
        {
            errorOut = "Archivo de estado invalido";
            return false;
        }
        ifs.seekg(0, std::ios::beg);
        std::vector<uint8_t> blob(static_cast<size_t>(sz));
        if (!ifs.read(reinterpret_cast<char *>(blob.data()), sz))
        {
            errorOut = "Error al leer savestate";
            return false;
        }

        const uint8_t *cur = blob.data();
        const uint8_t *end = blob.data() + blob.size();
        ps2_state::BinReader r{cur, end};
        uint32_t magic = 0u, version = 0u;
        if (!r.readPod(magic) || !r.readPod(version) ||
            magic != kSaveStateMagic || version != kSaveStateVersion)
        {
            errorOut = "Formato de savestate incompatible";
            return false;
        }
        cur = r.cur;

        if (!deserializeMemoryState(runtime.memory(), cur, end))
        {
            errorOut = "Error al cargar memoria EE/IOP";
            return false;
        }

        r.cur = cur;
#if defined(PS2X_USE_VULKAN)
        ps2_vk::GSVkBackend::VkSavedState vkState{};
        vkState.vram.resize(PS2_GS_VRAM_SIZE);
        uint8_t latchB = 0u;
        if (!r.readBytes(vkState.vram.data(), PS2_GS_VRAM_SIZE) ||
            !r.readPod(vkState.clut) || !r.readPod(vkState.clutCbp) ||
            !r.readPod(latchB) ||
            !r.readPod(vkState.latchedPmode) ||
            !r.readPod(vkState.latchedDispfb1) || !r.readPod(vkState.latchedDisplay1) ||
            !r.readPod(vkState.latchedDispfb2) || !r.readPod(vkState.latchedDisplay2) ||
            !r.readPod(vkState.lastVsyncTick))
        {
            errorOut = "Error al cargar VRAM";
            return false;
        }
        vkState.hasLatchedFlipRegs = (latchB != 0u);
        cur = r.cur;
        if (vkBackendPtr)
        {
            vkBackendPtr->loadStateOnVkThread(vkState);
        }
        else
        {
            std::memcpy(runtime.memory().getGSVRAM(), vkState.vram.data(), PS2_GS_VRAM_SIZE);
        }
#elif defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        ps2_gl::GSGlBackend::GlSavedState glState{};
        glState.vram.resize(PS2_GS_VRAM_SIZE);
        uint8_t latchB = 0u;
        if (!r.readBytes(glState.vram.data(), PS2_GS_VRAM_SIZE) ||
            !r.readPod(glState.clut) || !r.readPod(glState.clutCbp) ||
            !r.readPod(latchB) ||
            !r.readPod(glState.latchedPmode) ||
            !r.readPod(glState.latchedDispfb1) || !r.readPod(glState.latchedDisplay1) ||
            !r.readPod(glState.latchedDispfb2) || !r.readPod(glState.latchedDisplay2) ||
            !r.readPod(glState.lastVsyncTick))
        {
            errorOut = "Error al cargar VRAM";
            return false;
        }
        glState.hasLatchedFlipRegs = (latchB != 0u);
        cur = r.cur;
        if (glBackendPtr)
        {
            glBackendPtr->loadStateOnGlThread(glState);
        }
        else
        {
            std::memcpy(runtime.memory().getGSVRAM(), glState.vram.data(), PS2_GS_VRAM_SIZE);
        }
#else
        if (!r.readBytes(runtime.memory().getGSVRAM(), PS2_GS_VRAM_SIZE))
        {
            errorOut = "Error al cargar VRAM";
            return false;
        }
        std::array<uint16_t, 512> skipClut{};
        std::array<uint32_t, 2> skipCbp{};
        uint8_t skipB = 0u;
        uint64_t skip64[6]{};
        if (!r.readPod(skipClut) || !r.readPod(skipCbp) || !r.readPod(skipB) || !r.readBytes(skip64, sizeof(skip64)))
            return false;
        cur = r.cur;
#endif

        if (!ps2_state::loadGsFrontendState(runtime.gs(), cur, end))
        {
            errorOut = "Error al cargar registros GS";
            return false;
        }
        if (!runtime.eeScheduler().deserializeState(cur, end))
        {
            errorOut = "Error al cargar EeScheduler";
            return false;
        }
        if (!runtime.eeScheduler().loadRuntimeExtraState(cur, end))
        {
            errorOut = "Error al cargar VU/IOP";
            return false;
        }
        if (!ps2_state::loadSifState(cur, end) ||
            !ps2_state::loadPadState(cur, end) ||
            !ps2_state::loadAudioStubState(cur, end) ||
            !ps2_state::loadSyscallState(cur, end))
        {
            errorOut = "Error al cargar subsistemas SIF/Pad/Audio/RPC";
            return false;
        }
        {
            const PS2Runtime::IoPaths &ioPaths = PS2Runtime::getIoPaths();
            const PS2VfsMounts vfsMounts{ioPaths.hostRoot, ioPaths.cdRoot, ioPaths.mcRoot};
            if (!ps2_state::loadVfsState(runtime.vfs(), vfsMounts, runtime.romDevice(), cur, end) ||
                !ps2_state::loadMc2State(cur, end))
            {
                errorOut = "Error al cargar VFS/MC2";
                return false;
            }
        }

        runtime.audioBackend().resetPcmStream();

        std::cout << "[SaveState] Loaded " << path
                  << " (vsyncTick=" << runtime.eeScheduler().currentVSyncTick() << ")" << std::endl;
        return true;
    }
}

extern "C" void ps2Spu2SetDualSenseVoiceMask(uint64_t mask);
extern "C" void ps2Spu2SetVoiceNoteVoiceMask(uint64_t mask);
extern "C" void ps2AudioSetMasterVolume(int level0to10);
extern "C" void ps2AudioSetMuted(bool muted);

namespace
{
    std::atomic<uint64_t> g_shsmPhoneGraceUntilMs{0ull};
    std::atomic<uint64_t> g_shsmVoiceNoteGraceUntilMs{0ull};
    std::atomic<bool> g_shsmEnemyStaticToDualSense{true};

    uint64_t steadyNowMs()
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
}

extern "C" void ps2NotifyShsmPhoneAudioEvent()
{
    const uint64_t until = steadyNowMs() + 5000ull;
    uint64_t prev = g_shsmPhoneGraceUntilMs.load(std::memory_order_relaxed);
    while (until > prev && !g_shsmPhoneGraceUntilMs.compare_exchange_weak(prev, until, std::memory_order_relaxed)) {}
}

extern "C" void ps2NotifyShsmVoiceNoteAudioEvent()
{
    const uint64_t until = steadyNowMs() + 5000ull;
    uint64_t prev = g_shsmVoiceNoteGraceUntilMs.load(std::memory_order_relaxed);
    while (until > prev && !g_shsmVoiceNoteGraceUntilMs.compare_exchange_weak(prev, until, std::memory_order_relaxed)) {}
}

namespace
{
    bool strContainsCI(const std::string &haystack, const char *needle)
    {
        if (!needle || !*needle)
            return false;
        const size_t nlen = std::strlen(needle);
        if (haystack.size() < nlen)
            return false;
        for (size_t i = 0; i + nlen <= haystack.size(); ++i)
        {
            bool ok = true;
            for (size_t j = 0; j < nlen; ++j)
            {
                const unsigned char a = static_cast<unsigned char>(haystack[i + j]);
                const unsigned char b = static_cast<unsigned char>(needle[j]);
                if (std::tolower(a) != std::tolower(b))
                {
                    ok = false;
                    break;
                }
            }
            if (ok)
                return true;
        }
        return false;
    }

    void updateShsmDualSensePhoneVoiceMask(const uint8_t *rdram)
    {
        if (!rdram)
            return;

        auto rd32 = [rdram](uint32_t addr) -> uint32_t {
            if (addr < 0x100000u || addr + 4u > PS2_RAM_SIZE)
                return 0u;
            uint32_t v = 0u;
            std::memcpy(&v, rdram + addr, 4u);
            return v;
        };

        auto rdCstr = [rdram](uint32_t addr) -> std::string {
            if (addr < 0x100000u || addr >= PS2_RAM_SIZE)
                return {};
            std::string out;
            out.reserve(64);
            for (uint32_t i = 0; i < 96u && (addr + i) < PS2_RAM_SIZE; ++i)
            {
                const char c = static_cast<char>(rdram[addr + i]);
                if (c == '\0')
                    break;
                if (static_cast<unsigned char>(c) < 0x20u || static_cast<unsigned char>(c) >= 0x7Fu)
                    return {};
                out.push_back(c);
            }
            return out;
        };

        const uint32_t fmodSys = rd32(0x005EA398u);
        if (fmodSys < 0x100000u || fmodSys + 0x0EA0u > PS2_RAM_SIZE)
        {
            ps2Spu2SetDualSenseVoiceMask(0ull);
            ps2Spu2SetVoiceNoteVoiceMask(0ull);
            return;
        }
        const uint32_t pool = rd32(fmodSys + 0x0E84u);
        if (pool < 0x100000u || pool + 0x18u > PS2_RAM_SIZE)
        {
            ps2Spu2SetDualSenseVoiceMask(0ull);
            ps2Spu2SetVoiceNoteVoiceMask(0ull);
            return;
        }
        const uint32_t numCh = rd32(pool + 0x00u);
        const uint32_t chanArr = rd32(pool + 0x10u);
        if (numCh == 0u || numCh > 48u || chanArr < 0x100000u || chanArr + numCh * 4u > PS2_RAM_SIZE)
        {
            ps2Spu2SetDualSenseVoiceMask(0ull);
            ps2Spu2SetVoiceNoteVoiceMask(0ull);
            return;
        }

        // Detect if the SH:SM Cell Phone UI (screenIds 0..20) or Main/Pause/Options UI (24, 26, 38, 39, 44) is open.
        bool isPhoneUiOpen = false;
        bool isMenuUiOpen = false;
        {
            const uint32_t uiMgr = rd32(0x00445FDCu);
            if (uiMgr >= 0x00100000u && (uiMgr + 0x2220u) < PS2_RAM_SIZE)
            {
                const uint32_t vecBegin = rd32(uiMgr + 0x220Cu);
                const uint32_t vecEnd = rd32(uiMgr + 0x2210u);
                if (vecBegin >= 0x00100000u && vecEnd > vecBegin && vecEnd < PS2_RAM_SIZE && ((vecEnd - vecBegin) % 0x28u) == 0u)
                {
                    const uint32_t count = std::min<uint32_t>((vecEnd - vecBegin) / 0x28u, 32u);
                    for (uint32_t si = 0u; si < count; ++si)
                    {
                        const int32_t sid = static_cast<int32_t>(rd32(vecBegin + si * 0x28u + 0x20u));
                        if (sid >= 0 && sid <= 20)
                            isPhoneUiOpen = true;
                        if (sid == 24 || sid == 26 || sid == 38 || sid == 39 || sid == 44)
                            isMenuUiOpen = true;
                    }
                }
            }
        }

        static const bool tracePhone = (std::getenv("PS2X_TRACE_PHONE_AUDIO") != nullptr);
        static std::array<uint32_t, 48> s_lastLoggedSndPtr{};
        static std::array<std::string, 48> s_lastLoggedSound{};
        static std::array<uint32_t, 48> s_latchedSndPtr{};
        static std::array<uint8_t, 48> s_latchedBus{}; // 0 = MAIN, 1 = PHONE, 2 = VOICENOTE
        static uint64_t s_dialGreenUntilMs = 0ull;
        const uint64_t nowMs = steadyNowMs();
        const bool phoneSessionActive = (nowMs < g_shsmPhoneGraceUntilMs.load(std::memory_order_relaxed));
        const bool voiceNoteSessionActive = (nowMs < g_shsmVoiceNoteGraceUntilMs.load(std::memory_order_relaxed));
        bool anyPhoneSfxActive = false;
        bool anyStreamedPhoneSpeechActive = false;
        bool anyVoiceNoteSfxActive = false;
        bool anyStreamedVoiceNoteSpeechActive = false;
        bool anyRingActive = false;
        bool anyNightmareActive = false;
        bool anyEnemyStaticActive = false;
        const bool routeEnemyStatic = g_shsmEnemyStaticToDualSense.load(std::memory_order_relaxed);

        uint64_t phoneMask = 0ull;
        uint64_t voiceNoteMask = 0ull;
        for (uint32_t i = 0u; i < numCh; ++i)
        {
            const uint32_t rc = rd32(chanArr + i * 4u);
            if (rc < 0x100000u || rc + 0x30u > PS2_RAM_SIZE)
                continue;
            const uint32_t snd = rd32(rc + 0x14u);
            if (snd < 0x100000u || snd + 0x20u > PS2_RAM_SIZE)
            {
                s_latchedSndPtr[i] = 0u;
                s_latchedBus[i] = 0u;
                if (tracePhone)
                {
                    s_lastLoggedSndPtr[i] = 0u;
                    s_lastLoggedSound[i].clear();
                }
                continue;
            }

            const std::string sndName = rdCstr(rd32(snd + 0x18u));
            const uint32_t ch = rd32(rc + 0x0Cu);
            uint32_t cg = (ch >= 0x100000u && ch + 0x90u <= PS2_RAM_SIZE) ? rd32(ch + 0x8Cu) : 0u;

            bool isPhoneAudio = false;
            bool isVoiceNoteAudio = false;
            bool isSpeechGroup = false;
            bool isUiChannelGroup = false;
            bool hasAnyCg = false;
            std::string cgChain;
            for (int hop = 0; hop < 6 && cg >= 0x100000u && cg + 0x38u <= PS2_RAM_SIZE; ++hop)
            {
                const std::string cgName = rdCstr(rd32(cg + 0x34u));
                if (!cgName.empty())
                {
                    hasAnyCg = true;
                    if (tracePhone)
                    {
                        if (!cgChain.empty()) cgChain += "->";
                        cgChain += cgName;
                    }
                    if (cgName.size() == 2 && (cgName[0] == 'U' || cgName[0] == 'u') && (cgName[1] == 'I' || cgName[1] == 'i'))
                    {
                        isUiChannelGroup = true;
                    }
                    if (strContainsCI(cgName, "speech"))
                    {
                        isSpeechGroup = true;
                    }
                    if (strContainsCI(cgName, "phonecall") ||
                        strContainsCI(cgName, "voicemail") ||
                        strContainsCI(cgName, "wiimote"))
                    {
                        isPhoneAudio = true;
                    }
                }
                const uint32_t nextCg = rd32(cg + 0x1Cu);
                if (nextCg == cg)
                    break;
                cg = nextCg;
            }

            // Refresh green dial-pulse timer whenever a keypad dial tone (0-9, *, #) is active
            if (!sndName.empty() && strContainsCI(sndName, "afx_celltone"))
            {
                s_dialGreenUntilMs = std::max(s_dialGreenUntilMs, nowMs + 500ull);
            }

            // If this exact SoundI is already latched to Phone/VoiceNote, preserve its bus even if
            // the player closes the Cell Phone UI mid-playback.
            if (snd == s_latchedSndPtr[i] && s_latchedBus[i] != 0u)
            {
                if ((isMenuUiOpen || isUiChannelGroup) && !sndName.empty() && strContainsCI(sndName, "cellphonedist"))
                {
                    s_latchedBus[i] = 0u;
                }
                else if (s_latchedBus[i] == 1u) isPhoneAudio = true;
                else if (s_latchedBus[i] == 2u) isVoiceNoteAudio = true;
            }
            if (!(snd == s_latchedSndPtr[i] && s_latchedBus[i] != 0u))
            {
                if (!isPhoneAudio && !sndName.empty())
                {
                    if (strContainsCI(sndName, "afx_cellring"))
                        anyRingActive = true;
                    if (strContainsCI(sndName, "nightmare") ||
                        strContainsCI(sndName, "chase") ||
                        strContainsCI(sndName, "freeze") ||
                        strContainsCI(sndName, "icerefract") ||
                        strContainsCI(sndName, "rawshock"))
                    {
                        anyNightmareActive = true;
                    }
                    // Frozen-world Raw Shock enemy spotted alarm (e.g. AFX_RawShock_Int_SpottedSend2.)
                    if (strContainsCI(sndName, "spottedsend") ||
                        (strContainsCI(sndName, "rawshock") && strContainsCI(sndName, "spotted")))
                    {
                        anyEnemyStaticActive = true;
                        if (routeEnemyStatic)
                            isPhoneAudio = true;
                    }
                    // Echo / photo proximity tones & distortion (Ranura 4 photo echo & Ranura 5 dress echo)
                    // Never route while main/pause menu is open or on UI channel group so menu static stays off the DualSense.
                    if (!isPhoneAudio && !isMenuUiOpen && !isUiChannelGroup &&
                        (strContainsCI(sndName, "afx_cellphonetone") ||
                         strContainsCI(sndName, "cellphonedist") ||
                         strContainsCI(sndName, "afx_echo_mes_start") ||
                         strContainsCI(sndName, "afx_cellvoice")))
                    {
                        isPhoneAudio = true;
                    }
                    if (!isPhoneAudio && strContainsCI(sndName, "afx_celltone"))
                    {
                        // Keypad dialing tones (0-9, *, #): route to Phone Calls bus without arming speech grace
                        isPhoneAudio = true;
                    }
                    else if (strContainsCI(sndName, "afx_phonecall") ||
                        strContainsCI(sndName, "phonecall") ||
                        strContainsCI(sndName, "afx_vm_") ||
                        strContainsCI(sndName, "voicemail") ||
                        strContainsCI(sndName, "afx_celldialout") ||
                        strContainsCI(sndName, "afx_celldialbusy") ||
                        strContainsCI(sndName, "cellphoneringout") ||
                        strContainsCI(sndName, "cellphoneengaged") ||
                        strContainsCI(sndName, "cellphoneunrecognised") ||
                        strContainsCI(sndName, "cellphonehangup") ||
                        strContainsCI(sndName, "uicellvoicemail") ||
                        strContainsCI(sndName, "afx_cellring"))
                    {
                        isPhoneAudio = true;
                        anyPhoneSfxActive = true;
                    }
                    else if ((phoneSessionActive || anyPhoneSfxActive) && strContainsCI(sndName, "wiimote"))
                    {
                        // Keep the accompanying phone stem on the Phone bus ONLY when answering an active call
                        // so nothing from the answered call leaks onto the main speakers.
                        isPhoneAudio = true;
                        anyStreamedPhoneSpeechActive = true;
                    }
                    else if (strContainsCI(sndName, "answer_be") ||
                             strContainsCI(sndName, "answer_bt") ||
                             strContainsCI(sndName, "answermachine") ||
                             strContainsCI(sndName, "answering") ||
                             strContainsCI(sndName, "radio_puzzle") ||
                             strContainsCI(sndName, "afx_radio_") ||
                             strContainsCI(sndName, "dictaphone") ||
                             strContainsCI(sndName, "taperecorder") ||
                             strContainsCI(sndName, "tape_play") ||
                             strContainsCI(sndName, "tape_beep") ||
                             strContainsCI(sndName, "cassette") ||
                             strContainsCI(sndName, "voicenote") ||
                             strContainsCI(sndName, "voice_note") ||
                             strContainsCI(sndName, "audiolog") ||
                             strContainsCI(sndName, "audio_log") ||
                             strContainsCI(sndName, "recorder"))
                    {
                        // Voice messages played from inside the Cell Phone "Messages" menu link to the Phone Calls bus;
                        // in-world recorders / answering machines use the dedicated Voice Note bus.
                        if (isPhoneUiOpen)
                        {
                            isPhoneAudio = true;
                            anyPhoneSfxActive = true;
                        }
                        else
                        {
                            isVoiceNoteAudio = true;
                            anyVoiceNoteSfxActive = true;
                        }
                    }
                }

                // Any Speech playback started while the Cell Phone UI is open (e.g. saved Messages voice notes)
                // links to the Phone Calls bus.
                if (!isPhoneAudio && !isVoiceNoteAudio && isSpeechGroup && isPhoneUiOpen)
                {
                    isPhoneAudio = true;
                    anyStreamedPhoneSpeechActive = true;
                }

                // Streamed phone call & answered incoming-call sequences play with empty SoundI->mName
                // (in cg="Speech" for normal calls, or cg="" for answered incoming calls) right after
                // AFX_CellRing / AFX_CellDialOut / PlayEvent.
                if (!isPhoneAudio && !isVoiceNoteAudio && sndName.empty())
                {
                    if ((isSpeechGroup || !hasAnyCg) && (phoneSessionActive || anyPhoneSfxActive))
                    {
                        isPhoneAudio = true;
                        anyStreamedPhoneSpeechActive = true;
                    }
                    else if (isSpeechGroup && (voiceNoteSessionActive || anyVoiceNoteSfxActive))
                    {
                        isVoiceNoteAudio = true;
                        anyStreamedVoiceNoteSpeechActive = true;
                    }
                }

                s_latchedSndPtr[i] = snd;
                s_latchedBus[i] = isPhoneAudio ? 1u : (isVoiceNoteAudio ? 2u : 0u);
            }

            if (isPhoneAudio || isVoiceNoteAudio)
            {
                const uint32_t voiceIdx = rd32(rc + 0x24u);
                const uint32_t targetBit = (voiceIdx < 48u) ? voiceIdx : i;
                if (isPhoneAudio)
                    phoneMask |= (1ull << targetBit);
                else
                    voiceNoteMask |= (1ull << targetBit);
            }

            if (tracePhone && (snd != s_lastLoggedSndPtr[i] || sndName != s_lastLoggedSound[i]))
            {
                s_lastLoggedSndPtr[i] = snd;
                s_lastLoggedSound[i] = sndName;
                std::printf("[PHONE_AUDIO] rc[%u] voice=%u snd=0x%08x \"%s\" cg=\"%s\" -> %s\n",
                            i, rd32(rc + 0x24u), snd, sndName.c_str(), cgChain.c_str(),
                            isPhoneAudio ? "PHONE_DUALSENSE" : (isVoiceNoteAudio ? "VOICENOTE_DUALSENSE" : "MAIN"));
            }
        }

        if (anyPhoneSfxActive)
        {
            const uint64_t until = nowMs + 5000ull;
            uint64_t prev = g_shsmPhoneGraceUntilMs.load(std::memory_order_relaxed);
            while (until > prev && !g_shsmPhoneGraceUntilMs.compare_exchange_weak(prev, until, std::memory_order_relaxed)) {}
        }
        else if (anyStreamedPhoneSpeechActive)
        {
            const uint64_t until = nowMs + 1500ull;
            uint64_t prev = g_shsmPhoneGraceUntilMs.load(std::memory_order_relaxed);
            while (until > prev && !g_shsmPhoneGraceUntilMs.compare_exchange_weak(prev, until, std::memory_order_relaxed)) {}
        }

        if (anyVoiceNoteSfxActive)
        {
            const uint64_t until = nowMs + 5000ull;
            uint64_t prev = g_shsmVoiceNoteGraceUntilMs.load(std::memory_order_relaxed);
            while (until > prev && !g_shsmVoiceNoteGraceUntilMs.compare_exchange_weak(prev, until, std::memory_order_relaxed)) {}
        }
        else if (anyStreamedVoiceNoteSpeechActive)
        {
            const uint64_t until = nowMs + 1500ull;
            uint64_t prev = g_shsmVoiceNoteGraceUntilMs.load(std::memory_order_relaxed);
            while (until > prev && !g_shsmVoiceNoteGraceUntilMs.compare_exchange_weak(prev, until, std::memory_order_relaxed)) {}
        }

        ps2Spu2SetDualSenseVoiceMask(phoneMask);
        ps2Spu2SetVoiceNoteVoiceMask(voiceNoteMask);

#if defined(_WIN32)
        // Update Dynamic DualSense Lightbar:
        // 1) Dialing a phone keypad digit -> GREEN for ~0.5s
        // 2) Flashlight OFF -> Lightbar OFF (0, 0, 0)
        // 3) Flashlight ON  -> Dynamic lightbar color (ring / call / nightmare / ice-blue)
        const bool flashlightOn = ::ps2IsShsmFlashlightOn();
        const double pulse = 0.5 + 0.5 * std::sin(static_cast<double>(nowMs) * 0.006);
        if (nowMs < s_dialGreenUntilMs)
        {
            ps2_host::setDualSenseLightbarColor(0u, 255u, 64u);
        }
        else if (!flashlightOn)
        {
            ps2_host::setDualSenseLightbarColor(0u, 0u, 0u);
        }
        else if (anyRingActive)
        {
            const uint8_t g = static_cast<uint8_t>(90.0 + 165.0 * pulse);
            const uint8_t b = static_cast<uint8_t>(110.0 + 145.0 * pulse);
            ps2_host::setDualSenseLightbarColor(10u, g, b);
        }
        else if (phoneMask != 0ull)
        {
            ps2_host::setDualSenseLightbarColor(28u, 150u, 255u);
        }
        else if (anyNightmareActive || anyEnemyStaticActive)
        {
            const uint8_t r = anyEnemyStaticActive ? static_cast<uint8_t>(120.0 + 135.0 * pulse) : static_cast<uint8_t>(20.0 + 40.0 * pulse);
            const uint8_t g = anyEnemyStaticActive ? static_cast<uint8_t>(16.0) : static_cast<uint8_t>(110.0 + 115.0 * pulse);
            const uint8_t b = anyEnemyStaticActive ? static_cast<uint8_t>(36.0) : static_cast<uint8_t>(180.0 + 75.0 * pulse);
            ps2_host::setDualSenseLightbarColor(r, g, b);
        }
        else
        {
            ps2_host::setDualSenseLightbarColor(18u, 56u, 118u);
        }
#endif
    }
}

void ps2NotifyGsDisplayFlip(uint64_t pmode, uint64_t dispfb1, uint64_t display1, uint64_t dispfb2, uint64_t display2)
{
#if defined(PS2X_USE_VULKAN)
    if (auto *vk = g_activeVkBackend.load(std::memory_order_acquire))
    {
        vk->onDisplayFlipFromGameThread(pmode, dispfb1, display1, dispfb2, display2);
    }
#elif defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (auto *gl = g_activeGlBackend.load(std::memory_order_acquire))
    {
        gl->onDisplayFlipFromGameThread(pmode, dispfb1, display1, dispfb2, display2);
    }
#else
    (void)pmode; (void)dispfb1; (void)display1; (void)dispfb2; (void)display2;
#endif
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

#if defined(PS2X_USE_VULKAN)
    struct PcAppSettings
    {
        bool fullscreen = false;
        int windowResIdx = 0;   // 0=1280x720, 1=1600x900, 2=1920x1080, 3=2560x1440
        int internalResIdx = 5; // 0=Nativa, 1=1366x768, 2=1920x1080, 3=2560x1440, 4=3840x2160, 5=AUTO (Monitor)
        ps2_vk::VkGraphicsConfig gfx{};
        int gameplayFovOffset = 0; // -15 .. +35 degrees (step 5, applied outside clinic)
        int targetFps = 0;         // 0 = AUTO (Monitor Hz), or 60, 90, 120, 144, 165, 240
        bool showPerfHud = false;
        std::string phoneAudioDevice;     // "" = AUTO (DualSense), "MAIN" = Main Speakers, or exact WASAPI device name
        int phoneCallVol = 5;             // 0..10 (5 = baseline, 6..10 = boosted)
        std::string voiceNoteAudioDevice; // "" = AUTO (DualSense), "MAIN" = Main Speakers, or exact WASAPI device name
        int voiceNoteVol = 5;             // 0..10 (5 = baseline, 6..10 = boosted)
        int masterVolume = 10;            // 0..10 (10 = 100%)
        bool dsLightbar = true;           // Dynamic DualSense LED lightbar
        bool enemyStaticDs = true;        // Route enemy-proximity phone static to DualSense
        bool mouseLook = true;            // Mouse controls right-stick camera/flashlight
        int mouseSens = 5;                // 1..10
        bool mouseInvertY = false;        // Invert mouse Y axis
        bool skipIntro = false;           // Auto-skip opening Konami/Climax logos
        ps2_vk_host::KeyBindings kb{};    // Rebindable keyboard & mouse controls
        std::string gameLang = "en";      // Launcher UI/Game language ("es","en","pt","fr","de","ja","it")
    };
    constexpr int kFpsPresets[7] = {0, 60, 90, 120, 144, 165, 240};
    auto sanitizeTargetFps = [&](int v) -> int {
        for (int p : kFpsPresets)
            if (p == v) return p;
        return 0;
    };
    constexpr int kWinResW[4] = {1280, 1600, 1920, 2560};
    constexpr int kWinResH[4] = {720, 900, 1080, 1440};
    constexpr int kInternalResW[5] = {0, 1366, 1920, 2560, 3840};
    constexpr int kInternalResH[5] = {0, 768, 1080, 1440, 2160};
    constexpr const char *kPcSettingsPath = "pc_settings.ini";

    PcAppSettings pcSettings{};
    auto syncInternalResToGfx = [&]() {
        const int idx = std::clamp(pcSettings.internalResIdx, 0, 5);
        pcSettings.internalResIdx = idx;
        if (idx == 0)
        {
            pcSettings.gfx.internalScale = 1;
            pcSettings.gfx.internalResW = 0;
            pcSettings.gfx.internalResH = 0;
        }
        else if (idx == 5)
        {
            int monW = 1920, monH = 1080;
            ps2_vk_host::getMonitorResolution(monW, monH);
            pcSettings.gfx.internalResW = monW;
            pcSettings.gfx.internalResH = monH;
        }
        else
        {
            pcSettings.gfx.internalResW = kInternalResW[idx];
            pcSettings.gfx.internalResH = kInternalResH[idx];
        }
    };
    auto loadPcSettings = [&]() {
        std::ifstream ifs(kPcSettingsPath);
        if (!ifs)
            return;
        bool hasNewInternalRes = false;
        int legacyScale = 3;
        std::string line;
        while (std::getline(ifs, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);
            if (key == "fullscreen") pcSettings.fullscreen = (std::atoi(val.c_str()) != 0);
            else if (key == "window_res_idx") pcSettings.windowResIdx = std::clamp(std::atoi(val.c_str()), 0, 3);
            else if (key == "internal_res_idx") { pcSettings.internalResIdx = std::clamp(std::atoi(val.c_str()), 0, 5); hasNewInternalRes = true; }
            else if (key == "internal_scale") legacyScale = std::clamp(std::atoi(val.c_str()), 1, 4);
            else if (key == "vsync") pcSettings.gfx.vsync = (std::atoi(val.c_str()) != 0);
            else if (key == "aspect_mode") pcSettings.gfx.aspectMode = std::clamp(std::atoi(val.c_str()), 0, 4);
            else if (key == "tex_filter_mode") pcSettings.gfx.texFilterMode = std::clamp(std::atoi(val.c_str()), 0, 2);
            else if (key == "aniso_level")
            {
                const int a = std::atoi(val.c_str());
                pcSettings.gfx.anisoLevel = (a == 1 || a == 4 || a == 8 || a == 16) ? a : 4;
            }
            else if (key == "fxaa") pcSettings.gfx.fxaa = (std::atoi(val.c_str()) != 0);
            else if (key == "cas_sharpness") pcSettings.gfx.casSharpness = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.0f, 1.0f);
            else if (key == "gamma") pcSettings.gfx.gamma = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.80f, 1.30f);
            else if (key == "contrast") pcSettings.gfx.contrast = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.80f, 1.30f);
            else if (key == "saturation") pcSettings.gfx.saturation = std::clamp(static_cast<float>(std::atof(val.c_str())), 0.50f, 1.50f);
            else if (key == "color_temp") pcSettings.gfx.colorTemp = std::clamp(static_cast<float>(std::atof(val.c_str())), -1.0f, 1.0f);
            else if (key == "bloom_level") pcSettings.gfx.bloomLevel = 5; // Removed from UI; fixed neutral
            else if (key == "shadow_softness") pcSettings.gfx.shadowSoftness = std::clamp(std::atoi(val.c_str()), 0, 2);
            else if (key == "static_filter") pcSettings.gfx.staticFilterLevel = std::clamp(std::atoi(val.c_str()), 0, 10);
            else if (key == "gameplay_fov_offset") pcSettings.gameplayFovOffset = std::clamp(std::atoi(val.c_str()), -15, 35);
            else if (key == "target_fps") pcSettings.targetFps = sanitizeTargetFps(std::atoi(val.c_str()));
            else if (key == "show_perf_hud") pcSettings.showPerfHud = (std::atoi(val.c_str()) != 0);
            else if (key == "phone_audio_device") pcSettings.phoneAudioDevice = val;
            else if (key == "phone_call_vol") pcSettings.phoneCallVol = std::clamp(std::atoi(val.c_str()), 0, 10);
            else if (key == "voicenote_audio_device") pcSettings.voiceNoteAudioDevice = val;
            else if (key == "voicenote_vol") pcSettings.voiceNoteVol = std::clamp(std::atoi(val.c_str()), 0, 10);
            else if (key == "master_volume") pcSettings.masterVolume = std::clamp(std::atoi(val.c_str()), 0, 10);
            else if (key == "ds_lightbar") pcSettings.dsLightbar = (std::atoi(val.c_str()) != 0);
            else if (key == "enemy_static_ds") pcSettings.enemyStaticDs = (std::atoi(val.c_str()) != 0);
            else if (key == "mouse_look") pcSettings.mouseLook = true; // Auto-active when using KB+M
            else if (key == "mouse_sens") pcSettings.mouseSens = std::clamp(std::atoi(val.c_str()), 1, 10);
            else if (key == "mouse_invert_y") pcSettings.mouseInvertY = (std::atoi(val.c_str()) != 0);
            else if (key == "skip_intro") pcSettings.skipIntro = (std::atoi(val.c_str()) != 0);
            else if (key == "kb_move_up") pcSettings.kb.moveUp = std::atoi(val.c_str());
            else if (key == "kb_move_down") pcSettings.kb.moveDown = std::atoi(val.c_str());
            else if (key == "kb_move_left") pcSettings.kb.moveLeft = std::atoi(val.c_str());
            else if (key == "kb_move_right") pcSettings.kb.moveRight = std::atoi(val.c_str());
            else if (key == "kb_sprint") pcSettings.kb.sprint = std::atoi(val.c_str());
            else if (key == "kb_slow_walk") pcSettings.kb.slowWalk = std::atoi(val.c_str());
            else if (key == "kb_interact") pcSettings.kb.interact = std::atoi(val.c_str());
            else if (key == "kb_interact_alt") pcSettings.kb.interactAlt = std::atoi(val.c_str());
            else if (key == "kb_interact_alt2") pcSettings.kb.interactAlt2 = std::atoi(val.c_str());
            else if (key == "kb_flashlight") pcSettings.kb.flashlight = std::atoi(val.c_str());
            else if (key == "kb_look_behind") pcSettings.kb.lookBehind = std::atoi(val.c_str());
            else if (key == "kb_phone") pcSettings.kb.phone = std::atoi(val.c_str());
            else if (key == "kb_zoom") pcSettings.kb.zoom = std::atoi(val.c_str());
            else if (key == "kb_phone_up") pcSettings.kb.phoneUp = std::atoi(val.c_str());
            else if (key == "kb_phone_down") pcSettings.kb.phoneDown = std::atoi(val.c_str());
            else if (key == "kb_phone_left") pcSettings.kb.phoneLeft = std::atoi(val.c_str());
            else if (key == "kb_phone_right") pcSettings.kb.phoneRight = std::atoi(val.c_str());
            else if (key == "kb_pause") pcSettings.kb.pause = std::atoi(val.c_str());
            else if (key == "kb_cancel") pcSettings.kb.cancel = std::atoi(val.c_str());
            else if (key == "game_lang")
            {
                std::string low = val;
                for (char &ch : low)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (!low.empty())
                    pcSettings.gameLang = low;
            }
        }
        if (!hasNewInternalRes)
        {
            static constexpr int kLegacyMap[4] = {0, 1, 2, 3};
            pcSettings.internalResIdx = kLegacyMap[std::clamp(legacyScale - 1, 0, 3)];
        }
    };
    auto savePcSettings = [&]() {
        std::ofstream ofs(kPcSettingsPath, std::ios::trunc);
        if (!ofs)
            return;
        ofs << "fullscreen=" << (pcSettings.fullscreen ? 1 : 0) << "\n";
        ofs << "window_res_idx=" << pcSettings.windowResIdx << "\n";
        ofs << "internal_res_idx=" << pcSettings.internalResIdx << "\n";
        ofs << "vsync=" << (pcSettings.gfx.vsync ? 1 : 0) << "\n";
        ofs << "aspect_mode=" << pcSettings.gfx.aspectMode << "\n";
        ofs << "tex_filter_mode=" << pcSettings.gfx.texFilterMode << "\n";
        ofs << "aniso_level=" << pcSettings.gfx.anisoLevel << "\n";
        ofs << "fxaa=" << (pcSettings.gfx.fxaa ? 1 : 0) << "\n";
        ofs << "cas_sharpness=" << pcSettings.gfx.casSharpness << "\n";
        ofs << "gamma=" << pcSettings.gfx.gamma << "\n";
        ofs << "contrast=" << pcSettings.gfx.contrast << "\n";
        ofs << "saturation=" << pcSettings.gfx.saturation << "\n";
        ofs << "color_temp=" << pcSettings.gfx.colorTemp << "\n";
        ofs << "bloom_level=" << pcSettings.gfx.bloomLevel << "\n";
        ofs << "shadow_softness=" << pcSettings.gfx.shadowSoftness << "\n";
        ofs << "static_filter=" << pcSettings.gfx.staticFilterLevel << "\n";
        ofs << "gameplay_fov_offset=" << pcSettings.gameplayFovOffset << "\n";
        ofs << "target_fps=" << pcSettings.targetFps << "\n";
        ofs << "show_perf_hud=" << (pcSettings.showPerfHud ? 1 : 0) << "\n";
        ofs << "phone_audio_device=" << pcSettings.phoneAudioDevice << "\n";
        ofs << "phone_call_vol=" << pcSettings.phoneCallVol << "\n";
        ofs << "voicenote_audio_device=" << pcSettings.voiceNoteAudioDevice << "\n";
        ofs << "voicenote_vol=" << pcSettings.voiceNoteVol << "\n";
        ofs << "master_volume=" << pcSettings.masterVolume << "\n";
        ofs << "ds_lightbar=" << (pcSettings.dsLightbar ? 1 : 0) << "\n";
        ofs << "enemy_static_ds=" << (pcSettings.enemyStaticDs ? 1 : 0) << "\n";
        ofs << "mouse_look=" << (pcSettings.mouseLook ? 1 : 0) << "\n";
        ofs << "mouse_sens=" << pcSettings.mouseSens << "\n";
        ofs << "mouse_invert_y=" << (pcSettings.mouseInvertY ? 1 : 0) << "\n";
        ofs << "skip_intro=" << (pcSettings.skipIntro ? 1 : 0) << "\n";
        ofs << "kb_move_up=" << pcSettings.kb.moveUp << "\n";
        ofs << "kb_move_down=" << pcSettings.kb.moveDown << "\n";
        ofs << "kb_move_left=" << pcSettings.kb.moveLeft << "\n";
        ofs << "kb_move_right=" << pcSettings.kb.moveRight << "\n";
        ofs << "kb_sprint=" << pcSettings.kb.sprint << "\n";
        ofs << "kb_slow_walk=" << pcSettings.kb.slowWalk << "\n";
        ofs << "kb_interact=" << pcSettings.kb.interact << "\n";
        ofs << "kb_interact_alt=" << pcSettings.kb.interactAlt << "\n";
        ofs << "kb_interact_alt2=" << pcSettings.kb.interactAlt2 << "\n";
        ofs << "kb_flashlight=" << pcSettings.kb.flashlight << "\n";
        ofs << "kb_look_behind=" << pcSettings.kb.lookBehind << "\n";
        ofs << "kb_phone=" << pcSettings.kb.phone << "\n";
        ofs << "kb_zoom=" << pcSettings.kb.zoom << "\n";
        ofs << "kb_phone_up=" << pcSettings.kb.phoneUp << "\n";
        ofs << "kb_phone_down=" << pcSettings.kb.phoneDown << "\n";
        ofs << "kb_phone_left=" << pcSettings.kb.phoneLeft << "\n";
        ofs << "kb_phone_right=" << pcSettings.kb.phoneRight << "\n";
        ofs << "kb_pause=" << pcSettings.kb.pause << "\n";
        ofs << "kb_cancel=" << pcSettings.kb.cancel << "\n";
        ofs << "game_lang=" << (pcSettings.gameLang.empty() ? "en" : pcSettings.gameLang) << "\n";
    };
    loadPcSettings();
    {
        uint32_t osdLang = 1u; // English
        int32_t shsmLang = 0;  // 0=Eng, 1=Fre, 2=Ita, 3=Ger, 4=Spa, 5=Jap
        if (pcSettings.gameLang == "es")      { osdLang = 3u; shsmLang = 4; }
        else if (pcSettings.gameLang == "fr") { osdLang = 2u; shsmLang = 1; }
        else if (pcSettings.gameLang == "it") { osdLang = 5u; shsmLang = 2; }
        else if (pcSettings.gameLang == "de") { osdLang = 4u; shsmLang = 3; }
        else if (pcSettings.gameLang == "ja") { osdLang = 0u; shsmLang = 5; }
        else /* "en", "pt", etc. */           { osdLang = 1u; shsmLang = 0; }
        ps2_syscalls::setDefaultOsdLanguage(osdLang);
        ps2SetShsmGameLanguage(shsmLang);
    }
    auto applyPhoneAudioSettings = [&]() {
        ps2AudioSetMasterVolume(pcSettings.masterVolume);
        ps2AudioSetMuted(false);
        ps2_vk_host::setRumbleIntensity(10);
        ps2_vk_host::setAspectMode(pcSettings.gfx.aspectMode);
        ps2_vk_host::setMouseLookConfig(pcSettings.mouseLook, pcSettings.mouseSens, pcSettings.mouseInvertY);
        ps2_vk_host::setKeyBindings(pcSettings.kb);
        ps2SetShsmSkipIntroEnabled(pcSettings.skipIntro);
        g_shsmEnemyStaticToDualSense.store(pcSettings.enemyStaticDs, std::memory_order_relaxed);
#if defined(_WIN32)
        ps2_host::setDualSenseLightbarEnabled(pcSettings.dsLightbar);
        ps2_host::setPhoneCallVolumeLevel(pcSettings.phoneCallVol);
        ps2_host::setPhoneAudioOutputDevice(pcSettings.phoneAudioDevice);
        ps2_host::setVoiceNoteVolumeLevel(pcSettings.voiceNoteVol);
        ps2_host::setVoiceNoteAudioOutputDevice(pcSettings.voiceNoteAudioDevice);
#endif
    };
    applyPhoneAudioSettings();
    const bool benchMode = (std::getenv("PS2X_BENCH_SLOTS") != nullptr);
    if (benchMode)
    {
        if (const char *bRes = std::getenv("PS2X_BENCH_RES"))
            pcSettings.internalResIdx = std::clamp(std::atoi(bRes), 0, 5);
        if (const char *bFps = std::getenv("PS2X_BENCH_FPS"))
            pcSettings.targetFps = sanitizeTargetFps(std::atoi(bFps));
        pcSettings.gfx.vsync = false;
        pcSettings.fullscreen = false;
        ps2SetMtvuProfiling(true);
    }
    auto resolveTargetFps = [&]() -> int {
        if (pcSettings.targetFps <= 0)
            return ps2_vk_host::getMonitorRefreshRate();
        return std::clamp(pcSettings.targetFps, 60, 240);
    };
    syncInternalResToGfx();
    ps2_vk_host::setGameplayFovOffset(static_cast<float>(pcSettings.gameplayFovOffset));
    if (m_eeScheduler)
    {
        m_eeScheduler->setTargetFps(resolveTargetFps());
    }

    if (pcSettings.windowResIdx > 0)
    {
        ps2_vk_host::setWindowResolution(kWinResW[pcSettings.windowResIdx], kWinResH[pcSettings.windowResIdx]);
    }
    if (pcSettings.fullscreen)
    {
        ps2_vk_host::setBorderlessFullscreen(true);
    }

    ps2_vk::GSVkBackend *vkBackendPtr = nullptr;
    {
        const char *backendEnv = std::getenv("PS2X_GS_BACKEND");
        const bool wantCpu = (backendEnv && std::strcmp(backendEnv, "cpu") == 0);
        if (!wantCpu)
        {
            int gsScale = pcSettings.gfx.internalScale;
            if (const char *scaleEnv = std::getenv("PS2X_GS_SCALE"))
            {
                const int parsed = std::atoi(scaleEnv);
                if (parsed >= 1 && parsed <= 4)
                {
                    gsScale = parsed;
                    pcSettings.gfx.internalScale = parsed;
                }
            }
            auto vkBackend = std::make_unique<ps2_vk::GSVkBackend>(gsScale);
            vkBackend->applyGraphicsConfig(pcSettings.gfx);
            if (vkBackend->initVk(ps2_vk_host::getWindow()))
            {
                vkBackendPtr = vkBackend.get();
                g_activeVkBackend.store(vkBackendPtr, std::memory_order_release);
                m_gs.setRasterBackend(std::move(vkBackend));
            }
        }
    }

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    const std::string defaultSaveStatePath = []() -> std::string {
        if (const char *envPath = std::getenv("PS2X_SAVESTATE_PATH"); envPath && envPath[0] != '\0')
            return std::string(envPath);
        return "savestate_slot0.bin";
    }();

    int pendingStateOp = 0; // 0=none, 1=save, 2=load
    int pendingSlotIdx = 0;
    int activeSaveSlot = 0;
    std::string pendingStatePath;
    ps2_vk::ToastOverlay toastOverlay{};
    double stateToastUntil = 0.0;

    bool showPerfOverlay = pcSettings.showPerfHud;
    bool showSaveMenu = false;
    bool showPcGfxMenu = false;
    int pcMenuTab = 0; // 0 = OPTIONS (game), 1 = GRAPHICS (PC), 2 = AUDIO (PC), 3 = CONTROLS (PC), 4 = ACCESSIBILITY (PC)
    int pcGfxSelectedRow = 0;
    int pcGfxScrollTop = 0;
    int pcAudioSelectedRow = 0;
    int pcCtrlSelectedRow = 0;
    int pcCtrlScrollTop = 0;
    int pcRebindRow = -1; // >= 0 when waiting for key/mouse press to rebind action
    int pcAccSelectedRow = 0;
    const auto appStartSteady = std::chrono::steady_clock::now();
    bool skipIntroFinished = false;
    double nextSkipIntroPulseT = 0.0;
    bool skipIntroHoldActive = false;
    std::vector<std::string> audioOutputDevices;
    bool dsAudioConnectedCached = false;
    std::string defaultWinAudioDevCached;
    auto refreshAudioOutputDevices = [&]() {
        audioOutputDevices.clear();
        audioOutputDevices.push_back("");     // AUTO (DUALSENSE / WIN DEFAULT)
        audioOutputDevices.push_back("MAIN"); // WIN DEFAULT
#if defined(_WIN32)
        dsAudioConnectedCached = ps2_host::isDualSenseAudioConnected();
        defaultWinAudioDevCached = ps2_host::getDefaultWindowsAudioDeviceNameUtf8();
        const auto devs = ps2_host::listAudioOutputDevicesUtf8();
        for (const auto &d : devs)
        {
            if (!d.empty() && d != "MAIN" && d != "AUTO")
                audioOutputDevices.push_back(d);
        }
#endif
        if (!pcSettings.phoneAudioDevice.empty() && pcSettings.phoneAudioDevice != "MAIN")
        {
            if (std::find(audioOutputDevices.begin(), audioOutputDevices.end(), pcSettings.phoneAudioDevice) == audioOutputDevices.end())
                audioOutputDevices.push_back(pcSettings.phoneAudioDevice);
        }
        if (!pcSettings.voiceNoteAudioDevice.empty() && pcSettings.voiceNoteAudioDevice != "MAIN")
        {
            if (std::find(audioOutputDevices.begin(), audioOutputDevices.end(), pcSettings.voiceNoteAudioDevice) == audioOutputDevices.end())
                audioOutputDevices.push_back(pcSettings.voiceNoteAudioDevice);
        }
    };
    auto setPcMenuTab = [&](int tab) {
        pcMenuTab = std::clamp(tab, 0, 4);
        showPcGfxMenu = (pcMenuTab != 0);
        if (pcMenuTab == 2)
            refreshAudioOutputDevices();
    };
    double pcGfxCloseReleaseUntil = 0.0;
    double pcGfxNextNavRepeat = 0.0;
    bool pcGfxPrevGpUp = false, pcGfxPrevGpDown = false, pcGfxPrevGpLeft = false, pcGfxPrevGpRight = false;
    bool pcGfxPrevGpCross = false, pcGfxPrevGpCircle = false, pcGfxPrevGpR1 = false, pcGfxPrevGpL1 = false;
    bool pcGfxDirty = false;
    double pcGfxSavedBannerUntil = 0.0;

    auto readShsmActiveScreenId = [&](bool *outStartGameScreen = nullptr,
                                      bool *outYesNoScreen = nullptr,
                                      bool *outCameraPhotoScreen = nullptr,
                                      bool *outGestureScreen = nullptr) -> int32_t {
        if (outStartGameScreen) *outStartGameScreen = false;
        if (outYesNoScreen) *outYesNoScreen = false;
        if (outCameraPhotoScreen) *outCameraPhotoScreen = false;
        if (outGestureScreen) *outGestureScreen = false;
        const uint8_t *ram = m_memory.getRDRAM();
        if (!ram)
            return -1;
        uint32_t uiMgr = 0u;
        std::memcpy(&uiMgr, ram + 0x445FDCu, sizeof(uiMgr));
        if (uiMgr < 0x00100000u || (uiMgr + 0x2220u) >= PS2_RAM_SIZE)
            return -1;

        auto scanFlags = [&](int32_t sid) {
            if (sid == 20 && outStartGameScreen) *outStartGameScreen = true; // UI_StartGame.xaml
            if (sid == 52 && outYesNoScreen) *outYesNoScreen = true; // UI_YesNo.xaml
            if ((sid == 11 || sid == 12) && outCameraPhotoScreen) *outCameraPhotoScreen = true; // UI_CameraPhoto / TakePhoto
            if ((sid == 56 || sid == 57 || sid == 58) && outGestureScreen) *outGestureScreen = true; // UI_PS2Gestures / TTGrabGestures
        };

        // Check HUD/prompt stack vector at uiMgr + 0x7D4..0x7D8 (stride 0x28, screenId at +0x20)
        {
            uint32_t hBegin = 0u, hEnd = 0u;
            std::memcpy(&hBegin, ram + uiMgr + 0x7D4u, sizeof(hBegin));
            std::memcpy(&hEnd, ram + uiMgr + 0x7D8u, sizeof(hEnd));
            if (hBegin >= 0x00100000u && hEnd > hBegin && hEnd < PS2_RAM_SIZE && ((hEnd - hBegin) % 0x28u) == 0u)
            {
                const uint32_t hCount = std::min<uint32_t>((hEnd - hBegin) / 0x28u, 32u);
                for (uint32_t i = 0u; i < hCount; ++i)
                {
                    int32_t sid = -1;
                    std::memcpy(&sid, ram + hBegin + i * 0x28u + 0x20u, sizeof(sid));
                    scanFlags(sid);
                }
            }
        }

        // Active screen stack vector at uiMgr + 0x2208 (stride 0x28, screenId at +0x20)
        uint32_t vecBegin = 0u, vecEnd = 0u;
        std::memcpy(&vecBegin, ram + uiMgr + 0x220Cu, sizeof(vecBegin));
        std::memcpy(&vecEnd, ram + uiMgr + 0x2210u, sizeof(vecEnd));
        int32_t foundMenuId = -1;
        if (vecBegin >= 0x00100000u && vecEnd > vecBegin && vecEnd < PS2_RAM_SIZE && ((vecEnd - vecBegin) % 0x28u) == 0u)
        {
            const uint32_t count = std::min<uint32_t>((vecEnd - vecBegin) / 0x28u, 32u);
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t entry = vecBegin + i * 0x28u;
                int32_t sid = -1;
                std::memcpy(&sid, ram + entry + 0x20u, sizeof(sid));
                scanFlags(sid);
                if (sid == 26 || sid == 44)
                    return sid; // Prioritize Options screens (Main Menu Options / In-Game Options)
                if (sid == 24 || sid == 38 || sid == 39)
                    foundMenuId = sid;
            }
        }
        if (foundMenuId >= 0)
            return foundMenuId;

        // Fallback: pause menu active flag at uiMgr + 0xBCC + 0xC
        uint32_t pauseActive = 0u;
        std::memcpy(&pauseActive, ram + uiMgr + 0xBD8u, sizeof(pauseActive));
        if (pauseActive != 0u)
            return 38;
        return -1;
    };

    struct ShsmUiBtn
    {
        float nx0 = 0.0f, ny0 = 0.0f, nx1 = 0.0f, ny1 = 0.0f;
        bool focused = false;
    };
    auto readShsmScreenButtons = [&](int32_t sid, std::vector<ShsmUiBtn> &outBtns, int &outFocusedIdx) {
        outBtns.clear();
        outFocusedIdx = -1;
        if (sid < 0 || sid >= 80)
            return;
        const uint8_t *ram = m_memory.getRDRAM();
        if (!ram)
            return;
        uint32_t uiMgr = 0u;
        std::memcpy(&uiMgr, ram + 0x445FDCu, sizeof(uiMgr));
        if (uiMgr < 0x00100000u || (uiMgr + 0x2220u) >= PS2_RAM_SIZE)
            return;
        const uint32_t vecOff = 0x151Cu + static_cast<uint32_t>(sid) * 0x28u;
        uint32_t vb = 0u, ve = 0u;
        std::memcpy(&vb, ram + uiMgr + vecOff, sizeof(vb));
        std::memcpy(&ve, ram + uiMgr + vecOff + 4u, sizeof(ve));
        if (vb < 0x00100000u || ve <= vb || ve >= PS2_RAM_SIZE || ((ve - vb) & 3u) != 0u)
            return;
        const uint32_t count = std::min<uint32_t>((ve - vb) / 4u, 256u);
        for (uint32_t i = 0u; i < count; ++i)
        {
            uint32_t w = 0u;
            std::memcpy(&w, ram + vb + i * 4u, sizeof(w));
            if (w < 0x00100000u || (w + 0x74u) >= PS2_RAM_SIZE)
                continue;
            uint32_t vtbl = 0u;
            std::memcpy(&vtbl, ram + w + 4u, sizeof(vtbl));
            if (vtbl != 0x569678u) // SH1RButton vtable
                continue;
            uint32_t foc = 0u;
            float px0 = 0.0f, py0 = 0.0f, px1 = 0.0f, py1 = 0.0f;
            std::memcpy(&foc, ram + w + 0x60u, sizeof(foc));
            std::memcpy(&px0, ram + w + 0x64u, sizeof(px0));
            std::memcpy(&py0, ram + w + 0x68u, sizeof(py0));
            std::memcpy(&px1, ram + w + 0x6Cu, sizeof(px1));
            std::memcpy(&py1, ram + w + 0x70u, sizeof(py1));
            if (px1 > px0 && py1 > py0 && px0 >= -64.0f && py0 >= -64.0f && px1 <= 576.0f && py1 <= 512.0f)
            {
                const int idx = static_cast<int>(outBtns.size());
                outBtns.push_back(ShsmUiBtn{px0 / 512.0f, py0 / 448.0f, px1 / 512.0f, py1 / 448.0f, foc != 0u});
                if (foc != 0u)
                    outFocusedIdx = idx;
            }
        }
    };

    struct SaveSlotEntry
    {
        bool exists = false;
        uint64_t sizeBytes = 0u;
        std::string dateStr;
        std::array<char, 64> label{};
    };
    std::array<SaveSlotEntry, 10> saveSlots{};

    auto slotFilePath = [&](int idx) -> std::string {
        if (idx == 0)
            return defaultSaveStatePath;
        return "savestate_slot" + std::to_string(idx) + ".bin";
    };
    auto slotLabelPath = [&](int idx) -> std::string {
        return slotFilePath(idx) + ".txt";
    };
    auto writeSlotLabelFile = [&](int idx, const char *text) {
        std::ofstream ofs(slotLabelPath(idx), std::ios::binary | std::ios::trunc);
        if (ofs && text)
            ofs.write(text, static_cast<std::streamsize>(std::strlen(text)));
    };
    auto refreshSaveSlots = [&]() {
        for (int i = 0; i < 10; ++i)
        {
            SaveSlotEntry &s = saveSlots[static_cast<size_t>(i)];
            const std::string p = slotFilePath(i);
            std::error_code ec;
            s.exists = std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec);
            s.sizeBytes = s.exists ? static_cast<uint64_t>(std::filesystem::file_size(p, ec)) : 0u;
            s.dateStr.clear();
            if (s.exists)
            {
                const auto ftime = std::filesystem::last_write_time(p, ec);
                if (!ec)
                {
                    const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        ftime - decltype(ftime)::clock::now() + std::chrono::system_clock::now());
                    const std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
                    std::tm tmLocal{};
                    if (localtime_s(&tmLocal, &tt) == 0)
                    {
                        char tbuf[32]{};
                        std::snprintf(tbuf, sizeof(tbuf), "%02d/%02d/%04d %02d:%02d:%02d",
                                      tmLocal.tm_mday, tmLocal.tm_mon + 1, tmLocal.tm_year + 1900,
                                      tmLocal.tm_hour, tmLocal.tm_min, tmLocal.tm_sec);
                        s.dateStr = tbuf;
                    }
                }
            }
            std::string loadedLabel;
            {
                std::ifstream ifs(slotLabelPath(i), std::ios::binary);
                if (ifs)
                    std::getline(ifs, loadedLabel);
            }
            if (!loadedLabel.empty() && loadedLabel.back() == '\r')
                loadedLabel.pop_back();
            s.label.fill('\0');
            if (!loadedLabel.empty())
            {
                std::snprintf(s.label.data(), s.label.size(), "%s", loadedLabel.c_str());
            }
            else if (s.label[0] == '\0')
            {
                std::snprintf(s.label.data(), s.label.size(), "Ranura %d", i + 1);
            }
        }
    };
    refreshSaveSlots();

    // Performance telemetry state for reworked F3 HUD
    double perfGameFps = 0.0;
    double perfOutputFps = 0.0;
    double perfFrameMs = 0.0;
    float perf1PctLowFps = 0.0f;
    std::vector<float> perfFrameHistMs;
    ps2_host::HostSysPerfSample perfSys{};
    auto perfWindowStart = std::chrono::steady_clock::now();
    uint32_t perfFrameAccum = 0u;

    auto nextFrameTime = std::chrono::steady_clock::now();
    // Optional automated 10-slot benchmark state (ONLY active when PS2X_BENCH_SLOTS is set)
    int benchSlot = 0;
    int benchEndSlot = 10;
    if (benchMode)
    {
        if (const char *onlyS = std::getenv("PS2X_BENCH_ONLY_SLOT"))
        {
            benchSlot = std::clamp(std::atoi(onlyS), 0, 9);
            benchEndSlot = benchSlot + 1;
        }
    }
    int benchStage = 0; // 0=boot-wait, 1=load-slot, 2=wait-load, 3=warmupA, 4=measureA, 5=toggle-light, 6=warmupB, 7=measureB
    auto benchT0 = std::chrono::steady_clock::now();
    uint64_t benchStartVsync = 0u;
    uint32_t benchFrames = 0u;
    double benchRenderMsSum = 0.0;
    std::ofstream benchOut;
    if (benchMode)
    {
        const char *outPath = std::getenv("PS2X_BENCH_OUT");
        benchOut.open(outPath ? outPath : "bench_results.txt", std::ios::trunc);
        benchOut << "slot,phase,res,targetFps,vps,fps,renderMs,vif1Ms,gif3Ms,eeWaitMs,draws,verts\n";
        benchOut.flush();
    }
#if defined(_WIN32)
    struct ScopedWinTimer1ms
    {
        ScopedWinTimer1ms() { timeBeginPeriod(1u); }
        ~ScopedWinTimer1ms() { timeEndPeriod(1u); }
    } scopedWinTimer1ms;
#endif

    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        ps2_vk_host::pollEvents();

        if (benchMode && vkBackendPtr)
        {
            const auto nowB = std::chrono::steady_clock::now();
            const double secB = std::chrono::duration<double>(nowB - benchT0).count();
            if (benchStage == 0)
            {
                if (secB >= 1.5)
                {
                    benchStage = 1;
                    benchT0 = nowB;
                }
            }
            else if (benchStage == 1)
            {
                if (benchSlot >= benchEndSlot)
                {
                    ps2SetSyntheticPadMask(0u);
                    ps2SetMtvuProfiling(false);
                    benchOut.close();
                    requestStop();
                    break;
                }
                if (!saveSlots[benchSlot].exists)
                {
                    ++benchSlot;
                }
                else if (pendingStateOp == 0)
                {
                    activeSaveSlot = benchSlot;
                    pendingSlotIdx = benchSlot;
                    pendingStateOp = 2;
                    pendingStatePath = slotFilePath(benchSlot);
                    m_eeScheduler->requestStatePause(false);
                    benchStage = 2;
                    benchT0 = nowB;
                }
            }
            else if (benchStage == 2)
            {
                if (pendingStateOp == 0 && secB >= 0.1)
                {
                    benchStage = 3;
                    benchT0 = nowB;
                }
            }
            else if (benchStage == 3 || benchStage == 6)
            {
                if (secB >= 0.45)
                {
                    uint64_t d1, d2, d3, d4, s1, s2, s3, s4;
                    ps2ConsumeMtvuProfile(d1, d2, d3, d4);
                    ps2ConsumeSubProfile(s1, s2, s3, s4);
                    benchStartVsync = m_eeScheduler->currentVSyncTick();
                    benchFrames = 0u;
                    benchRenderMsSum = 0.0;
                    benchT0 = nowB;
                    benchStage = (benchStage == 3) ? 4 : 7;
                }
            }
            else if (benchStage == 4 || benchStage == 7)
            {
                const double stageDur = (benchStage == 7 && std::getenv("PS2X_TRACE_PHONE_AUDIO") != nullptr) ? 20.0 : 1.40;
                if (secB >= stageDur)
                {
                    const uint64_t curVs = m_eeScheduler->currentVSyncTick();
                    const double vps = static_cast<double>(curVs - benchStartVsync) / secB;
                    const double fps = static_cast<double>(benchFrames) / secB;
                    const double avgRen = (benchFrames > 0u) ? (benchRenderMsSum / static_cast<double>(benchFrames)) : 0.0;
                    uint64_t vif1Ns = 0u, gif3Ns = 0u, eeWaitNs = 0u, flips = 0u;
                    ps2ConsumeMtvuProfile(vif1Ns, gif3Ns, eeWaitNs, flips);
                    uint64_t vu1Ns = 0u, gif1Ns = 0u, jitBlocks = 0u, interpSteps = 0u;
                    ps2ConsumeSubProfile(vu1Ns, gif1Ns, jitBlocks, interpSteps);
                    const double fDiv = std::max(1.0, static_cast<double>(flips));
                    const double vif1Ms = (static_cast<double>(vif1Ns) * 1e-6) / fDiv;
                    const double vu1Ms = (static_cast<double>(vu1Ns) * 1e-6) / fDiv;
                    const double gif1Ms = (static_cast<double>(gif1Ns) * 1e-6) / fDiv;
                    const double gif3Ms = (static_cast<double>(gif3Ns) * 1e-6) / fDiv;
                    const double eeWaitMs = (static_cast<double>(eeWaitNs) * 1e-6) / fDiv;
                    const ps2_vk::VkPerfStats st = vkBackendPtr->getPerfStats();
                    const double gameFps = (static_cast<double>(flips) * 0.5) / secB;
                    char lineBuf[340];
                    std::snprintf(lineBuf, sizeof(lineBuf), "%d,%s,%ux%u,%d,%.1f,%.1f,%.1f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu,%u,%u\n",
                                  benchSlot, (benchStage == 4) ? "A_init" : "B_toggle",
                                  st.dispW, st.dispH, resolveTargetFps(),
                                  vps, gameFps, fps, avgRen, vif1Ms, vu1Ms, gif1Ms, gif3Ms, eeWaitMs,
                                  static_cast<unsigned long long>(jitBlocks / std::max<uint64_t>(1u, flips)),
                                  static_cast<unsigned long long>(interpSteps / std::max<uint64_t>(1u, flips)),
                                  st.batchesPerFrame, st.vertsPerFrame);
                    benchOut << lineBuf;
                    benchOut.flush();
                    std::cout << "[BENCH] " << lineBuf << std::flush;

                    if (benchStage == 4)
                    {
                        uint16_t padMask = 0x1000u; // PAD_TRIANGLE = flashlight toggle in SH:SM PS2
                        if (const char *padEnv = std::getenv("PS2X_BENCH_PAD"))
                            padMask = static_cast<uint16_t>(std::strtoul(padEnv, nullptr, 0));
                        ps2SetSyntheticPadMask(padMask);
                        benchStage = 5;
                        benchT0 = nowB;
                    }
                    else
                    {
                        ++benchSlot;
                        benchStage = 1;
                        benchT0 = nowB;
                    }
                }
            }
            else if (benchStage == 5)
            {
                if (secB >= 0.12)
                {
                    ps2SetSyntheticPadMask(0u);
                    benchStage = 6;
                    benchT0 = nowB;
                }
            }
        }

        // Update real-game FPS, 1% Low, frametime graph, and CPU/RAM telemetry every 350ms
        {
            const auto nowPerf = std::chrono::steady_clock::now();
            const double elapsedSec = std::chrono::duration<double>(nowPerf - perfWindowStart).count();
            if (elapsedSec >= 0.35)
            {
                if (vkBackendPtr)
                {
                    const uint32_t realF = vkBackendPtr->consumeRealGameFrameCount();
                    perfGameFps = static_cast<double>(realF) / elapsedSec;
                    perfOutputFps = static_cast<double>(perfFrameAccum) / elapsedSec;
                    perfFrameMs = (perfGameFps > 0.1) ? (1000.0 / perfGameFps) : 0.0;
                    float avgHistMs = 0.0f;
                    vkBackendPtr->copyGameFrameTimeHistory(perfFrameHistMs, perf1PctLowFps, avgHistMs);
                    ps2_host::sampleProcessPerf(perfSys);
                }
                perfWindowStart = nowPerf;
                perfFrameAccum = 0u;
            }
        }

        // Hotkeys: F11 / Alt+Enter fullscreen; F3 perf HUD; F4 PC Graphics; F5 savestates; F7 quick-load
        if (ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_F11) ||
            (ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_ENTER) &&
             (ps2_vk_host::isKeyDown(ps2_vk_host::KEY_LEFT_ALT) || ps2_vk_host::isKeyDown(ps2_vk_host::KEY_RIGHT_ALT))))
        {
            ps2_vk_host::toggleBorderlessFullscreen();
            pcSettings.fullscreen = ps2_vk_host::isBorderlessFullscreen();
            savePcSettings();
        }
        if (ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_F3))
        {
            showPerfOverlay = !showPerfOverlay;
            pcSettings.showPerfHud = showPerfOverlay;
            savePcSettings();
        }
        if (ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_F4))
        {
            if (pcMenuTab == 0)
            {
                setPcMenuTab(1);
                showSaveMenu = false;
            }
            else
            {
                setPcMenuTab(0);
                pcGfxCloseReleaseUntil = ps2_vk_host::getTime() + 0.20;
            }
        }
        if (ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_F5))
        {
            showSaveMenu = !showSaveMenu;
            if (showSaveMenu)
            {
                setPcMenuTab(0);
                refreshSaveSlots();
            }
        }
        if (showSaveMenu && ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_ESCAPE))
        {
            showSaveMenu = false;
            pcGfxCloseReleaseUntil = ps2_vk_host::getTime() + 0.22;
        }

        // Detect SH:SM active UI screen (11/12=CameraPhoto, 20=StartGame, 24=MainMenu, 26/44=Options, 38/39=Pause, 52=YesNo, 56/57/58=Gestures)
        bool isShsmStartGameScreen = false;
        bool isShsmYesNoScreen = false;
        bool isShsmCameraPhotoScreen = false;
        bool isShsmGestureScreen = false;
        const int32_t activeUiScreenId = readShsmActiveScreenId(&isShsmStartGameScreen, &isShsmYesNoScreen, &isShsmCameraPhotoScreen, &isShsmGestureScreen);
        ps2_vk_host::setShsmStartGameScreenActive(isShsmStartGameScreen);
        ps2_vk_host::setShsmYesNoScreenActive(isShsmYesNoScreen);
        ps2_vk_host::setShsmCameraPhotoActive(isShsmCameraPhotoScreen);
        ps2_vk_host::setShsmGestureActive(isShsmGestureScreen);
        {
            static const bool s_traceStartScreen = (std::getenv("PS2X_TRACE_START_SCREEN") != nullptr);
            static const bool s_traceYesNo = (std::getenv("PS2X_TRACE_YESNO") != nullptr) || s_traceStartScreen;
            static bool s_prevStartGameScreen = false;
            static bool s_prevYesNoScreen = false;
            static bool s_prevCamScreen = false;
            if (s_traceStartScreen && isShsmStartGameScreen != s_prevStartGameScreen)
            {
                s_prevStartGameScreen = isShsmStartGameScreen;
                std::printf("[SHSM:START_SCREEN] active=%d\n", isShsmStartGameScreen ? 1 : 0);
                std::fflush(stdout);
            }
            if (s_traceYesNo && isShsmYesNoScreen != s_prevYesNoScreen)
            {
                s_prevYesNoScreen = isShsmYesNoScreen;
                std::printf("[SHSM:YESNO] active=%d\n", isShsmYesNoScreen ? 1 : 0);
                std::fflush(stdout);
            }
            if (s_traceYesNo && isShsmCameraPhotoScreen != s_prevCamScreen)
            {
                s_prevCamScreen = isShsmCameraPhotoScreen;
                std::printf("[SHSM:CAM_PHOTO] active=%d\n", isShsmCameraPhotoScreen ? 1 : 0);
                std::fflush(stdout);
            }
        }
        const bool isShsmOptionsScreen = (activeUiScreenId == 26 || activeUiScreenId == 44);
        const bool isShsmMenuScreen = isShsmOptionsScreen || (activeUiScreenId == 24 || activeUiScreenId == 38 || activeUiScreenId == 39);

        // Mouse Look capture + Skip Intro Logos
        {
            const bool focusedNow = ps2_vk_host::isWindowFocused();
            const bool isShsmPointerActive = ps2_vk_host::isShsmPointerCursorActive();
            ps2_vk_host::setMouseLookCaptured(pcSettings.mouseLook && !isShsmPointerActive && !isShsmStartGameScreen && !showSaveMenu && !showPcGfxMenu && !isShsmMenuScreen && focusedNow);

            if (!benchMode && pcSettings.skipIntro && !skipIntroFinished)
            {
                const double upSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - appStartSteady).count();
                if (isShsmMenuScreen || ps2HasShsmReachedTitleLoop() || upSec > 18.0)
                {
                    if (skipIntroHoldActive)
                    {
                        ps2SetSyntheticPadMask(0u);
                        skipIntroHoldActive = false;
                    }
                    skipIntroFinished = true;
                }
                else if (upSec >= 0.8)
                {
                    const double nowT = ps2_vk_host::getTime();
                    if (nowT >= nextSkipIntroPulseT)
                    {
                        skipIntroHoldActive = !skipIntroHoldActive;
                        ps2SetSyntheticPadMask(skipIntroHoldActive ? 0x4008u : 0u); // Cross + Start
                        nextSkipIntroPulseT = nowT + (skipIntroHoldActive ? 0.08 : 0.16);
                    }
                }
            }
        }

        // Controller & Keyboard navigation for PC Graphics menu (integrated with Main Menu / Pause Options)
        {
            const double nowT = ps2_vk_host::getTime();
            const bool gpAvail = ps2_vk_host::isGamepadAvailable(0);
            const float lx = gpAvail ? ps2_vk_host::getGamepadAxis(0, ps2_vk_host::GP_AXIS_LEFT_X) : 0.0f;
            const float ly = gpAvail ? ps2_vk_host::getGamepadAxis(0, ps2_vk_host::GP_AXIS_LEFT_Y) : 0.0f;
            const bool gpUp = gpAvail && (ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_DPAD_UP) || ly < -0.55f);
            const bool gpDown = gpAvail && (ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_DPAD_DOWN) || ly > 0.55f);
            const bool gpLeft = gpAvail && (ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_DPAD_LEFT) || lx < -0.55f);
            const bool gpRight = gpAvail && (ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_DPAD_RIGHT) || lx > 0.55f);
            const bool gpCross = gpAvail && ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_CROSS);
            const bool gpCircle = gpAvail && ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_CIRCLE);
            const bool gpR1 = gpAvail && ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_R1);
            const bool gpL1 = gpAvail && ps2_vk_host::isGamepadButtonDown(0, ps2_vk_host::GP_BTN_L1);

            const bool r1Pressed = gpR1 && !pcGfxPrevGpR1;
            const bool l1Pressed = gpL1 && !pcGfxPrevGpL1;
            const bool crossPressed = gpCross && !pcGfxPrevGpCross;
            const bool circlePressed = gpCircle && !pcGfxPrevGpCircle;

            if (pcMenuTab == 0 && !showSaveMenu && isShsmOptionsScreen)
            {
                if (r1Pressed || ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_TAB))
                {
                    setPcMenuTab(1);
                    pcGfxNextNavRepeat = nowT + 0.25;
                    ps2_vk_host::requestGameUiSound(5); // AFX_UINavigateSelect
                }
                else if (l1Pressed)
                {
                    setPcMenuTab(4);
                    pcGfxNextNavRepeat = nowT + 0.25;
                    ps2_vk_host::requestGameUiSound(5); // AFX_UINavigateSelect
                }
            }
            else if (pcMenuTab != 0)
            {
                constexpr int kNumGfxRows = 19;
                constexpr int kNumAudioRows = 7;
                constexpr int kNumKbBinds = 19;
                constexpr int kNumCtrlRows = 3 + kNumKbBinds + 1; // 3 mouse/intro + 19 binds + Reset
                constexpr int kNumAccRows = 3;
                auto getKbSlotPtr = [&](int bindIdx) -> int * {
                    ps2_vk_host::KeyBindings &k = pcSettings.kb;
                    switch (bindIdx)
                    {
                    case 0:  return &k.moveUp;
                    case 1:  return &k.moveDown;
                    case 2:  return &k.moveLeft;
                    case 3:  return &k.moveRight;
                    case 4:  return &k.sprint;
                    case 5:  return &k.slowWalk;
                    case 6:  return &k.interact;
                    case 7:  return &k.interactAlt;
                    case 8:  return &k.interactAlt2;
                    case 9:  return &k.flashlight;
                    case 10: return &k.lookBehind;
                    case 11: return &k.phone;
                    case 12: return &k.zoom;
                    case 13: return &k.phoneUp;
                    case 14: return &k.phoneDown;
                    case 15: return &k.phoneLeft;
                    case 16: return &k.phoneRight;
                    case 17: return &k.pause;
                    case 18: return &k.cancel;
                    default: return nullptr;
                    }
                };
                auto stepPcGfxRow = [&](int row, int dir) {
                    bool changed = false;
                    switch (row)
                    {
                    case 0: // Fullscreen
                        pcSettings.fullscreen = !pcSettings.fullscreen;
                        ps2_vk_host::setBorderlessFullscreen(pcSettings.fullscreen);
                        changed = true;
                        break;
                    case 1: // Window Resolution
                        pcSettings.windowResIdx = (pcSettings.windowResIdx + dir + 4) % 4;
                        ps2_vk_host::setWindowResolution(kWinResW[pcSettings.windowResIdx], kWinResH[pcSettings.windowResIdx]);
                        changed = true;
                        break;
                    case 2: // Internal Resolution Preset
                        pcSettings.internalResIdx = (pcSettings.internalResIdx + dir + 6) % 6;
                        syncInternalResToGfx();
                        changed = true;
                        break;
                    case 3: // Aspect Ratio (16:9, 4:3, Stretch, 21:9, 32:9)
                        pcSettings.gfx.aspectMode = (pcSettings.gfx.aspectMode + dir + 5) % 5;
                        ps2_vk_host::setAspectMode(pcSettings.gfx.aspectMode);
                        changed = true;
                        break;
                    case 4: // Gameplay FOV (outside clinic)
                        pcSettings.gameplayFovOffset = std::clamp(pcSettings.gameplayFovOffset + dir * 5, -15, 35);
                        ps2_vk_host::setGameplayFovOffset(static_cast<float>(pcSettings.gameplayFovOffset));
                        changed = true;
                        break;
                    case 5: // Max FPS (AUTO / 60..240)
                    {
                        int idx = 0;
                        for (int k = 0; k < 7; ++k)
                            if (kFpsPresets[k] == pcSettings.targetFps) idx = k;
                        idx = std::clamp(idx + dir, 0, 6);
                        pcSettings.targetFps = kFpsPresets[idx];
                        if (m_eeScheduler)
                            m_eeScheduler->setTargetFps(resolveTargetFps());
                        changed = true;
                        break;
                    }
                    case 6: // VSync
                        pcSettings.gfx.vsync = !pcSettings.gfx.vsync;
                        changed = true;
                        break;
                    case 7: // Texture Filtering
                        pcSettings.gfx.texFilterMode = (pcSettings.gfx.texFilterMode + dir + 3) % 3;
                        changed = true;
                        break;
                    case 8: // Anisotropic Filtering
                    {
                        static constexpr int kAnisoVals[4] = {1, 4, 8, 16};
                        int idx = 1;
                        for (int k = 0; k < 4; ++k)
                            if (kAnisoVals[k] == pcSettings.gfx.anisoLevel) idx = k;
                        idx = std::clamp(idx + dir, 0, 3);
                        pcSettings.gfx.anisoLevel = kAnisoVals[idx];
                        changed = true;
                        break;
                    }
                    case 9: // FXAA
                        pcSettings.gfx.fxaa = !pcSettings.gfx.fxaa;
                        changed = true;
                        break;
                    case 10: // Shadow Softness (OFF / LOW / HIGH)
                        pcSettings.gfx.shadowSoftness = (pcSettings.gfx.shadowSoftness + dir + 3) % 3;
                        changed = true;
                        break;
                    case 11: // Static Filter (0..10)
                        pcSettings.gfx.staticFilterLevel = std::clamp(pcSettings.gfx.staticFilterLevel + dir, 0, 10);
                        changed = true;
                        break;
                    case 12: // CAS Sharpness
                        pcSettings.gfx.casSharpness = std::clamp(std::round((pcSettings.gfx.casSharpness + dir * 0.10f) * 10.0f) / 10.0f, 0.0f, 1.0f);
                        changed = true;
                        break;
                    case 13: // Gamma
                        pcSettings.gfx.gamma = std::clamp(std::round((pcSettings.gfx.gamma + dir * 0.05f) * 20.0f) / 20.0f, 0.80f, 1.30f);
                        changed = true;
                        break;
                    case 14: // Contrast (0.80..1.30)
                        pcSettings.gfx.contrast = std::clamp(std::round((pcSettings.gfx.contrast + dir * 0.05f) * 20.0f) / 20.0f, 0.80f, 1.30f);
                        changed = true;
                        break;
                    case 15: // Saturation (0.50..1.50)
                        pcSettings.gfx.saturation = std::clamp(std::round((pcSettings.gfx.saturation + dir * 0.10f) * 10.0f) / 10.0f, 0.50f, 1.50f);
                        changed = true;
                        break;
                    case 16: // Color Temp (-1.0..+1.0, step 0.2)
                        pcSettings.gfx.colorTemp = std::clamp(std::round((pcSettings.gfx.colorTemp + dir * 0.20f) * 5.0f) / 5.0f, -1.0f, 1.0f);
                        changed = true;
                        break;
                    case 17: // Perf HUD
                        showPerfOverlay = !showPerfOverlay;
                        pcSettings.showPerfHud = showPerfOverlay;
                        changed = true;
                        break;
                    case 18: // Reset Defaults
                        pcSettings = PcAppSettings{};
                        syncInternalResToGfx();
                        applyPhoneAudioSettings();
                        showPerfOverlay = pcSettings.showPerfHud;
                        ps2_vk_host::setGameplayFovOffset(static_cast<float>(pcSettings.gameplayFovOffset));
                        if (m_eeScheduler)
                            m_eeScheduler->setTargetFps(resolveTargetFps());
                        ps2_vk_host::setBorderlessFullscreen(pcSettings.fullscreen);
                        ps2_vk_host::setWindowResolution(kWinResW[pcSettings.windowResIdx], kWinResH[pcSettings.windowResIdx]);
                        changed = true;
                        break;
                    default:
                        break;
                    }
                    if (changed)
                    {
                        pcGfxDirty = true;
                        ps2_vk_host::requestGameUiSound(5);
                    }
                };
                auto stepPcAudioRow = [&](int row, int dir) {
                    bool changed = false;
                    auto cycleDevice = [&](std::string &targetDev) {
                        if (audioOutputDevices.empty())
                            refreshAudioOutputDevices();
                        const int n = static_cast<int>(audioOutputDevices.size());
                        if (n > 0)
                        {
                            int idx = 0;
                            for (int k = 0; k < n; ++k)
                            {
                                if (audioOutputDevices[static_cast<size_t>(k)] == targetDev)
                                {
                                    idx = k;
                                    break;
                                }
                            }
                            idx = (idx + dir + n) % n;
                            targetDev = audioOutputDevices[static_cast<size_t>(idx)];
                            applyPhoneAudioSettings();
                            changed = true;
                        }
                    };
                    switch (row)
                    {
                    case 0: // Master Volume (0..10)
                        pcSettings.masterVolume = std::clamp(pcSettings.masterVolume + dir, 0, 10);
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    case 1: // Phone Audio Out
                        cycleDevice(pcSettings.phoneAudioDevice);
                        break;
                    case 2: // Phone Call Vol (0..10)
                        pcSettings.phoneCallVol = std::clamp(pcSettings.phoneCallVol + dir, 0, 10);
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    case 3: // Voice Note Out
                        cycleDevice(pcSettings.voiceNoteAudioDevice);
                        break;
                    case 4: // Voice Note Vol (0..10)
                        pcSettings.voiceNoteVol = std::clamp(pcSettings.voiceNoteVol + dir, 0, 10);
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    case 5: // Refresh Devices
                        refreshAudioOutputDevices();
                        ps2_vk_host::requestGameUiSound(5);
                        break;
                    case 6: // Reset Audio
                        pcSettings.masterVolume = 10;
                        pcSettings.phoneAudioDevice.clear();
                        pcSettings.phoneCallVol = 5;
                        pcSettings.voiceNoteAudioDevice.clear();
                        pcSettings.voiceNoteVol = 5;
                        refreshAudioOutputDevices();
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    default:
                        break;
                    }
                    if (changed)
                    {
                        pcGfxDirty = true;
                        ps2_vk_host::requestGameUiSound(5);
                    }
                };
                auto stepPcAccRow = [&](int row, int dir) {
                    (void)dir;
                    bool changed = false;
                    switch (row)
                    {
                    case 0: // DualSense Lightbar
                        pcSettings.dsLightbar = !pcSettings.dsLightbar;
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    case 1: // Enemy Alarm (DualSense)
                        pcSettings.enemyStaticDs = !pcSettings.enemyStaticDs;
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    case 2: // Reset Accessibility
                        pcSettings.dsLightbar = true;
                        pcSettings.enemyStaticDs = true;
                        applyPhoneAudioSettings();
                        changed = true;
                        break;
                    default:
                        break;
                    }
                    if (changed)
                    {
                        pcGfxDirty = true;
                        ps2_vk_host::requestGameUiSound(5);
                    }
                };
                auto stepPcCtrlRow = [&](int row, int dir) {
                    bool changed = false;
                    if (row == 0) { pcSettings.mouseSens = std::clamp(pcSettings.mouseSens + dir, 1, 10); applyPhoneAudioSettings(); changed = true; }
                    else if (row == 1) { pcSettings.mouseInvertY = !pcSettings.mouseInvertY; applyPhoneAudioSettings(); changed = true; }
                    else if (row == 2) { pcSettings.skipIntro = !pcSettings.skipIntro; ps2SetShsmSkipIntroEnabled(pcSettings.skipIntro); changed = true; }
                    else if (row >= 3 && row < 3 + kNumKbBinds)
                    {
                        pcRebindRow = row - 3;
                        ps2_vk_host::requestGameUiSound(5);
                        return;
                    }
                    else if (row == 3 + kNumKbBinds)
                    {
                        pcSettings.mouseLook = true;
                        pcSettings.mouseSens = 5;
                        pcSettings.mouseInvertY = false;
                        pcSettings.skipIntro = false;
                        pcSettings.kb = ps2_vk_host::KeyBindings{};
                        pcRebindRow = -1;
                        applyPhoneAudioSettings();
                        changed = true;
                    }
                    if (changed)
                    {
                        pcGfxDirty = true;
                        ps2_vk_host::requestGameUiSound(5);
                    }
                };

                if (pcMenuTab == 3 && pcRebindRow >= 0)
                {
                    if (ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_F4) || ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_ESCAPE))
                    {
                        pcRebindRow = -1;
                        ps2_vk_host::requestGameUiSound(5);
                    }
                    else if (int captured = ps2_vk_host::pollAnyRebindInput(); captured != 0)
                    {
                        if (int *slot = getKbSlotPtr(pcRebindRow))
                        {
                            *slot = captured;
                            ps2_vk_host::setKeyBindings(pcSettings.kb);
                            pcGfxDirty = true;
                            ps2_vk_host::requestGameUiSound(5);
                        }
                        pcRebindRow = -1;
                    }
                }
                else
                {

                const bool navUp = (gpUp && (!pcGfxPrevGpUp || nowT >= pcGfxNextNavRepeat)) ||
                                   ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_UP) ||
                                   ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_W);
                const bool navDown = (gpDown && (!pcGfxPrevGpDown || nowT >= pcGfxNextNavRepeat)) ||
                                     ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_DOWN) ||
                                     ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_S);
                const bool navLeft = (gpLeft && (!pcGfxPrevGpLeft || nowT >= pcGfxNextNavRepeat)) ||
                                     ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_LEFT) ||
                                     ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_A);
                const bool navRight = (gpRight && (!pcGfxPrevGpRight || nowT >= pcGfxNextNavRepeat)) ||
                                      ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_RIGHT) ||
                                      ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_D);
                const bool navActivate = crossPressed ||
                                         ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_ENTER) ||
                                         ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_SPACE);
                const bool navTabNext = r1Pressed || ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_TAB);
                const bool navTabPrev = l1Pressed;
                const bool navClose = circlePressed || ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_ESCAPE);

                if (navTabNext)
                {
                    if (pcMenuTab < 4)
                        setPcMenuTab(pcMenuTab + 1);
                    else if (isShsmOptionsScreen)
                    {
                        setPcMenuTab(0);
                        pcGfxCloseReleaseUntil = nowT + 0.22;
                    }
                    else
                        setPcMenuTab(1);
                    ps2_vk_host::requestGameUiSound(5);
                }
                else if (navTabPrev)
                {
                    if (pcMenuTab > 1)
                        setPcMenuTab(pcMenuTab - 1);
                    else if (isShsmOptionsScreen)
                    {
                        setPcMenuTab(0);
                        pcGfxCloseReleaseUntil = nowT + 0.22;
                    }
                    else
                        setPcMenuTab(4);
                    ps2_vk_host::requestGameUiSound(5);
                }
                else if (navClose)
                {
                    setPcMenuTab(0);
                    pcGfxCloseReleaseUntil = nowT + 0.22;
                    ps2_vk_host::requestGameUiSound(5);
                }
                else if (pcMenuTab == 1)
                {
                    if (navUp)
                    {
                        pcGfxSelectedRow = (pcGfxSelectedRow + kNumGfxRows - 1) % kNumGfxRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpUp) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navDown)
                    {
                        pcGfxSelectedRow = (pcGfxSelectedRow + 1) % kNumGfxRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpDown) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navLeft && pcGfxSelectedRow != (kNumGfxRows - 1))
                    {
                        stepPcGfxRow(pcGfxSelectedRow, -1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpLeft) ? 0.24 : 0.10);
                    }
                    else if (navRight && pcGfxSelectedRow != (kNumGfxRows - 1))
                    {
                        stepPcGfxRow(pcGfxSelectedRow, +1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpRight) ? 0.24 : 0.10);
                    }
                    else if (navActivate)
                    {
                        stepPcGfxRow(pcGfxSelectedRow, +1);
                    }
                }
                else if (pcMenuTab == 2)
                {
                    if (navUp)
                    {
                        pcAudioSelectedRow = (pcAudioSelectedRow + kNumAudioRows - 1) % kNumAudioRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpUp) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navDown)
                    {
                        pcAudioSelectedRow = (pcAudioSelectedRow + 1) % kNumAudioRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpDown) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navLeft && pcAudioSelectedRow < 5)
                    {
                        stepPcAudioRow(pcAudioSelectedRow, -1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpLeft) ? 0.24 : 0.10);
                    }
                    else if (navRight && pcAudioSelectedRow < 5)
                    {
                        stepPcAudioRow(pcAudioSelectedRow, +1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpRight) ? 0.24 : 0.10);
                    }
                    else if (navActivate)
                    {
                        stepPcAudioRow(pcAudioSelectedRow, +1);
                    }
                }
                else if (pcMenuTab == 3)
                {
                    if (navUp)
                    {
                        pcCtrlSelectedRow = (pcCtrlSelectedRow + kNumCtrlRows - 1) % kNumCtrlRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpUp) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navDown)
                    {
                        pcCtrlSelectedRow = (pcCtrlSelectedRow + 1) % kNumCtrlRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpDown) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navLeft && pcCtrlSelectedRow < 3)
                    {
                        stepPcCtrlRow(pcCtrlSelectedRow, -1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpLeft) ? 0.24 : 0.10);
                    }
                    else if (navRight && pcCtrlSelectedRow < 3)
                    {
                        stepPcCtrlRow(pcCtrlSelectedRow, +1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpRight) ? 0.24 : 0.10);
                    }
                    else if (navActivate)
                    {
                        stepPcCtrlRow(pcCtrlSelectedRow, +1);
                    }
                }
                else if (pcMenuTab == 4)
                {
                    if (navUp)
                    {
                        pcAccSelectedRow = (pcAccSelectedRow + kNumAccRows - 1) % kNumAccRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpUp) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navDown)
                    {
                        pcAccSelectedRow = (pcAccSelectedRow + 1) % kNumAccRows;
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpDown) ? 0.24 : 0.11);
                        ps2_vk_host::requestGameUiSound(1);
                    }
                    else if (navLeft && pcAccSelectedRow < 2)
                    {
                        stepPcAccRow(pcAccSelectedRow, -1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpLeft) ? 0.24 : 0.10);
                    }
                    else if (navRight && pcAccSelectedRow < 2)
                    {
                        stepPcAccRow(pcAccSelectedRow, +1);
                        pcGfxNextNavRepeat = nowT + ((!pcGfxPrevGpRight) ? 0.24 : 0.10);
                    }
                    else if (navActivate)
                    {
                        stepPcAccRow(pcAccSelectedRow, +1);
                    }
                }
                } // end !rebind capture
            }

            pcGfxPrevGpUp = gpUp;
            pcGfxPrevGpDown = gpDown;
            pcGfxPrevGpLeft = gpLeft;
            pcGfxPrevGpRight = gpRight;
            pcGfxPrevGpCross = gpCross;
            pcGfxPrevGpCircle = gpCircle;
            pcGfxPrevGpR1 = gpR1;
            pcGfxPrevGpL1 = gpL1;
            ps2_vk_host::setUiCapturingPad(showPcGfxMenu || showSaveMenu || (nowT < pcGfxCloseReleaseUntil));
        }

        if (pcGfxDirty && vkBackendPtr)
        {
            vkBackendPtr->applyGraphicsConfig(pcSettings.gfx);
            savePcSettings();
            pcGfxDirty = false;
            pcGfxSavedBannerUntil = ps2_vk_host::getTime() + 1.8;
        }
        if (pendingStateOp == 0 && ps2_vk_host::isKeyPressed(ps2_vk_host::KEY_F7))
        {
            showSaveMenu = false;
            pendingStateOp = 2;
            pendingSlotIdx = activeSaveSlot;
            pendingStatePath = slotFilePath(activeSaveSlot);
            m_eeScheduler->requestStatePause(false);
        }

        if (pendingStateOp != 0 && m_eeScheduler->isPausedForState())
        {
            std::string errMsg;
            bool ok = false;
            const std::string slotLabel = saveSlots[static_cast<size_t>(pendingSlotIdx)].label.data();
            if (pendingStateOp == 1)
            {
                ok = saveFullStateOnMainThread(*this, vkBackendPtr, pendingStatePath, errMsg);
                if (ok)
                    writeSlotLabelFile(pendingSlotIdx, slotLabel.c_str());
                refreshSaveSlots();
                toastOverlay.text = ok
                    ? ("Guardado: Ranura " + std::to_string(pendingSlotIdx + 1) + " (" + slotLabel + ")")
                    : ("Error guardar: " + errMsg);
                toastOverlay.r = ok ? 80 : 255;
                toastOverlay.g = ok ? 235 : 95;
                toastOverlay.b = ok ? 120 : 95;
                toastOverlay.a = 255;
            }
            else if (pendingStateOp == 2)
            {
                ok = loadFullStateOnMainThread(*this, vkBackendPtr, pendingStatePath, errMsg);
                toastOverlay.text = ok
                    ? ("Cargado: Ranura " + std::to_string(pendingSlotIdx + 1) + " (" + slotLabel + ")")
                    : ("Error cargar: " + errMsg);
                toastOverlay.r = ok ? 90 : 255;
                toastOverlay.g = ok ? 210 : 95;
                toastOverlay.b = ok ? 255 : 95;
                toastOverlay.a = 255;
            }
            stateToastUntil = ps2_vk_host::getTime() + 2.5;
            pendingStateOp = 0;
            pendingStatePath.clear();
            m_eeScheduler->resumeFromStatePause();
        }

        toastOverlay.active = (!toastOverlay.text.empty() && ps2_vk_host::getTime() < stateToastUntil);
        updateShsmDualSensePhoneVoiceMask(m_memory.getRDRAM());

        if (vkBackendPtr)
        {
            m_gs.latchHostPresentationFrame();
            std::function<void()> uiFn = [&]() {
                if (m_debugUiInitialized && m_debugUiDrawCallback)
                {
                    m_debugUiDrawCallback(*this, m_debugUiUserData);
                }
#if defined(PS2X_ENABLE_DEBUG_UI)
                if (showPerfOverlay)
                {
                    const ps2_vk::VkPerfStats st = vkBackendPtr->getPerfStats();
                    ImFont *hudFont = vkBackendPtr->getUiFont() ? vkBackendPtr->getUiFont() : ImGui::GetFont();
                    ImDrawList *dl = ImGui::GetForegroundDrawList();

                    const int effTgtFps = resolveTargetFps();
                    const double tgtFpsD = static_cast<double>(effTgtFps);
                    const bool pausedState = showSaveMenu || (m_eeScheduler && m_eeScheduler->isPausedForState());

                    const bool isGood = (perfGameFps >= tgtFpsD * 0.94);
                    const bool isWarn = (perfGameFps >= tgtFpsD * 0.75);
                    const ImU32 colAccent = pausedState ? IM_COL32(160, 185, 220, 255)
                                          : (isGood ? IM_COL32(82, 232, 128, 255)
                                          : (isWarn ? IM_COL32(255, 208, 72, 255)
                                                    : IM_COL32(255, 92, 92, 255)));
                    const ImU32 colText     = IM_COL32(236, 242, 250, 255);
                    const ImU32 colMuted    = IM_COL32(150, 168, 192, 255);
                    const ImU32 colDim      = IM_COL32(118, 134, 158, 255);
                    const ImU32 colCyan     = IM_COL32(95, 215, 255, 255);

                    const char *langCode = pcSettings.gameLang.c_str();
                    const bool isEn = (std::strcmp(langCode, "en") == 0);
                    const bool isFr = (std::strcmp(langCode, "fr") == 0);
                    const bool isDe = (std::strcmp(langCode, "de") == 0);
                    const bool isIt = (std::strcmp(langCode, "it") == 0);
                    const bool isPt = (std::strcmp(langCode, "pt") == 0);
                    const bool isJa = (std::strcmp(langCode, "ja") == 0);

                    const char *lblNative = isEn ? "Native" : (isFr ? "Natif" : (isDe ? "Nativ" : (isJa ? "ネイティブ" : "Nativa")));
                    const char *lblPaused = isEn ? "PAUSED" : (isFr ? "PAUSE" : (isDe ? "PAUSE" : (isIt ? "PAUSA" : (isJa ? "一時停止" : "PAUSA"))));
                    const char *lblFooter = isEn ? "F3 Hide  ·  F4 PC Settings  ·  F5 States  ·  F7 Load"
                                          : isFr ? "F3 Masquer  ·  F4 Options PC  ·  F5 États  ·  F7 Charger"
                                          : isDe ? "F3 Ausbl.  ·  F4 PC-Optionen  ·  F5 Stände  ·  F7 Laden"
                                          : isIt ? "F3 Nascondi  ·  F4 Opzioni PC  ·  F5 Stati  ·  F7 Carica"
                                          : isPt ? "F3 Ocultar  ·  F4 Opções PC  ·  F5 Estados  ·  F7 Carregar"
                                          : isJa ? "F3 非表示  ·  F4 PC設定  ·  F5 ステート  ·  F7 読込"
                                                 : "F3 Ocultar  ·  F4 Opciones PC  ·  F5 Estados  ·  F7 Cargar";

                    std::string gpuShort = st.gpuName.empty() ? "GPU" : st.gpuName;
                    if (gpuShort.rfind("NVIDIA GeForce ", 0) == 0) gpuShort.erase(0, 15);
                    else if (gpuShort.rfind("AMD Radeon ", 0) == 0) gpuShort.erase(0, 4);

                    char fpsMainBuf[32]{};
                    std::snprintf(fpsMainBuf, sizeof(fpsMainBuf), "%.0f FPS", perfGameFps);

                    char fpsSubBuf[48]{};
                    if (pausedState)
                        std::snprintf(fpsSubBuf, sizeof(fpsSubBuf), "%s", lblPaused);
                    else
                        std::snprintf(fpsSubBuf, sizeof(fpsSubBuf), "/ %d", effTgtFps);

                    char rightRow1Buf[64]{};
                    std::snprintf(rightRow1Buf, sizeof(rightRow1Buf), "1%% Low: %.0f  ·  %.1f ms",
                                  perf1PctLowFps, perfFrameMs);

                    char row3Buf[96]{};
                    std::snprintf(row3Buf, sizeof(row3Buf), "GPU: %.1f ms  ·  CPU: %.0f%%  ·  RAM: %u MB  ·  VSync: %s",
                                  st.frameRenderMs, perfSys.cpuPercent, perfSys.ramMb,
                                  pcSettings.gfx.vsync ? "ON" : "OFF");

                    const bool sameRes = (st.dispW == st.swapW && st.dispH == st.swapH) || st.dispW == 0u;
                    char row4Buf[160]{};
                    if (sameRes)
                        std::snprintf(row4Buf, sizeof(row4Buf), "%s  ·  %ux%u  ·  %s",
                                      gpuShort.c_str(), st.swapW, st.swapH, lblNative);
                    else
                        std::snprintf(row4Buf, sizeof(row4Buf), "%s  ·  %ux%u -> %ux%u",
                                      gpuShort.c_str(), st.dispW, st.dispH, st.swapW, st.swapH);

                    const float szHero   = 22.0f;
                    const float szSub    = 14.5f;
                    const float szMeta   = 13.5f;
                    const float szRow4   = 13.0f;
                    const float szFooter = 11.5f;

                    const ImVec2 heroSz = hudFont->CalcTextSizeA(szHero, FLT_MAX, 0.0f, fpsMainBuf);
                    const ImVec2 subSz  = fpsSubBuf[0] ? hudFont->CalcTextSizeA(szSub, FLT_MAX, 0.0f, fpsSubBuf) : ImVec2(0.0f, 0.0f);
                    const ImVec2 r1Sz   = hudFont->CalcTextSizeA(szSub, FLT_MAX, 0.0f, rightRow1Buf);
                    const ImVec2 r3Sz   = hudFont->CalcTextSizeA(szMeta, FLT_MAX, 0.0f, row3Buf);
                    const ImVec2 r4Sz   = hudFont->CalcTextSizeA(szRow4, FLT_MAX, 0.0f, row4Buf);
                    const ImVec2 ftrSz  = hudFont->CalcTextSizeA(szFooter, FLT_MAX, 0.0f, lblFooter);

                    const float padX = 12.0f;
                    const float padY = 10.0f;
                    const float row1W = heroSz.x + (subSz.x > 0.0f ? (8.0f + subSz.x) : 0.0f) + 20.0f + r1Sz.x;
                    const float innerW = std::max({310.0f, row1W, r3Sz.x, r4Sz.x, ftrSz.x});
                    const float cardW = innerW + padX * 2.0f;
                    const float graphH = 26.0f;
                    const float cardH = padY + heroSz.y + 6.0f + graphH + 7.0f + r3Sz.y + 4.0f + r4Sz.y + 5.0f + ftrSz.y + padY;

                    const ImVec2 p0(14.0f, 14.0f);
                    const ImVec2 p1(p0.x + cardW, p0.y + cardH);

                    dl->AddRectFilled(p0, p1, IM_COL32(10, 14, 22, 206), 6.0f);
                    dl->AddRect(p0, p1, IM_COL32(110, 165, 225, 92), 6.0f, 0, 1.0f);

                    float y = p0.y + padY;
                    // Row 1: Real FPS + optional FG / cap + 1% Low + frame time
                    dl->AddText(hudFont, szHero, ImVec2(p0.x + padX, y), colAccent, fpsMainBuf);
                    if (fpsSubBuf[0])
                    {
                        dl->AddText(hudFont, szSub, ImVec2(p0.x + padX + heroSz.x + 8.0f, y + (heroSz.y - subSz.y) * 0.62f), colMuted, fpsSubBuf);
                    }
                    dl->AddText(hudFont, szSub, ImVec2(p1.x - padX - r1Sz.x, y + (heroSz.y - r1Sz.y) * 0.60f), colText, rightRow1Buf);
                    y += heroSz.y + 6.0f;

                    // Row 2: Live Frametime Sparkline Graph (0..33.3 ms, dashed-feel 16.7 ms guide)
                    const ImVec2 g0(p0.x + padX, y);
                    const ImVec2 g1(p1.x - padX, y + graphH);
                    dl->AddRectFilled(g0, g1, IM_COL32(6, 9, 15, 218), 3.0f);
                    dl->AddRect(g0, g1, IM_COL32(80, 110, 150, 55), 3.0f, 0, 1.0f);
                    const float y60 = g1.y - (16.667f / 33.333f) * graphH;
                    dl->AddLine(ImVec2(g0.x + 1.0f, y60), ImVec2(g1.x - 1.0f, y60), IM_COL32(150, 175, 210, 62), 1.0f);

                    const size_t totalHist = perfFrameHistMs.size();
                    if (totalHist >= 2u)
                    {
                        const size_t showN = std::min<size_t>(totalHist, 90u);
                        const size_t startIdx = totalHist - showN;
                        const float gw = g1.x - g0.x - 4.0f;
                        const float gh = graphH - 4.0f;
                        const float stepX = gw / static_cast<float>(std::max<size_t>(1u, showN - 1u));
                        for (size_t i = 1u; i < showN; ++i)
                        {
                            const float v0 = std::clamp(perfFrameHistMs[startIdx + i - 1u], 0.0f, 33.333f);
                            const float v1 = std::clamp(perfFrameHistMs[startIdx + i], 0.0f, 33.333f);
                            const ImVec2 a(g0.x + 2.0f + stepX * static_cast<float>(i - 1u), g1.y - 2.0f - (v0 / 33.333f) * gh);
                            const ImVec2 b(g0.x + 2.0f + stepX * static_cast<float>(i),      g1.y - 2.0f - (v1 / 33.333f) * gh);
                            dl->AddLine(a, b, colAccent, 1.5f);
                        }
                    }
                    y += graphH + 7.0f;

                    // Row 3: GPU render ms · CPU % · RAM MB · VSync
                    dl->AddText(hudFont, szMeta, ImVec2(p0.x + padX, y), colText, row3Buf);
                    y += r3Sz.y + 4.0f;

                    // Row 4: GPU short name · Resolution · Tech
                    dl->AddText(hudFont, szRow4, ImVec2(p0.x + padX, y), colMuted, row4Buf);
                    y += r4Sz.y + 5.0f;

                    // Row 5: Compact localized shortcuts footer
                    dl->AddText(hudFont, szFooter, ImVec2(p0.x + padX, y), colDim, lblFooter);
                }

                if (showSaveMenu)
                {
                    const ImGuiViewport *mvp = ImGui::GetMainViewport();
                    ImGui::SetNextWindowPos(mvp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
                    ImGui::SetNextWindowSize(ImVec2(760.0f, 0.0f), ImGuiCond_Always);
                    if (ImGui::Begin("Gestor de Estados (10 Ranuras)##f5_savestates", &showSaveMenu,
                                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings))
                    {
                        ImGui::TextUnformatted("Guarda y carga hasta 10 partes distintas del juego.");
                        ImGui::SameLine();
                        ImGui::TextDisabled("  ([F5] Cerrar  |  [F7] Carga rapida: Ranura %d)", activeSaveSlot + 1);
                        ImGui::Separator();

                        constexpr ImGuiTableFlags kTblFlags =
                            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
                        if (ImGui::BeginTable("save_slots_tbl", 4, kTblFlags))
                        {
                            ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 58.0f);
                            ImGui::TableSetupColumn("Nombre", ImGuiTableColumnFlags_WidthFixed, 220.0f);
                            ImGui::TableSetupColumn("Estado guardado", ImGuiTableColumnFlags_WidthStretch);
                            ImGui::TableSetupColumn("Acciones", ImGuiTableColumnFlags_WidthFixed, 210.0f);
                            ImGui::TableHeadersRow();

                            for (int i = 0; i < 10; ++i)
                            {
                                SaveSlotEntry &slot = saveSlots[static_cast<size_t>(i)];
                                ImGui::PushID(i);
                                ImGui::TableNextRow();

                                ImGui::TableNextColumn();
                                if (i == activeSaveSlot)
                                    ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.0f, 1.0f), "> %2d", i + 1);
                                else
                                    ImGui::Text("  %2d", i + 1);

                                ImGui::TableNextColumn();
                                ImGui::SetNextItemWidth(-1.0f);
                                if (ImGui::InputText("##lbl", slot.label.data(), slot.label.size()))
                                {
                                    if (slot.exists)
                                        writeSlotLabelFile(i, slot.label.data());
                                }

                                ImGui::TableNextColumn();
                                if (slot.exists)
                                {
                                    const double mb = static_cast<double>(slot.sizeBytes) / (1024.0 * 1024.0);
                                    ImGui::TextColored(ImVec4(0.55f, 0.95f, 0.65f, 1.0f), "%s (%.1f MB)",
                                                       slot.dateStr.empty() ? "Guardado" : slot.dateStr.c_str(), mb);
                                }
                                else
                                {
                                    ImGui::TextDisabled("Vacio");
                                }

                                ImGui::TableNextColumn();
                                if (ImGui::Button("Guardar", ImVec2(64.0f, 0.0f)) && pendingStateOp == 0)
                                {
                                    activeSaveSlot = i;
                                    pendingSlotIdx = i;
                                    pendingStateOp = 1;
                                    pendingStatePath = slotFilePath(i);
                                    m_eeScheduler->requestStatePause(true);
                                    showSaveMenu = false;
                                }
                                ImGui::SameLine();
                                ImGui::BeginDisabled(!slot.exists || pendingStateOp != 0);
                                if (ImGui::Button("Cargar", ImVec2(62.0f, 0.0f)))
                                {
                                    activeSaveSlot = i;
                                    pendingSlotIdx = i;
                                    pendingStateOp = 2;
                                    pendingStatePath = slotFilePath(i);
                                    m_eeScheduler->requestStatePause(false);
                                    showSaveMenu = false;
                                }
                                ImGui::SameLine();
                                if (ImGui::Button("Borrar", ImVec2(58.0f, 0.0f)))
                                {
                                    std::error_code ec;
                                    std::filesystem::remove(slotFilePath(i), ec);
                                    std::filesystem::remove(slotLabelPath(i), ec);
                                    refreshSaveSlots();
                                }
                                ImGui::EndDisabled();

                                ImGui::PopID();
                            }
                            ImGui::EndTable();
                        }
                    }
                    ImGui::End();
                }

                // Native Silent Hill: Shattered Memories Options Integration (Royal Blue / Light Gray / Amber Gold)
                if (!showSaveMenu && (isShsmOptionsScreen || showPcGfxMenu))
                {
                    const ps2_vk::VkPerfStats st = vkBackendPtr->getPerfStats();
                    const float vx = st.presentX;
                    const float vy = st.presentY;
                    const float vw = (st.presentW > 64.0f) ? st.presentW : static_cast<float>(st.swapW);
                    const float vh = (st.presentH > 64.0f) ? st.presentH : static_cast<float>(st.swapH);

                    // Exact SH:SM OPTIONS box coordinates inside the 16:9 game viewport (pixel-aligned to UI_InGameOptions)
                    const float boxX0 = vx + vw * 0.265f;
                    const float boxX1 = vx + vw * 0.735f;
                    const float boxW = boxX1 - boxX0;
                    const float headerY0 = vy + vh * 0.168f;
                    const float headerY1 = vy + vh * 0.232f;
                    const float headerH = headerY1 - headerY0;
                    const float bodyY0 = headerY1;
                    const float bodyY1 = vy + vh * 0.916f;
                    const float bodyH = bodyY1 - bodyY0;
                    const float footerY0 = bodyY1;
                    const float footerY1 = vy + vh * 0.992f;
                    const float footerH = footerY1 - footerY0;

                    // Authentic SH:SM palette sampled from UI_InGameOptions / UI_Options
                    const ImU32 kColBarBg      = IM_COL32(212, 214, 218, 255);
                    const ImU32 kColBodyBg     = IM_COL32(20, 48, 134, 255);
                    const ImU32 kColBodySubtle = IM_COL32(16, 40, 114, 255);
                    const ImU32 kColDarkBlue   = IM_COL32(18, 42, 118, 255);
                    const ImU32 kColMutedBlue  = IM_COL32(102, 116, 152, 255);
                    const ImU32 kColAmber      = IM_COL32(222, 168, 52, 255);
                    const ImU32 kColWhite      = IM_COL32(244, 246, 250, 255);
                    const ImU32 kColDimSeg     = IM_COL32(62, 92, 174, 255);
                    const ImU32 kColDivider    = IM_COL32(168, 174, 186, 255);

                    ImFont *font = vkBackendPtr->getUiFont() ? vkBackendPtr->getUiFont() : ImGui::GetFont();
                    const float hdrFontSz = std::clamp(headerH * 0.56f, 16.0f, 38.0f);
                    const float rowFontSz = std::clamp(bodyH / 20.5f, 15.0f, 32.0f);
                    const float ftrFontSz = std::clamp(footerH * 0.46f, 14.0f, 30.0f);

                    ImDrawList *dl = ImGui::GetForegroundDrawList();
                    const ImVec2 mousePos = ImGui::GetIO().MousePos;
                    const bool mouseClicked = ImGui::IsMouseClicked(0);

                    auto drawCenteredText = [&](float x0, float y0, float x1, float y1, float sz, ImU32 col, const char *txt) {
                        float useSz = sz;
                        const float maxW = std::max(16.0f, (x1 - x0) - 8.0f);
                        ImVec2 tsz = font->CalcTextSizeA(useSz, FLT_MAX, 0.0f, txt);
                        if (tsz.x > maxW && tsz.x > 1.0f)
                        {
                            useSz *= (maxW / tsz.x);
                            tsz = font->CalcTextSizeA(useSz, FLT_MAX, 0.0f, txt);
                        }
                        const float tx = x0 + ((x1 - x0) - tsz.x) * 0.5f;
                        const float ty = y0 + ((y1 - y0) - tsz.y) * 0.5f;
                        dl->AddText(font, useSz, ImVec2(tx, ty), col, txt);
                    };
                    static ImVec2 s_prevOptMouse(-1.0f, -1.0f);
                    const bool optMouseMoved = (s_prevOptMouse.x >= 0.0f) &&
                                               (std::fabs(mousePos.x - s_prevOptMouse.x) > 0.5f || std::fabs(mousePos.y - s_prevOptMouse.y) > 0.5f);
                    s_prevOptMouse = mousePos;
                    const float descBandH = bodyH * 0.095f;
                    const float descY0 = bodyY1 - descBandH;
                    auto drawOptionDescBar = [&](float padX, const char *desc) {
                        dl->AddLine(ImVec2(boxX0 + padX * 0.6f, descY0), ImVec2(boxX1 - padX * 0.6f, descY0), IM_COL32(80, 120, 200, 110), 1.0f);
                        if (desc && desc[0] != '\0')
                            drawCenteredText(boxX0 + padX * 0.6f, descY0 + 2.0f, boxX1 - padX * 0.6f, bodyY1 - 2.0f, rowFontSz * 0.78f, IM_COL32(196, 212, 245, 255), desc);
                    };

                    // 1) Native 5-Tab Header Bar seamlessly replacing the game's "OPTIONS" top bar
                    const float tabW = boxW / 5.0f;
                    const float tabX1 = boxX0 + tabW;
                    const float tabX2 = boxX0 + tabW * 2.0f;
                    const float tabX3 = boxX0 + tabW * 3.0f;
                    const float tabX4 = boxX0 + tabW * 4.0f;
                    dl->AddRectFilled(ImVec2(boxX0, headerY0), ImVec2(boxX1, headerY1), kColBarBg);
                    dl->AddLine(ImVec2(tabX1, headerY0 + headerH * 0.20f), ImVec2(tabX1, headerY1 - headerH * 0.20f), kColDivider, 1.5f);
                    dl->AddLine(ImVec2(tabX2, headerY0 + headerH * 0.20f), ImVec2(tabX2, headerY1 - headerH * 0.20f), kColDivider, 1.5f);
                    dl->AddLine(ImVec2(tabX3, headerY0 + headerH * 0.20f), ImVec2(tabX3, headerY1 - headerH * 0.20f), kColDivider, 1.5f);
                    dl->AddLine(ImVec2(tabX4, headerY0 + headerH * 0.20f), ImVec2(tabX4, headerY1 - headerH * 0.20f), kColDivider, 1.5f);

                    const bool hovGameTab  = (mousePos.x >= boxX0 && mousePos.x < tabX1 && mousePos.y >= headerY0 && mousePos.y <= headerY1);
                    const bool hovGfxTab   = (mousePos.x >= tabX1 && mousePos.x < tabX2 && mousePos.y >= headerY0 && mousePos.y <= headerY1);
                    const bool hovAudioTab = (mousePos.x >= tabX2 && mousePos.x < tabX3 && mousePos.y >= headerY0 && mousePos.y <= headerY1);
                    const bool hovCtrlTab  = (mousePos.x >= tabX3 && mousePos.x < tabX4 && mousePos.y >= headerY0 && mousePos.y <= headerY1);
                    const bool hovAccTab   = (mousePos.x >= tabX4 && mousePos.x <= boxX1 && mousePos.y >= headerY0 && mousePos.y <= headerY1);
                    if (mouseClicked && hovGameTab && pcMenuTab != 0)
                    {
                        setPcMenuTab(0);
                        pcGfxCloseReleaseUntil = ps2_vk_host::getTime() + 0.20;
                        ps2_vk_host::requestGameUiSound(5);
                    }
                    else if (mouseClicked && hovGfxTab && pcMenuTab != 1)
                    {
                        setPcMenuTab(1);
                        ps2_vk_host::requestGameUiSound(5);
                    }
                    else if (mouseClicked && hovAudioTab && pcMenuTab != 2)
                    {
                        setPcMenuTab(2);
                        ps2_vk_host::requestGameUiSound(5);
                    }
                    else if (mouseClicked && hovCtrlTab && pcMenuTab != 3)
                    {
                        setPcMenuTab(3);
                        ps2_vk_host::requestGameUiSound(5);
                    }
                    else if (mouseClicked && hovAccTab && pcMenuTab != 4)
                    {
                        setPcMenuTab(4);
                        ps2_vk_host::requestGameUiSound(5);
                    }

                    struct PcMenuI18n
                    {
                        const char *tabs[5];
                        const char *gfxRows[19];
                        const char *audioMasterFmt;
                        const char *audioPhoneOut;
                        const char *audioPhoneVolFmt;
                        const char *audioVnOut;
                        const char *audioVnVolFmt;
                        const char *audioEnemyStatic;
                        const char *audioLightbar;
                        const char *audioRefresh;
                        const char *audioReset;
                        const char *accReset;
                        const char *accHelp1;
                        const char *accHelp2;
                        const char *ctrlMouseLook;
                        const char *ctrlMouseSensFmt;
                        const char *ctrlMouseInvertY;
                        const char *ctrlSkipIntro;
                        const char *ctrlReset;
                        const char *ctrlHelp1;
                        const char *ctrlHelp2;
                        const char *valFullscreen;
                        const char *valWindowed;
                        const char *valNative;
                        const char *valDefault;
                        const char *valOnSel;
                        const char *valOffSel;
                        const char *valFxaaOn;
                        const char *valFxaaOff;
                        const char *valOff;
                        const char *valLow;
                        const char *valHigh;
                        const char *valPressX;
                        const char *valRefresh;
                        const char *valRestore;
                        const char *valWinDefault;
                        const char *lblPhoneCalls;
                        const char *lblVoiceNotes;
                        const char *lblAutoDs;
                        const char *lblNoDs;
                        const char *arLabels[5];
                        const char *tfLabels[3];
                        const char *ftrSaved;
                        const char *ftrHint;
                    };
#define SHSM_U8(s) reinterpret_cast<const char *>(u8##s)
                    static const PcMenuI18n kI18nEn = {
                        {"OPTIONS", "GRAPHICS", "AUDIO", "CONTROLS", "ACCESSIBILITY"},
                        {"Display Mode", "Window Size", "Internal Res", "Aspect Ratio", "Gameplay FOV",
                         "Max FPS", "VSync", "Texture Filter", "Anisotropic", "Anti-Aliasing",
                         "Shadow Softness", "Static Filter", "Sharpness (CAS)", "Gamma (PC)",
                         "Contrast", "Saturation", "Color Tone", "Perf HUD (F3)", "Reset Defaults"},
                        "Master Vol (%d)", "Phone Audio Out", "Phone Call Vol (%d)", "Voice Note Out", "Voice Note Vol (%d)",
                        "Enemy Alarm (DS)", "DualSense Lightbar", "Refresh Devices", "Reset Audio",
                        "Reset Accessibility",
                        "Lightbar: OFF without flashlight, ON with flashlight, GREEN while dialing",
                        "Enemy Alarm routes frozen-world enemy spotted alerts to DualSense speaker",
                        "Mouse Look (Cam)", "Mouse Sens (%d)", "Mouse Invert Y", "Skip Intro Logos", "Reset Controls",
                        "Mouse Look maps mouse movement to Right Stick (Flashlight / Camera)",
                        "Press F4 or Pause to release cursor anytime",
                        "[FULLSCREEN]", "[WINDOWED]", "NATIVE", "DEFAULT", "[ON]     OFF", " ON    [OFF]",
                        "[FXAA]   OFF", " FXAA  [OFF]", "OFF", "LOW", "HIGH",
                        "[ PRESS X ]", "REFRESH", "RESTORE", "WIN DEFAULT",
                        "Phone Calls: ", "Voice Notes: ", "Auto DualSense Speaker", "No DualSense",
                        {"16:9 WIDE", "4:3 CLASSIC", "STRETCH", "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIVE", "BILINEAR", "NEAREST"},
                        "SAVED TO pc_settings.ini", "[<- ->] ADJUST    [L1/R1] TABS    [O] BACK"
                    };
                    static const PcMenuI18n kI18nEs = {
                        {SHSM_U8("OPCIONES"), SHSM_U8("GRÁFICOS"), "AUDIO", "CONTROLES", "ACCESIBILIDAD"},
                        {SHSM_U8("Modo de Pantalla"), SHSM_U8("Tamaño Ventana"), SHSM_U8("Res. Interna"), SHSM_U8("Relación Aspecto"), "FOV Gameplay",
                         SHSM_U8("FPS Máximos"), "VSync", "Filtro Texturas", SHSM_U8("Anisotrópico"), "Anti-Aliasing",
                         "Suavizado Sombras", SHSM_U8("Filtro Estática"), "Nitidez (CAS)", "Gamma (PC)",
                         "Contraste", SHSM_U8("Saturación"), "Tono de Color", "HUD Rend. (F3)", "Restablecer"},
                        "Vol. Maestro (%d)", SHSM_U8("Salida Teléfono"), "Vol. Llamadas (%d)", "Salida Notas Voz", "Vol. Notas Voz (%d)",
                        "Alarma Enemigo (DS)", "Barra LED DualSense", "Actualizar Disp.", "Restablecer Audio",
                        "Restablecer Acces.",
                        "Barra LED: apagada sin linterna, encendida con linterna, verde al marcar",
                        SHSM_U8("Alarma Enemigo envía la alerta del mundo congelado al altavoz DualSense"),
                        SHSM_U8("Cámara con Ratón"), SHSM_U8("Sens. Ratón (%d)"), SHSM_U8("Invertir Y Ratón"), "Omitir Intros", "Restablecer Ctrl.",
                        SHSM_U8("Cámara con Ratón asigna el ratón al Stick Derecho (Linterna / Cámara)"),
                        "Pulsa F4 o Pausa para liberar el cursor en cualquier momento",
                        "[PANT. COMPLETA]", "[VENTANA]", "NATIVA", SHSM_U8("ESTÁNDAR"), SHSM_U8("[SÍ]     NO"), SHSM_U8(" SÍ    [NO]"),
                        "[FXAA]   NO", " FXAA  [NO]", "NO", "BAJO", "ALTO",
                        "[ PULSA X ]", "ACTUALIZAR", "RESTAURAR", "PREDET. WIN",
                        "Llamadas: ", "Notas de Voz: ", "Altavoz DualSense Auto", "Sin DualSense",
                        {"16:9 PANOR.", SHSM_U8("4:3 CLÁSICO"), "ESTIRADO", "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIVO", "BILINEAL", "CERCANO"},
                        "GUARDADO EN pc_settings.ini", SHSM_U8("[<- ->] AJUSTAR   [L1/R1] PESTAÑAS   [O] VOLVER")
                    };
                    static const PcMenuI18n kI18nFr = {
                        {"OPTIONS", "GRAPHIQUES", "AUDIO", SHSM_U8("CONTRÔLES"), SHSM_U8("ACCESSIBILITÉ")},
                        {"Mode Affichage", SHSM_U8("Taille Fenêtre"), SHSM_U8("Rés. Interne"), "Format Image", "FOV Jeu",
                         "FPS Max", "VSync", "Filtre Textures", "Anisotrope", SHSM_U8("Anticrénelage"),
                         "Ombres Douces", "Filtre Statique", SHSM_U8("Netteté (CAS)"), "Gamma (PC)",
                         "Contraste", "Saturation", "Teinte Couleur", "HUD Perf (F3)", SHSM_U8("Réinitialiser")},
                        SHSM_U8("Vol. Maître (%d)"), SHSM_U8("Sortie Téléphone"), "Vol. Appels (%d)", "Sortie Notes Voc.", "Vol. Notes Voc. (%d)",
                        "Alarme Ennemi (DS)", "Barre LED DualSense", SHSM_U8("Actualiser Pér."), SHSM_U8("Réinit. Audio"),
                        SHSM_U8("Réinit. Accessib."),
                        SHSM_U8("Barre LED : éteinte sans lampe, allumée avec lampe, verte en numérotant"),
                        SHSM_U8("Alarme Ennemi envoie l'alerte du monde gelé au haut-parleur DualSense"),
                        SHSM_U8("Caméra Souris"), "Sens. Souris (%d)", "Inverser Y Souris", "Passer Intros", SHSM_U8("Réinit. Contrôles"),
                        SHSM_U8("Caméra Souris associe la souris au Stick Droit (Lampe / Caméra)"),
                        SHSM_U8("Appuyez sur F4 ou Pause pour libérer le curseur"),
                        SHSM_U8("[PLEIN ÉCRAN]"), SHSM_U8("[FENÊTRÉ]"), "NATIVE", SHSM_U8("DÉFAUT"), "[OUI]   NON", " OUI  [NON]",
                        "[FXAA]  NON", " FXAA [NON]", "NON", "BAS", "HAUT",
                        "[ APPUYER X ]", "ACTUALISER", "RESTAURER", SHSM_U8("DÉFAUT WIN"),
                        "Appels : ", "Notes Vocales : ", "Haut-parleur DualSense", "Sans DualSense",
                        {"16:9 LARGE", "4:3 CLASSIQUE", SHSM_U8("ÉTIRÉ"), "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIF", SHSM_U8("BILINÉAIRE"), "PROCHE"},
                        SHSM_U8("ENREGISTRÉ DANS pc_settings.ini"), SHSM_U8("[<- ->] RÉGLER    [L1/R1] ONGLETS    [O] RETOUR")
                    };
                    static const PcMenuI18n kI18nDe = {
                        {"OPTIONEN", "GRAFIK", "AUDIO", "STEUERUNG", "BARRIEREFREI."},
                        {"Anzeigemodus", SHSM_U8("Fenstergröße"), SHSM_U8("Interne Aufl."), SHSM_U8("Seitenverhältnis"), "Gameplay-FOV",
                         "Max. FPS", "VSync", "Texturfilter", "Anisotropisch", SHSM_U8("Kantenglättung"),
                         "Weiche Schatten", "Statik-Filter", SHSM_U8("Schärfe (CAS)"), "Gamma (PC)",
                         "Kontrast", SHSM_U8("Sättigung"), "Farbton", "Perf-HUD (F3)", SHSM_U8("Zurücksetzen")},
                        "Gesamt-Vol (%d)", "Telefon-Ausgabe", "Anruf-Vol (%d)", "Sprachnotiz-Ausg.", "Sprachnotiz-Vol (%d)",
                        "Feind-Alarm (DS)", "DualSense-Lichtleiste", SHSM_U8("Geräte aktual."), SHSM_U8("Audio zurücks."),
                        SHSM_U8("Barrierefr. zurücks."),
                        SHSM_U8("Lichtleiste: AUS ohne Lampe, EIN mit Lampe, GRÜN beim Wählen"),
                        "Feind-Alarm sendet Eiswelt-Alarm an den DualSense-Lautsprecher",
                        "Maus-Kamera", "Maus-Empf. (%d)", "Maus Y umkehren", SHSM_U8("Intros überspr."), SHSM_U8("Steuerung zurücks."),
                        "Maus-Kamera belegt den rechten Stick (Taschenlampe / Kamera)",
                        SHSM_U8("F4 oder Pause drücken, um den Cursor freizugeben"),
                        "[VOLLBILD]", "[FENSTER]", "NATIV", "STANDARD", "[EIN]   AUS", " EIN  [AUS]",
                        "[FXAA]  AUS", " FXAA [AUS]", "AUS", "NIEDRIG", "HOCH",
                        SHSM_U8("[ X DRÜCKEN ]"), "AKTUALIS.", SHSM_U8("ZURÜCKS."), "WIN-STANDARD",
                        "Anrufe: ", "Sprachnotizen: ", "Auto DualSense-Lautspr.", "Kein DualSense",
                        {"16:9 BREIT", "4:3 KLASSISCH", "GESTRECKT", "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIV", "BILINEAR", SHSM_U8("NÄCHSTER")},
                        "IN pc_settings.ini GESPEICHERT", SHSM_U8("[<- ->] ÄNDERN    [L1/R1] REITER    [O] ZURÜCK")
                    };
                    static const PcMenuI18n kI18nIt = {
                        {"OPZIONI", "GRAFICA", "AUDIO", "COMANDI", SHSM_U8("ACCESSIBILITÀ")},
                        {SHSM_U8("Modalità Schermo"), "Dim. Finestra", "Ris. Interna", "Proporzioni", "FOV Gioco",
                         "FPS Massimi", "VSync", "Filtro Texture", "Anisotropico", "Anti-Aliasing",
                         "Ombre Morbide", "Filtro Statica", "Nitidezza (CAS)", "Gamma (PC)",
                         "Contrasto", "Saturazione", "Tono Colore", "HUD Perf (F3)", "Ripristina"},
                        "Vol. Master (%d)", "Uscita Telefono", "Vol. Chiamate (%d)", "Uscita Note Voc.", "Vol. Note Voc. (%d)",
                        "Allarme Nemico (DS)", "Barra LED DualSense", "Aggiorna Disp.", "Ripristina Audio",
                        "Ripristina Access.",
                        "Barra LED: spenta senza torcia, accesa con torcia, verde durante chiamata",
                        "Allarme Nemico invia l'allerta del mondo ghiacciato allo speaker DualSense",
                        "Visuale Mouse", "Sens. Mouse (%d)", "Inverti Y Mouse", "Salta Intro", "Ripristina Comandi",
                        "Visuale Mouse assegna il mouse allo Stick Destro (Torcia / Camera)",
                        "Premi F4 o Pausa per rilasciare il cursore in ogni momento",
                        "[SCHERMO INT.]", "[FINESTRA]", "NATIVA", "PREDEF.", SHSM_U8("[SÌ]     NO"), SHSM_U8(" SÌ    [NO]"),
                        "[FXAA]   NO", " FXAA  [NO]", "NO", "BASSO", "ALTO",
                        "[ PREMI X ]", "AGGIORNA", "RIPRISTINA", "PREDEF. WIN",
                        "Chiamate: ", "Note Vocali: ", "Altoparlante DualSense", "Nessun DualSense",
                        {"16:9 WIDE", "4:3 CLASSICO", "ALLUNGATO", "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIVO", "BILINEARE", "VICINO"},
                        "SALVATO IN pc_settings.ini", "[<- ->] REGOLA    [L1/R1] SCHEDE    [O] INDIETRO"
                    };
                    static const PcMenuI18n kI18nPt = {
                        {SHSM_U8("OPÇÕES"), SHSM_U8("GRÁFICOS"), SHSM_U8("ÁUDIO"), "CONTROLES", "ACESSIBILIDADE"},
                        {"Modo de Tela", "Tam. da Janela", "Res. Interna", SHSM_U8("Proporção"), "FOV Gameplay",
                         SHSM_U8("FPS Máximo"), "VSync", "Filtro Textura", SHSM_U8("Anisotrópico"), "Anti-Aliasing",
                         "Sombras Suaves", SHSM_U8("Filtro Estática"), "Nitidez (CAS)", "Gama (PC)",
                         "Contraste", SHSM_U8("Saturação"), "Tom de Cor", "HUD Perf (F3)", "Restaurar"},
                        "Vol. Geral (%d)", SHSM_U8("Saída Telefone"), "Vol. Chamadas (%d)", SHSM_U8("Saída Notas Voz"), "Vol. Notas Voz (%d)",
                        "Alarme Inimigo (DS)", "Barra LED DualSense", "Atualizar Disp.", SHSM_U8("Restaurar Áudio"),
                        "Restaurar Acess.",
                        "Barra LED: desligada sem lanterna, ligada com lanterna, verde ao discar",
                        "Alarme Inimigo envia o alerta do mundo congelado ao falante DualSense",
                        SHSM_U8("Câmera no Mouse"), "Sens. Mouse (%d)", "Inverter Y Mouse", "Pular Intros", "Restaurar Ctrl.",
                        SHSM_U8("Câmera no Mouse mapeia o mouse ao Analógico Direito (Lanterna / Câmera)"),
                        "Pressione F4 ou Pausa para liberar o cursor a qualquer momento",
                        "[TELA CHEIA]", "[JANELA]", "NATIVA", SHSM_U8("PADRÃO"), SHSM_U8("[SIM]   NÃO"), SHSM_U8(" SIM  [NÃO]"),
                        SHSM_U8("[FXAA]  NÃO"), SHSM_U8(" FXAA [NÃO]"), SHSM_U8("NÃO"), "BAIXO", "ALTO",
                        "[ APERTE X ]", "ATUALIZAR", "RESTAURAR", SHSM_U8("PADRÃO WIN"),
                        "Chamadas: ", "Notas de Voz: ", "Alto-falante DualSense", "Sem DualSense",
                        {"16:9 WIDE", SHSM_U8("4:3 CLÁSSICO"), "ESTICADO", "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIVO", "BILINEAR", SHSM_U8("PRÓXIMO")},
                        "SALVO EM pc_settings.ini", "[<- ->] AJUSTAR    [L1/R1] ABAS    [O] VOLTAR"
                    };
                    static const PcMenuI18n kI18nJa = {
                        {SHSM_U8("オプション"), SHSM_U8("グラフィック"), SHSM_U8("オーディオ"), SHSM_U8("操作設定"), SHSM_U8("アクセシビリティ")},
                        {SHSM_U8("表示モード"), SHSM_U8("ウィンドウサイズ"), SHSM_U8("内部解像度"), SHSM_U8("アスペクト比"), SHSM_U8("視野角 (FOV)"),
                         SHSM_U8("最大 FPS"), "VSync", SHSM_U8("テクスチャ"), SHSM_U8("異方性フィルタ"), SHSM_U8("アンチエイリアス"),
                         SHSM_U8("影のぼかし"), SHSM_U8("ノイズフィルタ"), SHSM_U8("シャープ (CAS)"), SHSM_U8("ガンマ (PC)"),
                         SHSM_U8("コントラスト"), SHSM_U8("彩度"), SHSM_U8("色温度"), SHSM_U8("性能HUD (F3)"), SHSM_U8("初期値に戻す")},
                        SHSM_U8("マスター音量 (%d)"), SHSM_U8("通話出力先"), SHSM_U8("通話音量 (%d)"), SHSM_U8("録音出力先"), SHSM_U8("録音音量 (%d)"),
                        SHSM_U8("敵アラーム (DS)"), SHSM_U8("DSライトバー"), SHSM_U8("機器を更新"), SHSM_U8("音声を初期化"),
                        SHSM_U8("設定を初期化"),
                        SHSM_U8("ライトバー: 消灯時はOFF、点灯時はON、ダイヤル時は緑に点灯"),
                        SHSM_U8("敵アラーム: 氷の世界の敵発見アラームをDualSenseスピーカーへ出力"),
                        SHSM_U8("マウス視点操作"), SHSM_U8("マウス感度 (%d)"), SHSM_U8("マウスY軸反転"), SHSM_U8("イントロ省略"), SHSM_U8("操作を初期化"),
                        SHSM_U8("マウス移動を右スティック(ライト/カメラ)に割り当てます"),
                        SHSM_U8("F4 またはポーズでいつでもカーソルを解放できます"),
                        SHSM_U8("[フルスクリーン]"), SHSM_U8("[ウィンドウ]"), SHSM_U8("ネイティブ"), SHSM_U8("標準"), "[ON]     OFF", " ON    [OFF]",
                        "[FXAA]   OFF", " FXAA  [OFF]", "OFF", SHSM_U8("低"), SHSM_U8("高"),
                        SHSM_U8("[ X で実行 ]"), SHSM_U8("更新"), SHSM_U8("初期化"), SHSM_U8("WIN既定"),
                        SHSM_U8("通話: "), SHSM_U8("録音: "), SHSM_U8("DualSenseスピーカー"), SHSM_U8("DualSense未接続"),
                        {"16:9 WIDE", "4:3 CLASSIC", "STRETCH", "21:9 ULTRA", "32:9 SUPER"},
                        {"PS2 NATIVE", "BILINEAR", "NEAREST"},
                        SHSM_U8("pc_settings.ini に保存しました"), SHSM_U8("[<- ->] 変更    [L1/R1] タブ    [O] 戻る")
                    };
#undef SHSM_U8
                    const PcMenuI18n &tr =
                        (pcSettings.gameLang == "es") ? kI18nEs :
                        (pcSettings.gameLang == "fr") ? kI18nFr :
                        (pcSettings.gameLang == "de") ? kI18nDe :
                        (pcSettings.gameLang == "it") ? kI18nIt :
                        (pcSettings.gameLang == "pt") ? kI18nPt :
                        (pcSettings.gameLang == "ja") ? kI18nJa : kI18nEn;

                    const float tabHdrSz = hdrFontSz * 0.68f;
                    const float tabInactiveSz = hdrFontSz * 0.63f;
                    const float tabXs[6] = {boxX0, tabX1, tabX2, tabX3, tabX4, boxX1};
                    const bool tabHovs[5] = {hovGameTab, hovGfxTab, hovAudioTab, hovCtrlTab, hovAccTab};
                    for (int t = 0; t < 5; ++t)
                    {
                        const bool act = (pcMenuTab == t);
                        if (act)
                            dl->AddRectFilled(ImVec2(tabXs[t], headerY1 - 4.0f), ImVec2(tabXs[t + 1], headerY1), kColDarkBlue);
                        float useTabSz = act ? tabHdrSz : tabInactiveSz;
                        const float maxTw = (tabXs[t + 1] - tabXs[t]) - 8.0f;
                        const float tw = font->CalcTextSizeA(useTabSz, FLT_MAX, 0.0f, tr.tabs[t]).x;
                        if (tw > maxTw && tw > 1.0f)
                            useTabSz *= (maxTw / tw);
                        drawCenteredText(tabXs[t], headerY0, tabXs[t + 1], headerY1 - 2.0f,
                                         useTabSz,
                                         (act || tabHovs[t]) ? kColDarkBlue : kColMutedBlue,
                                         tr.tabs[t]);
                    }

                    auto drawSegBar = [&](float vx0, float vy0, float vx1, float vy1, float rH, int filled, bool sel, ImU32 valCol) {
                        const float btnW = rH * 0.65f;
                        drawCenteredText(vx0, vy0, vx0 + btnW, vy1, rowFontSz * 1.10f, valCol, "-");
                        drawCenteredText(vx1 - btnW, vy0, vx1, vy1, rowFontSz * 1.10f, valCol, "+");
                        const float barX0 = vx0 + btnW + 6.0f;
                        const float barX1 = vx1 - btnW - 6.0f;
                        const float segStep = (barX1 - barX0) / 10.0f;
                        const float segW = std::max(3.0f, segStep * 0.58f);
                        const float segY0 = vy0 + rH * 0.25f;
                        const float segY1 = vy1 - rH * 0.25f;
                        for (int s = 0; s < 10; ++s)
                        {
                            const float sx = barX0 + static_cast<float>(s) * segStep + (segStep - segW) * 0.5f;
                            const ImU32 segCol = (s < filled) ? valCol : (sel ? IM_COL32(150, 114, 34, 255) : kColDimSeg);
                            dl->AddRectFilled(ImVec2(sx, segY0), ImVec2(sx + segW, segY1), segCol);
                        }
                    };

                    // 2) Native Royal-Blue Body & Light-Gray Footer when GRAPHICS, AUDIO, or CONTROLS tab is active
                    if (pcMenuTab == 1)
                    {
                        dl->AddRectFilled(ImVec2(boxX0, bodyY0), ImVec2(boxX1, bodyY1), kColBodyBg);
                        dl->AddRectFilled(ImVec2(boxX0, footerY0), ImVec2(boxX1, footerY1), kColBarBg);

                        constexpr int kNumRows = 19;
                        constexpr int kVisRows = 14;
                        const float wheel = ImGui::GetIO().MouseWheel;
                        if (wheel > 0.1f) pcGfxScrollTop = std::max(0, pcGfxScrollTop - 1);
                        else if (wheel < -0.1f) pcGfxScrollTop = std::min(kNumRows - kVisRows, pcGfxScrollTop + 1);
                        if (pcGfxSelectedRow >= kNumRows) pcGfxSelectedRow = kNumRows - 1;
                        if (pcGfxSelectedRow < pcGfxScrollTop) pcGfxScrollTop = pcGfxSelectedRow;
                        if (pcGfxSelectedRow >= pcGfxScrollTop + kVisRows) pcGfxScrollTop = pcGfxSelectedRow - kVisRows + 1;
                        pcGfxScrollTop = std::clamp(pcGfxScrollTop, 0, kNumRows - kVisRows);

                        const float padX = boxW * 0.055f;
                        const float padTop = bodyH * 0.022f;
                        const float padBot = descBandH + bodyH * 0.014f;
                        const float rowH = (bodyH - padTop - padBot) / static_cast<float>(kVisRows);
                        const float labelX = boxX0 + padX;
                        const float valX0 = boxX0 + boxW * 0.49f;
                        const float valX1 = boxX1 - padX;

                        auto applyRowClick = [&](int row, int dir) {
                            pcGfxSelectedRow = row;
                            switch (row)
                            {
                            case 0:
                                pcSettings.fullscreen = !pcSettings.fullscreen;
                                ps2_vk_host::setBorderlessFullscreen(pcSettings.fullscreen);
                                break;
                            case 1:
                                pcSettings.windowResIdx = (pcSettings.windowResIdx + dir + 4) % 4;
                                ps2_vk_host::setWindowResolution(kWinResW[pcSettings.windowResIdx], kWinResH[pcSettings.windowResIdx]);
                                break;
                            case 2:
                                pcSettings.internalResIdx = (pcSettings.internalResIdx + dir + 6) % 6;
                                syncInternalResToGfx();
                                break;
                            case 3:
                                pcSettings.gfx.aspectMode = (pcSettings.gfx.aspectMode + dir + 5) % 5;
                                ps2_vk_host::setAspectMode(pcSettings.gfx.aspectMode);
                                break;
                            case 4:
                                pcSettings.gameplayFovOffset = std::clamp(pcSettings.gameplayFovOffset + dir * 5, -15, 35);
                                ps2_vk_host::setGameplayFovOffset(static_cast<float>(pcSettings.gameplayFovOffset));
                                break;
                            case 5:
                            {
                                int idx = 0;
                                for (int k = 0; k < 7; ++k)
                                    if (kFpsPresets[k] == pcSettings.targetFps) idx = k;
                                idx = std::clamp(idx + dir, 0, 6);
                                pcSettings.targetFps = kFpsPresets[idx];
                                if (m_eeScheduler)
                                    m_eeScheduler->setTargetFps(resolveTargetFps());
                                break;
                            }
                            case 6:
                                pcSettings.gfx.vsync = !pcSettings.gfx.vsync;
                                break;
                            case 7:
                                pcSettings.gfx.texFilterMode = (pcSettings.gfx.texFilterMode + dir + 3) % 3;
                                break;
                            case 8:
                            {
                                static constexpr int kAnisoVals[4] = {1, 4, 8, 16};
                                int idx = 1;
                                for (int k = 0; k < 4; ++k)
                                    if (kAnisoVals[k] == pcSettings.gfx.anisoLevel) idx = k;
                                idx = std::clamp(idx + dir, 0, 3);
                                pcSettings.gfx.anisoLevel = kAnisoVals[idx];
                                break;
                            }
                            case 9:
                                pcSettings.gfx.fxaa = !pcSettings.gfx.fxaa;
                                break;
                            case 10:
                                pcSettings.gfx.shadowSoftness = (pcSettings.gfx.shadowSoftness + dir + 3) % 3;
                                break;
                            case 11:
                                pcSettings.gfx.staticFilterLevel = std::clamp(pcSettings.gfx.staticFilterLevel + dir, 0, 10);
                                break;
                            case 12:
                                pcSettings.gfx.casSharpness = std::clamp(std::round((pcSettings.gfx.casSharpness + dir * 0.10f) * 10.0f) / 10.0f, 0.0f, 1.0f);
                                break;
                            case 13:
                                pcSettings.gfx.gamma = std::clamp(std::round((pcSettings.gfx.gamma + dir * 0.05f) * 20.0f) / 20.0f, 0.80f, 1.30f);
                                break;
                            case 14:
                                pcSettings.gfx.contrast = std::clamp(std::round((pcSettings.gfx.contrast + dir * 0.05f) * 20.0f) / 20.0f, 0.80f, 1.30f);
                                break;
                            case 15:
                                pcSettings.gfx.saturation = std::clamp(std::round((pcSettings.gfx.saturation + dir * 0.10f) * 10.0f) / 10.0f, 0.50f, 1.50f);
                                break;
                            case 16:
                                pcSettings.gfx.colorTemp = std::clamp(std::round((pcSettings.gfx.colorTemp + dir * 0.20f) * 5.0f) / 5.0f, -1.0f, 1.0f);
                                break;
                            case 17:
                                showPerfOverlay = !showPerfOverlay;
                                pcSettings.showPerfHud = showPerfOverlay;
                                break;
                            case 18:
                                pcSettings = PcAppSettings{};
                                syncInternalResToGfx();
                                applyPhoneAudioSettings();
                                showPerfOverlay = pcSettings.showPerfHud;
                                ps2_vk_host::setGameplayFovOffset(static_cast<float>(pcSettings.gameplayFovOffset));
                                if (m_eeScheduler)
                                    m_eeScheduler->setTargetFps(resolveTargetFps());
                                ps2_vk_host::setBorderlessFullscreen(pcSettings.fullscreen);
                                ps2_vk_host::setWindowResolution(kWinResW[pcSettings.windowResIdx], kWinResH[pcSettings.windowResIdx]);
                                break;
                            default:
                                break;
                            }
                            pcGfxDirty = true;
                            ps2_vk_host::requestGameUiSound(5);
                        };

                        for (int vi = 0; vi < kVisRows; ++vi)
                        {
                            const int r = pcGfxScrollTop + vi;
                            const float ry0 = bodyY0 + padTop + static_cast<float>(vi) * rowH;
                            const float ry1 = ry0 + rowH;
                            const bool sel = (pcGfxSelectedRow == r);
                            const bool hovered = (mousePos.x >= boxX0 && mousePos.x <= boxX1 && mousePos.y >= ry0 && mousePos.y < ry1);

                            if (hovered && optMouseMoved)
                                pcGfxSelectedRow = r;
                            if (hovered && mouseClicked)
                            {
                                const float valMid = (valX0 + valX1) * 0.5f;
                                const int dir = (mousePos.x >= valX0 && mousePos.x < valMid) ? -1 : +1;
                                applyRowClick(r, dir);
                            }

                            if (sel)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 2.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 2.0f), kColAmber);
                            else if ((r & 1) == 1)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 1.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 1.0f), kColBodySubtle);

                            const ImU32 lblCol = sel ? kColDarkBlue : kColWhite;
                            const ImU32 valCol = sel ? kColDarkBlue : kColWhite;

                            const ImVec2 lsz = font->CalcTextSizeA(rowFontSz, FLT_MAX, 0.0f, tr.gfxRows[r]);
                            dl->AddText(font, rowFontSz, ImVec2(labelX, ry0 + (rowH - lsz.y) * 0.5f), lblCol, tr.gfxRows[r]);

                            if (r == 11 || r == 12 || r == 13 || r == 14 || r == 15 || r == 16)
                            {
                                int filled = 5;
                                if (r == 11) filled = std::clamp(pcSettings.gfx.staticFilterLevel, 0, 10);
                                else if (r == 12) filled = std::clamp(static_cast<int>(std::round(pcSettings.gfx.casSharpness * 10.0f)), 0, 10);
                                else if (r == 13) filled = std::clamp(static_cast<int>(std::round(((pcSettings.gfx.gamma - 0.80f) / 0.50f) * 10.0f)), 0, 10);
                                else if (r == 14) filled = std::clamp(static_cast<int>(std::round(((pcSettings.gfx.contrast - 0.80f) / 0.50f) * 10.0f)), 0, 10);
                                else if (r == 15) filled = std::clamp(static_cast<int>(std::round(((pcSettings.gfx.saturation - 0.50f) / 1.00f) * 10.0f)), 0, 10);
                                else if (r == 16) filled = std::clamp(static_cast<int>(std::round(((pcSettings.gfx.colorTemp + 1.0f) / 2.0f) * 10.0f)), 0, 10);
                                drawSegBar(valX0, ry0, valX1, ry1, rowH, filled, sel, valCol);
                            }
                            else if (r == 18)
                            {
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, sel ? tr.valPressX : tr.valRestore);
                            }
                            else
                            {
                                char valBuf[64]{};
                                switch (r)
                                {
                                case 0:
                                    std::snprintf(valBuf, sizeof(valBuf), "%s", pcSettings.fullscreen ? tr.valFullscreen : tr.valWindowed);
                                    break;
                                case 1:
                                    std::snprintf(valBuf, sizeof(valBuf), "<  %dx%d  >", kWinResW[pcSettings.windowResIdx], kWinResH[pcSettings.windowResIdx]);
                                    break;
                                case 2:
                                {
                                    if (pcSettings.internalResIdx == 0)
                                        std::snprintf(valBuf, sizeof(valBuf), "< %s (512x448) >", tr.valNative);
                                    else if (pcSettings.internalResIdx == 5)
                                    {
                                        int monW = 1920, monH = 1080;
                                        ps2_vk_host::getMonitorResolution(monW, monH);
                                        std::snprintf(valBuf, sizeof(valBuf), "< AUTO (%dx%d) >", monW, monH);
                                    }
                                    else
                                    {
                                        static constexpr const char *kResLbl[5] = {
                                            "NATIVA", "1366x768", "1920x1080", "2560x1440", "3840x2160"
                                        };
                                        std::snprintf(valBuf, sizeof(valBuf), "<  %s  >", kResLbl[std::clamp(pcSettings.internalResIdx, 0, 4)]);
                                    }
                                    break;
                                }
                                case 3:
                                    std::snprintf(valBuf, sizeof(valBuf), "<  %s  >", tr.arLabels[std::clamp(pcSettings.gfx.aspectMode, 0, 4)]);
                                    break;
                                case 4:
                                    if (pcSettings.gameplayFovOffset == 0)
                                        std::snprintf(valBuf, sizeof(valBuf), "<  %s  >", tr.valDefault);
                                    else
                                        std::snprintf(valBuf, sizeof(valBuf), "<   %+d DEG   >", pcSettings.gameplayFovOffset);
                                    break;
                                case 5:
                                    if (pcSettings.targetFps <= 0)
                                        std::snprintf(valBuf, sizeof(valBuf), "< AUTO (%d Hz) >", ps2_vk_host::getMonitorRefreshRate());
                                    else
                                        std::snprintf(valBuf, sizeof(valBuf), "<  %d FPS  >", pcSettings.targetFps);
                                    break;
                                case 6:
                                    std::snprintf(valBuf, sizeof(valBuf), "%s", pcSettings.gfx.vsync ? tr.valOnSel : tr.valOffSel);
                                    break;
                                case 7:
                                    std::snprintf(valBuf, sizeof(valBuf), "<  %s  >", tr.tfLabels[std::clamp(pcSettings.gfx.texFilterMode, 0, 2)]);
                                    break;
                                case 8:
                                    if (pcSettings.gfx.anisoLevel <= 1)
                                        std::snprintf(valBuf, sizeof(valBuf), "<    %s    >", tr.valOff);
                                    else
                                        std::snprintf(valBuf, sizeof(valBuf), "<    %dx    >", pcSettings.gfx.anisoLevel);
                                    break;
                                case 9:
                                    std::snprintf(valBuf, sizeof(valBuf), "%s", pcSettings.gfx.fxaa ? tr.valFxaaOn : tr.valFxaaOff);
                                    break;
                                case 10:
                                {
                                    const char *kSh[3] = {tr.valOff, tr.valLow, tr.valHigh};
                                    std::snprintf(valBuf, sizeof(valBuf), "<   %s   >", kSh[std::clamp(pcSettings.gfx.shadowSoftness, 0, 2)]);
                                    break;
                                }
                                case 17:
                                    std::snprintf(valBuf, sizeof(valBuf), "%s", showPerfOverlay ? tr.valOnSel : tr.valOffSel);
                                    break;
                                default:
                                    break;
                                }
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, valBuf);
                            }
                        }

                        // Subtle scrollbar indicator on right edge
                        {
                            const float sbX = boxX1 - 6.0f;
                            const float sbY0 = bodyY0 + padTop;
                            const float sbH = bodyH - padTop - padBot;
                            const float thumbH = sbH * (static_cast<float>(kVisRows) / static_cast<float>(kNumRows));
                            const float thumbY = sbY0 + (sbH - thumbH) * (static_cast<float>(pcGfxScrollTop) / static_cast<float>(kNumRows - kVisRows));
                            dl->AddRectFilled(ImVec2(sbX, sbY0), ImVec2(sbX + 3.0f, sbY0 + sbH), kColDimSeg);
                            dl->AddRectFilled(ImVec2(sbX, thumbY), ImVec2(sbX + 3.0f, thumbY + thumbH), kColWhite);
                        }

                        // Dynamic option description bar
                        {
                            const bool isEsDesc = (pcSettings.gameLang == "es");
                            static const char *kGfxDescEs[19] = {
                                "Cambia entre modo ventana y pantalla completa sin bordes",
                                "Define el tamaño de la ventana en modo ventana",
                                "Ajusta la resolución interna de renderizado 3D (Vulkan)",
                                "Cambia la proporción de imagen (16:9, 4:3, Ultrawide, etc.)",
                                "Amplía o reduce el campo de visión fuera del consultorio",
                                "Limita los FPS máximos o los vincula a los Hz del monitor",
                                "Sincroniza los fotogramas con el monitor para evitar cortes",
                                "Selecciona el filtrado de texturas (PS2, Bilineal o Cercano)",
                                "Mejora la nitidez de texturas vistas en ángulo oblicuo",
                                "Suaviza los bordes dentados de la imagen (FXAA)",
                                "Suaviza las sombras proyectadas por la linterna",
                                "Ajusta el ruido/estática VHS (0 = desactivado, 10 = PS2)",
                                "Aplica realce de nitidez AMD CAS sobre la imagen final",
                                "Ajusta el brillo general de los tonos medios",
                                "Ajusta la diferencia entre luces y sombras",
                                "Ajusta la intensidad de los colores en pantalla",
                                "Cambia el balance entre tonos fríos y cálidos",
                                "Muestra u oculta el indicador de rendimiento (F3)",
                                "Restaura todos los ajustes a sus valores por defecto"
                            };
                            static const char *kGfxDescEn[19] = {
                                "Switch between windowed and borderless fullscreen",
                                "Set the window dimensions in windowed mode",
                                "Adjust the internal 3D Vulkan rendering resolution",
                                "Change the display aspect ratio (16:9, 4:3, Ultrawide)",
                                "Widen or narrow the field of view outside the clinic",
                                "Cap max FPS or sync automatically with monitor Hz",
                                "Sync frame presentation to prevent screen tearing",
                                "Select texture filtering (PS2 Native, Bilinear, Nearest)",
                                "Sharpen textures viewed at oblique angles",
                                "Smooth jagged geometry edges with FXAA",
                                "Soften flashlight-cast shadow edges",
                                "Adjust VHS static grain (0 = off, 10 = PS2 default)",
                                "Apply AMD CAS image sharpening pass",
                                "Adjust overall mid-tone brightness",
                                "Adjust contrast between dark and bright areas",
                                "Adjust color intensity across the screen",
                                "Shift color balance between cool and warm tones",
                                "Show or hide the performance overlay (F3)",
                                "Restore all settings to their default values"
                            };
                            const char **gDesc = isEsDesc ? kGfxDescEs : kGfxDescEn;
                            drawOptionDescBar(padX, gDesc[std::clamp(pcGfxSelectedRow, 0, 18)]);
                        }

                        const char *ftrText = (ps2_vk_host::getTime() < pcGfxSavedBannerUntil)
                            ? tr.ftrSaved : tr.ftrHint;
                        drawCenteredText(boxX0, footerY0, boxX1, footerY1, ftrFontSz, kColDarkBlue, ftrText);
                    }
                    else if (pcMenuTab == 2)
                    {
                        dl->AddRectFilled(ImVec2(boxX0, bodyY0), ImVec2(boxX1, bodyY1), kColBodyBg);
                        dl->AddRectFilled(ImVec2(boxX0, footerY0), ImVec2(boxX1, footerY1), kColBarBg);

                        if (audioOutputDevices.empty())
                            refreshAudioOutputDevices();

                        constexpr int kNumAudioRows = 7;
                        const float padX = boxW * 0.055f;
                        const float padTop = bodyH * 0.045f;
                        const float padBot = bodyH * 0.11f;
                        const float rowH = std::min(bodyH * 0.095f, (bodyH - padTop - padBot) / static_cast<float>(kNumAudioRows));
                        const float labelX = boxX0 + padX;
                        const float valX0 = boxX0 + boxW * 0.46f;
                        const float valX1 = boxX1 - padX;

                        auto applyAudioRowClick = [&](int row, int dir) {
                            pcAudioSelectedRow = row;
                            bool changed = false;
                            auto cycleDev = [&](std::string &targetDev) {
                                const int n = static_cast<int>(audioOutputDevices.size());
                                if (n > 0)
                                {
                                    int idx = 0;
                                    for (int k = 0; k < n; ++k)
                                    {
                                        if (audioOutputDevices[static_cast<size_t>(k)] == targetDev)
                                        {
                                            idx = k;
                                            break;
                                        }
                                    }
                                    idx = (idx + dir + n) % n;
                                    targetDev = audioOutputDevices[static_cast<size_t>(idx)];
                                    applyPhoneAudioSettings();
                                    changed = true;
                                }
                            };
                            switch (row)
                            {
                            case 0: pcSettings.masterVolume = std::clamp(pcSettings.masterVolume + dir, 0, 10); applyPhoneAudioSettings(); changed = true; break;
                            case 1: cycleDev(pcSettings.phoneAudioDevice); break;
                            case 2: pcSettings.phoneCallVol = std::clamp(pcSettings.phoneCallVol + dir, 0, 10); applyPhoneAudioSettings(); changed = true; break;
                            case 3: cycleDev(pcSettings.voiceNoteAudioDevice); break;
                            case 4: pcSettings.voiceNoteVol = std::clamp(pcSettings.voiceNoteVol + dir, 0, 10); applyPhoneAudioSettings(); changed = true; break;
                            case 5: refreshAudioOutputDevices(); ps2_vk_host::requestGameUiSound(5); break;
                            case 6:
                                pcSettings.masterVolume = 10;
                                pcSettings.phoneAudioDevice.clear();
                                pcSettings.phoneCallVol = 5;
                                pcSettings.voiceNoteAudioDevice.clear();
                                pcSettings.voiceNoteVol = 5;
                                refreshAudioOutputDevices();
                                applyPhoneAudioSettings();
                                changed = true;
                                break;
                            default: break;
                            }
                            if (changed)
                            {
                                pcGfxDirty = true;
                                ps2_vk_host::requestGameUiSound(5);
                            }
                        };

                        char masterLbl[64]{}, phoneVolLbl[64]{}, vnVolLbl[64]{};
                        std::snprintf(masterLbl, sizeof(masterLbl), tr.audioMasterFmt, pcSettings.masterVolume);
                        std::snprintf(phoneVolLbl, sizeof(phoneVolLbl), tr.audioPhoneVolFmt, pcSettings.phoneCallVol);
                        std::snprintf(vnVolLbl, sizeof(vnVolLbl), tr.audioVnVolFmt, pcSettings.voiceNoteVol);
                        const char *kAudioRowNames[kNumAudioRows] = {
                            masterLbl,
                            tr.audioPhoneOut,
                            phoneVolLbl,
                            tr.audioVnOut,
                            vnVolLbl,
                            tr.audioRefresh,
                            tr.audioReset
                        };

                        const std::string autoDevLabel = dsAudioConnectedCached
                            ? std::string("AUTO (DUALSENSE)")
                            : (defaultWinAudioDevCached.empty()
                                ? (std::string("AUTO (") + tr.valWinDefault + ")")
                                : ("AUTO (" + defaultWinAudioDevCached + ")"));

                        for (int r = 0; r < kNumAudioRows; ++r)
                        {
                            const float ry0 = bodyY0 + padTop + static_cast<float>(r) * rowH;
                            const float ry1 = ry0 + rowH;
                            const bool sel = (pcAudioSelectedRow == r);
                            const bool hovered = (mousePos.x >= boxX0 && mousePos.x <= boxX1 && mousePos.y >= ry0 && mousePos.y < ry1);

                            if (hovered && optMouseMoved)
                                pcAudioSelectedRow = r;
                            if (hovered && mouseClicked)
                            {
                                const float valMid = (valX0 + valX1) * 0.5f;
                                const int dir = (mousePos.x >= valX0 && mousePos.x < valMid) ? -1 : +1;
                                applyAudioRowClick(r, dir);
                            }

                            if (sel)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 2.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 2.0f), kColAmber);
                            else if ((r & 1) == 1)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 1.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 1.0f), kColBodySubtle);

                            const ImU32 lblCol = sel ? kColDarkBlue : kColWhite;
                            const ImU32 valCol = sel ? kColDarkBlue : kColWhite;
                            const ImVec2 lsz = font->CalcTextSizeA(rowFontSz, FLT_MAX, 0.0f, kAudioRowNames[r]);
                            dl->AddText(font, rowFontSz, ImVec2(labelX, ry0 + (rowH - lsz.y) * 0.5f), lblCol, kAudioRowNames[r]);

                            if (r == 1 || r == 3)
                            {
                                const std::string &devStr = (r == 1) ? pcSettings.phoneAudioDevice : pcSettings.voiceNoteAudioDevice;
                                std::string origDisp = devStr.empty() ? autoDevLabel
                                                                      : ((devStr == "MAIN") ? std::string(tr.valWinDefault) : devStr);
                                std::string disp = origDisp;
                                std::string fullVal = "<  " + disp + "  >";
                                float useSz = rowFontSz;
                                const float maxValW = (valX1 - valX0) - 8.0f;
                                if (font->CalcTextSizeA(useSz, FLT_MAX, 0.0f, fullVal.c_str()).x > maxValW)
                                {
                                    useSz = rowFontSz * 0.84f;
                                    while (disp.size() > 10 &&
                                           font->CalcTextSizeA(useSz, FLT_MAX, 0.0f, ("< " + disp + "... >").c_str()).x > maxValW)
                                        disp.pop_back();
                                    fullVal = (disp != origDisp) ? ("< " + disp + "... >") : ("< " + disp + " >");
                                }
                                drawCenteredText(valX0, ry0, valX1, ry1, useSz, valCol, fullVal.c_str());
                            }
                            else if (r == 0 || r == 2 || r == 4)
                            {
                                const int filled = (r == 0) ? pcSettings.masterVolume
                                                 : ((r == 2) ? pcSettings.phoneCallVol : pcSettings.voiceNoteVol);
                                drawSegBar(valX0, ry0, valX1, ry1, rowH, std::clamp(filled, 0, 10), sel, valCol);
                            }
                            else if (r == 5)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, sel ? tr.valPressX : tr.valRefresh);
                            else if (r == 6)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, sel ? tr.valPressX : tr.valRestore);
                        }

                        const bool focusVn = (pcAudioSelectedRow == 3 || pcAudioSelectedRow == 4);
                        const std::string &curDev = focusVn ? pcSettings.voiceNoteAudioDevice : pcSettings.phoneAudioDevice;
                        const char *curPrefix = focusVn ? tr.lblVoiceNotes : tr.lblPhoneCalls;
                        std::string activeOutLabel = curDev.empty()
                            ? (std::string(curPrefix) + (dsAudioConnectedCached
                                ? std::string(tr.lblAutoDs)
                                : ((defaultWinAudioDevCached.empty() ? std::string(tr.valWinDefault) : defaultWinAudioDevCached) + " (" + tr.lblNoDs + ")")))
                            : ((curDev == "MAIN") ? (std::string(curPrefix) + (defaultWinAudioDevCached.empty() ? std::string(tr.valWinDefault) : defaultWinAudioDevCached))
                                                  : (std::string(curPrefix) + curDev));
                        const bool isEsAud = (pcSettings.gameLang == "es");
                        const char *audDescBuf = activeOutLabel.c_str();
                        switch (pcAudioSelectedRow)
                        {
                        case 0: audDescBuf = isEsAud ? "Ajusta el volumen general de todo el juego" : "Adjusts overall master volume for the entire game"; break;
                        case 1: audDescBuf = activeOutLabel.c_str(); break;
                        case 2: audDescBuf = isEsAud ? "Volumen de llamadas, mensajes y teclado del celular (5 = normal)" : "Volume for phone calls, messages & keypad tones (5 = normal)"; break;
                        case 3: audDescBuf = activeOutLabel.c_str(); break;
                        case 4: audDescBuf = isEsAud ? "Volumen de notas de voz y grabadoras (5 = normal, 6-10 = extra)" : "Volume for voice notes & recorders (5 = normal, 6-10 = boost)"; break;
                        case 5: audDescBuf = isEsAud ? "Vuelve a buscar dispositivos de salida de audio conectados" : "Re-scan connected Windows audio output devices"; break;
                        case 6: audDescBuf = isEsAud ? "Restaura todos los ajustes de audio a sus valores por defecto" : "Restore all audio settings to default values"; break;
                        default: break;
                        }
                        drawOptionDescBar(padX, audDescBuf);

                        // Dynamic option description bar
                        {
                            const bool isEsDesc = (pcSettings.gameLang == "es");
                            static const char *kGfxDescEs[19] = {
                                "Cambia entre modo ventana y pantalla completa sin bordes",
                                "Define el tamaño de la ventana en modo ventana",
                                "Ajusta la resolución interna de renderizado 3D (Vulkan)",
                                "Cambia la proporción de imagen (16:9, 4:3, Ultrawide, etc.)",
                                "Amplía o reduce el campo de visión fuera del consultorio",
                                "Limita los FPS máximos o los vincula a los Hz del monitor",
                                "Sincroniza los fotogramas con el monitor para evitar cortes",
                                "Selecciona el filtrado de texturas (PS2, Bilineal o Cercano)",
                                "Mejora la nitidez de texturas vistas en ángulo oblicuo",
                                "Suaviza los bordes dentados de la imagen (FXAA)",
                                "Suaviza las sombras proyectadas por la linterna",
                                "Ajusta el ruido/estática VHS (0 = desactivado, 10 = PS2)",
                                "Aplica realce de nitidez AMD CAS sobre la imagen final",
                                "Ajusta el brillo general de los tonos medios",
                                "Ajusta la diferencia entre luces y sombras",
                                "Ajusta la intensidad de los colores en pantalla",
                                "Cambia el balance entre tonos fríos y cálidos",
                                "Muestra u oculta el indicador de rendimiento (F3)",
                                "Restaura todos los ajustes a sus valores por defecto"
                            };
                            static const char *kGfxDescEn[19] = {
                                "Switch between windowed and borderless fullscreen",
                                "Set the window dimensions in windowed mode",
                                "Adjust the internal 3D Vulkan rendering resolution",
                                "Change the display aspect ratio (16:9, 4:3, Ultrawide)",
                                "Widen or narrow the field of view outside the clinic",
                                "Cap max FPS or sync automatically with monitor Hz",
                                "Sync frame presentation to prevent screen tearing",
                                "Select texture filtering (PS2 Native, Bilinear, Nearest)",
                                "Sharpen textures viewed at oblique angles",
                                "Smooth jagged geometry edges with FXAA",
                                "Soften flashlight-cast shadow edges",
                                "Adjust VHS static grain (0 = off, 10 = PS2 default)",
                                "Apply AMD CAS image sharpening pass",
                                "Adjust overall mid-tone brightness",
                                "Adjust contrast between dark and bright areas",
                                "Adjust color intensity across the screen",
                                "Shift color balance between cool and warm tones",
                                "Show or hide the performance overlay (F3)",
                                "Restore all settings to their default values"
                            };
                            const char **gDesc = isEsDesc ? kGfxDescEs : kGfxDescEn;
                            drawOptionDescBar(padX, gDesc[std::clamp(pcGfxSelectedRow, 0, 18)]);
                        }

                        const char *ftrText = (ps2_vk_host::getTime() < pcGfxSavedBannerUntil)
                            ? tr.ftrSaved : tr.ftrHint;
                        drawCenteredText(boxX0, footerY0, boxX1, footerY1, ftrFontSz, kColDarkBlue, ftrText);
                    }
                    else if (pcMenuTab == 3)
                    {
                        dl->AddRectFilled(ImVec2(boxX0, bodyY0), ImVec2(boxX1, bodyY1), kColBodyBg);
                        dl->AddRectFilled(ImVec2(boxX0, footerY0), ImVec2(boxX1, footerY1), kColBarBg);

                        constexpr int kNumKbBinds = 19;
                        constexpr int kNumCtrlRows = 3 + kNumKbBinds + 1; // 23 total
                        constexpr int kVisCtrlRows = 14;
                        const float wheel = ImGui::GetIO().MouseWheel;
                        if (wheel > 0.1f) pcCtrlScrollTop = std::max(0, pcCtrlScrollTop - 1);
                        else if (wheel < -0.1f) pcCtrlScrollTop = std::min(kNumCtrlRows - kVisCtrlRows, pcCtrlScrollTop + 1);
                        if (pcCtrlSelectedRow >= kNumCtrlRows) pcCtrlSelectedRow = kNumCtrlRows - 1;
                        if (pcCtrlSelectedRow < pcCtrlScrollTop) pcCtrlScrollTop = pcCtrlSelectedRow;
                        if (pcCtrlSelectedRow >= pcCtrlScrollTop + kVisCtrlRows) pcCtrlScrollTop = pcCtrlSelectedRow - kVisCtrlRows + 1;
                        pcCtrlScrollTop = std::clamp(pcCtrlScrollTop, 0, kNumCtrlRows - kVisCtrlRows);

                        const float padX = boxW * 0.055f;
                        const float padTop = bodyH * 0.022f;
                        const float padBot = descBandH + bodyH * 0.014f;
                        const float rowH = (bodyH - padTop - padBot) / static_cast<float>(kVisCtrlRows);
                        const float labelX = boxX0 + padX;
                        const float valX0 = boxX0 + boxW * 0.49f;
                        const float valX1 = boxX1 - padX;

                        auto getKbSlotUi = [&](int bindIdx) -> int * {
                            ps2_vk_host::KeyBindings &k = pcSettings.kb;
                            switch (bindIdx)
                            {
                            case 0:  return &k.moveUp;
                            case 1:  return &k.moveDown;
                            case 2:  return &k.moveLeft;
                            case 3:  return &k.moveRight;
                            case 4:  return &k.sprint;
                            case 5:  return &k.slowWalk;
                            case 6:  return &k.interact;
                            case 7:  return &k.interactAlt;
                            case 8:  return &k.interactAlt2;
                            case 9:  return &k.flashlight;
                            case 10: return &k.lookBehind;
                            case 11: return &k.phone;
                            case 12: return &k.zoom;
                            case 13: return &k.phoneUp;
                            case 14: return &k.phoneDown;
                            case 15: return &k.phoneLeft;
                            case 16: return &k.phoneRight;
                            case 17: return &k.pause;
                            case 18: return &k.cancel;
                            default: return nullptr;
                            }
                        };

                        auto applyCtrlRowClick = [&](int row, int dir) {
                            pcCtrlSelectedRow = row;
                            if (row == 0) { pcSettings.mouseSens = std::clamp(pcSettings.mouseSens + dir, 1, 10); applyPhoneAudioSettings(); pcGfxDirty = true; }
                            else if (row == 1) { pcSettings.mouseInvertY = !pcSettings.mouseInvertY; applyPhoneAudioSettings(); pcGfxDirty = true; }
                            else if (row == 2) { pcSettings.skipIntro = !pcSettings.skipIntro; ps2SetShsmSkipIntroEnabled(pcSettings.skipIntro); pcGfxDirty = true; }
                            else if (row >= 3 && row < 3 + kNumKbBinds)
                            {
                                pcRebindRow = row - 3;
                                ps2_vk_host::requestGameUiSound(5);
                                return;
                            }
                            else if (row == 3 + kNumKbBinds)
                            {
                                pcSettings.mouseLook = true;
                                pcSettings.mouseSens = 5;
                                pcSettings.mouseInvertY = false;
                                pcSettings.skipIntro = false;
                                pcSettings.kb = ps2_vk_host::KeyBindings{};
                                pcRebindRow = -1;
                                applyPhoneAudioSettings();
                                pcGfxDirty = true;
                            }
                            ps2_vk_host::requestGameUiSound(5);
                        };

                        const bool isEs = (pcSettings.gameLang == "es");
                        const char *kBindLabelsEn[kNumKbBinds] = {
                            "Move Forward", "Move Back", "Move Left", "Move Right",
                            "Run / Sprint", "Slow Walk (Hold)", "Interact / Door", "Interact (Alt)", "Interact (Alt 2)",
                            "Flashlight", "Look Behind", "Cell Phone", "Zoom (Hold)",
                            "Phone Up", "Phone Down", "Phone Left", "Phone Right",
                            "Pause Menu", "Cancel / Back"
                        };
                        const char *kBindLabelsEs[kNumKbBinds] = {
                            "Avanzar", "Retroceder", "Izquierda", "Derecha",
                            "Correr / Sprint", "Caminar Lento", "Interactuar / Puerta", "Interactuar (Alt)", "Interactuar (Alt 2)",
                            "Linterna", "Mirar Atrás", "Celular", "Zoom (Mantener)",
                            "Celular Arriba", "Celular Abajo", "Celular Izq.", "Celular Der.",
                            "Menú Pausa", "Cancelar / Atrás"
                        };
                        const char **bindLabels = isEs ? kBindLabelsEs : kBindLabelsEn;

                        char sensLbl[64]{};
                        std::snprintf(sensLbl, sizeof(sensLbl), tr.ctrlMouseSensFmt, pcSettings.mouseSens);

                        for (int vi = 0; vi < kVisCtrlRows; ++vi)
                        {
                            const int r = pcCtrlScrollTop + vi;
                            const float ry0 = bodyY0 + padTop + static_cast<float>(vi) * rowH;
                            const float ry1 = ry0 + rowH;
                            const bool sel = (pcCtrlSelectedRow == r);
                            const bool hovered = (mousePos.x >= boxX0 && mousePos.x <= boxX1 && mousePos.y >= ry0 && mousePos.y < ry1);

                            if (hovered && optMouseMoved && pcRebindRow < 0)
                                pcCtrlSelectedRow = r;
                            if (hovered && mouseClicked && pcRebindRow < 0)
                            {
                                const float valMid = (valX0 + valX1) * 0.5f;
                                const int dir = (mousePos.x >= valX0 && mousePos.x < valMid) ? -1 : +1;
                                applyCtrlRowClick(r, dir);
                            }

                            if (sel)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 2.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 2.0f), kColAmber);
                            else if ((r & 1) == 1)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 1.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 1.0f), kColBodySubtle);

                            const ImU32 lblCol = sel ? kColDarkBlue : kColWhite;
                            const ImU32 valCol = sel ? kColDarkBlue : kColWhite;

                            const char *rowLbl =
                                (r == 0) ? sensLbl :
                                (r == 1) ? tr.ctrlMouseInvertY :
                                (r == 2) ? tr.ctrlSkipIntro :
                                (r < 3 + kNumKbBinds) ? bindLabels[r - 3] : tr.ctrlReset;

                            const ImVec2 lsz = font->CalcTextSizeA(rowFontSz, FLT_MAX, 0.0f, rowLbl);
                            dl->AddText(font, rowFontSz, ImVec2(labelX, ry0 + (rowH - lsz.y) * 0.5f), lblCol, rowLbl);

                            if (r == 0)
                                drawSegBar(valX0, ry0, valX1, ry1, rowH, std::clamp(pcSettings.mouseSens, 1, 10), sel, valCol);
                            else if (r == 1)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, pcSettings.mouseInvertY ? tr.valOnSel : tr.valOffSel);
                            else if (r == 2)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, pcSettings.skipIntro ? tr.valOnSel : tr.valOffSel);
                            else if (r < 3 + kNumKbBinds)
                            {
                                const int bIdx = r - 3;
                                if (pcRebindRow == bIdx)
                                {
                                    drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz * 0.90f, valCol,
                                                     isEs ? "[ PULSA TECLA... ]" : "[ PRESS KEY... ]");
                                }
                                else
                                {
                                    const int *slot = getKbSlotUi(bIdx);
                                    const char *kn = slot ? ps2_vk_host::getInputDisplayName(*slot) : "?";
                                    char kbuf[40]{};
                                    std::snprintf(kbuf, sizeof(kbuf), "[  %s  ]", kn);
                                    drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, kbuf);
                                }
                            }
                            else
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, sel ? tr.valPressX : tr.valRestore);
                        }

                        // Scrollbar indicator
                        {
                            const float sbX = boxX1 - 6.0f;
                            const float sbY0 = bodyY0 + padTop;
                            const float sbH = bodyH - padTop - padBot;
                            const float thumbH = sbH * (static_cast<float>(kVisCtrlRows) / static_cast<float>(kNumCtrlRows));
                            const float thumbY = sbY0 + (sbH - thumbH) * (static_cast<float>(pcCtrlScrollTop) / static_cast<float>(kNumCtrlRows - kVisCtrlRows));
                            dl->AddRectFilled(ImVec2(sbX, sbY0), ImVec2(sbX + 3.0f, sbY0 + sbH), kColDimSeg);
                            dl->AddRectFilled(ImVec2(sbX, thumbY), ImVec2(sbX + 3.0f, thumbY + thumbH), kColWhite);
                        }

                        const char *ctrlDesc = "";
                        if (pcCtrlSelectedRow == 0)
                            ctrlDesc = isEs ? "Ajusta la velocidad de la cámara y linterna con ratón (1-10)" : "Adjust mouse camera and flashlight look speed (1-10)";
                        else if (pcCtrlSelectedRow == 1)
                            ctrlDesc = isEs ? "Invierte el movimiento vertical de la cámara con ratón" : "Invert vertical mouse look direction";
                        else if (pcCtrlSelectedRow == 2)
                            ctrlDesc = isEs ? "Omite automáticamente los logos de Konami y Climax al iniciar" : "Automatically skip Konami and Climax intro videos on boot";
                        else if (pcCtrlSelectedRow >= 3 && pcCtrlSelectedRow < 3 + kNumKbBinds)
                            ctrlDesc = isEs ? "Pulsa Enter/X o clic para reasignar esta acción (ESC cancela)" : "Press Enter/X or click to rebind this action (ESC cancels)";
                        else
                            ctrlDesc = isEs ? "Restaura sensibilidad, opciones y teclas predeterminadas" : "Restore default mouse settings and key bindings";
                        drawOptionDescBar(padX, ctrlDesc);

                        const char *ftrText = (pcRebindRow >= 0)
                            ? (isEs ? "PULSA UNA TECLA O BOTÓN DE RATÓN   [ESC/F4] CANCELAR" : "PRESS ANY KEY OR MOUSE BUTTON   [ESC/F4] CANCEL")
                            : ((ps2_vk_host::getTime() < pcGfxSavedBannerUntil) ? tr.ftrSaved : tr.ftrHint);
                        drawCenteredText(boxX0, footerY0, boxX1, footerY1, ftrFontSz, kColDarkBlue, ftrText);
                    }
                    else if (pcMenuTab == 4)
                    {
                        dl->AddRectFilled(ImVec2(boxX0, bodyY0), ImVec2(boxX1, bodyY1), kColBodyBg);
                        dl->AddRectFilled(ImVec2(boxX0, footerY0), ImVec2(boxX1, footerY1), kColBarBg);

                        constexpr int kNumAccRows = 3;
                        const float padX = boxW * 0.055f;
                        const float padTop = bodyH * 0.06f;
                        const float rowH = bodyH * 0.095f;
                        const float labelX = boxX0 + padX;
                        const float valX0 = boxX0 + boxW * 0.48f;
                        const float valX1 = boxX1 - padX;

                        auto applyAccRowClick = [&](int row) {
                            pcAccSelectedRow = row;
                            switch (row)
                            {
                            case 0: pcSettings.dsLightbar = !pcSettings.dsLightbar; applyPhoneAudioSettings(); break;
                            case 1: pcSettings.enemyStaticDs = !pcSettings.enemyStaticDs; applyPhoneAudioSettings(); break;
                            case 2:
                                pcSettings.dsLightbar = true;
                                pcSettings.enemyStaticDs = true;
                                applyPhoneAudioSettings();
                                break;
                            default: break;
                            }
                            pcGfxDirty = true;
                            ps2_vk_host::requestGameUiSound(5);
                        };

                        const char *kAccRowNames[kNumAccRows] = {
                            tr.audioLightbar,
                            tr.audioEnemyStatic,
                            tr.accReset
                        };

                        for (int r = 0; r < kNumAccRows; ++r)
                        {
                            const float ry0 = bodyY0 + padTop + static_cast<float>(r) * rowH;
                            const float ry1 = ry0 + rowH;
                            const bool sel = (pcAccSelectedRow == r);
                            const bool hovered = (mousePos.x >= boxX0 && mousePos.x <= boxX1 && mousePos.y >= ry0 && mousePos.y < ry1);

                            if (hovered && optMouseMoved)
                                pcAccSelectedRow = r;
                            if (hovered && mouseClicked)
                                applyAccRowClick(r);

                            if (sel)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 2.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 2.0f), kColAmber);
                            else if ((r & 1) == 1)
                                dl->AddRectFilled(ImVec2(boxX0 + padX * 0.45f, ry0 + 1.0f), ImVec2(boxX1 - padX * 0.45f, ry1 - 1.0f), kColBodySubtle);

                            const ImU32 lblCol = sel ? kColDarkBlue : kColWhite;
                            const ImU32 valCol = sel ? kColDarkBlue : kColWhite;
                            const ImVec2 lsz = font->CalcTextSizeA(rowFontSz, FLT_MAX, 0.0f, kAccRowNames[r]);
                            dl->AddText(font, rowFontSz, ImVec2(labelX, ry0 + (rowH - lsz.y) * 0.5f), lblCol, kAccRowNames[r]);

                            if (r == 0)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, pcSettings.dsLightbar ? tr.valOnSel : tr.valOffSel);
                            else if (r == 1)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, pcSettings.enemyStaticDs ? tr.valOnSel : tr.valOffSel);
                            else if (r == 2)
                                drawCenteredText(valX0, ry0, valX1, ry1, rowFontSz, valCol, sel ? tr.valPressX : tr.valRestore);
                        }

                        const bool isEsAcc = (pcSettings.gameLang == "es");
                        const char *accDesc = (pcAccSelectedRow == 0) ? tr.accHelp1
                                            : ((pcAccSelectedRow == 1) ? tr.accHelp2
                                            : (isEsAcc ? "Restaura los ajustes de DualSense a sus valores por defecto" : "Restore DualSense accessibility settings to default"));
                        drawOptionDescBar(padX, accDesc);

                        // Dynamic option description bar
                        {
                            const bool isEsDesc = (pcSettings.gameLang == "es");
                            static const char *kGfxDescEs[19] = {
                                "Cambia entre modo ventana y pantalla completa sin bordes",
                                "Define el tamaño de la ventana en modo ventana",
                                "Ajusta la resolución interna de renderizado 3D (Vulkan)",
                                "Cambia la proporción de imagen (16:9, 4:3, Ultrawide, etc.)",
                                "Amplía o reduce el campo de visión fuera del consultorio",
                                "Limita los FPS máximos o los vincula a los Hz del monitor",
                                "Sincroniza los fotogramas con el monitor para evitar cortes",
                                "Selecciona el filtrado de texturas (PS2, Bilineal o Cercano)",
                                "Mejora la nitidez de texturas vistas en ángulo oblicuo",
                                "Suaviza los bordes dentados de la imagen (FXAA)",
                                "Suaviza las sombras proyectadas por la linterna",
                                "Ajusta el ruido/estática VHS (0 = desactivado, 10 = PS2)",
                                "Aplica realce de nitidez AMD CAS sobre la imagen final",
                                "Ajusta el brillo general de los tonos medios",
                                "Ajusta la diferencia entre luces y sombras",
                                "Ajusta la intensidad de los colores en pantalla",
                                "Cambia el balance entre tonos fríos y cálidos",
                                "Muestra u oculta el indicador de rendimiento (F3)",
                                "Restaura todos los ajustes a sus valores por defecto"
                            };
                            static const char *kGfxDescEn[19] = {
                                "Switch between windowed and borderless fullscreen",
                                "Set the window dimensions in windowed mode",
                                "Adjust the internal 3D Vulkan rendering resolution",
                                "Change the display aspect ratio (16:9, 4:3, Ultrawide)",
                                "Widen or narrow the field of view outside the clinic",
                                "Cap max FPS or sync automatically with monitor Hz",
                                "Sync frame presentation to prevent screen tearing",
                                "Select texture filtering (PS2 Native, Bilinear, Nearest)",
                                "Sharpen textures viewed at oblique angles",
                                "Smooth jagged geometry edges with FXAA",
                                "Soften flashlight-cast shadow edges",
                                "Adjust VHS static grain (0 = off, 10 = PS2 default)",
                                "Apply AMD CAS image sharpening pass",
                                "Adjust overall mid-tone brightness",
                                "Adjust contrast between dark and bright areas",
                                "Adjust color intensity across the screen",
                                "Shift color balance between cool and warm tones",
                                "Show or hide the performance overlay (F3)",
                                "Restore all settings to their default values"
                            };
                            const char **gDesc = isEsDesc ? kGfxDescEs : kGfxDescEn;
                            drawOptionDescBar(padX, gDesc[std::clamp(pcGfxSelectedRow, 0, 18)]);
                        }

                        const char *ftrText = (ps2_vk_host::getTime() < pcGfxSavedBannerUntil)
                            ? tr.ftrSaved : tr.ftrHint;
                        drawCenteredText(boxX0, footerY0, boxX1, footerY1, ftrFontSz, kColDarkBlue, ftrText);
                    }
                }

                const bool hideCursor = (ps2_vk_host::isBorderlessFullscreen() || ps2_vk_host::isShsmPointerCursorActive()) &&
                                        !showSaveMenu && !showPcGfxMenu && !isShsmMenuScreen;
                ps2_vk_host::setCursorHidden(hideCursor);
                if (hideCursor)
                {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
                }

                // Native SH:SM Pause Menu & UI mouse navigation synced directly to live RAM SH1RButton focus/bounds
                if (!benchMode && skipIntroFinished && !showSaveMenu && !showPcGfxMenu && pcMenuTab == 0 && isShsmMenuScreen)
                {
                    static int32_t s_prevUiScreen = -1;
                    static int s_pauseTargetIdx = -1;
                    static bool s_pausePendingClick = false;
                    static uint16_t s_uiPulseMask = 0u;
                    static double s_uiPulseEndT = 0.0;
                    static double s_uiNextStepT = 0.0;
                    static ImVec2 s_prevUiMouse(-1.0f, -1.0f);
                    static std::vector<ShsmUiBtn> s_uiBtns;

                    const double nowUi = ps2_vk_host::getTime();
                    const bool isPauseMenu = (activeUiScreenId == 38 || activeUiScreenId == 39 || activeUiScreenId == 24);
                    if (activeUiScreenId != s_prevUiScreen)
                    {
                        s_prevUiScreen = activeUiScreenId;
                        s_pauseTargetIdx = -1;
                        s_pausePendingClick = false;
                        s_uiPulseMask = 0u;
                        s_uiPulseEndT = 0.0;
                        s_uiNextStepT = nowUi + 0.08;
                        s_prevUiMouse = ImVec2(-1.0f, -1.0f);
                        ps2SetSyntheticPadMask(0u);
                    }

                    // Expire active synthetic pulse
                    if (s_uiPulseMask != 0u && nowUi >= s_uiPulseEndT)
                    {
                        s_uiPulseMask = 0u;
                        ps2SetSyntheticPadMask(0u);
                    }

                    auto queuePulse = [&](uint16_t mask, double holdSec = 0.032, double gapSec = 0.045) {
                        s_uiPulseMask = mask;
                        s_uiPulseEndT = nowUi + holdSec;
                        s_uiNextStepT = nowUi + holdSec + gapSec;
                        ps2SetSyntheticPadMask(mask);
                    };

                    const ImGuiIO &uiIo = ImGui::GetIO();
                    const ImVec2 mPos = uiIo.MousePos;
                    const bool mouseMoved = (s_prevUiMouse.x >= 0.0f) &&
                                            (std::fabs(mPos.x - s_prevUiMouse.x) > 0.5f || std::fabs(mPos.y - s_prevUiMouse.y) > 0.5f);
                    s_prevUiMouse = mPos;

                    const ps2_vk::VkPerfStats vpSt = vkBackendPtr->getPerfStats();
                    const float vpX = vpSt.presentX;
                    const float vpY = vpSt.presentY;
                    const float vpW = std::max(1.0f, vpSt.presentW);
                    const float vpH = std::max(1.0f, vpSt.presentH);
                    const float nx = (mPos.x - vpX) / vpW;
                    const float ny = (mPos.y - vpY) / vpH;

                    const bool leftClick = ImGui::IsMouseClicked(0);
                    const bool rightClick = ImGui::IsMouseClicked(1);
                    const float wheel = uiIo.MouseWheel;

                    if (isPauseMenu)
                    {
                        int realFocusedIdx = -1;
                        readShsmScreenButtons(activeUiScreenId, s_uiBtns, realFocusedIdx);

                        int hovIdx = -1;
                        if (!s_uiBtns.empty())
                        {
                            for (int i = 0; i < static_cast<int>(s_uiBtns.size()); ++i)
                            {
                                const ShsmUiBtn &b = s_uiBtns[static_cast<size_t>(i)];
                                if (nx >= (b.nx0 - 0.03f) && nx <= (b.nx1 + 0.03f) &&
                                    ny >= (b.ny0 - 0.012f) && ny <= (b.ny1 + 0.012f))
                                {
                                    hovIdx = i;
                                    break;
                                }
                            }
                        }

                        if (hovIdx >= 0 && mouseMoved)
                        {
                            s_pauseTargetIdx = hovIdx;
                        }
                        if (hovIdx >= 0 && leftClick)
                        {
                            s_pauseTargetIdx = hovIdx;
                            s_pausePendingClick = true;
                        }
                        if (rightClick && s_uiPulseMask == 0u && nowUi >= s_uiNextStepT)
                        {
                            s_pausePendingClick = false;
                            s_pauseTargetIdx = -1;
                            queuePulse(0x2000u); // Circle = back / resume
                        }
                        else if (wheel > 0.1f && s_uiPulseMask == 0u && nowUi >= s_uiNextStepT)
                        {
                            s_pausePendingClick = false;
                            s_pauseTargetIdx = -1;
                            queuePulse(0x0010u); // D-Pad Up
                        }
                        else if (wheel < -0.1f && s_uiPulseMask == 0u && nowUi >= s_uiNextStepT)
                        {
                            s_pausePendingClick = false;
                            s_pauseTargetIdx = -1;
                            queuePulse(0x0040u); // D-Pad Down
                        }

                        // Step toward hovered/clicked option using LIVE RAM focus (never drifts out of sync!)
                        if (s_uiPulseMask == 0u && nowUi >= s_uiNextStepT && realFocusedIdx >= 0 && s_pauseTargetIdx >= 0)
                        {
                            if (realFocusedIdx != s_pauseTargetIdx)
                            {
                                if (s_pauseTargetIdx > realFocusedIdx)
                                    queuePulse(0x0040u); // D-Pad Down
                                else
                                    queuePulse(0x0010u); // D-Pad Up
                            }
                            else if (s_pausePendingClick)
                            {
                                s_pausePendingClick = false;
                                queuePulse(0x4000u); // Cross = select
                            }
                        }
                        else if (s_uiPulseMask == 0u && nowUi >= s_uiNextStepT && s_pausePendingClick && s_uiBtns.empty())
                        {
                            s_pausePendingClick = false;
                            queuePulse(0x4000u);
                        }
                    }
                    else
                    {
                        // Other native SH:SM menus (Main Menu=24, Options=26/44 when on native tab)
                        const bool inPcTabBar = isShsmOptionsScreen && (ny >= 0.15f && ny <= 0.25f && nx >= 0.25f && nx <= 0.75f);
                        if (s_uiPulseMask == 0u && nowUi >= s_uiNextStepT)
                        {
                            if (wheel > 0.1f) queuePulse(0x0010u);
                            else if (wheel < -0.1f) queuePulse(0x0040u);
                            else if (rightClick) queuePulse(0x2000u);
                            else if (leftClick && !inPcTabBar && nx >= 0.0f && nx <= 1.0f && ny >= 0.0f && ny <= 1.0f)
                                queuePulse(0x4000u);
                        }
                    }
                }
                else if (!benchMode && skipIntroFinished)
                {
                    ps2SetSyntheticPadMask(0u);
                }

                ps2_vk_host::setUiCapturingKeyboard(ImGui::GetIO().WantCaptureKeyboard || showSaveMenu || showPcGfxMenu ||
                                                    (ps2_vk_host::getTime() < pcGfxCloseReleaseUntil));
#endif
            };
            vkBackendPtr->renderAndPresentFrame(uiFn, toastOverlay);
            const uint32_t presentedNow = vkBackendPtr->consumePresentedFrameCount();
            perfFrameAccum += presentedNow;
            if (benchMode && (benchStage == 4 || benchStage == 7))
            {
                benchFrames += presentedNow;
                benchRenderMsSum += vkBackendPtr->getPerfStats().frameRenderMs * static_cast<double>(presentedNow);
            }
        }

        if (ps2_vk_host::windowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }

        // Software frame pacer for the Vulkan main loop
        {
            const int curTargetFps = resolveTargetFps();
            const auto curFramePeriod = std::chrono::microseconds(
                std::max<int64_t>(4166, 1000000 / std::max(60, curTargetFps)));
            nextFrameTime += curFramePeriod;
            const auto now = std::chrono::steady_clock::now();
            if (nextFrameTime > now)
            {
                if (nextFrameTime - now > std::chrono::milliseconds(2))
                {
                    std::this_thread::sleep_until(nextFrameTime - std::chrono::milliseconds(1));
                }
                while (std::chrono::steady_clock::now() < nextFrameTime)
                {
                    std::this_thread::yield();
                }
            }
            else if (now - nextFrameTime > std::chrono::milliseconds(100))
            {
                nextFrameTime = now;
            }
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    ::ps2ShutdownVu1Worker(&m_memory);

    if (vkBackendPtr)
    {
        g_activeVkBackend.store(nullptr, std::memory_order_release);
        vkBackendPtr->shutdownVk();
        vkBackendPtr = nullptr;
        m_gs.setRasterBackend(nullptr);
    }
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    ps2_vk_host::shutdownWindow();

    RUNTIME_LOG("[run] exiting loop");
#else
    // A blank image to use as a framebuffer (fallback for CPU backend)
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    ps2_gl::GSGlBackend *glBackendPtr = nullptr;
    {
        const char *backendEnv = std::getenv("PS2X_GS_BACKEND");
        const bool wantCpu = (backendEnv && std::strcmp(backendEnv, "cpu") == 0);
        if (!wantCpu)
        {
            int gsScale = 3;
            if (const char *scaleEnv = std::getenv("PS2X_GS_SCALE"))
            {
                const int parsed = std::atoi(scaleEnv);
                if (parsed >= 1 && parsed <= 4)
                    gsScale = parsed;
            }
            auto glBackend = std::make_unique<ps2_gl::GSGlBackend>(gsScale);
            if (glBackend->initGl())
            {
                glBackendPtr = glBackend.get();
                g_activeGlBackend.store(glBackendPtr, std::memory_order_release);
                m_gs.setRasterBackend(std::move(glBackend));
            }
        }
    }

    // Lightweight Contrast-Adaptive Sharpening (CAS) presentation shader on GPU
    static const char *kCasFragShader = R"GLSL(
#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec2 uTexelSize;
uniform float uSharpness;
out vec4 finalColor;
void main()
{
    vec3 c = texture(texture0, fragTexCoord).rgb;
    if (uSharpness <= 0.001)
    {
        finalColor = vec4(c, 1.0) * fragColor;
        return;
    }
    vec3 n = texture(texture0, fragTexCoord + vec2(0.0, -uTexelSize.y)).rgb;
    vec3 s = texture(texture0, fragTexCoord + vec2(0.0,  uTexelSize.y)).rgb;
    vec3 e = texture(texture0, fragTexCoord + vec2( uTexelSize.x, 0.0)).rgb;
    vec3 w = texture(texture0, fragTexCoord + vec2(-uTexelSize.x, 0.0)).rgb;
    vec3 mn = min(c, min(min(n, s), min(e, w)));
    vec3 mx = max(c, max(max(n, s), max(e, w)));
    vec3 amp = clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0);
    vec3 weight = -sqrt(amp) * (uSharpness * 0.2);
    vec3 outCol = clamp((c + (n + s + e + w) * weight) / (1.0 + 4.0 * weight), 0.0, 1.0);
    finalColor = vec4(outCol, 1.0) * fragColor;
}
)GLSL";
    Shader presentShader = LoadShaderFromMemory(nullptr, kCasFragShader);
    const int locTexelSize = (presentShader.id > 0) ? GetShaderLocation(presentShader, "uTexelSize") : -1;
    const int locSharpness = (presentShader.id > 0) ? GetShaderLocation(presentShader, "uSharpness") : -1;
#endif

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    const std::string defaultSaveStatePath = []() -> std::string {
        if (const char *envPath = std::getenv("PS2X_SAVESTATE_PATH"); envPath && envPath[0] != '\0')
            return std::string(envPath);
        return "savestate_slot0.bin";
    }();

    int pendingStateOp = 0; // 0=none, 1=save, 2=load
    std::string pendingStatePath;
    std::string stateToastText;
    Color stateToastColor = GREEN;
    double stateToastUntil = 0.0;

    uint64_t tick = 0;
    const char *diagDirEnv = std::getenv("PS2X_DIAG_DIR");
    const std::string diagDir = (diagDirEnv && diagDirEnv[0] != '\0') ? std::string(diagDirEnv) : std::string();
    bool diagLoaded = false;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        if (!diagDir.empty() && !diagLoaded && tick == 30 && pendingStateOp == 0)
        {
            diagLoaded = true;
            pendingStateOp = 2;
            pendingStatePath = defaultSaveStatePath;
            m_eeScheduler->requestStatePause(false);
        }
        // Hotkeys: F11 / Alt+Enter toggles borderless fullscreen; F5 saves state; F7 loads state
        if (IsKeyPressed(KEY_F11) ||
            (IsKeyPressed(KEY_ENTER) && (IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT))))
        {
            ToggleBorderlessWindowed();
        }
        if (pendingStateOp == 0)
        {
            if (IsKeyPressed(KEY_F5))
            {
                pendingStateOp = 1;
                pendingStatePath = defaultSaveStatePath;
                m_eeScheduler->requestStatePause(true);
            }
            else if (IsKeyPressed(KEY_F7))
            {
                pendingStateOp = 2;
                pendingStatePath = defaultSaveStatePath;
                m_eeScheduler->requestStatePause(false);
            }
        }

        if (pendingStateOp != 0 && m_eeScheduler->isPausedForState())
        {
            std::string errMsg;
            bool ok = false;
            if (pendingStateOp == 1)
            {
                ok = saveFullStateOnMainThread(*this,
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                                               glBackendPtr,
#endif
                                               pendingStatePath, errMsg);
                stateToastText = ok ? "Estado guardado (F5)" : ("Error F5: " + errMsg);
                stateToastColor = ok ? Color{80, 235, 120, 255} : Color{255, 95, 95, 255};
            }
            else if (pendingStateOp == 2)
            {
                ok = loadFullStateOnMainThread(*this,
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
                                               glBackendPtr,
#endif
                                               pendingStatePath, errMsg);
                stateToastText = ok ? "Estado cargado (F7)" : ("Error F7: " + errMsg);
                stateToastColor = ok ? Color{90, 210, 255, 255} : Color{255, 95, 95, 255};
            }
            stateToastUntil = GetTime() + 2.5;
            pendingStateOp = 0;
            pendingStatePath.clear();
            m_eeScheduler->resumeFromStatePause();
        }
        ++tick;

        Texture2D activeTex = frameTex;
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        if (glBackendPtr)
        {
            glBackendPtr->setHostViewport(GetScreenWidth(), GetScreenHeight());
            m_gs.latchHostPresentationFrame();

            const auto &glRes = glBackendPtr->lastPresentResult();
            if (glRes.valid && glRes.textureId != 0u)
            {
                activeTex.id = glRes.textureId;
                activeTex.width = static_cast<int>(glRes.texWidth);
                activeTex.height = static_cast<int>(glRes.texHeight);
                activeTex.mipmaps = 1;
                activeTex.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                presentWidth = glRes.displayWidth;
                presentHeight = glRes.displayHeight;
            }
        }
        else
#endif
        {
            UploadFrame(frameTex, this, presentWidth, presentHeight);
        }

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        // Present PS2 anamorphic output at true 16:9 display aspect ratio across all 16:9 resolutions
        constexpr float kTargetAspect = 16.0f / 9.0f;
        float dstWidth = screenWidth;
        float dstHeight = screenWidth / kTargetAspect;
        if (dstHeight > screenHeight)
        {
            dstHeight = screenHeight;
            dstWidth = screenHeight * kTargetAspect;
        }
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        if (presentShader.id > 0 && activeTex.width > 0 && activeTex.height > 0)
        {
            const float texelSz[2] = {1.0f / static_cast<float>(activeTex.width), 1.0f / static_cast<float>(activeTex.height)};
            const float sharpness = 0.65f;
            if (locTexelSize >= 0) SetShaderValue(presentShader, locTexelSize, texelSz, SHADER_UNIFORM_VEC2);
            if (locSharpness >= 0) SetShaderValue(presentShader, locSharpness, &sharpness, SHADER_UNIFORM_FLOAT);
            BeginShaderMode(presentShader);
            DrawTexturePro(activeTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            EndShaderMode();
        }
        else
#endif
        {
            DrawTexturePro(activeTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        }
        if (!stateToastText.empty() && GetTime() < stateToastUntil)
        {
            const int fontSize = 20;
            const int tw = MeasureText(stateToastText.c_str(), fontSize);
            DrawRectangle(16, 40, tw + 24, 34, Color{10, 12, 16, 210});
            DrawRectangleLines(16, 40, tw + 24, 34, stateToastColor);
            DrawText(stateToastText.c_str(), 28, 47, fontSize, stateToastColor);
        }
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        EndDrawing();
        if (!diagDir.empty() && tick == 100)
        {
            TakeScreenshot((diagDir + "/cap_100.png").c_str());
            requestStop();
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
    }
    {
        ::ps2ShutdownVu1Worker(&m_memory);
    }

#if defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (glBackendPtr)
    {
        g_activeGlBackend.store(nullptr, std::memory_order_release);
        glBackendPtr->shutdownGl();
        glBackendPtr = nullptr;
        m_gs.setRasterBackend(nullptr);
    }
    if (presentShader.id > 0)
    {
        UnloadShader(presentShader);
    }
#endif
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
#endif
}
