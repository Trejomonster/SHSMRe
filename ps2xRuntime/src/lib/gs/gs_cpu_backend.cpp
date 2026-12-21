#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace GSInternal;

extern uint64_t g_gsDrawStateGen;

namespace
{
    // Lightweight persistent thread pool for parallelizing GS scanline rasterization
    // and framebuffer presentation across CPU cores.
    class GsRowThreadPool
    {
    public:
        static GsRowThreadPool &instance()
        {
            static GsRowThreadPool pool;
            return pool;
        }

        void parallelForRows(int yBegin, int yEnd, const std::function<void(int, int)> &fn)
        {
            const int totalRows = yEnd - yBegin;
            if (totalRows <= 0)
                return;
            const int numWorkers = static_cast<int>(m_workers.size());
            const int totalThreads = numWorkers + 1;
            if (numWorkers == 0 || totalRows < totalThreads * 2)
            {
                fn(yBegin, yEnd);
                return;
            }

            std::lock_guard<std::mutex> dispatchLock(m_dispatchMutex);
            m_fn = &fn;
            m_bandFn = nullptr;
            m_yBegin = yBegin;
            m_yEnd = yEnd;
            m_remaining.store(numWorkers, std::memory_order_release);
            m_generation.fetch_add(1u, std::memory_order_release);
            if (m_sleepingWorkers.load(std::memory_order_acquire) > 0)
            {
                {
                    std::lock_guard<std::mutex> lk(m_cvMutex);
                }
                m_cv.notify_all();
            }

            // Caller executes chunk 0
            const int rowsPerThread = (totalRows + totalThreads - 1) / totalThreads;
            const int myEnd = std::min(yEnd, yBegin + rowsPerThread);
            fn(yBegin, myEnd);

            // Spin waiting for workers to finish
            while (m_remaining.load(std::memory_order_acquire) > 0)
            {
                std::this_thread::yield();
            }
            m_fn = nullptr;
        }

        void parallelForBands(int numBands, const std::function<void(int)> &bandFn)
        {
            if (numBands <= 0)
                return;
            const int numWorkers = static_cast<int>(m_workers.size());
            if (numWorkers == 0 || numBands <= 1)
            {
                for (int b = 0; b < numBands; ++b)
                    bandFn(b);
                return;
            }

            std::lock_guard<std::mutex> dispatchLock(m_dispatchMutex);
            m_fn = nullptr;
            m_bandFn = &bandFn;
            m_numBands = numBands;
            m_nextBand.store(0, std::memory_order_release);
            m_remaining.store(numWorkers, std::memory_order_release);
            m_generation.fetch_add(1u, std::memory_order_release);
            if (m_sleepingWorkers.load(std::memory_order_acquire) > 0)
            {
                {
                    std::lock_guard<std::mutex> lk(m_cvMutex);
                }
                m_cv.notify_all();
            }

            while (true)
            {
                const int b = m_nextBand.fetch_add(1, std::memory_order_relaxed);
                if (b >= numBands)
                    break;
                bandFn(b);
            }

            while (m_remaining.load(std::memory_order_acquire) > 0)
            {
                std::this_thread::yield();
            }
            m_bandFn = nullptr;
        }

    private:
        GsRowThreadPool()
        {
            const unsigned hc = std::thread::hardware_concurrency();
            const unsigned targetThreads = std::clamp(hc ? (hc >= 12u ? 6u : hc) : 4u, 1u, 6u);
            const unsigned numWorkers = (targetThreads > 1u) ? (targetThreads - 1u) : 0u;
            m_workers.reserve(numWorkers);
            for (unsigned i = 0; i < numWorkers; ++i)
            {
                m_workers.emplace_back([this, workerIdx = static_cast<int>(i + 1), totalThreads = static_cast<int>(targetThreads)]()
                                       { workerLoop(workerIdx, totalThreads); });
            }
        }

        ~GsRowThreadPool()
        {
            {
                std::lock_guard<std::mutex> lk(m_cvMutex);
                m_stop.store(true, std::memory_order_release);
                m_generation.fetch_add(1u, std::memory_order_release);
            }
            m_cv.notify_all();
            for (std::thread &t : m_workers)
            {
                if (t.joinable())
                    t.join();
            }
        }

        void workerLoop(int workerIdx, int totalThreads)
        {
            uint64_t seenGen = 0u;
            while (true)
            {
                // Spin briefly before sleeping on condition variable for low-latency dispatch
                uint64_t curGen = m_generation.load(std::memory_order_acquire);
                if (curGen == seenGen)
                {
                    for (int spin = 0; spin < 12000; ++spin)
                    {
                        curGen = m_generation.load(std::memory_order_acquire);
                        if (curGen != seenGen)
                            break;
                    }
                }
                if (curGen == seenGen)
                {
                    m_sleepingWorkers.fetch_add(1, std::memory_order_acq_rel);
                    std::unique_lock<std::mutex> lk(m_cvMutex);
                    m_cv.wait(lk, [&]()
                              { return m_generation.load(std::memory_order_acquire) != seenGen || m_stop.load(std::memory_order_acquire); });
                    m_sleepingWorkers.fetch_sub(1, std::memory_order_acq_rel);
                    curGen = m_generation.load(std::memory_order_acquire);
                }
                if (m_stop.load(std::memory_order_acquire))
                    return;
                seenGen = curGen;

                if (const auto *bandFn = m_bandFn)
                {
                    const int nb = m_numBands;
                    while (true)
                    {
                        const int b = m_nextBand.fetch_add(1, std::memory_order_relaxed);
                        if (b >= nb)
                            break;
                        (*bandFn)(b);
                    }
                }
                else if (const auto *fn = m_fn)
                {
                    const int totalRows = m_yEnd - m_yBegin;
                    const int rowsPerThread = (totalRows + totalThreads - 1) / totalThreads;
                    const int startY = m_yBegin + workerIdx * rowsPerThread;
                    const int endY = std::min(m_yEnd, startY + rowsPerThread);
                    if (startY < endY)
                    {
                        (*fn)(startY, endY);
                    }
                }
                m_remaining.fetch_sub(1, std::memory_order_release);
            }
        }

        std::mutex m_dispatchMutex;
        std::mutex m_cvMutex;
        std::condition_variable m_cv;
        std::atomic<uint64_t> m_generation{0u};
        std::atomic<int> m_remaining{0};
        std::atomic<int> m_sleepingWorkers{0};
        std::atomic<int> m_nextBand{0};
        std::atomic<bool> m_stop{false};
        const std::function<void(int, int)> *m_fn = nullptr;
        const std::function<void(int)> *m_bandFn = nullptr;
        int m_yBegin = 0;
        int m_yEnd = 0;
        int m_numBands = 0;
        std::vector<std::thread> m_workers;
    };

    // 512-bit VRAM page bitmap (1 bit per 8 KB GS page across 4 MB VRAM) for exact hazard checks
    struct VramPageMask
    {
        uint64_t bits[8]{};
    };

    static inline void clearPageMask(VramPageMask &m)
    {
        std::memset(m.bits, 0, sizeof(m.bits));
    }

    static inline bool pageMaskOverlaps(const VramPageMask &a, const VramPageMask &b)
    {
        uint64_t acc = 0u;
        for (int i = 0; i < 8; ++i)
            acc |= (a.bits[i] & b.bits[i]);
        return acc != 0u;
    }

    static inline void pageMaskOr(VramPageMask &dst, const VramPageMask &src)
    {
        for (int i = 0; i < 8; ++i)
            dst.bits[i] |= src.bits[i];
    }

    static inline void markPageRange(VramPageMask &m, uint32_t baseBlock, uint32_t bw, uint32_t psm, uint32_t heightPx)
    {
        const uint32_t startPage = (baseBlock >> 5u) & 511u;
        uint32_t pageW = 64u, pageH = 32u;
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
        case GS_PSM_Z32:
        case GS_PSM_Z24:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            pageW = 64u; pageH = 32u; break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageW = 64u; pageH = 64u; break;
        case GS_PSM_T8:
            pageW = 128u; pageH = 64u; break;
        case GS_PSM_T4:
            pageW = 128u; pageH = 128u; break;
        default:
            pageW = 64u; pageH = 32u; break;
        }
        const uint32_t widthPx = std::max<uint32_t>(bw, 1u) * 64u;
        const uint32_t pagesX = std::max<uint32_t>(1u, (widthPx + pageW - 1u) / pageW);
        const uint32_t pagesY = std::max<uint32_t>(1u, (std::max<uint32_t>(heightPx, 1u) + pageH - 1u) / pageH);
        const uint32_t extra = (baseBlock & 31u) ? pagesX : 0u;
        const uint32_t numPages = std::min<uint32_t>(512u, pagesX * pagesY + extra);
        for (uint32_t i = 0u; i < numPages; ++i)
        {
            const uint32_t p = (startPage + i) & 511u;
            m.bits[p >> 6u] |= (1ull << (p & 63u));
        }
    }

    // Depth-8 FIFO async background flusher so 64-row GS band rasterization and post-processing
    // sprites execute in strict FIFO order on Cores 2..7 while overlapping with EE + VIF1 + VU1 on Core 0.
    class GsAsyncFlusher
    {
    public:
        static constexpr uint32_t kCap = 128u;
        static constexpr uint32_t kTriCap = 16u;

        static GsAsyncFlusher &instance()
        {
            static GsAsyncFlusher flusher;
            return flusher;
        }

        void waitForSpace()
        {
            if (m_inFlight.load(std::memory_order_acquire) < kCap)
                return;
            for (int spin = 0; spin < 4000; ++spin)
            {
                if (m_inFlight.load(std::memory_order_acquire) < kCap)
                    return;
            }
            std::unique_lock<std::mutex> lk(m_mtx);
            m_doneCv.wait(lk, [this]() { return m_inFlight.load(std::memory_order_acquire) < kCap; });
        }

        void waitForTriSpace()
        {
            if (m_triInFlight.load(std::memory_order_acquire) < kTriCap && m_inFlight.load(std::memory_order_acquire) < kCap)
                return;
            for (int spin = 0; spin < 4000; ++spin)
            {
                if (m_triInFlight.load(std::memory_order_acquire) < kTriCap && m_inFlight.load(std::memory_order_acquire) < kCap)
                    return;
            }
            std::unique_lock<std::mutex> lk(m_mtx);
            m_doneCv.wait(lk, [this]() {
                return m_triInFlight.load(std::memory_order_acquire) < kTriCap && m_inFlight.load(std::memory_order_acquire) < kCap;
            });
        }

        void submit(std::function<void()> &&job, const VramPageMask &readPages, const VramPageMask &writePages, bool usesTriSlot = false)
        {
            if (usesTriSlot)
                waitForTriSpace();
            else
                waitForSpace();
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                const uint32_t idx = m_tail & (kCap - 1u);
                m_slots[idx].job = std::move(job);
                m_slots[idx].readPages = readPages;
                m_slots[idx].writePages = writePages;
                m_slots[idx].usesTriSlot = usesTriSlot;
                m_slots[idx].active = true;
                ++m_tail;
                if (usesTriSlot)
                    m_triInFlight.fetch_add(1u, std::memory_order_release);
                m_inFlight.fetch_add(1u, std::memory_order_release);
            }
            m_cv.notify_one();
        }

        void wait()
        {
            if (m_inFlight.load(std::memory_order_acquire) == 0u)
                return;
            for (int spin = 0; spin < 8000; ++spin)
            {
                if (m_inFlight.load(std::memory_order_acquire) == 0u)
                    return;
            }
            std::unique_lock<std::mutex> lk(m_mtx);
            m_doneCv.wait(lk, [this]() { return m_inFlight.load(std::memory_order_acquire) == 0u; });
        }

        void waitIfOverlaps(const VramPageMask &mask, bool checkReads)
        {
            waitIfOverlapsBefore(mask, checkReads, UINT64_MAX);
        }

        void waitIfOverlapsBefore(const VramPageMask &mask, bool checkReads, uint64_t barrierTail)
        {
            if (m_inFlight.load(std::memory_order_acquire) == 0u)
                return;
            std::unique_lock<std::mutex> lk(m_mtx);
            auto hasConflict = [&]() -> bool {
                const uint32_t n = m_inFlight.load(std::memory_order_acquire);
                for (uint32_t i = 0u; i < n; ++i)
                {
                    const uint64_t seq = m_head + i;
                    if (seq >= barrierTail)
                        break;
                    const auto &s = m_slots[seq & (kCap - 1u)];
                    if (!s.active) continue;
                    if (pageMaskOverlaps(mask, s.writePages)) return true;
                    if (checkReads && pageMaskOverlaps(mask, s.readPages)) return true;
                }
                return false;
            };
            if (!hasConflict())
                return;
            m_doneCv.wait(lk, [&]() { return !hasConflict(); });
        }

        uint64_t beginPresent(const VramPageMask &dispMask)
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_presentMask = dispMask;
            m_presentBarrierTail = m_tail;
            m_presentActive.store(true, std::memory_order_release);
            return m_presentBarrierTail;
        }

        void endPresent()
        {
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                m_presentActive.store(false, std::memory_order_release);
            }
            m_presentCv.notify_all();
        }

        void waitPresentClear(const VramPageMask &writeMask)
        {
            if (!m_presentActive.load(std::memory_order_acquire))
                return;
            std::unique_lock<std::mutex> lk(m_mtx);
            if (!m_presentActive.load(std::memory_order_acquire) || !pageMaskOverlaps(writeMask, m_presentMask))
                return;
            m_presentCv.wait(lk, [&]() {
                return !m_presentActive.load(std::memory_order_acquire) || !pageMaskOverlaps(writeMask, m_presentMask);
            });
        }

        void waitPresentClearAll()
        {
            if (!m_presentActive.load(std::memory_order_acquire))
                return;
            std::unique_lock<std::mutex> lk(m_mtx);
            m_presentCv.wait(lk, [&]() { return !m_presentActive.load(std::memory_order_acquire); });
        }

        bool isBusy() const
        {
            return m_inFlight.load(std::memory_order_acquire) != 0u;
        }

    private:
        struct Slot
        {
            std::function<void()> job;
            VramPageMask readPages{};
            VramPageMask writePages{};
            bool usesTriSlot = false;
            bool active = false;
        };

        GsAsyncFlusher()
        {
            m_thread = std::thread([this]() { loop(); });
        }

        ~GsAsyncFlusher()
        {
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                m_stop = true;
            }
            m_cv.notify_one();
            m_presentCv.notify_all();
            if (m_thread.joinable())
                m_thread.join();
        }

        void loop()
        {
            while (true)
            {
                std::function<void()> job;
                uint32_t curIdx = 0u;
                {
                    std::unique_lock<std::mutex> lk(m_mtx);
                    m_cv.wait(lk, [this]() { return m_head != m_tail || m_stop; });
                    if (m_stop && m_head == m_tail)
                        return;
                    curIdx = static_cast<uint32_t>(m_head & (kCap - 1u));
                    // Never overwrite the framebuffer pages currently being read out by Present()
                    // for jobs queued at or after beginPresent(). Jobs queued before beginPresent()
                    // must complete first because Present() is waiting for them.
                    if (m_presentActive.load(std::memory_order_acquire) &&
                        m_head >= m_presentBarrierTail &&
                        pageMaskOverlaps(m_slots[curIdx].writePages, m_presentMask))
                    {
                        m_presentCv.wait(lk, [this, curIdx]() {
                            return m_stop ||
                                   !m_presentActive.load(std::memory_order_acquire) ||
                                   m_head < m_presentBarrierTail ||
                                   !pageMaskOverlaps(m_slots[curIdx].writePages, m_presentMask);
                        });
                        if (m_stop && m_head == m_tail)
                            return;
                    }
                    job = std::move(m_slots[curIdx].job);
                }
                if (job)
                    job();
                {
                    std::lock_guard<std::mutex> lk(m_mtx);
                    const bool wasTri = m_slots[curIdx].usesTriSlot;
                    m_slots[curIdx].usesTriSlot = false;
                    m_slots[curIdx].active = false;
                    ++m_head;
                    if (wasTri)
                        m_triInFlight.fetch_sub(1u, std::memory_order_release);
                    m_inFlight.fetch_sub(1u, std::memory_order_release);
                }
                m_doneCv.notify_all();
            }
        }

        std::mutex m_mtx;
        std::condition_variable m_cv;
        std::condition_variable m_doneCv;
        std::condition_variable m_presentCv;
        std::atomic<uint32_t> m_inFlight{0u};
        std::atomic<uint32_t> m_triInFlight{0u};
        std::atomic<bool> m_presentActive{false};
        VramPageMask m_presentMask{};
        uint64_t m_presentBarrierTail = 0u;
        uint64_t m_head = 0u;
        uint64_t m_tail = 0u;
        bool m_stop = false;
        Slot m_slots[kCap]{};
        std::thread m_thread;
    };

    // Band-parallel triangle/sprite batch queue sidecar (keyed by GSCpuBackend* to avoid header changes)
    struct QueuedTri
    {
        uint32_t stateIdx = 0u;
        uint16_t paletteIdx = 0xFFFFu;
        uint8_t isSprite = 0u;
        int16_t minY = 0;
        int16_t maxY = 0;
        std::array<GSVertex, 3> v{};
    };

    struct AsyncBatchSlot
    {
        std::vector<GSDrawState> states;
        std::vector<std::array<u32, 256>> palettes;
        std::vector<QueuedTri> tris;
    };

    struct TriBatchQueue
    {
        const GSCpuBackend *owner = nullptr;
        std::vector<GSDrawState> states;
        std::vector<std::array<u32, 256>> palettes;
        std::vector<QueuedTri> tris;
        // Depth-16 ring of pre-allocated batch slots consumed in strict FIFO order by GsAsyncFlusher
        AsyncBatchSlot ring[GsAsyncFlusher::kTriCap]{};
        uint32_t ringWrite = 0u;
        VramPageMask readPages{};
        VramPageMask writePages{};
        VramPageMask lastTransferPages{};
        bool hasTransferPages = false;
        u32 fbp = 0u;
        u32 fbw = 0u;
        u8 fpsm = 0xFFu;
        int minY = 4096;
        int maxY = -1;
        int64_t totalBboxPx = 0;
        uint64_t lastStateGen = 0u;
        uint32_t lastStateIdx = 0u;
        uint16_t lastPalIdx = 0xFFFFu;
        uint64_t lastPalGen = 0u;
        uint8_t lastPalPsm = 0xFFu;
        uint8_t lastPalCpsm = 0xFFu;
        uint8_t lastPalCsm = 0xFFu;
        uint8_t lastPalCsa = 0xFFu;
        uint8_t lastPalTa0 = 0xFFu;
        uint8_t lastPalTa1 = 0xFFu;
        bool lastPalAem = false;
    };

    static TriBatchQueue s_triQueues[4]{};
    static thread_local int t_bandClipY0 = -1;
    static thread_local int t_bandClipY1 = -1;
    static thread_local const u32 *t_bandPalette = nullptr;
    static thread_local bool t_inAsyncDirectSprite = false;
    static const GSPrimitiveBatch kFlushTriAsyncSentinel{};
    static const GSPrimitiveBatch kFlushTriSentinel = []() {
        GSPrimitiveBatch b{};
        b.vertexCount = 0u;
        b.state.prim.type = GS_PRIM_LINE; // non-zero => sync flush + wait for async flusher
        return b;
    }();

    static inline TriBatchQueue &triQueueFor(const GSCpuBackend *self)
    {
        if (s_triQueues[0].owner == self) return s_triQueues[0];
        if (s_triQueues[1].owner == self) return s_triQueues[1];
        for (auto &q : s_triQueues)
            if (q.owner == self) return q;
        for (auto &q : s_triQueues)
        {
            if (q.owner == nullptr)
            {
                q.owner = self;
                q.states.reserve(256);
                q.palettes.reserve(256);
                q.tris.reserve(8192);
                return q;
            }
        }
        return s_triQueues[3];
    }

    static inline bool tbpOverlapsCt32Fb(u32 tbpBlocks, u32 fbpBlocks, u32 fbwPages, u32 tbwPages)
    {
        const u32 fbEnd = fbpBlocks + std::max<u32>(fbwPages, 1u) * 512u;
        const u32 texEnd = tbpBlocks + std::max<u32>(tbwPages, 1u) * 512u;
        return (tbpBlocks < fbEnd) && (texEnd > fbpBlocks);
    }
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }

    // Local TU-private swizzle lookup tables for C32, C16, C16S, Z32, Z16, Z16S, P8, P4 so MSVC can inline
    // pixel reads/writes directly into hot DrawSprite / DrawTriangle / Present loops.
    static GSMem::PixelStorageTraits<GSMem::C32>::PageLookupTableT s_fastPageTableC32{};
    static GSMem::PixelStorageTraits<GSMem::C16>::PageLookupTableT s_fastPageTableC16{};
    static GSMem::PixelStorageTraits<GSMem::C16S>::PageLookupTableT s_fastPageTableC16S{};
    static GSMem::PixelStorageTraits<GSMem::Z32>::PageLookupTableT s_fastPageTableZ32{};
    static GSMem::PixelStorageTraits<GSMem::Z16>::PageLookupTableT s_fastPageTableZ16{};
    static GSMem::PixelStorageTraits<GSMem::Z16S>::PageLookupTableT s_fastPageTableZ16S{};
    static GSMem::PixelStorageTraits<GSMem::P8>::PageLookupTableT s_fastPageTableP8{};
    static GSMem::PixelStorageTraits<GSMem::P4>::PageLookupTableT s_fastPageTableP4{};

    static void initFastPageTables()
    {
        static constexpr GSMem::PixelStorageTraits<GSMem::C32>::BlockLookupTableT kBlockC32{{
            {  0,  1,  4,  5, 16, 17, 20, 21 },
            {  2,  3,  6,  7, 18, 19, 22, 23 },
            {  8,  9, 12, 13, 24, 25, 28, 29 },
            { 10, 11, 14, 15, 26, 27, 30, 31 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::C16>::BlockLookupTableT kBlockC16{{
            {  0,  2,  8, 10 },
            {  1,  3,  9, 11 },
            {  4,  6, 12, 14 },
            {  5,  7, 13, 15 },
            { 16, 18, 24, 26 },
            { 17, 19, 25, 27 },
            { 20, 22, 28, 30 },
            { 21, 23, 29, 31 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::C16S>::BlockLookupTableT kBlockC16S{{
            {  0,  2, 16, 18 },
            {  1,  3, 17, 19 },
            {  8, 10, 24, 26 },
            {  9, 11, 25, 27 },
            {  4,  6, 20, 22 },
            {  5,  7, 21, 23 },
            { 12, 14, 28, 30 },
            { 13, 15, 29, 31 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::Z32>::BlockLookupTableT kBlockZ32{{
            { 24, 25, 28, 29,  8,  9, 12, 13 },
            { 26, 27, 30, 31, 10, 11, 14, 15 },
            { 16, 17, 20, 21,  0,  1,  4,  5 },
            { 18, 19, 22, 23,  2,  3,  6,  7 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::Z16>::BlockLookupTableT kBlockZ16{{
            { 24, 26, 16, 18 },
            { 25, 27, 17, 19 },
            { 28, 30, 20, 22 },
            { 29, 31, 21, 23 },
            {  8, 10,  0,  2 },
            {  9, 11,  1,  3 },
            { 12, 14,  4,  6 },
            { 13, 15,  5,  7 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::Z16S>::BlockLookupTableT kBlockZ16S{{
            { 24, 26,  8, 10 },
            { 25, 27,  9, 11 },
            { 16, 18,  0,  2 },
            { 17, 19,  1,  3 },
            { 28, 30, 12, 14 },
            { 29, 31, 13, 15 },
            { 20, 22,  4,  6 },
            { 21, 23,  5,  7 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::C32>::ColumnLookupTableT kCol32{{
            {  0,  1,  4,  5,  8,  9, 12, 13 },
            {  2,  3,  6,  7, 10, 11, 14, 15 },
            { 16, 17, 20, 21, 24, 25, 28, 29 },
            { 18, 19, 22, 23, 26, 27, 30, 31 },
            { 32, 33, 36, 37, 40, 41, 44, 45 },
            { 34, 35, 38, 39, 42, 43, 46, 47 },
            { 48, 49, 52, 53, 56, 57, 60, 61 },
            { 50, 51, 54, 55, 58, 59, 62, 63 },
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::Z16>::ColumnLookupTableT kCol16{{
            {   0,   2,   8,  10,  16,  18,  24,  26,   1,   3,   9,  11,  17,  19,  25,  27 },
            {   4,   6,  12,  14,  20,  22,  28,  30,   5,   7,  13,  15,  21,  23,  29,  31 },
            {  32,  34,  40,  42,  48,  50,  56,  58,  33,  35,  41,  43,  49,  51,  57,  59 },
            {  36,  38,  44,  46,  52,  54,  60,  62,  37,  39,  45,  47,  53,  55,  61,  63 },
            {  64,  66,  72,  74,  80,  82,  88,  90,  65,  67,  73,  75,  81,  83,  89,  91 },
            {  68,  70,  76,  78,  84,  86,  92,  94,  69,  71,  77,  79,  85,  87,  93,  95 },
            {  96,  98, 104, 106, 112, 114, 120, 122,  97,  99, 105, 107, 113, 115, 121, 123 },
            { 100, 102, 108, 110, 116, 118, 124, 126, 101, 103, 109, 111, 117, 119, 125, 127 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::P8>::BlockLookupTableT kBlockP8{{
            {  0,  1,  4,  5, 16, 17, 20, 21},
            {  2,  3,  6,  7, 18, 19, 22, 23},
            {  8,  9, 12, 13, 24, 25, 28, 29},
            { 10, 11, 14, 15, 26, 27, 30, 31}
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::P8>::ColumnLookupTableT kCol8{{
            {   0,   4,  16,  20,  32,  36,  48,  52,   2,   6,  18,  22,  34,  38,  50,  54 },
            {   8,  12,  24,  28,  40,  44,  56,  60,  10,  14,  26,  30,  42,  46,  58,  62 },
            {  33,  37,  49,  53,   1,   5,  17,  21,  35,  39,  51,  55,   3,   7,  19,  23 },
            {  41,  45,  57,  61,   9,  13,  25,  29,  43,  47,  59,  63,  11,  15,  27,  31 },
            {  96, 100, 112, 116,  64,  68,  80,  84,  98, 102, 114, 118,  66,  70,  82,  86 },
            { 104, 108, 120, 124,  72,  76,  88,  92, 106, 110, 122, 126,  74,  78,  90,  94 },
            {  65,  69,  81,  85,  97, 101, 113, 117,  67,  71,  83,  87,  99, 103, 115, 119 },
            {  73,  77,  89,  93, 105, 109, 121, 125,  75,  79,  91,  95, 107, 111, 123, 127 },
            { 128, 132, 144, 148, 160, 164, 176, 180, 130, 134, 146, 150, 162, 166, 178, 182 },
            { 136, 140, 152, 156, 168, 172, 184, 188, 138, 142, 154, 158, 170, 174, 186, 190 },
            { 161, 165, 177, 181, 129, 133, 145, 149, 163, 167, 179, 183, 131, 135, 147, 151 },
            { 169, 173, 185, 189, 137, 141, 153, 157, 171, 175, 187, 191, 139, 143, 155, 159 },
            { 224, 228, 240, 244, 192, 196, 208, 212, 226, 230, 242, 246, 194, 198, 210, 214 },
            { 232, 236, 248, 252, 200, 204, 216, 220, 234, 238, 250, 254, 202, 206, 218, 222 },
            { 193, 197, 209, 213, 225, 229, 241, 245, 195, 199, 211, 215, 227, 231, 243, 247 },
            { 201, 205, 217, 221, 233, 237, 249, 253, 203, 207, 219, 223, 235, 239, 251, 255 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::P4>::BlockLookupTableT kBlockP4{{
            {  0,  2,  8, 10 },
            {  1,  3,  9, 11 },
            {  4,  6, 12, 14 },
            {  5,  7, 13, 15 },
            { 16, 18, 24, 26 },
            { 17, 19, 25, 27 },
            { 20, 22, 28, 30 },
            { 21, 23, 29, 31 }
        }};
        static constexpr GSMem::PixelStorageTraits<GSMem::P4>::ColumnLookupTableT kCol4{{
            {   0,   8,  32,  40,  64,  72,  96, 104,   2,  10,  34,  42,  66,  74,  98, 106,   4,  12,  36,  44,  68,  76, 100, 108,   6,  14,  38,  46,  70,  78, 102, 110 },
            {  16,  24,  48,  56,  80,  88, 112, 120,  18,  26,  50,  58,  82,  90, 114, 122,  20,  28,  52,  60,  84,  92, 116, 124,  22,  30,  54,  62,  86,  94, 118, 126 },
            {  65,  73,  97, 105,   1,   9,  33,  41,  67,  75,  99, 107,   3,  11,  35,  43,  69,  77, 101, 109,   5,  13,  37,  45,  71,  79, 103, 111,   7,  15,  39,  47 },
            {  81,  89, 113, 121,  17,  25,  49,  57,  83,  91, 115, 123,  19,  27,  51,  59,  85,  93, 117, 125,  21,  29,  53,  61,  87,  95, 119, 127,  23,  31,  55,  63 },
            { 192, 200, 224, 232, 128, 136, 160, 168, 194, 202, 226, 234, 130, 138, 162, 170, 196, 204, 228, 236, 132, 140, 164, 172, 198, 206, 230, 238, 134, 142, 166, 174 },
            { 208, 216, 240, 248, 144, 152, 176, 184, 210, 218, 242, 250, 146, 154, 178, 186, 212, 220, 244, 252, 148, 156, 180, 188, 214, 222, 246, 254, 150, 158, 182, 190 },
            { 129, 137, 161, 169, 193, 201, 225, 233, 131, 139, 163, 171, 195, 203, 227, 235, 133, 141, 165, 173, 197, 205, 229, 237, 135, 143, 167, 175, 199, 207, 231, 239 },
            { 145, 153, 177, 185, 209, 217, 241, 249, 147, 155, 179, 187, 211, 219, 243, 251, 149, 157, 181, 189, 213, 221, 245, 253, 151, 159, 183, 191, 215, 223, 247, 255 },
            { 256, 264, 288, 296, 320, 328, 352, 360, 258, 266, 290, 298, 322, 330, 354, 362, 260, 268, 292, 300, 324, 332, 356, 364, 262, 270, 294, 302, 326, 334, 358, 366 },
            { 272, 280, 304, 312, 336, 344, 368, 376, 274, 282, 306, 314, 338, 346, 370, 378, 276, 284, 308, 316, 340, 348, 372, 380, 278, 286, 310, 318, 342, 350, 374, 382 },
            { 321, 329, 353, 361, 257, 265, 289, 297, 323, 331, 355, 363, 259, 267, 291, 299, 325, 333, 357, 365, 261, 269, 293, 301, 327, 335, 359, 367, 263, 271, 295, 303 },
            { 337, 345, 369, 377, 273, 281, 305, 313, 339, 347, 371, 379, 275, 283, 307, 315, 341, 349, 373, 381, 277, 285, 309, 317, 343, 351, 375, 383, 279, 287, 311, 319 },
            { 448, 456, 480, 488, 384, 392, 416, 424, 450, 458, 482, 490, 386, 394, 418, 426, 452, 460, 484, 492, 388, 396, 420, 428, 454, 462, 486, 494, 390, 398, 422, 430 },
            { 464, 472, 496, 504, 400, 408, 432, 440, 466, 474, 498, 506, 402, 410, 434, 442, 468, 476, 500, 508, 404, 412, 436, 444, 470, 478, 502, 510, 406, 414, 438, 446 },
            { 385, 393, 417, 425, 449, 457, 481, 489, 387, 395, 419, 427, 451, 459, 483, 491, 389, 397, 421, 429, 453, 461, 485, 493, 391, 399, 423, 431, 455, 463, 487, 495 },
            { 401, 409, 433, 441, 465, 473, 497, 505, 403, 411, 435, 443, 467, 475, 499, 507, 405, 413, 437, 445, 469, 477, 501, 509, 407, 415, 439, 447, 471, 479, 503, 511 },
        }};
        GSMem::PixelStorageTraits<GSMem::C32>::InitPageLookupTable(s_fastPageTableC32, kBlockC32, kCol32);
        GSMem::PixelStorageTraits<GSMem::C16>::InitPageLookupTable(s_fastPageTableC16, kBlockC16, kCol16);
        GSMem::PixelStorageTraits<GSMem::C16S>::InitPageLookupTable(s_fastPageTableC16S, kBlockC16S, kCol16);
        GSMem::PixelStorageTraits<GSMem::Z32>::InitPageLookupTable(s_fastPageTableZ32, kBlockZ32, kCol32);
        GSMem::PixelStorageTraits<GSMem::Z16>::InitPageLookupTable(s_fastPageTableZ16, kBlockZ16, kCol16);
        GSMem::PixelStorageTraits<GSMem::Z16S>::InitPageLookupTable(s_fastPageTableZ16S, kBlockZ16S, kCol16);
        GSMem::PixelStorageTraits<GSMem::P8>::InitPageLookupTable(s_fastPageTableP8, kBlockP8, kCol8);
        GSMem::PixelStorageTraits<GSMem::P4>::InitPageLookupTable(s_fastPageTableP4, kBlockP4, kCol4);
    }

#if defined(_MSC_VER)
#define GS_FAST_INLINE __forceinline
#else
#define GS_FAST_INLINE inline __attribute__((always_inline))
#endif

    GS_FAST_INLINE u32 readCt32Fast(const u8 *data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return GSMem::PixelStorageTraits<GSMem::C32>::Read(s_fastPageTableC32, data, bp, bw, x, y);
    }

    GS_FAST_INLINE void writeCt32Fast(u8 *data, u32 bp, u32 bw, u32 x, u32 y, u32 value)
    {
        GSMem::PixelStorageTraits<GSMem::C32>::Write(s_fastPageTableC32, data, bp, bw, x, y, value);
    }

    GS_FAST_INLINE u16 readCt16Fast(const u8 *data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return GSMem::PixelStorageTraits<GSMem::C16>::Read(s_fastPageTableC16, data, bp, bw, x, y);
    }

    GS_FAST_INLINE void writeCt16Fast(u8 *data, u32 bp, u32 bw, u32 x, u32 y, u16 value)
    {
        GSMem::PixelStorageTraits<GSMem::C16>::Write(s_fastPageTableC16, data, bp, bw, x, y, value);
    }

    GS_FAST_INLINE u16 readCt16sFast(const u8 *data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return GSMem::PixelStorageTraits<GSMem::C16S>::Read(s_fastPageTableC16S, data, bp, bw, x, y);
    }

    GS_FAST_INLINE void writeCt16sFast(u8 *data, u32 bp, u32 bw, u32 x, u32 y, u16 value)
    {
        GSMem::PixelStorageTraits<GSMem::C16S>::Write(s_fastPageTableC16S, data, bp, bw, x, y, value);
    }

    GS_FAST_INLINE u32 readZFast(const u8 *data, u32 zpsm, u32 zbp, u32 bw, u32 x, u32 y)
    {
        if (zpsm == GS_PSM_Z24)
            return GSMem::PixelStorageTraits<GSMem::Z24>::Read(s_fastPageTableZ32, data, zbp, bw, x, y);
        if (zpsm == GS_PSM_Z32)
            return GSMem::PixelStorageTraits<GSMem::Z32>::Read(s_fastPageTableZ32, data, zbp, bw, x, y);
        if (zpsm == GS_PSM_Z16S)
            return GSMem::PixelStorageTraits<GSMem::Z16S>::Read(s_fastPageTableZ16S, data, zbp, bw, x, y);
        return GSMem::PixelStorageTraits<GSMem::Z16>::Read(s_fastPageTableZ16, data, zbp, bw, x, y);
    }

    GS_FAST_INLINE void writeZFast(u8 *data, u32 zpsm, u32 zbp, u32 bw, u32 x, u32 y, u32 value)
    {
        if (zpsm == GS_PSM_Z24)
            GSMem::PixelStorageTraits<GSMem::Z24>::Write(s_fastPageTableZ32, data, zbp, bw, x, y, value);
        else if (zpsm == GS_PSM_Z32)
            GSMem::PixelStorageTraits<GSMem::Z32>::Write(s_fastPageTableZ32, data, zbp, bw, x, y, value);
        else if (zpsm == GS_PSM_Z16S)
            GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, data, zbp, bw, x, y, static_cast<u16>(value));
        else
            GSMem::PixelStorageTraits<GSMem::Z16>::Write(s_fastPageTableZ16, data, zbp, bw, x, y, static_cast<u16>(value));
    }

    static std::atomic<uint64_t> s_clutGeneration{1u};

    GS_FAST_INLINE u32 readP8Fast(const u8 *data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return GSMem::PixelStorageTraits<GSMem::P8>::Read(s_fastPageTableP8, data, bp, bw, x, y);
    }

    GS_FAST_INLINE void writeP8Fast(u8 *data, u32 bp, u32 bw, u32 x, u32 y, u8 value)
    {
        GSMem::PixelStorageTraits<GSMem::P8>::Write(s_fastPageTableP8, data, bp, bw, x, y, value);
    }

    GS_FAST_INLINE u32 readP4Fast(const u8 *data, u32 bp, u32 bw, u32 x, u32 y)
    {
        return GSMem::PixelStorageTraits<GSMem::P4>::Read(s_fastPageTableP4, data, bp, bw, x, y);
    }

    GS_FAST_INLINE u32 bilinearBlendSwar(u32 c00, u32 c10, u32 c01, u32 c11, int wx, int wy)
    {
        // Exact two-stage separable SWAR blend:
        // wx0 + wx1 == 256 and wy0 + wy1 == 256 identically for all 0 <= wx, wy <= 256,
        // so max per 16-bit lane is 255*256 + 128 = 0xFF80 < 0x10000 (zero overflow/wraparound).
        const u32 wx1 = static_cast<u32>(wx);
        const u32 wx0 = 256u - wx1;
        const u32 wy1 = static_cast<u32>(wy);
        const u32 wy0 = 256u - wy1;
        const u32 topRB = (((c00 & 0x00FF00FFu) * wx0 + (c10 & 0x00FF00FFu) * wx1 + 0x00800080u) >> 8) & 0x00FF00FFu;
        const u32 topGA = ((((c00 >> 8) & 0x00FF00FFu) * wx0 + ((c10 >> 8) & 0x00FF00FFu) * wx1 + 0x00800080u) >> 8) & 0x00FF00FFu;
        const u32 botRB = (((c01 & 0x00FF00FFu) * wx0 + (c11 & 0x00FF00FFu) * wx1 + 0x00800080u) >> 8) & 0x00FF00FFu;
        const u32 botGA = ((((c01 >> 8) & 0x00FF00FFu) * wx0 + ((c11 >> 8) & 0x00FF00FFu) * wx1 + 0x00800080u) >> 8) & 0x00FF00FFu;
        const u32 outRB = ((topRB * wy0 + botRB * wy1 + 0x00800080u) >> 8) & 0x00FF00FFu;
        const u32 outGA = ((topGA * wy0 + botGA * wy1 + 0x00800080u)) & 0xFF00FF00u;
        return outRB | outGA;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   {
                       InitLookupTables();
                       initFastPageTables();
                   });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

static std::atomic<uint64_t> g_lastPresentTick{0u};

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    GsAsyncFlusher::instance().wait();
    auto &tq = triQueueFor(this);
    tq.tris.clear();
    tq.states.clear();
    tq.palettes.clear();
    clearPageMask(tq.readPages);
    clearPageMask(tq.writePages);
    tq.hasTransferPages = false;
    tq.fpsm = 0xFFu;
    tq.minY = 4096;
    tq.maxY = -1;
    tq.totalBboxPx = 0;
    tq.lastStateGen = 0u;
    tq.lastPalGen = 0u;
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_texturePageCache.Invalidate();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    DrawPrimitive(batch);
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    auto &tq = triQueueFor(this);
    if (!tq.tris.empty() || GsAsyncFlusher::instance().isBusy())
    {
        VramPageMask clutMask{};
        markPageRange(clutMask, tex0.cbp, 1u, tex0.cpsm, 16u);
        if (!tq.tris.empty() && pageMaskOverlaps(clutMask, tq.writePages))
            DrawTriangle(kFlushTriSentinel);
        else
            GsAsyncFlusher::instance().waitIfOverlaps(clutMask, false);
    }
    s_clutGeneration.fetch_add(1u, std::memory_order_relaxed);
    ++g_gsDrawStateGen;
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY); 
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            m_clut[destination] = static_cast<uint16_t>(raw);
        }
        else
        {
            m_clut[destination] = static_cast<uint16_t>(raw & 0xFFFFu);
            m_clut[destination + 256u] = static_cast<uint16_t>(raw >> 16u);
        }
    }
}

void GSCpuBackend::Flush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
        DrawTriangle(kFlushTriSentinel);
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
        DrawTriangle(kFlushTriSentinel);
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
        const_cast<GSCpuBackend *>(this)->DrawTriangle(kFlushTriSentinel);
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return ReadVramUnlocked(psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
        DrawTriangle(kFlushTriSentinel);
    GsAsyncFlusher::instance().waitPresentClearAll();
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
        const_cast<GSCpuBackend *>(this)->DrawTriangle(kFlushTriSentinel);
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
            DrawTriangle(kFlushTriSentinel);
        GsAsyncFlusher::instance().waitPresentClearAll();
        DrawLine(batch);
        break;
    case GS_PRIM_POINT:
    {
        if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
            DrawTriangle(kFlushTriSentinel);
        GsAsyncFlusher::instance().waitPresentClearAll();
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        WriteVramUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    auto samplePoint = [&](int sampleU, int sampleV) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        u32 out = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, sampleU, sampleV);

        switch (tex.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(state.texa, tex.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
            if (t_bandPalette)
                return t_bandPalette[out & 0xFFu];
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            if (t_bandPalette)
                return t_bandPalette[out & 0x0Fu];
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        }

        return 0xFFFF00FFu;
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    const int wx = static_cast<int>(fx * 256.0f + 0.5f);
    const int wy = static_cast<int>(fy * 256.0f + 0.5f);
    const int wx0 = 256 - wx;
    const int wy0 = 256 - wy;
    const int w00 = wx0 * wy0;
    const int w10 = wx * wy0;
    const int w01 = wx0 * wy;
    const int w11 = wx * wy;

    const uint32_t r = static_cast<uint32_t>((((c00 & 0xFFu) * w00 + (c10 & 0xFFu) * w10 + (c01 & 0xFFu) * w01 + (c11 & 0xFFu) * w11 + 32768) >> 16) & 0xFFu);
    const uint32_t g = static_cast<uint32_t>(((((c00 >> 8) & 0xFFu) * w00 + ((c10 >> 8) & 0xFFu) * w10 + ((c01 >> 8) & 0xFFu) * w01 + ((c11 >> 8) & 0xFFu) * w11 + 32768) >> 16) & 0xFFu);
    const uint32_t b = static_cast<uint32_t>(((((c00 >> 16) & 0xFFu) * w00 + ((c10 >> 16) & 0xFFu) * w10 + ((c01 >> 16) & 0xFFu) * w01 + ((c11 >> 16) & 0xFFu) * w11 + 32768) >> 16) & 0xFFu);
    const uint32_t a = static_cast<uint32_t>(((((c00 >> 24) & 0xFFu) * w00 + ((c10 >> 24) & 0xFFu) * w10 + ((c01 >> 24) & 0xFFu) * w01 + ((c11 >> 24) & 0xFFu) * w11 + 32768) >> 16) & 0xFFu);

    return r | (g << 8) | (b << 16) | (a << 24);
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);
    if (drawX0 > drawX1 || drawY0 > drawY1)
        return;

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const bool inBandWorker = (t_bandClipY0 >= 0);

    if (inBandWorker)
    {
        if (drawY0 < t_bandClipY0) drawY0 = t_bandClipY0;
        if (drawY1 >= t_bandClipY1) drawY1 = t_bandClipY1 - 1;
        if (drawY0 > drawY1)
            return;
    }
    else if (!t_inAsyncDirectSprite)
    {
        const bool queueablePsm = (ctx.frame.psm == GS_PSM_CT32 || ctx.frame.psm == GS_PSM_CT16S);
        const bool selfOverlap = state.prim.tme && tbpOverlapsCt32Fb(ctx.tex0.tbp0, fbp, fbw, ctx.tex0.tbw);
        const uint32_t fbH = std::min<uint32_t>(512u, std::max<uint32_t>(1u, static_cast<uint32_t>(drawY1) + 1u));
        if (m_vram != nullptr && queueablePsm && !selfOverlap)
        {
            TriBatchQueue &tq = triQueueFor(this);
            if (!tq.tris.empty())
            {
                const bool hazard = (tq.tris.size() >= 4096u) ||
                                    (tq.fbp != fbp || tq.fbw != fbw || tq.fpsm != ctx.frame.psm) ||
                                    (state.prim.tme && tbpOverlapsCt32Fb(ctx.tex0.tbp0, tq.fbp, tq.fbw, ctx.tex0.tbw));
                if (hazard)
                    DrawTriangle(kFlushTriAsyncSentinel);
            }
            if (tq.tris.empty())
            {
                tq.fbp = fbp;
                tq.fbw = fbw;
                tq.fpsm = ctx.frame.psm;
                tq.minY = drawY0;
                tq.maxY = drawY1;
                tq.totalBboxPx = 0;
                clearPageMask(tq.readPages);
                clearPageMask(tq.writePages);
                markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, fbH);
            }
            else
            {
                if (drawY0 < tq.minY) tq.minY = drawY0;
                if (drawY1 > tq.maxY)
                {
                    tq.maxY = drawY1;
                    markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, fbH);
                }
            }
            uint32_t stateIdx = 0u;
            if (!tq.states.empty() && std::memcmp(&tq.states.back(), &state, sizeof(GSDrawState)) == 0)
            {
                stateIdx = static_cast<uint32_t>(tq.states.size() - 1u);
            }
            else
            {
                stateIdx = static_cast<uint32_t>(tq.states.size());
                tq.states.push_back(state);
                markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, fbH);
                if (state.prim.tme)
                    markPageRange(tq.readPages, ctx.tex0.tbp0, std::max<u32>(ctx.tex0.tbw, 1u), ctx.tex0.psm, std::max<u32>(state.textureHeight, 1u));
                if (!ctx.zbuf.zmask)
                {
                    const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                    markPageRange(tq.writePages, zbpM, fbw, ctx.zbuf.psm, fbH);
                    markPageRange(tq.readPages, zbpM, fbw, ctx.zbuf.psm, fbH);
                }
                else if (((ctx.test >> 17) & 3u) >= 2u)
                {
                    const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                    markPageRange(tq.readPages, zbpM, fbw, ctx.zbuf.psm, fbH);
                }
            }
            uint16_t paletteIdx = 0xFFFFu;
            if (state.prim.tme && (isEightBitIndexedPsm(ctx.tex0.psm) || isFourBitIndexedPsm(ctx.tex0.psm)))
            {
                const auto &tex0 = ctx.tex0;
                const uint64_t curGen = s_clutGeneration.load(std::memory_order_relaxed);
                if (!tq.palettes.empty() &&
                    tq.lastPalGen == curGen &&
                    tq.lastPalPsm == tex0.psm &&
                    tq.lastPalCpsm == tex0.cpsm &&
                    tq.lastPalCsm == tex0.csm &&
                    tq.lastPalCsa == tex0.csa &&
                    tq.lastPalTa0 == state.texa.ta0 &&
                    tq.lastPalTa1 == state.texa.ta1 &&
                    tq.lastPalAem == state.texa.aem)
                {
                    paletteIdx = static_cast<uint16_t>(tq.palettes.size() - 1u);
                }
                else
                {
                    if (tq.palettes.size() >= 65000u)
                    {
                        DrawTriangle(kFlushTriSentinel);
                        tq.fbp = fbp;
                        tq.fbw = fbw;
                        tq.fpsm = ctx.frame.psm;
                        tq.minY = drawY0;
                        tq.maxY = drawY1;
                        tq.totalBboxPx = 0;
                        clearPageMask(tq.readPages);
                        clearPageMask(tq.writePages);
                        markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, 512u);
                        markPageRange(tq.readPages, ctx.tex0.tbp0, std::max<u32>(ctx.tex0.tbw, 1u), ctx.tex0.psm, std::max<u32>(state.textureHeight, 1u));
                        stateIdx = 0u;
                        tq.states.push_back(state);
                    }
                    tq.palettes.emplace_back();
                    auto &pal = tq.palettes.back();
                    const int count = isEightBitIndexedPsm(tex0.psm) ? 256 : 16;
                    for (int pi = 0; pi < count; ++pi)
                        pal[pi] = LookupCLUT(state, static_cast<uint8_t>(pi), tex0.cpsm, tex0.csm, tex0.csa, tex0.psm);
                    tq.lastPalGen = curGen;
                    tq.lastPalPsm = tex0.psm;
                    tq.lastPalCpsm = tex0.cpsm;
                    tq.lastPalCsm = tex0.csm;
                    tq.lastPalCsa = tex0.csa;
                    tq.lastPalTa0 = state.texa.ta0;
                    tq.lastPalTa1 = state.texa.ta1;
                    tq.lastPalAem = state.texa.aem;
                    paletteIdx = static_cast<uint16_t>(tq.palettes.size() - 1u);
                }
            }
            tq.tris.push_back(QueuedTri{stateIdx, paletteIdx, 1u, static_cast<int16_t>(drawY0), static_cast<int16_t>(drawY1), batch.vertices});
            tq.totalBboxPx += static_cast<int64_t>(drawX1 - drawX0 + 1) * static_cast<int64_t>(drawY1 - drawY0 + 1);
            tq.lastStateGen = 0u; // sprites and tris don't share cached stateIdx shortcut
            return;
        }
        // Self-overlapping non-indexed sprites (bloom/blur passes) can also run asynchronously in strict FIFO order!
        const bool isIndexedTex = state.prim.tme && (isFourBitIndexedPsm(ctx.tex0.psm) || isEightBitIndexedPsm(ctx.tex0.psm));
        const int64_t spritePx = static_cast<int64_t>(drawX1 - drawX0 + 1) * static_cast<int64_t>(drawY1 - drawY0 + 1);
        if (m_vram != nullptr && !isIndexedTex && (spritePx >= 2048 || GsAsyncFlusher::instance().isBusy()))
        {
            if (!triQueueFor(this).tris.empty())
                DrawTriangle(kFlushTriAsyncSentinel);
            VramPageMask rMask{}, wMask{};
            markPageRange(wMask, fbp, fbw, ctx.frame.psm, fbH);
            if (state.prim.tme)
                markPageRange(rMask, ctx.tex0.tbp0, std::max<u32>(ctx.tex0.tbw, 1u), ctx.tex0.psm, std::max<u32>(state.textureHeight, 1u));
            if (!ctx.zbuf.zmask)
            {
                const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                markPageRange(wMask, zbpM, fbw, ctx.zbuf.psm, fbH);
                markPageRange(rMask, zbpM, fbw, ctx.zbuf.psm, fbH);
            }
            else if (((ctx.test >> 17) & 3u) >= 2u)
            {
                const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                markPageRange(rMask, zbpM, fbw, ctx.zbuf.psm, fbH);
            }
            GSPrimitiveBatch copyBatch = batch;
            GsAsyncFlusher::instance().submit([this, copyBatch]() {
                t_inAsyncDirectSprite = true;
                DrawSprite(copyBatch);
                t_inAsyncDirectSprite = false;
            }, rMask, wMask, false);
            return;
        }
        if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
            DrawTriangle(kFlushTriSentinel);
        VramPageMask syncWMask{};
        markPageRange(syncWMask, fbp, fbw, ctx.frame.psm, fbH);
        if (!ctx.zbuf.zmask)
            markPageRange(syncWMask, GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw, ctx.zbuf.psm, fbH);
        GsAsyncFlusher::instance().waitPresentClear(syncWMask);
    }

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;
    const bool simpleCt32Write =
        (m_vram != nullptr) &&
        (ctx.frame.psm == GS_PSM_CT32) &&
        !state.prim.fge &&
        !state.prim.abe &&
        ((ctx.test & 0x1u) == 0u) &&          // ATE == 0
        (((ctx.test >> 14) & 0x1u) == 0u) &&  // DATE == 0
        (((ctx.test >> 17) & 0x3u) == 1u);    // ZTST == ALWAYS
    const u32 fbaOr = ((ctx.fba & 0x1ull) != 0ull) ? 0x80000000u : 0u;
    const bool writeDepth = !ctx.zbuf.zmask;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u) * (1.0f / 16.0f);
            v0f = static_cast<float>(v0.v) * (1.0f / 16.0f);
            u1f = static_cast<float>(v1.u) * (1.0f / 16.0f);
            v1f = static_cast<float>(v1.v) * (1.0f / 16.0f);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        const int drawW = drawX1 - drawX0 + 1;
        const int drawH = drawY1 - drawY0 + 1;
        // On PS2 GS hardware, FST=1 (UV) sprites sample u(x) = u0 + du*(x-x0)/spanX without
        // an extra +0.5 pixel-center bias (the game bakes +0.5/+1.0 into UV directly).
        const float pixelCenterOffset = state.prim.fst ? 0.0f : 0.5f;
        const float invSpriteW = 1.0f / spriteW;
        const float invSpriteH = 1.0f / spriteH;
        const float du = u1f - u0f;
        const float dv = v1f - v0f;
        const float stepU = du * invSpriteW;
        const float stepV = dv * invSpriteH;
        const float startU = u0f + du * ((static_cast<float>(drawX0 - unclippedX0) + pixelCenterOffset) * invSpriteW);
        const float startV = v0f + dv * ((static_cast<float>(drawY0 - unclippedY0) + pixelCenterOffset) * invSpriteH);
        // When bilinear sampling lands exactly on texel centers (wx == 0, wy == 0) with 1:1 step,
        // 4-tap bilinear is mathematically identical to 1-tap nearest sampling.
        const bool exactTexelCenter1to1 =
            state.linearFilter &&
            (std::fabs(stepU - 1.0f) < 1e-4f) &&
            (std::fabs(stepV - 1.0f) < 1e-4f) &&
            (std::fabs((startU - 0.5f) - std::round(startU - 0.5f)) < 1e-4f) &&
            (std::fabs((startV - 0.5f) - std::round(startV - 0.5f)) < 1e-4f);
        const bool effectiveLinear = state.linearFilter && !exactTexelCenter1to1;
        const bool sameRow1to1 = !effectiveLinear &&
                                 (std::fabs(stepV - 1.0f) < 1e-4f) &&
                                 (static_cast<int>(std::floor(startV)) == drawY0);
        const bool canParallel = !inBandWorker && (drawW * drawH >= 2048) && ((fbp != tex.tbp0) || sameRow1to1);
        const uint8_t wrapU = static_cast<uint8_t>(ctx.clamp & 0x3u);
        const uint8_t wrapV = static_cast<uint8_t>((ctx.clamp >> 2) & 0x3u);
        const int minU = static_cast<int>((ctx.clamp >> 4) & 0x3FFu);
        const int maxU = static_cast<int>((ctx.clamp >> 14) & 0x3FFu);
        const int minV = static_cast<int>((ctx.clamp >> 24) & 0x3FFu);
        const int maxV = static_cast<int>((ctx.clamp >> 34) & 0x3FFu);
        const bool simpleWrap = (wrapU <= 2u) && (wrapV <= 2u);
        const bool ateEnabled = (ctx.test & 0x1u) != 0u;
        const uint8_t afail = static_cast<uint8_t>((ctx.test >> 12) & 0x3u);
        // When depth writes are disabled, AFAIL=FB_ONLY(1) still writes full RGBA and skips nothing.
        const bool effectiveAte = ateEnabled && (afail == 0u);

        auto wrapCoordFast = [](int c, int size, int mask, bool isPow2, uint8_t mode, int rMin, int rMax) -> int
        {
            if (mode == 1u)
                return c < 0 ? 0 : (c >= size ? size - 1 : c);
            if (mode == 2u)
                return c < rMin ? rMin : (c > rMax ? rMax : c);
            if (isPow2)
                return c & mask;
            int m = c % size;
            return m < 0 ? m + size : m;
        };

        auto fastFloorInt = [](float x) -> int
        {
            const int i = static_cast<int>(x);
            return (x < static_cast<float>(i)) ? (i - 1) : i;
        };

        // Fast path for 16-bit CT16/CT16S DECAL sprites (used heavily for PS2 GS channel-swizzle passes).
        const bool fastCt16TexSprite =
            (m_vram != nullptr) &&
            (ctx.frame.psm == GS_PSM_CT16S || ctx.frame.psm == GS_PSM_CT16) &&
            (tex.psm == GS_PSM_CT16S || tex.psm == GS_PSM_CT16) &&
            (tex.tfx == 1u) && // DECAL
            !state.prim.abe &&
            !state.prim.fge &&
            !writeDepth &&
            !state.pabe &&
            !effectiveLinear &&
            (((ctx.test >> 14) & 0x1u) == 0u) && // DATE == 0
            (((ctx.test >> 17) & 0x3u) == 1u) && // ZTST == ALWAYS
            !effectiveAte &&
            simpleWrap &&
            texW > 0 && texH > 0;

        if (fastCt16TexSprite)
        {
            const u32 tbp0 = tex.tbp0;
            const u32 tbw = std::max<u32>(tex.tbw, 1u);
            const int texWMask = texW - 1;
            const int texHMask = texH - 1;
            const bool texWIsPow2 = (texW & texWMask) == 0;
            const bool texHIsPow2 = (texH & texHMask) == 0;
            const u16 mask16 = Rgba8888ToRgba5551(ctx.frame.fbmsk);
            const u16 invMask16 = static_cast<u16>(~mask16);
            const bool fbaSet = (ctx.fba & 0x1ull) != 0ull;
            const bool texHasAlpha = (tex.tcc != 0u);
            const bool identityAlpha = texHasAlpha && !fbaSet &&
                                       (state.texa.ta1 >= 0x80u) && (state.texa.ta0 < 0x80u);
            const u16 constAlphaBit = (fbaSet || ((texHasAlpha ? 0u : a) >= 0x80u)) ? 0x8000u : 0x0000u;
            const bool dstIs16S = (ctx.frame.psm == GS_PSM_CT16S);
            const bool srcIs16S = (tex.psm == GS_PSM_CT16S);

            auto fast16Rows = [&](int yStart, int yEnd)
            {
                for (int y = yStart; y < yEnd; ++y)
                {
                    const float ty = (static_cast<float>(y - unclippedY0) + pixelCenterOffset) * invSpriteH;
                    const int sv = wrapCoordFast(fastFloorInt(v0f + dv * ty), texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                    float texUf = startU;
                    for (int x = drawX0; x <= drawX1; ++x, texUf += stepU)
                    {
                        const int su = wrapCoordFast(fastFloorInt(texUf), texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                        u16 src16 = srcIs16S ? readCt16sFast(m_vram, tbp0, tbw, su, sv)
                                             : readCt16Fast(m_vram, tbp0, tbw, su, sv);
                        if (!identityAlpha)
                        {
                            u16 aBit = constAlphaBit;
                            if (texHasAlpha && !fbaSet)
                            {
                                const uint8_t a8 = (src16 & 0x8000u)
                                                       ? state.texa.ta1
                                                       : ((state.texa.aem && (src16 & 0x7FFFu) == 0u) ? 0u : state.texa.ta0);
                                aBit = (a8 >= 0x80u) ? 0x8000u : 0x0000u;
                            }
                            src16 = static_cast<u16>((src16 & 0x7FFFu) | aBit);
                        }
                        if (mask16 != 0u)
                        {
                            const u16 old16 = dstIs16S ? readCt16sFast(m_vram, fbp, fbw, x, y)
                                                       : readCt16Fast(m_vram, fbp, fbw, x, y);
                            src16 = static_cast<u16>((src16 & invMask16) | (old16 & mask16));
                        }
                        if (dstIs16S)
                            writeCt16sFast(m_vram, fbp, fbw, x, y, src16);
                        else
                            writeCt16Fast(m_vram, fbp, fbw, x, y, src16);
                    }
                }
            };
            if (canParallel)
                GsRowThreadPool::instance().parallelForRows(drawY0, drawY1 + 1, fast16Rows);
            else
                fast16Rows(drawY0, drawY1 + 1);
            return;
        }

        const bool unitModulate =
            (tex.tfx == 1u) ||
            (tex.tfx == 0u && r == 128u && g == 128u && b == 128u && a == 128u);
        const bool fastTexPsm = (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4);
        const bool fastCt32TexSprite =
            (m_vram != nullptr) &&
            (ctx.frame.psm == GS_PSM_CT32) &&
            !state.prim.fge &&
            !writeDepth &&
            !state.pabe &&
            (((ctx.test >> 14) & 0x1u) == 0u) &&          // DATE == 0
            (((ctx.test >> 17) & 0x3u) == 1u) &&          // ZTST == ALWAYS
            (!ateEnabled || afail == 0u || afail == 1u) && // KEEP or FB_ONLY (no-op when !writeDepth)
            fastTexPsm && simpleWrap &&
            (tex.tfx == 0u || tex.tfx == 1u || tex.tfx == 3u) &&
            texW > 0 && texH > 0;

        if (fastCt32TexSprite)
        {
            const u32 tbp0 = tex.tbp0;
            const u32 tbw = std::max<u32>(tex.tbw, 1u);
            const int texWMask = texW - 1;
            const int texHMask = texH - 1;
            const bool texWIsPow2 = (texW & texWMask) == 0;
            const bool texHIsPow2 = (texH & texHMask) == 0;
            const bool useLinear = effectiveLinear;

            struct SprClutPaletteCache
            {
                const GSCpuBackend *backend = nullptr;
                uint64_t generation = 0u;
                uint8_t psm = 0xFFu;
                uint8_t cpsm = 0xFFu;
                uint8_t csm = 0xFFu;
                uint8_t csa = 0xFFu;
                uint8_t ta0 = 0xFFu;
                uint8_t ta1 = 0xFFu;
                bool aem = false;
                u32 entries[256]{};
            };
            thread_local SprClutPaletteCache s_sprPalCache;
            const u32 *palette = t_bandPalette ? t_bandPalette : s_sprPalCache.entries;
            if (!t_bandPalette && (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4))
            {
                const uint64_t curGen = s_clutGeneration.load(std::memory_order_relaxed);
                if (s_sprPalCache.backend != this ||
                    s_sprPalCache.generation != curGen ||
                    s_sprPalCache.psm != tex.psm ||
                    s_sprPalCache.cpsm != tex.cpsm ||
                    s_sprPalCache.csm != tex.csm ||
                    s_sprPalCache.csa != tex.csa ||
                    s_sprPalCache.ta0 != state.texa.ta0 ||
                    s_sprPalCache.ta1 != state.texa.ta1 ||
                    s_sprPalCache.aem != state.texa.aem)
                {
                    const int count = (tex.psm == GS_PSM_T8) ? 256 : 16;
                    for (int i = 0; i < count; ++i)
                        s_sprPalCache.entries[i] = LookupCLUT(state, static_cast<uint8_t>(i), tex.cpsm, tex.csm, tex.csa, tex.psm);
                    s_sprPalCache.backend = this;
                    s_sprPalCache.generation = curGen;
                    s_sprPalCache.psm = tex.psm;
                    s_sprPalCache.cpsm = tex.cpsm;
                    s_sprPalCache.csm = tex.csm;
                    s_sprPalCache.csa = tex.csa;
                    s_sprPalCache.ta0 = state.texa.ta0;
                    s_sprPalCache.ta1 = state.texa.ta1;
                    s_sprPalCache.aem = state.texa.aem;
                }
            }

            const bool isCt32Tex = (tex.psm == GS_PSM_CT32);
            const bool isCt32Copy = isCt32Tex && unitModulate && !state.prim.abe && !effectiveAte && (ctx.frame.fbmsk == 0u);
            const bool isModulate = (tex.tfx == 0u) && !unitModulate;
            const bool isHighlight2 = (tex.tfx == 3u);
            const bool texHasAlpha = (tex.tcc != 0u);
            const bool abe = state.prim.abe;
            const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
            const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
            const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
            const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
            const bool isAlpha44 = abe && (alphaMode == 0x44u);
            const bool isAlpha68 = abe && (alphaMode == 0x68u);
            const bool isAlpha64 = abe && (alphaMode == 0x64u);
            const bool isAlpha89 = abe && (alphaMode == 0x89u);
            const bool isAlpha69 = abe && (alphaMode == 0x69u);
            const u32 fbmsk = ctx.frame.fbmsk;

            // When a CT32 sprite samples from the same VRAM buffer it is writing to (e.g. in-place
            // widescreen/overscan stretch or feedback blur), snapshot the source texel rectangle first
            // so writes to row y-1 (or earlier pixels on row y) never corrupt bilinear/nearest reads
            // within the same sprite — matching PS2 GS texture-cache isolation AND enabling parallel rows.
            thread_local std::vector<u32> s_selfOverlapSnap;
            const u32 *snapPtr = nullptr;
            int snapU0 = 0, snapV0 = 0, snapW = 0, snapH = 0;
            bool useParallelSprite = canParallel;
            if (isCt32Tex && tbpOverlapsCt32Fb(tbp0, fbp, fbw, tbw))
            {
                const float endU = startU + stepU * static_cast<float>(drawW - 1);
                const float endV = startV + stepV * static_cast<float>(drawH - 1);
                const float bias = useLinear ? 0.5f : 0.0f;
                const int pad = useLinear ? 1 : 0;
                const int uLo = fastFloorInt(std::min(startU, endU) - bias);
                const int uHi = fastFloorInt(std::max(startU, endU) - bias) + pad;
                const int vLo = fastFloorInt(std::min(startV, endV) - bias);
                const int vHi = fastFloorInt(std::max(startV, endV) - bias) + pad;
                const bool boxesOverlap = (fbp != tbp0) ||
                                          (uLo <= drawX1 && uHi >= drawX0 && vLo <= drawY1 && vHi >= drawY0);
                if (boxesOverlap)
                {
                    const int w = uHi - uLo + 1;
                    const int h = vHi - vLo + 1;
                    if (w > 0 && h > 0 && static_cast<int64_t>(w) * static_cast<int64_t>(h) <= 1024 * 1024)
                    {
                        s_selfOverlapSnap.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
                        for (int iy = 0; iy < h; ++iy)
                        {
                            const int sv = wrapCoordFast(vLo + iy, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            u32 *dstRow = s_selfOverlapSnap.data() + static_cast<size_t>(iy) * static_cast<size_t>(w);
                            for (int ix = 0; ix < w; ++ix)
                            {
                                const int su = wrapCoordFast(uLo + ix, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                dstRow[ix] = readCt32Fast(m_vram, tbp0, tbw, su, sv);
                            }
                        }
                        snapPtr = s_selfOverlapSnap.data();
                        snapU0 = uLo;
                        snapV0 = vLo;
                        snapW = w;
                        snapH = h;
                        useParallelSprite = !inBandWorker && (drawW * drawH >= 2048);
                    }
                }
            }

            auto fetchTexel = [&](int su, int sv) -> u32
            {
                if (tex.psm == GS_PSM_CT32)
                    return readCt32Fast(m_vram, tbp0, tbw, su, sv);
                if (tex.psm == GS_PSM_T8)
                    return palette[readP8Fast(m_vram, tbp0, tbw, su, sv) & 0xFFu];
                return palette[readP4Fast(m_vram, tbp0, tbw, su, sv) & 0x0Fu];
            };

            auto runFastSpriteRows = [&]<bool UseLinear, bool IsCt32, bool HasAbe>(int yStart, int yEnd)
            {
                for (int y = yStart; y < yEnd; ++y)
                {
                    const float ty = (static_cast<float>(y - unclippedY0) + pixelCenterOffset) * invSpriteH;
                    const float texVf = v0f + dv * ty;
                    if constexpr (!UseLinear && IsCt32 && !HasAbe)
                    {
                        if (isCt32Copy)
                        {
                            if (snapPtr)
                            {
                                const int iy = clampInt(fastFloorInt(texVf) - snapV0, 0, snapH - 1);
                                const u32 *snapRow = snapPtr + static_cast<size_t>(iy) * static_cast<size_t>(snapW);
                                float texUf = startU;
                                for (int x = drawX0; x <= drawX1; ++x, texUf += stepU)
                                {
                                    const int ix = clampInt(fastFloorInt(texUf) - snapU0, 0, snapW - 1);
                                    writeCt32Fast(m_vram, fbp, fbw, x, y, snapRow[ix] | fbaOr);
                                }
                                continue;
                            }
                            const int sv = wrapCoordFast(fastFloorInt(texVf), texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            float texUf = startU;
                            for (int x = drawX0; x <= drawX1; ++x, texUf += stepU)
                            {
                                const int su = wrapCoordFast(fastFloorInt(texUf), texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                const u32 texel = readCt32Fast(m_vram, tbp0, tbw, su, sv) | fbaOr;
                                writeCt32Fast(m_vram, fbp, fbw, x, y, texel);
                            }
                            continue;
                        }
                    }

                    int sv0 = 0, sv1 = 0, wy = 0;
                    const u32 *snapRow0 = nullptr;
                    const u32 *snapRow1 = nullptr;
                    if constexpr (!UseLinear)
                    {
                        const int v0i = fastFloorInt(texVf);
                        if constexpr (IsCt32)
                        {
                            if (snapPtr)
                                snapRow0 = snapPtr + static_cast<size_t>(clampInt(v0i - snapV0, 0, snapH - 1)) * static_cast<size_t>(snapW);
                            else
                                sv0 = wrapCoordFast(v0i, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                        }
                        else
                        {
                            sv0 = wrapCoordFast(v0i, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                        }
                    }
                    else
                    {
                        const float svf = texVf - 0.5f;
                        const int v0i = fastFloorInt(svf);
                        wy = static_cast<int>((svf - static_cast<float>(v0i)) * 256.0f + 0.5f);
                        if constexpr (IsCt32)
                        {
                            if (snapPtr)
                            {
                                snapRow0 = snapPtr + static_cast<size_t>(clampInt(v0i - snapV0, 0, snapH - 1)) * static_cast<size_t>(snapW);
                                snapRow1 = snapPtr + static_cast<size_t>(clampInt(v0i + 1 - snapV0, 0, snapH - 1)) * static_cast<size_t>(snapW);
                            }
                            else
                            {
                                sv0 = wrapCoordFast(v0i, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                                sv1 = wrapCoordFast(v0i + 1, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            }
                        }
                        else
                        {
                            sv0 = wrapCoordFast(v0i, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            sv1 = wrapCoordFast(v0i + 1, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                        }
                    }

                    float texUf = UseLinear ? (startU - 0.5f) : startU;
                    const bool singleRowBilinear = UseLinear && ((!snapPtr && sv0 == sv1) || (snapPtr && snapRow0 == snapRow1) || wy == 0 || wy == 256);
                    const int singleRowSv = (wy == 256) ? sv1 : sv0;
                    const u32 *singleSnapRow = (wy == 256) ? snapRow1 : snapRow0;
                    for (int x = drawX0; x <= drawX1; ++x, texUf += stepU)
                    {
                        u32 texel;
                        if constexpr (!UseLinear)
                        {
                            const int u0i = fastFloorInt(texUf);
                            if constexpr (IsCt32)
                                texel = snapRow0 ? snapRow0[clampInt(u0i - snapU0, 0, snapW - 1)]
                                                 : readCt32Fast(m_vram, tbp0, tbw, wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU), sv0);
                            else
                                texel = fetchTexel(wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU), sv0);
                        }
                        else if (singleRowBilinear)
                        {
                            const int u0i = fastFloorInt(texUf);
                            const int wx = static_cast<int>((texUf - static_cast<float>(u0i)) * 256.0f + 0.5f);
                            u32 c0, c1;
                            if constexpr (IsCt32)
                            {
                                if (singleSnapRow)
                                {
                                    const int ix0 = clampInt(u0i - snapU0, 0, snapW - 1);
                                    const int ix1 = clampInt(u0i + 1 - snapU0, 0, snapW - 1);
                                    c0 = singleSnapRow[ix0];
                                    c1 = (wx == 0 || ix0 == ix1) ? c0 : singleSnapRow[ix1];
                                }
                                else
                                {
                                    const int su0 = wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                    const int su1 = wrapCoordFast(u0i + 1, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                    c0 = readCt32Fast(m_vram, tbp0, tbw, su0, singleRowSv);
                                    c1 = (wx == 0 || su0 == su1) ? c0 : readCt32Fast(m_vram, tbp0, tbw, su1, singleRowSv);
                                }
                            }
                            else
                            {
                                const int su0 = wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                const int su1 = wrapCoordFast(u0i + 1, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                c0 = fetchTexel(su0, singleRowSv);
                                c1 = (wx == 0 || su0 == su1) ? c0 : fetchTexel(su1, singleRowSv);
                            }
                            if (wx == 0 || c0 == c1)
                            {
                                texel = c0;
                            }
                            else
                            {
                                const u32 w0 = static_cast<u32>(256 - wx);
                                const u32 w1 = static_cast<u32>(wx);
                                const u32 rb = (((c0 & 0x00FF00FFu) * w0 + (c1 & 0x00FF00FFu) * w1 + 0x00800080u) >> 8) & 0x00FF00FFu;
                                const u32 ga = ((((c0 >> 8) & 0x00FF00FFu) * w0 + ((c1 >> 8) & 0x00FF00FFu) * w1 + 0x00800080u)) & 0xFF00FF00u;
                                texel = rb | ga;
                            }
                        }
                        else
                        {
                            const int u0i = fastFloorInt(texUf);
                            const int wx = static_cast<int>((texUf - static_cast<float>(u0i)) * 256.0f + 0.5f);
                            u32 c00, c10, c01, c11;
                            if constexpr (IsCt32)
                            {
                                if (snapRow0)
                                {
                                    const int ix0 = clampInt(u0i - snapU0, 0, snapW - 1);
                                    const int ix1 = clampInt(u0i + 1 - snapU0, 0, snapW - 1);
                                    c00 = snapRow0[ix0];
                                    c10 = snapRow0[ix1];
                                    c01 = snapRow1[ix0];
                                    c11 = snapRow1[ix1];
                                }
                                else
                                {
                                    const int su0 = wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                    const int su1 = wrapCoordFast(u0i + 1, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                    c00 = readCt32Fast(m_vram, tbp0, tbw, su0, sv0);
                                    c10 = readCt32Fast(m_vram, tbp0, tbw, su1, sv0);
                                    c01 = readCt32Fast(m_vram, tbp0, tbw, su0, sv1);
                                    c11 = readCt32Fast(m_vram, tbp0, tbw, su1, sv1);
                                }
                            }
                            else
                            {
                                const int su0 = wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                const int su1 = wrapCoordFast(u0i + 1, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                                c00 = fetchTexel(su0, sv0);
                                c10 = fetchTexel(su1, sv0);
                                c01 = fetchTexel(su0, sv1);
                                c11 = fetchTexel(su1, sv1);
                            }
                            texel = bilinearBlendSwar(c00, c10, c01, c11, wx, wy);
                        }

                        uint8_t cr = static_cast<uint8_t>(texel & 0xFFu);
                        uint8_t cg = static_cast<uint8_t>((texel >> 8) & 0xFFu);
                        uint8_t cb = static_cast<uint8_t>((texel >> 16) & 0xFFu);
                        uint8_t ca = texHasAlpha ? static_cast<uint8_t>((texel >> 24) & 0xFFu) : a;
                        if (isModulate)
                        {
                            cr = clampU8((cr * r) >> 7);
                            cg = clampU8((cg * g) >> 7);
                            cb = clampU8((cb * b) >> 7);
                            if (texHasAlpha)
                                ca = clampU8((ca * a) >> 7);
                        }
                        else if (isHighlight2)
                        {
                            cr = clampU8(((cr * r) >> 7) + a);
                            cg = clampU8(((cg * g) >> 7) + a);
                            cb = clampU8(((cb * b) >> 7) + a);
                        }
                        if (effectiveAte && !passesAlphaTest(ctx.test, ca))
                            continue;

                        u32 pixel;
                        if constexpr (HasAbe)
                        {
                            const u32 dst = readCt32Fast(m_vram, fbp, fbw, x, y);
                            const int dr = static_cast<int>(dst & 0xFFu);
                            const int dg = static_cast<int>((dst >> 8) & 0xFFu);
                            const int db = static_cast<int>((dst >> 16) & 0xFFu);
                            if (isAlpha68)
                            {
                                const int af = static_cast<int>(alphaFix);
                                cr = clampU8(((static_cast<int>(cr) * af) >> 7) + dr);
                                cg = clampU8(((static_cast<int>(cg) * af) >> 7) + dg);
                                cb = clampU8(((static_cast<int>(cb) * af) >> 7) + db);
                            }
                            else if (isAlpha64)
                            {
                                const int af = static_cast<int>(alphaFix);
                                cr = clampU8((((static_cast<int>(cr) - dr) * af) >> 7) + dr);
                                cg = clampU8((((static_cast<int>(cg) - dg) * af) >> 7) + dg);
                                cb = clampU8((((static_cast<int>(cb) - db) * af) >> 7) + db);
                            }
                            else if (isAlpha44)
                            {
                                const int af = static_cast<int>(ca);
                                cr = clampU8((((static_cast<int>(cr) - dr) * af) >> 7) + dr);
                                cg = clampU8((((static_cast<int>(cg) - dg) * af) >> 7) + dg);
                                cb = clampU8((((static_cast<int>(cb) - db) * af) >> 7) + db);
                            }
                            else if (isAlpha69)
                            {
                                const int af = static_cast<int>(alphaFix);
                                cr = clampU8(((dr * af) >> 7) + dr);
                                cg = clampU8(((dg * af) >> 7) + dg);
                                cb = clampU8(((db * af) >> 7) + db);
                            }
                            else if (isAlpha89)
                            {
                                const int af = static_cast<int>(ca);
                                cr = clampU8((dr * af) >> 7);
                                cg = clampU8((dg * af) >> 7);
                                cb = clampU8((db * af) >> 7);
                            }
                            else
                            {
                                const int da = static_cast<int>((dst >> 24) & 0xFFu);
                                const int cAlpha = (csel == 0u) ? static_cast<int>(ca) : (csel == 1u ? da : static_cast<int>(alphaFix));
                                auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                                cr = clampU8(((pick(asel, cr, dr) - pick(bsel, cr, dr)) * cAlpha >> 7) + pick(dsel, cr, dr));
                                cg = clampU8(((pick(asel, cg, dg) - pick(bsel, cg, dg)) * cAlpha >> 7) + pick(dsel, cg, dg));
                                cb = clampU8(((pick(asel, cb, db) - pick(bsel, cb, db)) * cAlpha >> 7) + pick(dsel, cb, db));
                            }
                            pixel = (static_cast<u32>(cr) | (static_cast<u32>(cg) << 8) | (static_cast<u32>(cb) << 16) | (static_cast<u32>(ca) << 24)) | fbaOr;
                            if (fbmsk != 0u)
                                pixel = (pixel & ~fbmsk) | (dst & fbmsk);
                        }
                        else if (fbmsk != 0u)
                        {
                            const u32 dst = readCt32Fast(m_vram, fbp, fbw, x, y);
                            pixel = (static_cast<u32>(cr) | (static_cast<u32>(cg) << 8) | (static_cast<u32>(cb) << 16) | (static_cast<u32>(ca) << 24)) | fbaOr;
                            pixel = (pixel & ~fbmsk) | (dst & fbmsk);
                        }
                        else
                        {
                            pixel = (static_cast<u32>(cr) | (static_cast<u32>(cg) << 8) | (static_cast<u32>(cb) << 16) | (static_cast<u32>(ca) << 24)) | fbaOr;
                        }
                        writeCt32Fast(m_vram, fbp, fbw, x, y, pixel);
                    }
                }
            };

            auto dispatchFastSprite = [&]<bool UseLinear, bool IsCt32, bool HasAbe>()
            {
                if (useParallelSprite)
                    GsRowThreadPool::instance().parallelForRows(drawY0, drawY1 + 1, [&](int ys, int ye) { runFastSpriteRows.template operator()<UseLinear, IsCt32, HasAbe>(ys, ye); });
                else
                    runFastSpriteRows.template operator()<UseLinear, IsCt32, HasAbe>(drawY0, drawY1 + 1);
            };

            if (useLinear)
            {
                if (isCt32Tex) { if (abe) dispatchFastSprite.template operator()<true, true, true>(); else dispatchFastSprite.template operator()<true, true, false>(); }
                else           { if (abe) dispatchFastSprite.template operator()<true, false, true>(); else dispatchFastSprite.template operator()<true, false, false>(); }
            }
            else
            {
                if (isCt32Tex) { if (abe) dispatchFastSprite.template operator()<false, true, true>(); else dispatchFastSprite.template operator()<false, true, false>(); }
                else           { if (abe) dispatchFastSprite.template operator()<false, false, true>(); else dispatchFastSprite.template operator()<false, false, false>(); }
            }
            return;
        }

        auto rasterRows = [&](int yStart, int yEnd)
        {
            const float invTexW = 1.0f / static_cast<float>(texW);
            const float invTexH = 1.0f / static_cast<float>(texH);
            for (int y = yStart; y < yEnd; ++y)
            {
                const float ty = (static_cast<float>(y - unclippedY0) + pixelCenterOffset) * invSpriteH;
                const float texVf = v0f + dv * ty;

                for (int x = drawX0; x <= drawX1; ++x)
                {
                    const float tx = (static_cast<float>(x - unclippedX0) + pixelCenterOffset) * invSpriteW;
                    const float texUf = u0f + du * tx;
                    uint32_t texel = 0xFFFF00FFu;
                    if (state.prim.fst)
                    {
                        const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                        const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                        const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                        const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                        texel = SampleTexture(state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                    }
                    else
                    {
                        texel = SampleTexture(state, texUf * invTexW, texVf * invTexH, 1.0f, 0u, 0u);
                    }

                    const uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                    const uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                    const uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                    const uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                    const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                    WritePixel(state, x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
                }
            }
        };
        if (canParallel)
            GsRowThreadPool::instance().parallelForRows(drawY0, drawY1 + 1, rasterRows);
        else
            rasterRows(drawY0, drawY1 + 1);
    }
    else
    {
        const int drawW = drawX1 - drawX0 + 1;
        const int drawH = drawY1 - drawY0 + 1;
        if (simpleCt32Write)
        {
            const u32 solidPixel = pack32(r, g, b, a) | fbaOr;
            const u32 fbmsk = ctx.frame.fbmsk;
            const u32 maskedSolid = solidPixel & ~fbmsk;
            const bool isZ16S = (zpsm == GS_PSM_Z16S);
            auto fastFillRows = [&](int yStart, int yEnd)
            {
                if (!writeDepth && fbmsk == 0u)
                {
                    for (int y = yStart; y < yEnd; ++y)
                        for (int x = drawX0; x <= drawX1; ++x)
                            writeCt32Fast(m_vram, fbp, fbw, x, y, solidPixel);
                }
                else if (!writeDepth)
                {
                    for (int y = yStart; y < yEnd; ++y)
                        for (int x = drawX0; x <= drawX1; ++x)
                        {
                            const u32 old = readCt32Fast(m_vram, fbp, fbw, x, y);
                            writeCt32Fast(m_vram, fbp, fbw, x, y, maskedSolid | (old & fbmsk));
                        }
                }
                else if (fbmsk == 0u)
                {
                    for (int y = yStart; y < yEnd; ++y)
                        for (int x = drawX0; x <= drawX1; ++x)
                        {
                            writeCt32Fast(m_vram, fbp, fbw, x, y, solidPixel);
                            if (isZ16S)
                                GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y, static_cast<u16>(z1));
                            else
                                WriteVramUnlocked(zpsm, zbp, fbw, x, y, z1);
                        }
                }
                else
                {
                    for (int y = yStart; y < yEnd; ++y)
                        for (int x = drawX0; x <= drawX1; ++x)
                        {
                            const u32 old = readCt32Fast(m_vram, fbp, fbw, x, y);
                            writeCt32Fast(m_vram, fbp, fbw, x, y, maskedSolid | (old & fbmsk));
                            if (isZ16S)
                                GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y, static_cast<u16>(z1));
                            else
                                WriteVramUnlocked(zpsm, zbp, fbw, x, y, z1);
                        }
                }
            };
            if (!inBandWorker && drawW * drawH >= 4096)
                GsRowThreadPool::instance().parallelForRows(drawY0, drawY1 + 1, fastFillRows);
            else
                fastFillRows(drawY0, drawY1 + 1);
            return;
        }
        auto fillRows = [&](int yStart, int yEnd)
        {
            for (int y = yStart; y < yEnd; ++y)
                for (int x = drawX0; x <= drawX1; ++x)
                    WritePixel(state, x, y, z1, r, g, b, a, v1.fog);
        };
        if (!inBandWorker && drawW * drawH >= 4096)
            GsRowThreadPool::instance().parallelForRows(drawY0, drawY1 + 1, fillRows);
        else
            fillRows(drawY0, drawY1 + 1);
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    if (batch.vertexCount == 0u)
    {
        const bool syncFlush = (batch.state.prim.type != GS_PRIM_POINT);
        TriBatchQueue &tq = triQueueFor(this);
        if (tq.tris.empty())
        {
            if (syncFlush)
                GsAsyncFlusher::instance().wait();
            return;
        }

        if (syncFlush)
        {
            // Wait for all prior FIFO batches before running this final batch synchronously
            GsAsyncFlusher::instance().wait();
        }
        else
        {
            // Only wait if all 16 tri-batch FIFO slots are currently occupied
            GsAsyncFlusher::instance().waitForTriSpace();
        }

        const uint32_t slotIdx = tq.ringWrite & (GsAsyncFlusher::kTriCap - 1u);
        ++tq.ringWrite;
        AsyncBatchSlot *slotPtr = &tq.ring[slotIdx];
        slotPtr->tris.clear();
        slotPtr->states.clear();
        slotPtr->palettes.clear();
        slotPtr->tris.swap(tq.tris);
        slotPtr->states.swap(tq.states);
        slotPtr->palettes.swap(tq.palettes);
        const VramPageMask rMask = tq.readPages;
        const VramPageMask wMask = tq.writePages;
        clearPageMask(tq.readPages);
        clearPageMask(tq.writePages);
        const int qMinY = tq.minY;
        const int qMaxY = tq.maxY;
        const int64_t qTotalPx = tq.totalBboxPx;
        tq.fpsm = 0xFFu;
        tq.minY = 4096;
        tq.maxY = -1;
        tq.totalBboxPx = 0;
        tq.lastStateGen = 0u;
        tq.lastPalGen = 0u;

        auto execFlush = [this, slotPtr, qMinY, qMaxY, qTotalPx]()
        {
            const auto &tris = slotPtr->tris;
            const auto &states = slotPtr->states;
            const auto &palettes = slotPtr->palettes;

            const int firstBandY = qMinY & ~63;
            const int lastBandEndY = (qMaxY + 64) & ~63;
            const int numBands = (lastBandEndY - firstBandY) >> 6;
            const bool runParallel = (numBands > 1) && (tris.size() >= 8u || qTotalPx >= 2048);

            auto runBand = [&](int bandIdx)
            {
                const int by0 = firstBandY + (bandIdx << 6);
                const int by1 = by0 + 64;
                t_bandClipY0 = by0;
                t_bandClipY1 = by1;
                GSPrimitiveBatch tmpBatch{};
                uint32_t lastStateIdx = 0xFFFFFFFFu;
                for (const auto &qt : tris)
                {
                    if (qt.maxY < by0 || qt.minY >= by1)
                        continue;
                    if (qt.stateIdx != lastStateIdx)
                    {
                        tmpBatch.state = states[qt.stateIdx];
                        lastStateIdx = qt.stateIdx;
                    }
                    t_bandPalette = (qt.paletteIdx != 0xFFFFu) ? palettes[qt.paletteIdx].data() : nullptr;
                    tmpBatch.vertices = qt.v;
                    if (qt.isSprite)
                    {
                        tmpBatch.vertexCount = 2u;
                        DrawSprite(tmpBatch);
                    }
                    else
                    {
                        tmpBatch.vertexCount = 3u;
                        DrawTriangle(tmpBatch);
                    }
                }
                t_bandPalette = nullptr;
                t_bandClipY0 = -1;
                t_bandClipY1 = -1;
            };

            if (runParallel)
            {
                GsRowThreadPool::instance().parallelForBands(numBands, runBand);
            }
            else
            {
                t_bandClipY0 = qMinY;
                t_bandClipY1 = qMaxY + 1;
                GSPrimitiveBatch tmpBatch{};
                uint32_t lastStateIdx = 0xFFFFFFFFu;
                for (const auto &qt : tris)
                {
                    if (qt.stateIdx != lastStateIdx)
                    {
                        tmpBatch.state = states[qt.stateIdx];
                        lastStateIdx = qt.stateIdx;
                    }
                    t_bandPalette = (qt.paletteIdx != 0xFFFFu) ? palettes[qt.paletteIdx].data() : nullptr;
                    tmpBatch.vertices = qt.v;
                    if (qt.isSprite)
                    {
                        tmpBatch.vertexCount = 2u;
                        DrawSprite(tmpBatch);
                    }
                    else
                    {
                        tmpBatch.vertexCount = 3u;
                        DrawTriangle(tmpBatch);
                    }
                }
                t_bandPalette = nullptr;
                t_bandClipY0 = -1;
                t_bandClipY1 = -1;
            }
        };

        if (syncFlush || (!GsAsyncFlusher::instance().isBusy() && slotPtr->tris.size() < 16u && qTotalPx < 4096))
        {
            GsAsyncFlusher::instance().waitPresentClear(wMask);
            execFlush();
        }
        else
        {
            GsAsyncFlusher::instance().submit(std::move(execFlush), rMask, wMask, true);
        }
        return;
    }

    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    const float fMinX = (fx0 < fx1) ? ((fx0 < fx2) ? fx0 : fx2) : ((fx1 < fx2) ? fx1 : fx2);
    const float fMaxX = (fx0 > fx1) ? ((fx0 > fx2) ? fx0 : fx2) : ((fx1 > fx2) ? fx1 : fx2);
    const float fMinY = (fy0 < fy1) ? ((fy0 < fy2) ? fy0 : fy2) : ((fy1 < fy2) ? fy1 : fy2);
    const float fMaxY = (fy0 > fy1) ? ((fy0 > fy2) ? fy0 : fy2) : ((fy1 > fy2) ? fy1 : fy2);
    auto fastFloor = [](float f) -> int { int i = static_cast<int>(f); return i - (f < static_cast<float>(i)); };
    auto fastCeil = [](float f) -> int { int i = static_cast<int>(f); return i + (f > static_cast<float>(i)); };
    int minX = fastFloor(fMinX);
    int maxX = fastCeil(fMaxX);
    int minY = fastFloor(fMinY);
    int maxY = fastCeil(fMaxY);

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);
    if (minX > maxX || minY > maxY)
        return;

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);

    if (t_bandClipY0 >= 0)
    {
        if (minY < t_bandClipY0) minY = t_bandClipY0;
        if (maxY >= t_bandClipY1) maxY = t_bandClipY1 - 1;
        if (minY > maxY)
            return;
    }
    else
    {
        TriBatchQueue &tq = triQueueFor(this);
        const uint64_t curStateGen = g_gsDrawStateGen;
        // O(1) ultra-fast path for consecutive triangles in the same draw call / tristrip (~97% of all tris!)
        if (!tq.tris.empty() && tq.lastStateGen == curStateGen && tq.tris.size() < 4096u)
        {
            if (minY < tq.minY) tq.minY = minY;
            if (maxY > tq.maxY)
            {
                tq.maxY = maxY;
                const uint32_t fbH = std::min<uint32_t>(512u, std::max<uint32_t>(1u, static_cast<uint32_t>(maxY) + 1u));
                markPageRange(tq.writePages, tq.fbp, tq.fbw, tq.fpsm, fbH);
                if (!ctx.zbuf.zmask)
                {
                    const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                    markPageRange(tq.writePages, zbpM, tq.fbw, ctx.zbuf.psm, fbH);
                    markPageRange(tq.readPages, zbpM, tq.fbw, ctx.zbuf.psm, fbH);
                }
                else if (((ctx.test >> 17) & 3u) >= 2u)
                {
                    const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                    markPageRange(tq.readPages, zbpM, tq.fbw, ctx.zbuf.psm, fbH);
                }
            }
            tq.tris.push_back(QueuedTri{tq.lastStateIdx, tq.lastPalIdx, 0u, static_cast<int16_t>(minY), static_cast<int16_t>(maxY), batch.vertices});
            tq.totalBboxPx += static_cast<int64_t>(maxX - minX + 1) * static_cast<int64_t>(maxY - minY + 1);
            return;
        }
        const bool queueablePsm = (ctx.frame.psm == GS_PSM_CT32 || ctx.frame.psm == GS_PSM_CT16S);
        const bool selfOverlap = state.prim.tme && tbpOverlapsCt32Fb(ctx.tex0.tbp0, fbp, fbw, ctx.tex0.tbw);
        const uint32_t fbH = std::min<uint32_t>(512u, std::max<uint32_t>(1u, static_cast<uint32_t>(maxY) + 1u));
        if (m_vram != nullptr && queueablePsm && !selfOverlap)
        {
            if (!tq.tris.empty())
            {
                const bool hazard = (tq.tris.size() >= 4096u) ||
                                    (tq.fbp != fbp || tq.fbw != fbw || tq.fpsm != ctx.frame.psm) ||
                                    (state.prim.tme && tbpOverlapsCt32Fb(ctx.tex0.tbp0, tq.fbp, tq.fbw, ctx.tex0.tbw));
                if (hazard)
                    DrawTriangle(kFlushTriAsyncSentinel);
            }
            if (tq.tris.empty())
            {
                tq.fbp = fbp;
                tq.fbw = fbw;
                tq.fpsm = ctx.frame.psm;
                tq.minY = minY;
                tq.maxY = maxY;
                tq.totalBboxPx = 0;
                clearPageMask(tq.readPages);
                clearPageMask(tq.writePages);
                markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, fbH);
            }
            else
            {
                if (minY < tq.minY) tq.minY = minY;
                if (maxY > tq.maxY)
                {
                    tq.maxY = maxY;
                    markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, fbH);
                }
            }
            uint32_t stateIdx = 0u;
            if (!tq.states.empty() && std::memcmp(&tq.states.back(), &state, sizeof(GSDrawState)) == 0)
            {
                stateIdx = static_cast<uint32_t>(tq.states.size() - 1u);
            }
            else
            {
                stateIdx = static_cast<uint32_t>(tq.states.size());
                tq.states.push_back(state);
                markPageRange(tq.writePages, fbp, fbw, ctx.frame.psm, fbH);
                if (state.prim.tme)
                    markPageRange(tq.readPages, ctx.tex0.tbp0, std::max<u32>(ctx.tex0.tbw, 1u), ctx.tex0.psm, std::max<u32>(state.textureHeight, 1u));
                if (!ctx.zbuf.zmask)
                {
                    const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                    markPageRange(tq.writePages, zbpM, fbw, ctx.zbuf.psm, fbH);
                    markPageRange(tq.readPages, zbpM, fbw, ctx.zbuf.psm, fbH);
                }
                else if (((ctx.test >> 17) & 3u) >= 2u)
                {
                    const u32 zbpM = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
                    markPageRange(tq.readPages, zbpM, fbw, ctx.zbuf.psm, fbH);
                }
            }
            uint16_t paletteIdx = 0xFFFFu;
            if (state.prim.tme && (isEightBitIndexedPsm(ctx.tex0.psm) || isFourBitIndexedPsm(ctx.tex0.psm)))
            {
                const auto &tex0 = ctx.tex0;
                const uint64_t curGen = s_clutGeneration.load(std::memory_order_relaxed);
                if (!tq.palettes.empty() &&
                    tq.lastPalGen == curGen &&
                    tq.lastPalPsm == tex0.psm &&
                    tq.lastPalCpsm == tex0.cpsm &&
                    tq.lastPalCsm == tex0.csm &&
                    tq.lastPalCsa == tex0.csa &&
                    tq.lastPalTa0 == state.texa.ta0 &&
                    tq.lastPalTa1 == state.texa.ta1 &&
                    tq.lastPalAem == state.texa.aem)
                {
                    paletteIdx = static_cast<uint16_t>(tq.palettes.size() - 1u);
                }
                else
                {
                    if (tq.palettes.size() >= 65000u)
                    {
                        DrawTriangle(kFlushTriSentinel);
                        tq.fbp = fbp;
                        tq.fbw = fbw;
                        tq.fpsm = ctx.frame.psm;
                        tq.minY = minY;
                        tq.maxY = maxY;
                        tq.totalBboxPx = 0;
                        stateIdx = 0u;
                        tq.states.push_back(state);
                    }
                    tq.palettes.emplace_back();
                    auto &pal = tq.palettes.back();
                    const int count = isEightBitIndexedPsm(tex0.psm) ? 256 : 16;
                    for (int pi = 0; pi < count; ++pi)
                        pal[pi] = LookupCLUT(state, static_cast<uint8_t>(pi), tex0.cpsm, tex0.csm, tex0.csa, tex0.psm);
                    tq.lastPalGen = curGen;
                    tq.lastPalPsm = tex0.psm;
                    tq.lastPalCpsm = tex0.cpsm;
                    tq.lastPalCsm = tex0.csm;
                    tq.lastPalCsa = tex0.csa;
                    tq.lastPalTa0 = state.texa.ta0;
                    tq.lastPalTa1 = state.texa.ta1;
                    tq.lastPalAem = state.texa.aem;
                    paletteIdx = static_cast<uint16_t>(tq.palettes.size() - 1u);
                }
            }
            tq.lastStateGen = curStateGen;
            tq.lastStateIdx = stateIdx;
            tq.lastPalIdx = paletteIdx;
            tq.tris.push_back(QueuedTri{stateIdx, paletteIdx, 0u, static_cast<int16_t>(minY), static_cast<int16_t>(maxY), batch.vertices});
            tq.totalBboxPx += static_cast<int64_t>(maxX - minX + 1) * static_cast<int64_t>(maxY - minY + 1);
            return;
        }
        if (!tq.tris.empty() || GsAsyncFlusher::instance().isBusy())
            DrawTriangle(kFlushTriSentinel);
        VramPageMask syncWMask{};
        markPageRange(syncWMask, fbp, fbw, ctx.frame.psm, fbH);
        if (!ctx.zbuf.zmask)
            markPageRange(syncWMask, GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw, ctx.zbuf.psm, fbH);
        GsAsyncFlusher::instance().waitPresentClear(syncWMask);
    }

    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    const float dw0dx = (fy1 - fy2) * winding * invAbsDenom;
    const float dw0dy = (fx2 - fx1) * winding * invAbsDenom;
    const float dw1dx = (fy2 - fy0) * winding * invAbsDenom;
    const float dw1dy = (fx0 - fx2) * winding * invAbsDenom;

    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;
    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool zWriteEnabled = !ctx.zbuf.zmask;
    const bool fastZPsm = (zpsm == GS_PSM_Z32 || zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S);
    const bool simpleCt32Base =
        (m_vram != nullptr) &&
        (ctx.frame.psm == GS_PSM_CT32) &&
        !state.prim.fge &&
        !state.pabe &&
        (((ctx.test >> 14) & 0x1u) == 0u) &&  // DATE == 0
        (ztestMethod == 1u) &&                // ZTST == ALWAYS
        !zWriteEnabled;
    const bool simpleCt32ZBase =
        (m_vram != nullptr) &&
        (ctx.frame.psm == GS_PSM_CT32) &&
        !state.pabe &&
        (((ctx.test >> 14) & 0x1u) == 0u) &&  // DATE == 0
        (ztestMethod >= 1u) &&                // ALWAYS, GEQUAL, GREATER
        (!zWriteEnabled && ztestMethod == 1u ? true : fastZPsm);
    const bool ateEnabled = (ctx.test & 0x1u) != 0u;
    const uint8_t afail = static_cast<uint8_t>((ctx.test >> 12) & 0x3u);
    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);
    const u32 fbaOr = ((ctx.fba & 0x1ull) != 0ull) ? 0x80000000u : 0u;
    const u32 zMaskBits = (zpsm == GS_PSM_Z16 || zpsm == GS_PSM_Z16S) ? 0xFFFFu : (zpsm == GS_PSM_Z24 ? 0xFFFFFFu : 0xFFFFFFFFu);
    const bool simpleCt32Tri = simpleCt32Base && !state.prim.tme && (ctx.frame.fbmsk == 0u) && !ateEnabled;
    const bool simpleCt32Opaque = simpleCt32Tri && !state.prim.abe;
    const bool simpleCt32Alpha44 = simpleCt32Tri && state.prim.abe && (alphaMode == 0x44u);

    const auto &tex = ctx.tex0;
    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint8_t wrapU = static_cast<uint8_t>(ctx.clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((ctx.clamp >> 2) & 0x3u);
    const int minU = static_cast<int>((ctx.clamp >> 4) & 0x3FFu);
    const int maxU = static_cast<int>((ctx.clamp >> 14) & 0x3FFu);
    const int minV = static_cast<int>((ctx.clamp >> 24) & 0x3FFu);
    const int maxV = static_cast<int>((ctx.clamp >> 34) & 0x3FFu);
    const bool simpleWrap = (wrapU <= 2u) && (wrapV <= 2u);
    const bool ateKeep = ateEnabled && (afail == 0u);
    const bool ateFbOnly = ateEnabled && (afail == 1u);
    const bool fastTexPsm = (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_CT16S);
    const bool fastCt32TexTri =
        simpleCt32ZBase &&
        state.prim.tme &&
        (!ateEnabled || afail == 0u || afail == 1u) &&
        fastTexPsm && simpleWrap &&
        (tex.tfx == 0u || tex.tfx == 1u) &&
        texW > 0 && texH > 0;
    const bool fastCt32UntexTri =
        (m_vram != nullptr) &&
        (ctx.frame.psm == GS_PSM_CT32) &&
        !state.prim.tme &&
        !state.pabe &&
        (ztestMethod >= 1u) &&
        ((!zWriteEnabled && ztestMethod == 1u) || fastZPsm) &&
        (!ateEnabled || afail == 0u || afail == 1u) &&
        !simpleCt32Opaque && !simpleCt32Alpha44;

    const int bboxW = maxX - minX + 1;
    const int bboxH = maxY - minY + 1;
    const bool inBandWorker = (t_bandClipY0 >= 0);
    const bool canParallel = !inBandWorker &&
                             (bboxW * bboxH >= 2048) &&
                             (!state.prim.tme || fbp != ctx.tex0.tbp0);

    if (fastCt32TexTri)
    {
        const u32 tbp0 = tex.tbp0;
        const u32 tbw = std::max<u32>(tex.tbw, 1u);
        const int texWMask = texW - 1;
        const int texHMask = texH - 1;
        const bool texWIsPow2 = (texW & texWMask) == 0;
        const bool texHIsPow2 = (texH & texHMask) == 0;
        const bool useLinear = state.linearFilter;
        const bool texHasAlpha = (tex.tcc != 0u);
        const bool isModulate = (tex.tfx == 0u);
        const bool abe = state.prim.abe;
        const bool fge = state.prim.fge;
        const uint32_t fogR = state.fogR;
        const uint32_t fogG = state.fogG;
        const uint32_t fogB = state.fogB;
        const bool isAlpha44 = abe && (alphaMode == 0x44u);
        const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
        const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
        const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
        const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
        const u32 fbmsk = ctx.frame.fbmsk;
        const float fTexW = static_cast<float>(texW);
        const float fTexH = static_cast<float>(texH);

        struct ClutPaletteCache
        {
            const GSCpuBackend *backend = nullptr;
            uint64_t generation = 0u;
            uint8_t psm = 0xFFu;
            uint8_t cpsm = 0xFFu;
            uint8_t csm = 0xFFu;
            uint8_t csa = 0xFFu;
            uint8_t ta0 = 0xFFu;
            uint8_t ta1 = 0xFFu;
            bool aem = false;
            u32 entries[256]{};
        };
        thread_local ClutPaletteCache s_triPalCache;
        const u32 *palette = t_bandPalette ? t_bandPalette : s_triPalCache.entries;
        if (!t_bandPalette && (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4))
        {
            const uint64_t curGen = s_clutGeneration.load(std::memory_order_relaxed);
            if (s_triPalCache.backend != this ||
                s_triPalCache.generation != curGen ||
                s_triPalCache.psm != tex.psm ||
                s_triPalCache.cpsm != tex.cpsm ||
                s_triPalCache.csm != tex.csm ||
                s_triPalCache.csa != tex.csa ||
                s_triPalCache.ta0 != state.texa.ta0 ||
                s_triPalCache.ta1 != state.texa.ta1 ||
                s_triPalCache.aem != state.texa.aem)
            {
                const int count = (tex.psm == GS_PSM_T8) ? 256 : 16;
                for (int i = 0; i < count; ++i)
                    s_triPalCache.entries[i] = LookupCLUT(state, static_cast<uint8_t>(i), tex.cpsm, tex.csm, tex.csa, tex.psm);
                s_triPalCache.backend = this;
                s_triPalCache.generation = curGen;
                s_triPalCache.psm = tex.psm;
                s_triPalCache.cpsm = tex.cpsm;
                s_triPalCache.csm = tex.csm;
                s_triPalCache.csa = tex.csa;
                s_triPalCache.ta0 = state.texa.ta0;
                s_triPalCache.ta1 = state.texa.ta1;
                s_triPalCache.aem = state.texa.aem;
            }
        }

        auto wrapCoordFast = [](int c, int size, int mask, bool isPow2, uint8_t mode, int rMin, int rMax) -> int
        {
            if (mode == 1u)
                return c < 0 ? 0 : (c >= size ? size - 1 : c);
            if (mode == 2u)
                return c < rMin ? rMin : (c > rMax ? rMax : c);
            if (isPow2)
                return c & mask;
            int m = c % size;
            return m < 0 ? m + size : m;
        };

        auto fetchTexel = [&](int su, int sv) -> u32
        {
            if (tex.psm == GS_PSM_CT32)
                return readCt32Fast(m_vram, tbp0, tbw, su, sv);
            if (tex.psm == GS_PSM_T8)
                return palette[readP8Fast(m_vram, tbp0, tbw, su, sv) & 0xFFu];
            return palette[readP4Fast(m_vram, tbp0, tbw, su, sv) & 0x0Fu];
        };

        const bool flatColor = !state.prim.iip;
        const bool unitFlatModulate =
            !isModulate ||
            (flatColor && v2.r == 128u && v2.g == 128u && v2.b == 128u && v2.a == 128u);
        const bool affineUv = state.prim.fst ||
                              (std::fabs(v0.q - v1.q) < 1e-6f && std::fabs(v0.q - v2.q) < 1e-6f);
        float uvU0 = 0.0f, uvV0 = 0.0f, uvU1 = 0.0f, uvV1 = 0.0f, uvU2 = 0.0f, uvV2 = 0.0f;
        float duDx = 0.0f, dvDx = 0.0f;
        if (affineUv)
        {
            if (state.prim.fst)
            {
                uvU0 = static_cast<float>(v0.u) * (1.0f / 16.0f);
                uvV0 = static_cast<float>(v0.v) * (1.0f / 16.0f);
                uvU1 = static_cast<float>(v1.u) * (1.0f / 16.0f);
                uvV1 = static_cast<float>(v1.v) * (1.0f / 16.0f);
                uvU2 = static_cast<float>(v2.u) * (1.0f / 16.0f);
                uvV2 = static_cast<float>(v2.v) * (1.0f / 16.0f);
            }
            else
            {
                const float invQ = 1.0f / fabsQ(v0.q);
                uvU0 = v0.s * invQ * fTexW;
                uvV0 = v0.t * invQ * fTexH;
                uvU1 = v1.s * invQ * fTexW;
                uvV1 = v1.t * invQ * fTexH;
                uvU2 = v2.s * invQ * fTexW;
                uvV2 = v2.t * invQ * fTexH;
            }
            duDx = (uvU0 - uvU2) * dw0dx + (uvU1 - uvU2) * dw1dx;
            dvDx = (uvV0 - uvV2) * dw0dx + (uvV1 - uvV2) * dw1dx;
        }

        auto fastFloorInt = [](float x) -> int
        {
            const int i = static_cast<int>(x);
            return (x < static_cast<float>(i)) ? (i - 1) : i;
        };

        const float dzDx = static_cast<float>((v0.z - v2.z) * dw0dx + (v1.z - v2.z) * dw1dx);
        const float dsDx = (v0.s - v2.s) * dw0dx + (v1.s - v2.s) * dw1dx;
        const float dtDx = (v0.t - v2.t) * dw0dx + (v1.t - v2.t) * dw1dx;
        const float dqDx = (v0.q - v2.q) * dw0dx + (v1.q - v2.q) * dw1dx;
        const float drDx = (static_cast<float>(v0.r) - static_cast<float>(v2.r)) * dw0dx + (static_cast<float>(v1.r) - static_cast<float>(v2.r)) * dw1dx;
        const float dgDx = (static_cast<float>(v0.g) - static_cast<float>(v2.g)) * dw0dx + (static_cast<float>(v1.g) - static_cast<float>(v2.g)) * dw1dx;
        const float dbDx = (static_cast<float>(v0.b) - static_cast<float>(v2.b)) * dw0dx + (static_cast<float>(v1.b) - static_cast<float>(v2.b)) * dw1dx;
        const float daDx = (static_cast<float>(v0.a) - static_cast<float>(v2.a)) * dw0dx + (static_cast<float>(v1.a) - static_cast<float>(v2.a)) * dw1dx;
        const float dfogDx = (static_cast<float>(v0.fog) - static_cast<float>(v2.fog)) * dw0dx + (static_cast<float>(v1.fog) - static_cast<float>(v2.fog)) * dw1dx;
        const bool isZ16S = (zpsm == GS_PSM_Z16S);
        const bool isTexT8 = (tex.psm == GS_PSM_T8);
        const bool isTexT4 = (tex.psm == GS_PSM_T4);
        const bool isTexCt16S = (tex.psm == GS_PSM_CT16S);
        const bool fastPow2RepeatU = (wrapU == 0u) && texWIsPow2;
        const bool fastPow2RepeatV = (wrapV == 0u) && texHIsPow2;

        const float dw2dx = -(dw0dx + dw1dx);
        const bool needRgbaStep = !unitFlatModulate && !flatColor;
        const bool needAlphaOnlyStep = unitFlatModulate && !texHasAlpha && !flatColor;
        const bool fastZ16SGe = isZ16S && (ztestMethod == 2u) && zWriteEnabled && !ateFbOnly;
        const bool isAlpha58 = abe && (alphaMode == 0x58u);
        const bool isAlpha42 = abe && (alphaMode == 0x42u);
        const bool isAlpha48 = abe && (alphaMode == 0x48u);

        auto runFastTexTriRows = [&]<int TexFmt, bool UseLinear, bool HasFog, bool FastZ16>(int yStart, int yEnd)
        {
            const float pxStart = static_cast<float>(minX) + 0.5f;
            const float pyStart = static_cast<float>(yStart) + 0.5f;
            float w0Row = ((fy1 - fy2) * (pxStart - fx2) + (fx2 - fx1) * (pyStart - fy2)) * winding * invAbsDenom;
            float w1Row = ((fy2 - fy0) * (pxStart - fx2) + (fx0 - fx2) * (pyStart - fy2)) * winding * invAbsDenom;

            for (int y = yStart; y < yEnd; ++y)
            {
                const float w0Start = w0Row;
                const float w1Start = w1Row;
                w0Row += dw0dy;
                w1Row += dw1dy;

                // Compute exact horizontal span [spanStart, spanEnd] where w0, w1, w2 >= -kEdgeEpsilon
                float tMin = 0.0f;
                float tMax = static_cast<float>(maxX - minX);
                auto clipEdge = [&](float wAt0, float dw) -> bool
                {
                    if (dw > 1e-8f)
                    {
                        const float t = (-kEdgeEpsilon - wAt0) / dw;
                        if (t > tMin) tMin = t;
                    }
                    else if (dw < -1e-8f)
                    {
                        const float t = (-kEdgeEpsilon - wAt0) / dw;
                        if (t < tMax) tMax = t;
                    }
                    else if (wAt0 < -kEdgeEpsilon)
                    {
                        return false;
                    }
                    return tMin <= tMax;
                };
                if (!clipEdge(w0Start, dw0dx) || !clipEdge(w1Start, dw1dx) || !clipEdge(1.0f - w0Start - w1Start, dw2dx))
                    continue;
                const int spanStart = minX + std::max(0, static_cast<int>(std::ceil(tMin)));
                const int spanEnd = minX + std::min(maxX - minX, static_cast<int>(std::floor(tMax)));
                if (spanStart > spanEnd)
                    continue;

                const float dx0 = static_cast<float>(spanStart - minX);
                const float w0 = w0Start + dw0dx * dx0;
                const float w1 = w1Start + dw1dx * dx0;

                float curU = affineUv ? (uvU2 + (uvU0 - uvU2) * w0 + (uvU1 - uvU2) * w1) : 0.0f;
                float curV = affineUv ? (uvV2 + (uvV0 - uvV2) * w0 + (uvV1 - uvV2) * w1) : 0.0f;
                float curS = affineUv ? 0.0f : (v2.s + (v0.s - v2.s) * w0 + (v1.s - v2.s) * w1);
                float curT = affineUv ? 0.0f : (v2.t + (v0.t - v2.t) * w0 + (v1.t - v2.t) * w1);
                float curQ = affineUv ? 1.0f : (v2.q + (v0.q - v2.q) * w0 + (v1.q - v2.q) * w1);
                float curZf = (FastZ16 || ztestMethod > 1u || zWriteEnabled)
                                  ? static_cast<float>(v2.z + (v0.z - v2.z) * w0 + (v1.z - v2.z) * w1 + 0.5)
                                  : 0.0f;
                float curR = needRgbaStep ? (static_cast<float>(v2.r) + (static_cast<float>(v0.r) - static_cast<float>(v2.r)) * w0 + (static_cast<float>(v1.r) - static_cast<float>(v2.r)) * w1) : 0.0f;
                float curG = needRgbaStep ? (static_cast<float>(v2.g) + (static_cast<float>(v0.g) - static_cast<float>(v2.g)) * w0 + (static_cast<float>(v1.g) - static_cast<float>(v2.g)) * w1) : 0.0f;
                float curB = needRgbaStep ? (static_cast<float>(v2.b) + (static_cast<float>(v0.b) - static_cast<float>(v2.b)) * w0 + (static_cast<float>(v1.b) - static_cast<float>(v2.b)) * w1) : 0.0f;
                float curA = (needRgbaStep || needAlphaOnlyStep) ? (static_cast<float>(v2.a) + (static_cast<float>(v0.a) - static_cast<float>(v2.a)) * w0 + (static_cast<float>(v1.a) - static_cast<float>(v2.a)) * w1) : 0.0f;
                float curFog = HasFog ? (static_cast<float>(v2.fog) + (static_cast<float>(v0.fog) - static_cast<float>(v2.fog)) * w0 + (static_cast<float>(v1.fog) - static_cast<float>(v2.fog)) * w1) : 0.0f;

                for (int x = spanStart; x <= spanEnd; ++x)
                {
                    // Early-Z rejection before texture sampling when Z test is active
                    u32 curZ = 0u;
                    if constexpr (FastZ16)
                    {
                        curZ = static_cast<u32>(curZf) & 0xFFFFu;
                        curZf += dzDx;
                        const u32 storedZ = GSMem::PixelStorageTraits<GSMem::Z16S>::Read(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y);
                        if (curZ < storedZ)
                        {
                            if (affineUv) { curU += duDx; curV += dvDx; }
                            else { curS += dsDx; curT += dtDx; curQ += dqDx; }
                            if (needRgbaStep) { curR += drDx; curG += dgDx; curB += dbDx; curA += daDx; }
                            else if (needAlphaOnlyStep) { curA += daDx; }
                            if constexpr (HasFog) curFog += dfogDx;
                            continue;
                        }
                    }
                    else if (ztestMethod > 1u || zWriteEnabled)
                    {
                        curZ = static_cast<u32>(curZf) & zMaskBits;
                        curZf += dzDx;
                        if (ztestMethod > 1u)
                        {
                            const u32 storedZ = isZ16S
                                                    ? GSMem::PixelStorageTraits<GSMem::Z16S>::Read(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y)
                                                    : readZFast(m_vram, zpsm, zbp, fbw, x, y);
                            if (ztestMethod == 2u ? (curZ < storedZ) : (curZ <= storedZ))
                            {
                                if (affineUv) { curU += duDx; curV += dvDx; }
                                else { curS += dsDx; curT += dtDx; curQ += dqDx; }
                                if (needRgbaStep) { curR += drDx; curG += dgDx; curB += dbDx; curA += daDx; }
                                else if (needAlphaOnlyStep) { curA += daDx; }
                                if constexpr (HasFog) curFog += dfogDx;
                                continue;
                            }
                        }
                    }

                    float texUf, texVf;
                    if (affineUv)
                    {
                        texUf = curU;
                        texVf = curV;
                        curU += duDx;
                        curV += dvDx;
                    }
                    else
                    {
                        const float invQ = 1.0f / fabsQ(curQ);
                        texUf = curS * invQ * fTexW;
                        texVf = curT * invQ * fTexH;
                        curS += dsDx;
                        curT += dtDx;
                        curQ += dqDx;
                    }

                    u32 texel;
                    if constexpr (!UseLinear)
                    {
                        const int su = fastPow2RepeatU ? (static_cast<int>(texUf) & texWMask)
                                                       : wrapCoordFast(static_cast<int>(texUf), texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                        const int sv = fastPow2RepeatV ? (static_cast<int>(texVf) & texHMask)
                                                       : wrapCoordFast(static_cast<int>(texVf), texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                        if constexpr (TexFmt == 1)
                            texel = palette[readP8Fast(m_vram, tbp0, tbw, su, sv) & 0xFFu];
                        else if constexpr (TexFmt == 2)
                            texel = palette[readP4Fast(m_vram, tbp0, tbw, su, sv) & 0x0Fu];
                        else if constexpr (TexFmt == 3)
                            texel = applyTexa(state.texa, GS_PSM_CT16S, Rgba5551ToRgba8888(readCt16sFast(m_vram, tbp0, tbw, su, sv)));
                        else
                            texel = readCt32Fast(m_vram, tbp0, tbw, su, sv);
                    }
                    else
                    {
                        const float suf = texUf - 0.5f;
                        const float svf = texVf - 0.5f;
                        const int u0i = fastFloorInt(suf);
                        const int v0i = fastFloorInt(svf);
                        const int wx = static_cast<int>((suf - static_cast<float>(u0i)) * 256.0f + 0.5f);
                        const int wy = static_cast<int>((svf - static_cast<float>(v0i)) * 256.0f + 0.5f);
                        const int su0 = fastPow2RepeatU ? (u0i & texWMask) : wrapCoordFast(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                        const int su1 = fastPow2RepeatU ? ((u0i + 1) & texWMask) : wrapCoordFast(u0i + 1, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                        const int sv0 = fastPow2RepeatV ? (v0i & texHMask) : wrapCoordFast(v0i, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                        const int sv1 = fastPow2RepeatV ? ((v0i + 1) & texHMask) : wrapCoordFast(v0i + 1, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                        u32 c00, c10, c01, c11;
                        if constexpr (TexFmt == 1)
                        {
                            c00 = palette[readP8Fast(m_vram, tbp0, tbw, su0, sv0) & 0xFFu];
                            c10 = palette[readP8Fast(m_vram, tbp0, tbw, su1, sv0) & 0xFFu];
                            c01 = palette[readP8Fast(m_vram, tbp0, tbw, su0, sv1) & 0xFFu];
                            c11 = palette[readP8Fast(m_vram, tbp0, tbw, su1, sv1) & 0xFFu];
                        }
                        else if constexpr (TexFmt == 2)
                        {
                            c00 = palette[readP4Fast(m_vram, tbp0, tbw, su0, sv0) & 0x0Fu];
                            c10 = palette[readP4Fast(m_vram, tbp0, tbw, su1, sv0) & 0x0Fu];
                            c01 = palette[readP4Fast(m_vram, tbp0, tbw, su0, sv1) & 0x0Fu];
                            c11 = palette[readP4Fast(m_vram, tbp0, tbw, su1, sv1) & 0x0Fu];
                        }
                        else if constexpr (TexFmt == 3)
                        {
                            c00 = applyTexa(state.texa, GS_PSM_CT16S, Rgba5551ToRgba8888(readCt16sFast(m_vram, tbp0, tbw, su0, sv0)));
                            c10 = applyTexa(state.texa, GS_PSM_CT16S, Rgba5551ToRgba8888(readCt16sFast(m_vram, tbp0, tbw, su1, sv0)));
                            c01 = applyTexa(state.texa, GS_PSM_CT16S, Rgba5551ToRgba8888(readCt16sFast(m_vram, tbp0, tbw, su0, sv1)));
                            c11 = applyTexa(state.texa, GS_PSM_CT16S, Rgba5551ToRgba8888(readCt16sFast(m_vram, tbp0, tbw, su1, sv1)));
                        }
                        else
                        {
                            c00 = readCt32Fast(m_vram, tbp0, tbw, su0, sv0);
                            c10 = readCt32Fast(m_vram, tbp0, tbw, su1, sv0);
                            c01 = readCt32Fast(m_vram, tbp0, tbw, su0, sv1);
                            c11 = readCt32Fast(m_vram, tbp0, tbw, su1, sv1);
                        }
                        texel = bilinearBlendSwar(c00, c10, c01, c11, wx, wy);
                    }

                    uint8_t cr = static_cast<uint8_t>(texel & 0xFFu);
                    uint8_t cg = static_cast<uint8_t>((texel >> 8) & 0xFFu);
                    uint8_t cb = static_cast<uint8_t>((texel >> 16) & 0xFFu);
                    uint8_t ca = static_cast<uint8_t>((texel >> 24) & 0xFFu);

                    if (!unitFlatModulate)
                    {
                        uint8_t vr, vg, vb, va;
                        if (needRgbaStep)
                        {
                            vr = clampU8(static_cast<int>(curR)); curR += drDx;
                            vg = clampU8(static_cast<int>(curG)); curG += dgDx;
                            vb = clampU8(static_cast<int>(curB)); curB += dbDx;
                            va = clampU8(static_cast<int>(curA)); curA += daDx;
                        }
                        else
                        {
                            vr = v2.r;
                            vg = v2.g;
                            vb = v2.b;
                            va = v2.a;
                        }
                        cr = clampU8((cr * vr) >> 7);
                        cg = clampU8((cg * vg) >> 7);
                        cb = clampU8((cb * vb) >> 7);
                        ca = texHasAlpha ? clampU8((ca * va) >> 7) : va;
                    }
                    else if (!texHasAlpha)
                    {
                        if (needAlphaOnlyStep) { ca = clampU8(static_cast<int>(curA)); curA += daDx; }
                        else { ca = v2.a; }
                    }

                    uint32_t fogVal = 0u;
                    if constexpr (HasFog)
                    {
                        fogVal = static_cast<uint32_t>(clampU8(static_cast<int>(curFog)));
                        curFog += dfogDx;
                    }

                    if (ateKeep && !passesAlphaTest(ctx.test, ca))
                        continue;

                    if constexpr (HasFog)
                    {
                        const uint32_t invFog = 255u - fogVal;
                        cr = static_cast<uint8_t>(((fogVal * cr) >> 8) + ((invFog * fogR) >> 8));
                        cg = static_cast<uint8_t>(((fogVal * cg) >> 8) + ((invFog * fogG) >> 8));
                        cb = static_cast<uint8_t>(((fogVal * cb) >> 8) + ((invFog * fogB) >> 8));
                    }

                    u32 pixel;
                    if (abe || fbmsk != 0u)
                    {
                        const u32 dst = readCt32Fast(m_vram, fbp, fbw, x, y);
                        if (abe)
                        {
                            const int dr = static_cast<int>(dst & 0xFFu);
                            const int dg = static_cast<int>((dst >> 8) & 0xFFu);
                            const int db = static_cast<int>((dst >> 16) & 0xFFu);
                            if (isAlpha44)
                            {
                                const int af = static_cast<int>(ca);
                                cr = clampU8(((static_cast<int>(cr) - dr) * af >> 7) + dr);
                                cg = clampU8(((static_cast<int>(cg) - dg) * af >> 7) + dg);
                                cb = clampU8(((static_cast<int>(cb) - db) * af >> 7) + db);
                            }
                            else if (isAlpha58)
                            {
                                const int da = static_cast<int>((dst >> 24) & 0xFFu);
                                cr = clampU8(((static_cast<int>(cr) * da) >> 7) + dr);
                                cg = clampU8(((static_cast<int>(cg) * da) >> 7) + dg);
                                cb = clampU8(((static_cast<int>(cb) * da) >> 7) + db);
                            }
                            else if (isAlpha42)
                            {
                                const int af = static_cast<int>(ca);
                                cr = clampU8(dr - ((static_cast<int>(cr) * af) >> 7));
                                cg = clampU8(dg - ((static_cast<int>(cg) * af) >> 7));
                                cb = clampU8(db - ((static_cast<int>(cb) * af) >> 7));
                            }
                            else if (isAlpha48)
                            {
                                const int af = static_cast<int>(ca);
                                cr = clampU8(((static_cast<int>(cr) * af) >> 7) + dr);
                                cg = clampU8(((static_cast<int>(cg) * af) >> 7) + dg);
                                cb = clampU8(((static_cast<int>(cb) * af) >> 7) + db);
                            }
                            else
                            {
                                const int da = static_cast<int>((dst >> 24) & 0xFFu);
                                const int cAlpha = (csel == 0u) ? static_cast<int>(ca) : (csel == 1u ? da : static_cast<int>(alphaFix));
                                auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                                cr = clampU8(((pick(asel, cr, dr) - pick(bsel, cr, dr)) * cAlpha >> 7) + pick(dsel, cr, dr));
                                cg = clampU8(((pick(asel, cg, dg) - pick(bsel, cg, dg)) * cAlpha >> 7) + pick(dsel, cg, dg));
                                cb = clampU8(((pick(asel, cb, db) - pick(bsel, cb, db)) * cAlpha >> 7) + pick(dsel, cb, db));
                            }
                        }
                        pixel = (static_cast<u32>(cr) | (static_cast<u32>(cg) << 8) | (static_cast<u32>(cb) << 16) | (static_cast<u32>(ca) << 24)) | fbaOr;
                        if (fbmsk != 0u)
                            pixel = (pixel & ~fbmsk) | (dst & fbmsk);
                    }
                    else
                    {
                        pixel = (static_cast<u32>(cr) | (static_cast<u32>(cg) << 8) | (static_cast<u32>(cb) << 16) | (static_cast<u32>(ca) << 24)) | fbaOr;
                    }
                    writeCt32Fast(m_vram, fbp, fbw, x, y, pixel);
                    if constexpr (FastZ16)
                    {
                        GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y, static_cast<u16>(curZ));
                    }
                    else if (zWriteEnabled && (!ateFbOnly || passesAlphaTest(ctx.test, ca)))
                    {
                        if (isZ16S)
                            GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y, static_cast<u16>(curZ));
                        else
                            writeZFast(m_vram, zpsm, zbp, fbw, x, y, curZ);
                    }
                }
            }
        };

        auto dispatchFastTexTri = [&]<int TexFmt, bool UseLinear, bool HasFog, bool FastZ16>()
        {
            if (canParallel)
                GsRowThreadPool::instance().parallelForRows(minY, maxY + 1, [&](int ys, int ye) { runFastTexTriRows.template operator()<TexFmt, UseLinear, HasFog, FastZ16>(ys, ye); });
            else
                runFastTexTriRows.template operator()<TexFmt, UseLinear, HasFog, FastZ16>(minY, maxY + 1);
        };

        const int texFmtIdx = isTexT8 ? 1 : (isTexT4 ? 2 : (isTexCt16S ? 3 : 0));
        if (fastZ16SGe)
        {
            if (texFmtIdx == 1)
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<1, true, true, true>(); else dispatchFastTexTri.template operator()<1, true, false, true>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<1, false, true, true>(); else dispatchFastTexTri.template operator()<1, false, false, true>(); }
            }
            else if (texFmtIdx == 0)
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<0, true, true, true>(); else dispatchFastTexTri.template operator()<0, true, false, true>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<0, false, true, true>(); else dispatchFastTexTri.template operator()<0, false, false, true>(); }
            }
            else if (texFmtIdx == 3)
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<3, true, true, true>(); else dispatchFastTexTri.template operator()<3, true, false, true>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<3, false, true, true>(); else dispatchFastTexTri.template operator()<3, false, false, true>(); }
            }
            else
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<2, true, true, true>(); else dispatchFastTexTri.template operator()<2, true, false, true>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<2, false, true, true>(); else dispatchFastTexTri.template operator()<2, false, false, true>(); }
            }
        }
        else
        {
            if (texFmtIdx == 1)
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<1, true, true, false>(); else dispatchFastTexTri.template operator()<1, true, false, false>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<1, false, true, false>(); else dispatchFastTexTri.template operator()<1, false, false, false>(); }
            }
            else if (texFmtIdx == 0)
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<0, true, true, false>(); else dispatchFastTexTri.template operator()<0, true, false, false>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<0, false, true, false>(); else dispatchFastTexTri.template operator()<0, false, false, false>(); }
            }
            else if (texFmtIdx == 3)
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<3, true, true, false>(); else dispatchFastTexTri.template operator()<3, true, false, false>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<3, false, true, false>(); else dispatchFastTexTri.template operator()<3, false, false, false>(); }
            }
            else
            {
                if (useLinear) { if (fge) dispatchFastTexTri.template operator()<2, true, true, false>(); else dispatchFastTexTri.template operator()<2, true, false, false>(); }
                else           { if (fge) dispatchFastTexTri.template operator()<2, false, true, false>(); else dispatchFastTexTri.template operator()<2, false, false, false>(); }
            }
        }
        return;
    }

    if (fastCt32UntexTri)
    {
        const bool flatColor = !state.prim.iip;
        const bool abe = state.prim.abe;
        const bool fge = state.prim.fge;
        const bool dateEnabled = ((ctx.test >> 14) & 0x1u) != 0u;
        const bool datm = ((ctx.test >> 15) & 0x1u) != 0u;
        const uint32_t fogR = state.fogR;
        const uint32_t fogG = state.fogG;
        const uint32_t fogB = state.fogB;
        const bool isAlpha44 = abe && (alphaMode == 0x44u);
        const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
        const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
        const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
        const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
        const u32 fbmsk = ctx.frame.fbmsk;
        const bool needsDstRead = dateEnabled || abe || (fbmsk != 0u);
        const bool isZ16S = (zpsm == GS_PSM_Z16S);
        const bool alphaOnlyWrite = (fbmsk == 0x00FFFFFFu);
        const float dw2dx = -(dw0dx + dw1dx);
        const float dzDx = static_cast<float>((v0.z - v2.z) * dw0dx + (v1.z - v2.z) * dw1dx);
        const float drDx = (static_cast<float>(v0.r) - static_cast<float>(v2.r)) * dw0dx + (static_cast<float>(v1.r) - static_cast<float>(v2.r)) * dw1dx;
        const float dgDx = (static_cast<float>(v0.g) - static_cast<float>(v2.g)) * dw0dx + (static_cast<float>(v1.g) - static_cast<float>(v2.g)) * dw1dx;
        const float dbDx = (static_cast<float>(v0.b) - static_cast<float>(v2.b)) * dw0dx + (static_cast<float>(v1.b) - static_cast<float>(v2.b)) * dw1dx;
        const float daDx = (static_cast<float>(v0.a) - static_cast<float>(v2.a)) * dw0dx + (static_cast<float>(v1.a) - static_cast<float>(v2.a)) * dw1dx;
        const float dfogDx = (static_cast<float>(v0.fog) - static_cast<float>(v2.fog)) * dw0dx + (static_cast<float>(v1.fog) - static_cast<float>(v2.fog)) * dw1dx;

        auto fastUntexTriRows = [&](int yStart, int yEnd)
        {
            const float pxStart = static_cast<float>(minX) + 0.5f;
            const float pyStart = static_cast<float>(yStart) + 0.5f;
            float w0Row = ((fy1 - fy2) * (pxStart - fx2) + (fx2 - fx1) * (pyStart - fy2)) * winding * invAbsDenom;
            float w1Row = ((fy2 - fy0) * (pxStart - fx2) + (fx0 - fx2) * (pyStart - fy2)) * winding * invAbsDenom;

            for (int y = yStart; y < yEnd; ++y)
            {
                const float w0Start = w0Row;
                const float w1Start = w1Row;
                w0Row += dw0dy;
                w1Row += dw1dy;

                float tMin = 0.0f;
                float tMax = static_cast<float>(maxX - minX);
                auto clipEdge = [&](float wAt0, float dw) -> bool
                {
                    if (dw > 1e-8f)
                    {
                        const float t = (-kEdgeEpsilon - wAt0) / dw;
                        if (t > tMin) tMin = t;
                    }
                    else if (dw < -1e-8f)
                    {
                        const float t = (-kEdgeEpsilon - wAt0) / dw;
                        if (t < tMax) tMax = t;
                    }
                    else if (wAt0 < -kEdgeEpsilon)
                    {
                        return false;
                    }
                    return tMin <= tMax;
                };
                if (!clipEdge(w0Start, dw0dx) || !clipEdge(w1Start, dw1dx) || !clipEdge(1.0f - w0Start - w1Start, dw2dx))
                    continue;
                const int spanStart = minX + std::max(0, static_cast<int>(std::ceil(tMin)));
                const int spanEnd = minX + std::min(maxX - minX, static_cast<int>(std::floor(tMax)));
                if (spanStart > spanEnd)
                    continue;

                const float dx0 = static_cast<float>(spanStart - minX);
                const float w0 = w0Start + dw0dx * dx0;
                const float w1 = w1Start + dw1dx * dx0;

                float curZf = (ztestMethod > 1u || zWriteEnabled)
                                  ? static_cast<float>(v2.z + (v0.z - v2.z) * w0 + (v1.z - v2.z) * w1 + 0.5)
                                  : 0.0f;
                float curR = (!flatColor && !alphaOnlyWrite) ? (static_cast<float>(v2.r) + (static_cast<float>(v0.r) - static_cast<float>(v2.r)) * w0 + (static_cast<float>(v1.r) - static_cast<float>(v2.r)) * w1) : 0.0f;
                float curG = (!flatColor && !alphaOnlyWrite) ? (static_cast<float>(v2.g) + (static_cast<float>(v0.g) - static_cast<float>(v2.g)) * w0 + (static_cast<float>(v1.g) - static_cast<float>(v2.g)) * w1) : 0.0f;
                float curB = (!flatColor && !alphaOnlyWrite) ? (static_cast<float>(v2.b) + (static_cast<float>(v0.b) - static_cast<float>(v2.b)) * w0 + (static_cast<float>(v1.b) - static_cast<float>(v2.b)) * w1) : 0.0f;
                float curA = !flatColor ? (static_cast<float>(v2.a) + (static_cast<float>(v0.a) - static_cast<float>(v2.a)) * w0 + (static_cast<float>(v1.a) - static_cast<float>(v2.a)) * w1) : 0.0f;
                float curFog = (fge && !alphaOnlyWrite) ? (static_cast<float>(v2.fog) + (static_cast<float>(v0.fog) - static_cast<float>(v2.fog)) * w0 + (static_cast<float>(v1.fog) - static_cast<float>(v2.fog)) * w1) : 0.0f;

                for (int x = spanStart; x <= spanEnd; ++x)
                {
                    u32 curZ = 0u;
                    if (ztestMethod > 1u || zWriteEnabled)
                    {
                        curZ = static_cast<u32>(curZf) & zMaskBits;
                        curZf += dzDx;
                        if (ztestMethod > 1u)
                        {
                            const u32 storedZ = isZ16S
                                                    ? GSMem::PixelStorageTraits<GSMem::Z16S>::Read(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y)
                                                    : readZFast(m_vram, zpsm, zbp, fbw, x, y);
                            if (ztestMethod == 2u ? (curZ < storedZ) : (curZ <= storedZ))
                            {
                                if (!flatColor)
                                {
                                    if (!alphaOnlyWrite) { curR += drDx; curG += dgDx; curB += dbDx; }
                                    curA += daDx;
                                }
                                if (fge && !alphaOnlyWrite) curFog += dfogDx;
                                continue;
                            }
                        }
                    }

                    if (alphaOnlyWrite)
                    {
                        const uint8_t ca = flatColor ? v2.a : clampU8(static_cast<int>(curA));
                        if (!flatColor) curA += daDx;
                        if (ateKeep && !passesAlphaTest(ctx.test, ca))
                            continue;
                        const u32 dst = readCt32Fast(m_vram, fbp, fbw, x, y);
                        if (dateEnabled && ((((dst >> 31) & 1u) != 0u) != datm))
                            continue;
                        const u32 pixel = (dst & 0x00FFFFFFu) | ((static_cast<u32>(ca) << 24) | fbaOr);
                        writeCt32Fast(m_vram, fbp, fbw, x, y, pixel);
                        if (zWriteEnabled && (!ateFbOnly || passesAlphaTest(ctx.test, ca)))
                        {
                            if (isZ16S)
                                GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y, static_cast<u16>(curZ));
                            else
                                writeZFast(m_vram, zpsm, zbp, fbw, x, y, curZ);
                        }
                        continue;
                    }

                    uint8_t cr, cg, cb, ca;
                    if (flatColor)
                    {
                        cr = v2.r;
                        cg = v2.g;
                        cb = v2.b;
                        ca = v2.a;
                    }
                    else
                    {
                        cr = clampU8(static_cast<int>(curR)); curR += drDx;
                        cg = clampU8(static_cast<int>(curG)); curG += dgDx;
                        cb = clampU8(static_cast<int>(curB)); curB += dbDx;
                        ca = clampU8(static_cast<int>(curA)); curA += daDx;
                    }
                    const uint32_t fog = fge ? static_cast<uint32_t>(clampU8(static_cast<int>(curFog))) : 0u;
                    if (fge) curFog += dfogDx;

                    if (ateKeep && !passesAlphaTest(ctx.test, ca))
                        continue;

                    u32 dst = 0u;
                    if (needsDstRead)
                    {
                        dst = readCt32Fast(m_vram, fbp, fbw, x, y);
                        if (dateEnabled && ((((dst >> 31) & 1u) != 0u) != datm))
                            continue;
                    }

                    if (fge)
                    {
                        const uint32_t invFog = 255u - fog;
                        cr = static_cast<uint8_t>(((fog * cr) >> 8) + ((invFog * fogR) >> 8));
                        cg = static_cast<uint8_t>(((fog * cg) >> 8) + ((invFog * fogG) >> 8));
                        cb = static_cast<uint8_t>(((fog * cb) >> 8) + ((invFog * fogB) >> 8));
                    }

                    if (abe)
                    {
                        const int dr = static_cast<int>(dst & 0xFFu);
                        const int dg = static_cast<int>((dst >> 8) & 0xFFu);
                        const int db = static_cast<int>((dst >> 16) & 0xFFu);
                        if (isAlpha44)
                        {
                            const int af = static_cast<int>(ca);
                            cr = clampU8(((static_cast<int>(cr) - dr) * af >> 7) + dr);
                            cg = clampU8(((static_cast<int>(cg) - dg) * af >> 7) + dg);
                            cb = clampU8(((static_cast<int>(cb) - db) * af >> 7) + db);
                        }
                        else
                        {
                            const int da = static_cast<int>((dst >> 24) & 0xFFu);
                            const int cAlpha = (csel == 0u) ? static_cast<int>(ca) : (csel == 1u ? da : static_cast<int>(alphaFix));
                            auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                            cr = clampU8(((pick(asel, cr, dr) - pick(bsel, cr, dr)) * cAlpha >> 7) + pick(dsel, cr, dr));
                            cg = clampU8(((pick(asel, cg, dg) - pick(bsel, cg, dg)) * cAlpha >> 7) + pick(dsel, cg, dg));
                            cb = clampU8(((pick(asel, cb, db) - pick(bsel, cb, db)) * cAlpha >> 7) + pick(dsel, cb, db));
                        }
                    }
                    u32 pixel = (static_cast<u32>(cr) | (static_cast<u32>(cg) << 8) | (static_cast<u32>(cb) << 16) | (static_cast<u32>(ca) << 24)) | fbaOr;
                    if (fbmsk != 0u)
                        pixel = (pixel & ~fbmsk) | (dst & fbmsk);
                    writeCt32Fast(m_vram, fbp, fbw, x, y, pixel);
                    if (zWriteEnabled && (!ateFbOnly || passesAlphaTest(ctx.test, ca)))
                    {
                        if (isZ16S)
                            GSMem::PixelStorageTraits<GSMem::Z16S>::Write(s_fastPageTableZ16S, m_vram, zbp, fbw, x, y, static_cast<u16>(curZ));
                        else
                            writeZFast(m_vram, zpsm, zbp, fbw, x, y, curZ);
                    }
                }
            }
        };
        if (canParallel)
            GsRowThreadPool::instance().parallelForRows(minY, maxY + 1, fastUntexTriRows);
        else
            fastUntexTriRows(minY, maxY + 1);
        return;
    }

    const bool fastCt16sTri =
        (m_vram != nullptr) &&
        (ctx.frame.psm == GS_PSM_CT16S) &&
        !state.prim.fge &&
        !state.pabe &&
        (((ctx.test >> 14) & 0x1u) == 0u) && // DATE == 0
        (ztestMethod == 1u) &&               // ZTST == ALWAYS
        !zWriteEnabled &&
        (!ateEnabled || afail == 0u || afail == 1u) &&
        (!state.prim.tme || (fastTexPsm && simpleWrap && (tex.tfx == 0u || tex.tfx == 1u) && texW > 0 && texH > 0));

    if (fastCt16sTri)
    {
        const u32 tbp0 = tex.tbp0;
        const u32 tbw = std::max<u32>(tex.tbw, 1u);
        const int texWMask = texW - 1;
        const int texHMask = texH - 1;
        const bool texWIsPow2 = (texW & texWMask) == 0;
        const bool texHIsPow2 = (texH & texHMask) == 0;
        const bool useLinear = state.linearFilter;
        const bool texHasAlpha = (tex.tcc != 0u);
        const bool isModulate = (tex.tfx == 0u);
        const bool abe = state.prim.abe;
        const bool isAlpha44 = abe && (alphaMode == 0x44u);
        const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
        const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
        const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
        const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
        const u16 fbmsk16 = static_cast<u16>(ctx.frame.fbmsk & 0xFFFFu);
        const bool fbaSet = (ctx.fba & 0x1ull) != 0ull;
        const bool flatColor = !state.prim.iip;
        const float fTexW = static_cast<float>(texW);
        const float fTexH = static_cast<float>(texH);
        const float dw2dx = -(dw0dx + dw1dx);

        thread_local std::array<u32, 256> s_ct16Pal{};
        const u32 *palette = t_bandPalette;
        if (!palette && state.prim.tme && (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4))
        {
            const int count = (tex.psm == GS_PSM_T8) ? 256 : 16;
            for (int pi = 0; pi < count; ++pi)
                s_ct16Pal[pi] = LookupCLUT(state, static_cast<uint8_t>(pi), tex.cpsm, tex.csm, tex.csa, tex.psm);
            palette = s_ct16Pal.data();
        }

        auto wrapCoordFast16 = [](int c, int size, int mask, bool isPow2, uint8_t mode, int rMin, int rMax) -> int
        {
            if (mode == 1u) return c < 0 ? 0 : (c >= size ? size - 1 : c);
            if (mode == 2u) return c < rMin ? rMin : (c > rMax ? rMax : c);
            if (isPow2) return c & mask;
            int m = c % size;
            return m < 0 ? m + size : m;
        };
        auto fastFloor16 = [](float x) -> int
        {
            const int i = static_cast<int>(x);
            return (x < static_cast<float>(i)) ? (i - 1) : i;
        };

        const float dsDx = (v0.s - v2.s) * dw0dx + (v1.s - v2.s) * dw1dx;
        const float dtDx = (v0.t - v2.t) * dw0dx + (v1.t - v2.t) * dw1dx;
        const float dqDx = (v0.q - v2.q) * dw0dx + (v1.q - v2.q) * dw1dx;
        const float drDx = (static_cast<float>(v0.r) - static_cast<float>(v2.r)) * dw0dx + (static_cast<float>(v1.r) - static_cast<float>(v2.r)) * dw1dx;
        const float dgDx = (static_cast<float>(v0.g) - static_cast<float>(v2.g)) * dw0dx + (static_cast<float>(v1.g) - static_cast<float>(v2.g)) * dw1dx;
        const float dbDx = (static_cast<float>(v0.b) - static_cast<float>(v2.b)) * dw0dx + (static_cast<float>(v1.b) - static_cast<float>(v2.b)) * dw1dx;
        const float daDx = (static_cast<float>(v0.a) - static_cast<float>(v2.a)) * dw0dx + (static_cast<float>(v1.a) - static_cast<float>(v2.a)) * dw1dx;
        const bool isTexT8 = (tex.psm == GS_PSM_T8);
        const bool isTexT4 = (tex.psm == GS_PSM_T4);

        auto fastCt16sRows = [&](int yStart, int yEnd)
        {
            const float pxStart = static_cast<float>(minX) + 0.5f;
            const float pyStart = static_cast<float>(yStart) + 0.5f;
            float w0Row = ((fy1 - fy2) * (pxStart - fx2) + (fx2 - fx1) * (pyStart - fy2)) * winding * invAbsDenom;
            float w1Row = ((fy2 - fy0) * (pxStart - fx2) + (fx0 - fx2) * (pyStart - fy2)) * winding * invAbsDenom;
            for (int y = yStart; y < yEnd; ++y)
            {
                const float w0Start = w0Row;
                const float w1Start = w1Row;
                w0Row += dw0dy;
                w1Row += dw1dy;
                float tMin = 0.0f;
                float tMax = static_cast<float>(maxX - minX);
                auto clipEdge = [&](float wAt0, float dw) -> bool
                {
                    if (dw > 1e-8f) { const float t = (-kEdgeEpsilon - wAt0) / dw; if (t > tMin) tMin = t; }
                    else if (dw < -1e-8f) { const float t = (-kEdgeEpsilon - wAt0) / dw; if (t < tMax) tMax = t; }
                    else if (wAt0 < -kEdgeEpsilon) return false;
                    return tMin <= tMax;
                };
                if (!clipEdge(w0Start, dw0dx) || !clipEdge(w1Start, dw1dx) || !clipEdge(1.0f - w0Start - w1Start, dw2dx))
                    continue;
                const int spanStart = minX + std::max(0, static_cast<int>(std::ceil(tMin)));
                const int spanEnd = minX + std::min(maxX - minX, static_cast<int>(std::floor(tMax)));
                if (spanStart > spanEnd) continue;

                const float dx0 = static_cast<float>(spanStart - minX);
                const float w0 = w0Start + dw0dx * dx0;
                const float w1 = w1Start + dw1dx * dx0;

                float curS = state.prim.tme ? (v2.s + (v0.s - v2.s) * w0 + (v1.s - v2.s) * w1) : 0.0f;
                float curT = state.prim.tme ? (v2.t + (v0.t - v2.t) * w0 + (v1.t - v2.t) * w1) : 0.0f;
                float curQ = state.prim.tme ? (v2.q + (v0.q - v2.q) * w0 + (v1.q - v2.q) * w1) : 1.0f;
                float curR = !flatColor ? (static_cast<float>(v2.r) + (static_cast<float>(v0.r) - static_cast<float>(v2.r)) * w0 + (static_cast<float>(v1.r) - static_cast<float>(v2.r)) * w1) : 0.0f;
                float curG = !flatColor ? (static_cast<float>(v2.g) + (static_cast<float>(v0.g) - static_cast<float>(v2.g)) * w0 + (static_cast<float>(v1.g) - static_cast<float>(v2.g)) * w1) : 0.0f;
                float curB = !flatColor ? (static_cast<float>(v2.b) + (static_cast<float>(v0.b) - static_cast<float>(v2.b)) * w0 + (static_cast<float>(v1.b) - static_cast<float>(v2.b)) * w1) : 0.0f;
                float curA = !flatColor ? (static_cast<float>(v2.a) + (static_cast<float>(v0.a) - static_cast<float>(v2.a)) * w0 + (static_cast<float>(v1.a) - static_cast<float>(v2.a)) * w1) : 0.0f;

                for (int x = spanStart; x <= spanEnd; ++x)
                {
                    uint8_t vr, vg, vb, va;
                    if (flatColor) { vr = v2.r; vg = v2.g; vb = v2.b; va = v2.a; }
                    else
                    {
                        vr = clampU8(static_cast<int>(curR)); curR += drDx;
                        vg = clampU8(static_cast<int>(curG)); curG += dgDx;
                        vb = clampU8(static_cast<int>(curB)); curB += dbDx;
                        va = clampU8(static_cast<int>(curA)); curA += daDx;
                    }

                    uint8_t cr = vr, cg = vg, cb = vb, ca = va;
                    if (state.prim.tme)
                    {
                        float texUf, texVf;
                        if (state.prim.fst)
                        {
                            const float wx0 = w0Start + dw0dx * static_cast<float>(x - minX);
                            const float wx1 = w1Start + dw1dx * static_cast<float>(x - minX);
                            texUf = (static_cast<float>(v2.u) + (static_cast<float>(v0.u) - static_cast<float>(v2.u)) * wx0 + (static_cast<float>(v1.u) - static_cast<float>(v2.u)) * wx1) * (1.0f / 16.0f);
                            texVf = (static_cast<float>(v2.v) + (static_cast<float>(v0.v) - static_cast<float>(v2.v)) * wx0 + (static_cast<float>(v1.v) - static_cast<float>(v2.v)) * wx1) * (1.0f / 16.0f);
                        }
                        else
                        {
                            const float invQ = 1.0f / fabsQ(curQ);
                            texUf = curS * invQ * fTexW;
                            texVf = curT * invQ * fTexH;
                            curS += dsDx; curT += dtDx; curQ += dqDx;
                        }
                        auto fetch16 = [&](int su, int sv) -> u32
                        {
                            if (isTexT4) return palette[readP4Fast(m_vram, tbp0, tbw, su, sv) & 0x0Fu];
                            if (isTexT8) return palette[readP8Fast(m_vram, tbp0, tbw, su, sv) & 0xFFu];
                            return readCt32Fast(m_vram, tbp0, tbw, su, sv);
                        };
                        u32 texel;
                        if (!useLinear)
                        {
                            const int su = wrapCoordFast16(fastFloor16(texUf), texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                            const int sv = wrapCoordFast16(fastFloor16(texVf), texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            texel = fetch16(su, sv);
                        }
                        else
                        {
                            const float suf = texUf - 0.5f, svf = texVf - 0.5f;
                            const int u0i = fastFloor16(suf), v0i = fastFloor16(svf);
                            const int wx = static_cast<int>((suf - static_cast<float>(u0i)) * 256.0f + 0.5f);
                            const int wy = static_cast<int>((svf - static_cast<float>(v0i)) * 256.0f + 0.5f);
                            const int su0 = wrapCoordFast16(u0i, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                            const int su1 = wrapCoordFast16(u0i + 1, texW, texWMask, texWIsPow2, wrapU, minU, maxU);
                            const int sv0 = wrapCoordFast16(v0i, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            const int sv1 = wrapCoordFast16(v0i + 1, texH, texHMask, texHIsPow2, wrapV, minV, maxV);
                            texel = bilinearBlendSwar(fetch16(su0, sv0), fetch16(su1, sv0), fetch16(su0, sv1), fetch16(su1, sv1), wx, wy);
                        }
                        cr = static_cast<uint8_t>(texel & 0xFFu);
                        cg = static_cast<uint8_t>((texel >> 8) & 0xFFu);
                        cb = static_cast<uint8_t>((texel >> 16) & 0xFFu);
                        ca = texHasAlpha ? static_cast<uint8_t>((texel >> 24) & 0xFFu) : va;
                        if (isModulate)
                        {
                            cr = clampU8((cr * vr) >> 7);
                            cg = clampU8((cg * vg) >> 7);
                            cb = clampU8((cb * vb) >> 7);
                            if (texHasAlpha) ca = clampU8((ca * va) >> 7);
                        }
                    }

                    if (ateKeep && !passesAlphaTest(ctx.test, ca))
                        continue;

                    u16 old16 = 0u;
                    if (abe || fbmsk16 != 0u)
                    {
                        old16 = readCt16sFast(m_vram, fbp, fbw, x, y);
                        if (abe)
                        {
                            const int dr = static_cast<int>((old16 & 0x1Fu) << 3);
                            const int dg = static_cast<int>(((old16 >> 5) & 0x1Fu) << 3);
                            const int db = static_cast<int>(((old16 >> 10) & 0x1Fu) << 3);
                            if (isAlpha44)
                            {
                                const int af = static_cast<int>(ca);
                                cr = clampU8((((static_cast<int>(cr) - dr) * af) >> 7) + dr);
                                cg = clampU8((((static_cast<int>(cg) - dg) * af) >> 7) + dg);
                                cb = clampU8((((static_cast<int>(cb) - db) * af) >> 7) + db);
                            }
                            else
                            {
                                const int da = (old16 & 0x8000u) ? 0x80 : 0;
                                const int cAlpha = (csel == 0u) ? static_cast<int>(ca) : (csel == 1u ? da : static_cast<int>(alphaFix));
                                auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                                cr = clampU8(((pick(asel, cr, dr) - pick(bsel, cr, dr)) * cAlpha >> 7) + pick(dsel, cr, dr));
                                cg = clampU8(((pick(asel, cg, dg) - pick(bsel, cg, dg)) * cAlpha >> 7) + pick(dsel, cg, dg));
                                cb = clampU8(((pick(asel, cb, db) - pick(bsel, cb, db)) * cAlpha >> 7) + pick(dsel, cb, db));
                            }
                        }
                    }
                    const u16 aBit = (fbaSet || (ca >= 0x80u)) ? 0x8000u : 0u;
                    u16 px16 = static_cast<u16>(((cr >> 3) & 0x1Fu) | (((cg >> 3) & 0x1Fu) << 5) | (((cb >> 3) & 0x1Fu) << 10) | aBit);
                    if (fbmsk16 != 0u)
                        px16 = static_cast<u16>((px16 & ~fbmsk16) | (old16 & fbmsk16));
                    writeCt16sFast(m_vram, fbp, fbw, x, y, px16);
                }
            }
        };
        if (canParallel)
            GsRowThreadPool::instance().parallelForRows(minY, maxY + 1, fastCt16sRows);
        else
            fastCt16sRows(minY, maxY + 1);
        return;
    }

    auto rasterTriRows = [&](int yStart, int yEnd)
    {
        const float pxStart = static_cast<float>(minX) + 0.5f;
        const float pyStart = static_cast<float>(yStart) + 0.5f;
        float w0Row = ((fy1 - fy2) * (pxStart - fx2) + (fx2 - fx1) * (pyStart - fy2)) * winding * invAbsDenom;
        float w1Row = ((fy2 - fy0) * (pxStart - fx2) + (fx0 - fx2) * (pyStart - fy2)) * winding * invAbsDenom;

        for (int y = yStart; y < yEnd; ++y)
        {
            float w0 = w0Row;
            float w1 = w1Row;
            w0Row += dw0dy;
            w1Row += dw1dy;
            bool entered = false;

            for (int x = minX; x <= maxX; ++x, w0 += dw0dx, w1 += dw1dx)
            {
                const float w2 = 1.0f - w0 - w1;

                if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                {
                    if (entered)
                        break;
                    continue;
                }
                entered = true;

                uint8_t r, g, b, a;
                if (state.prim.iip)
                {
                    r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                    g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                    b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                    a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
                }
                else
                {
                    r = v2.r;
                    g = v2.g;
                    b = v2.b;
                    a = v2.a;
                }

                if (simpleCt32Opaque)
                {
                    const u32 packed = (static_cast<u32>(r) | (static_cast<u32>(g) << 8) |
                                        (static_cast<u32>(b) << 16) | (static_cast<u32>(a) << 24)) | fbaOr;
                    writeCt32Fast(m_vram, fbp, fbw, x, y, packed);
                    continue;
                }
                if (simpleCt32Alpha44)
                {
                    const u32 dst = readCt32Fast(m_vram, fbp, fbw, x, y);
                    const int dr = static_cast<int>(dst & 0xFFu);
                    const int dg = static_cast<int>((dst >> 8) & 0xFFu);
                    const int db = static_cast<int>((dst >> 16) & 0xFFu);
                    const int af = static_cast<int>(a);
                    const u32 orR = static_cast<u32>(clampU8(((static_cast<int>(r) - dr) * af >> 7) + dr));
                    const u32 orG = static_cast<u32>(clampU8(((static_cast<int>(g) - dg) * af >> 7) + dg));
                    const u32 orB = static_cast<u32>(clampU8(((static_cast<int>(b) - db) * af >> 7) + db));
                    const u32 packed = (orR | (orG << 8) | (orB << 16) | (static_cast<u32>(a) << 24)) | fbaOr;
                    writeCt32Fast(m_vram, fbp, fbw, x, y, packed);
                    continue;
                }

                double z = v0.z * w0 + v1.z * w1 + v2.z * w2;

                if (state.prim.tme)
                {
                    float is, it, iq;
                    uint16_t iu, iv;
                    if (state.prim.fst)
                    {
                        iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                        iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                        is = 0.0f;
                        it = 0.0f;
                        iq = 1.0f;
                    }
                    else
                    {
                        is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                        it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                        iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                        iu = 0;
                        iv = 0;
                    }

                    uint32_t texel = SampleTexture(state, is, it, iq, iu, iv);

                    uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                    uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                    uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                    uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                    const auto &tex = ctx.tex0;
                    const uint8_t shadeR = r;
                    const uint8_t shadeG = g;
                    const uint8_t shadeB = b;
                    const uint8_t shadeA = a;
                    const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                    r = color.r;
                    g = color.g;
                    b = color.b;
                    a = color.a;
                }

                const uint8_t fog = clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
                WritePixel(state, x, y, static_cast<u32>(z + 0.5), r, g, b, a, fog);
            }
        }
    };
    if (canParallel)
        GsRowThreadPool::instance().parallelForRows(minY, maxY + 1, rasterTriRows);
    else
        rasterTriRows(minY, maxY + 1);
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    TriBatchQueue &tq = triQueueFor(this);
    if (command.direction == 0u)
    {
        VramPageMask uMask{};
        const uint32_t effDbw = std::max<uint32_t>(std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                                                   (command.trxpos.dsax + command.trxreg.rrw + 63u) / 64u);
        markPageRange(uMask, command.bitbltbuf.dbp, effDbw,
                      command.bitbltbuf.dpsm, command.trxpos.dsay + command.trxreg.rrh);
        tq.lastTransferPages = uMask;
        tq.hasTransferPages = true;
        if (!tq.tris.empty() && (pageMaskOverlaps(uMask, tq.readPages) || pageMaskOverlaps(uMask, tq.writePages)))
            DrawTriangle(kFlushTriSentinel);
        else
            GsAsyncFlusher::instance().waitIfOverlaps(uMask, true);
    }
    else
    {
        tq.hasTransferPages = false;
        if (!tq.tris.empty() || GsAsyncFlusher::instance().isBusy())
            DrawTriangle(kFlushTriSentinel);
    }
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (command.direction == 2u)
    {
        GsAsyncFlusher::instance().waitPresentClearAll();
        PerformLocalToLocalTransfer();
    }
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    TriBatchQueue &tq = triQueueFor(this);
    if (!tq.tris.empty() || GsAsyncFlusher::instance().isBusy())
    {
        if (tq.hasTransferPages)
        {
            if (!tq.tris.empty() && (pageMaskOverlaps(tq.lastTransferPages, tq.readPages) || pageMaskOverlaps(tq.lastTransferPages, tq.writePages)))
                DrawTriangle(kFlushTriSentinel);
            else
                GsAsyncFlusher::instance().waitIfOverlaps(tq.lastTransferPages, true);
        }
        else
        {
            DrawTriangle(kFlushTriSentinel);
        }
    }
    if (tq.hasTransferPages)
        GsAsyncFlusher::instance().waitPresentClear(tq.lastTransferPages);
    else
        GsAsyncFlusher::instance().waitPresentClearAll();
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;

    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        m_transferState.copiedPixels =
            std::min<uint32_t>(totalPixels, m_transferState.copiedPixels + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }

        m_transferState.x = dsax + (m_transferState.copiedPixels % rrw);
        m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
    };

    // Fast bulk loops for CT32 and T8 Host->Local transfers (no per-pixel switch or div/mod)
    if (dpsm == GS_PSM_CT32)
    {
        const uint32_t availPixels = sizeBytes >> 2u;
        const uint32_t remPixels = m_transferState.totalPixels - m_transferState.copiedPixels;
        const uint32_t count = std::min<uint32_t>(availPixels, remPixels);
        if (count > 0u)
        {
            uint32_t x = m_transferState.x;
            uint32_t y = m_transferState.y;
            const uint32_t xEnd = dsax + rrw;
            const uint32_t *src32 = reinterpret_cast<const uint32_t *>(data);
            for (uint32_t i = 0u; i < count; ++i)
            {
                writeCt32Fast(m_vram, dbp, dbw, x, y, src32[i]);
                if (++x == xEnd)
                {
                    x = dsax;
                    ++y;
                }
            }
            m_transferState.copiedPixels += count;
            if (m_transferState.copiedPixels >= m_transferState.totalPixels)
            {
                m_transferState.direction = 3u;
                m_transferState.totalPixels = 0u;
            }
            else
            {
                m_transferState.x = x;
                m_transferState.y = y;
            }
        }
        return;
    }
    if (dpsm == GS_PSM_T8)
    {
        const uint32_t remPixels = m_transferState.totalPixels - m_transferState.copiedPixels;
        const uint32_t count = std::min<uint32_t>(sizeBytes, remPixels);
        if (count > 0u)
        {
            uint32_t x = m_transferState.x;
            uint32_t y = m_transferState.y;
            const uint32_t xEnd = dsax + rrw;
            for (uint32_t i = 0u; i < count; ++i)
            {
                writeP8Fast(m_vram, dbp, dbw, x, y, data[i]);
                if (++x == xEnd)
                {
                    x = dsax;
                    ++y;
                }
            }
            m_transferState.copiedPixels += count;
            if (m_transferState.copiedPixels >= m_transferState.totalPixels)
            {
                m_transferState.direction = 3u;
                m_transferState.totalPixels = 0u;
            }
            else
            {
                m_transferState.x = x;
                m_transferState.y = y;
            }
        }
        return;
    }
    if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S)
    {
        const uint32_t availPixels = sizeBytes >> 1u;
        const uint32_t remPixels = m_transferState.totalPixels - m_transferState.copiedPixels;
        const uint32_t count = std::min<uint32_t>(availPixels, remPixels);
        if (count > 0u)
        {
            uint32_t x = m_transferState.x;
            uint32_t y = m_transferState.y;
            const uint32_t xEnd = dsax + rrw;
            const uint16_t *src16 = reinterpret_cast<const uint16_t *>(data);
            if (dpsm == GS_PSM_CT16S)
            {
                for (uint32_t i = 0u; i < count; ++i)
                {
                    writeCt16sFast(m_vram, dbp, dbw, x, y, src16[i]);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
            }
            else
            {
                for (uint32_t i = 0u; i < count; ++i)
                {
                    writeCt16Fast(m_vram, dbp, dbw, x, y, src16[i]);
                    if (++x == xEnd) { x = dsax; ++y; }
                }
            }
            m_transferState.copiedPixels += count;
            if (m_transferState.copiedPixels >= m_transferState.totalPixels)
            {
                m_transferState.direction = 3u;
                m_transferState.totalPixels = 0u;
            }
            else
            {
                m_transferState.x = x;
                m_transferState.y = y;
            }
        }
        return;
    }

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 4u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            if (sizeBytes - offset < 3u)
                return;
            const uint32_t value = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 3u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            uint16_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 2u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, data[offset++]);
            advancePixel(1u);
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw,
                              dsax + (firstPixel % rrw),
                              m_transfer.trxpos.dsay + (firstPixel / rrw),
                              packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const uint32_t secondPixel = firstPixel + 1u;
                WriteVramUnlocked(dpsm, dbp, dbw,
                                  dsax + (secondPixel % rrw),
                                  m_transfer.trxpos.dsay + (secondPixel / rrw),
                                  (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!triQueueFor(this).tris.empty() || GsAsyncFlusher::instance().isBusy())
        DrawTriangle(kFlushTriSentinel);
    GsAsyncFlusher::instance().waitPresentClearAll();
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    if (frame.psm != GS_PSM_CT32 && frame.psm != GS_PSM_CT24 &&
        frame.psm != GS_PSM_CT16 && frame.psm != GS_PSM_CT16S)
    {
        outPixels.clear();
        return false;
    }

    std::atomic<bool> outOfBounds{false};
    auto copyRows = [&](int yStart, int yEnd)
    {
        for (int yi = yStart; yi < yEnd; ++yi)
        {
            const uint32_t y = static_cast<uint32_t>(yi);
            uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    const uint32_t sx = sourceOriginX + x;
                    uint32_t color = 0u;
                    if (useLocalMemoryLayout)
                    {
                        color = (frame.psm == GS_PSM_CT32)
                                    ? readCt32Fast(m_vram, basePtr, fbw, sx, sy)
                                    : (readCt32Fast(m_vram, basePtr, fbw, sx, sy) & 0x00FFFFFFu);
                    }
                    else
                    {
                        const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                        const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                        if (offset + pixelBytes > m_vramSize)
                        {
                            outOfBounds.store(true, std::memory_order_relaxed);
                            return;
                        }
                        color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                                (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                        if (pixelBytes == 4u)
                            color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                    }
                    dst[x * 4u] = static_cast<uint8_t>(color);
                    dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                    dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                    dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
                }
            }
            else
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    const uint32_t sx = sourceOriginX + x;
                    uint16_t color = 0u;
                    if (useLocalMemoryLayout)
                        color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                    else
                    {
                        const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                        if (offset + 2u > m_vramSize)
                        {
                            outOfBounds.store(true, std::memory_order_relaxed);
                            return;
                        }
                        std::memcpy(&color, m_vram + offset, sizeof(color));
                    }
                    const uint32_t r = color & 31u;
                    const uint32_t g = (color >> 5u) & 31u;
                    const uint32_t b = (color >> 10u) & 31u;
                    dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                    dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                    dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                    dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
                }
            }
        }
    };
    // Run directly on the calling (display) thread so Present never contends with
    // GsRowThreadPool::m_dispatchMutex while GsAsyncFlusher is rasterizing bands.
    copyRows(0, static_cast<int>(height));
    return !outOfBounds.load(std::memory_order_relaxed);
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    if (!m_vram || m_vramSize == 0u)
        return {};

    // Compute only the VRAM pages actually read by the displayed framebuffer(s).
    // When double-buffered (displaying fbp=0 while rendering fbp=112), Present
    // needs ZERO wait on GsAsyncFlusher and ZERO 4 MB VRAM memcpy under m_mutex!
    VramPageMask dispMask{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    if (pmode.enableCrt1)
    {
        const GSFrameReg df1 = decodeDisplayFrame(request.dispfb1);
        uint32_t w1 = 0u, h1 = 0u;
        decodeDisplaySize(request.display1, w1, h1);
        if (hasDisplaySetup(request.display1, df1))
            markPageRange(dispMask, GSInternal::framePageBaseToBlock(df1.fbp), std::max<uint32_t>(df1.fbw, 1u), df1.psm, std::max<uint32_t>(h1, 1u));
    }
    if (pmode.enableCrt2)
    {
        const GSFrameReg df2 = decodeDisplayFrame(request.dispfb2);
        uint32_t w2 = 0u, h2 = 0u;
        decodeDisplaySize(request.display2, w2, h2);
        if (hasDisplaySetup(request.display2, df2))
            markPageRange(dispMask, GSInternal::framePageBaseToBlock(df2.fbp), std::max<uint32_t>(df2.fbw, 1u), df2.psm, std::max<uint32_t>(h2, 1u));
    }
    if (request.hasPreferredSource)
    {
        markPageRange(dispMask, GSInternal::framePageBaseToBlock(request.preferredSource.fbp),
                      std::max<uint32_t>(request.preferredSource.fbw, 1u), request.preferredSource.psm, 448u);
    }

    // Briefly check if the pending producer queue targets the displayed framebuffer;
    // flush it async under m_mutex, register dispMask as active-for-Present so no subsequent
    // writes can tear/clear it while PresentFromLocalMemory reads it, then wait OUTSIDE m_mutex!
    uint64_t barrierTail = 0u;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto &tq = triQueueFor(this);
        if (!tq.tris.empty() && pageMaskOverlaps(dispMask, tq.writePages))
            DrawTriangle(kFlushTriAsyncSentinel);
        barrierTail = GsAsyncFlusher::instance().beginPresent(dispMask);
    }
    struct PresentEndGuard
    {
        ~PresentEndGuard() { GsAsyncFlusher::instance().endPresent(); }
    } presentGuard;
    GsAsyncFlusher::instance().waitIfOverlapsBefore(dispMask, false, barrierTail);

    return PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    g_lastPresentTick.store(request.vsyncTick, std::memory_order_relaxed);
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        return true;
    };

    if (valid1 && valid2)
    {
        const bool sameDisplayBuffer =
            (displayFrame1.fbp == displayFrame2.fbp &&
             displayFrame1.fbw == displayFrame2.fbw &&
             displayFrame1.psm == displayFrame2.psm &&
             width1 == width2 && height1 == height2 &&
             origin1.x == origin2.x &&
             (origin1.y == origin2.y || origin1.y + 1u == origin2.y || origin2.y + 1u == origin1.y));
        if (sameDisplayBuffer)
        {
            result.width = width1;
            result.height = height1;
            GSFrameReg selected = displayFrame1;
            if (!copySource(displayFrame1, origin1, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
                return {};
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected.fbp;
            return result;
        }
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}
