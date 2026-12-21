#include "runtime/ps2_memory.h"
#include "runtime/ps2_address.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_log.h"
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <thread>
#include <vector>

extern void ps2NotifyGsDisplayFlip(uint64_t pmode, uint64_t dispfb1, uint64_t display1, uint64_t dispfb2, uint64_t display2);

namespace
{
    thread_local std::vector<uint8_t> s_dmaChainScratch;

    struct MtvuJob
    {
        enum class Type : uint8_t
        {
            Vif1,
            GifPath3,
            DisplayFlip,
        };
        Type type = Type::Vif1;
        std::vector<uint8_t> data;
        uint64_t pmode = 0u;
        uint64_t dispfb1 = 0u;
        uint64_t display1 = 0u;
        uint64_t dispfb2 = 0u;
        uint64_t display2 = 0u;
    };

    static std::atomic<bool> g_mtvuProfEnabled{false};
    static std::atomic<uint64_t> g_mtvuProfVif1Ns{0u};
    static std::atomic<uint64_t> g_mtvuProfGif3Ns{0u};
    static std::atomic<uint64_t> g_mtvuProfEeWaitNs{0u};
    static std::atomic<uint64_t> g_mtvuProfDrainCsr{0u};
    static std::atomic<uint64_t> g_mtvuProfDrainVifW{0u};
    static std::atomic<uint64_t> g_mtvuProfDrainVifR{0u};
    static std::atomic<uint64_t> g_mtvuProfDrainVuPtr{0u};
    static std::atomic<uint64_t> g_mtvuProfFlips{0u};
    static std::atomic<uint64_t> g_mtvuProfActiveWorkers{0u};
    static std::atomic<uint64_t> g_mtvuProfPeakWorkers{0u};
    static std::atomic<uint64_t> g_mtvuProfPeakInFlight{0u};
    static std::atomic<uint64_t> g_mtvuProfNumWorkers{0u};
    static std::atomic<uint64_t> g_mtvuProfEeDmaVif1Ns{0u};
    static std::atomic<uint64_t> g_mtvuProfEeDmaVif0Ns{0u};
    static std::atomic<uint64_t> g_mtvuProfEeCsrReads{0u};
    static std::atomic<uint64_t> g_mtvuProfEeIoReads{0u};
    static std::atomic<uint64_t> g_mtvuProfSprDmaCnt{0u};
    static std::atomic<uint64_t> g_mtvuProfVif1FifoCnt{0u};
    static std::atomic<uint64_t> g_mtvuProfVu1Ns{0u};
    static std::atomic<uint64_t> g_mtvuProfGif1Ns{0u};
    static std::atomic<uint64_t> g_mtvuProfVu1JitBlocks{0u};
    static std::atomic<uint64_t> g_mtvuProfVu1InterpSteps{0u};

    struct GsFrontendJob
    {
        enum class Type : uint8_t
        {
            Packet = 0,
            DisplayFlip = 1,
        };
        Type type = Type::Packet;
        std::vector<uint8_t> data;
        uint64_t pmode = 0u;
        uint64_t dispfb1 = 0u;
        uint64_t display1 = 0u;
        uint64_t dispfb2 = 0u;
        uint64_t display2 = 0u;
    };

    struct GsFrontendWorker
    {
        std::function<void(const uint8_t *, uint32_t)> processFn;
        std::mutex mutex;
        std::condition_variable cvWork;
        std::condition_variable cvIdle;
        std::condition_variable cvSpace;
        std::deque<GsFrontendJob> queue;
        std::vector<std::vector<uint8_t>> freeBufs;
        std::thread thread;
        bool running = false;
        bool stop = false;
        bool busy = false;
        uint32_t pendingFlips = 0u;
        std::atomic<bool> hasWork{false};
        std::atomic<bool> started{false};

        void setProcessFn(std::function<void(const uint8_t *, uint32_t)> fn)
        {
            std::lock_guard<std::mutex> lock(mutex);
            processFn = std::move(fn);
        }

        void ensureStartedLocked()
        {
            if (running)
                return;
            stop = false;
            running = true;
            started.store(true, std::memory_order_release);
            thread = std::thread([this]() { workerLoop(); });
        }

        bool enqueuePacketBatch(std::vector<uint8_t> &&batchBuf)
        {
            if (batchBuf.empty())
                return true;
            std::unique_lock<std::mutex> lock(mutex);
            if (!processFn)
                return false;
            ensureStartedLocked();
            while (queue.size() >= 512u && !stop)
                cvSpace.wait(lock);
            GsFrontendJob job{};
            job.type = GsFrontendJob::Type::Packet;
            job.data = std::move(batchBuf);
            queue.push_back(std::move(job));
            hasWork.store(true, std::memory_order_release);
            lock.unlock();
            cvWork.notify_one();
            return true;
        }

        std::vector<uint8_t> acquireBatchBuf()
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!freeBufs.empty())
            {
                std::vector<uint8_t> buf = std::move(freeBufs.back());
                freeBufs.pop_back();
                buf.clear();
                return buf;
            }
            std::vector<uint8_t> buf;
            buf.reserve(131072u);
            return buf;
        }

        bool enqueueDisplayFlip(uint64_t pmode, uint64_t dispfb1, uint64_t display1, uint64_t dispfb2, uint64_t display2)
        {
            if (!started.load(std::memory_order_acquire))
                return false;
            std::unique_lock<std::mutex> lock(mutex);
            if (!running)
                return false;
            while (pendingFlips >= 8u && !stop)
                cvSpace.wait(lock);
            GsFrontendJob job{};
            job.type = GsFrontendJob::Type::DisplayFlip;
            job.pmode = pmode;
            job.dispfb1 = dispfb1;
            job.display1 = display1;
            job.dispfb2 = dispfb2;
            job.display2 = display2;
            queue.push_back(std::move(job));
            ++pendingFlips;
            hasWork.store(true, std::memory_order_release);
            lock.unlock();
            cvWork.notify_one();
            return true;
        }

        void drain()
        {
            if (!hasWork.load(std::memory_order_acquire))
                return;
            std::unique_lock<std::mutex> lock(mutex);
            while ((!queue.empty() || busy) && running)
                cvIdle.wait(lock);
        }

        void shutdown()
        {
            std::thread toJoin;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (!running)
                    return;
                while (!queue.empty() || busy)
                    cvIdle.wait(lock);
                stop = true;
                cvWork.notify_all();
                toJoin = std::move(thread);
                running = false;
                pendingFlips = 0u;
                hasWork.store(false, std::memory_order_release);
                started.store(false, std::memory_order_release);
                freeBufs.clear();
            }
            if (toJoin.joinable())
                toJoin.join();
        }

        void workerLoop()
        {
            for (;;)
            {
                GsFrontendJob job{};
                std::function<void(const uint8_t *, uint32_t)> fn;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cvWork.wait(lock, [this]() { return stop || !queue.empty(); });
                    if (stop && queue.empty())
                        break;
                    job = std::move(queue.front());
                    queue.pop_front();
                    busy = true;
                    fn = processFn;
                }

                if (job.type == GsFrontendJob::Type::Packet)
                {
                    if (fn)
                    {
                        const uint8_t *p = job.data.data();
                        const size_t total = job.data.size();
                        size_t off = 0u;
                        while (off + 4u <= total)
                        {
                            uint32_t sz = 0u;
                            std::memcpy(&sz, p + off, 4u);
                            off += 4u;
                            if (sz == 0u || off + sz > total)
                                break;
                            fn(p + off, sz);
                            off += sz;
                        }
                    }
                }
                else
                {
                    ps2NotifyGsDisplayFlip(job.pmode, job.dispfb1, job.display1, job.dispfb2, job.display2);
                }

                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (job.type == GsFrontendJob::Type::DisplayFlip && pendingFlips > 0u)
                        --pendingFlips;
                    else if (job.data.capacity() > 0u && freeBufs.size() < 64u)
                    {
                        job.data.clear();
                        freeBufs.push_back(std::move(job.data));
                    }
                    busy = false;
                    const bool emptyNow = queue.empty();
                    if (emptyNow)
                        hasWork.store(false, std::memory_order_release);
                    cvSpace.notify_all();
                    if (emptyNow)
                        cvIdle.notify_all();
                }
            }
        }
    };

    static GsFrontendWorker g_gsWorker;
    static std::function<void(PS2Memory &)> g_vu1WorkerBinder;

    struct MtvuFrameSlot
    {
        std::vector<MtvuJob> jobs;
        bool hasDisplayFlip = false;
        uint64_t pmode = 0u;
        uint64_t dispfb1 = 0u;
        uint64_t display1 = 0u;
        uint64_t dispfb2 = 0u;
        uint64_t display2 = 0u;
        std::vector<uint8_t> outGifBatch;
        alignas(16) uint8_t endVu1Code[PS2_VU1_CODE_SIZE]{};
        alignas(16) uint8_t endVu1Data[PS2_VU1_DATA_SIZE]{};
        VIFRegisters endVif1Regs{};
        uint64_t endCodeGen = 0u;
        bool modifiedCode = false;
        uint8_t state = 0u; // 0=free, 1=queued, 2=running, 3=done
    };

    struct MtvuWorker
    {
        static constexpr size_t kFrameSlots = 16u;
        static constexpr uint64_t kMaxFramesInFlight = 8u;

        PS2Memory *owner = nullptr;
        std::mutex mutex;
        std::condition_variable cvWork;
        std::condition_variable cvIdle;
        std::condition_variable cvSpace;
        std::vector<std::vector<uint8_t>> freeBufs;
        std::vector<std::thread> workers;
        std::array<MtvuFrameSlot, kFrameSlots> ring{};
        std::vector<MtvuJob> buildingJobs;
        alignas(16) uint8_t canonicalVu1Code[PS2_VU1_CODE_SIZE]{};
        alignas(16) uint8_t canonicalVu1Data[PS2_VU1_DATA_SIZE]{};
        VIFRegisters canonicalVif1Regs{};
        uint64_t canonicalCodeGen = 1u;
        bool canonicalSynced = false;
        uint64_t submitIdx = 0u;
        uint64_t claimIdx = 0u;
        uint64_t retireIdx = 0u;
        bool running = false;
        bool stop = false;
        std::atomic<bool> hasWork{false};
        std::atomic<bool> started{false};

        std::vector<uint8_t> acquireBuffer()
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!freeBufs.empty())
            {
                std::vector<uint8_t> buf = std::move(freeBufs.back());
                freeBufs.pop_back();
                buf.clear();
                return buf;
            }
            std::vector<uint8_t> buf;
            buf.reserve(65536u);
            return buf;
        }

        void releaseBufferLocked(std::vector<uint8_t> &buf)
        {
            if (buf.capacity() > 0u && freeBufs.size() < 64u)
            {
                buf.clear();
                freeBufs.push_back(std::move(buf));
            }
        }

        void ensureStartedLocked(PS2Memory *mem)
        {
            if (running && owner == mem)
                return;
            owner = mem;
            stop = false;
            running = true;
            canonicalSynced = false;
            submitIdx = 0u;
            claimIdx = 0u;
            retireIdx = 0u;
            started.store(true, std::memory_order_release);
            const unsigned hw = std::thread::hardware_concurrency();
            const unsigned numWorkers = std::clamp(hw >= 4u ? (hw / 2u) : 2u, 2u, 6u);
            g_mtvuProfNumWorkers.store(numWorkers, std::memory_order_relaxed);
            workers.reserve(numWorkers);
            for (unsigned i = 0u; i < numWorkers; ++i)
            {
                workers.emplace_back([this]() { workerLoop(); });
            }
        }

        void syncCanonicalFromOwnerLocked(PS2Memory *mem)
        {
            if (canonicalSynced || !mem)
                return;
            if (mem->getVU1Code())
                std::memcpy(canonicalVu1Code, mem->getVU1Code(), PS2_VU1_CODE_SIZE);
            if (mem->getVU1Data())
                std::memcpy(canonicalVu1Data, mem->getVU1Data(), PS2_VU1_DATA_SIZE);
            canonicalVif1Regs = mem->vif1_regs;
            canonicalCodeGen = std::max<uint64_t>(1u, mem->getVU1CodeGeneration());
            canonicalSynced = true;
        }

        void enqueueData(PS2Memory *mem, MtvuJob::Type type, std::vector<uint8_t> &&data)
        {
            if (data.empty())
                return;
            std::unique_lock<std::mutex> lock(mutex);
            ensureStartedLocked(mem);
            syncCanonicalFromOwnerLocked(mem);
            if (!buildingJobs.empty() && buildingJobs.back().type == type &&
                buildingJobs.back().data.size() + data.size() <= 524288u)
            {
                auto &dst = buildingJobs.back().data;
                const size_t oldSz = dst.size();
                dst.resize(oldSz + data.size());
                std::memcpy(dst.data() + oldSz, data.data(), data.size());
                releaseBufferLocked(data);
            }
            else
            {
                MtvuJob job{};
                job.type = type;
                job.data = std::move(data);
                buildingJobs.push_back(std::move(job));
            }
            hasWork.store(true, std::memory_order_release);
        }

        void enqueueVif1Bytes(PS2Memory *mem, const uint8_t *data, size_t size)
        {
            if (!data || size == 0u)
                return;
            std::unique_lock<std::mutex> lock(mutex);
            ensureStartedLocked(mem);
            syncCanonicalFromOwnerLocked(mem);
            if (!buildingJobs.empty() && buildingJobs.back().type == MtvuJob::Type::Vif1 &&
                buildingJobs.back().data.size() + size <= 524288u)
            {
                auto &dst = buildingJobs.back().data;
                const size_t oldSz = dst.size();
                dst.resize(oldSz + size);
                std::memcpy(dst.data() + oldSz, data, size);
            }
            else
            {
                MtvuJob job{};
                job.type = MtvuJob::Type::Vif1;
                if (!freeBufs.empty())
                {
                    job.data = std::move(freeBufs.back());
                    freeBufs.pop_back();
                    job.data.clear();
                }
                else
                {
                    job.data.reserve(65536u);
                }
                job.data.resize(size);
                std::memcpy(job.data.data(), data, size);
                buildingJobs.push_back(std::move(job));
            }
            hasWork.store(true, std::memory_order_release);
        }

        bool enqueueDisplayFlip(PS2Memory *mem, uint64_t pmode, uint64_t dispfb1, uint64_t display1, uint64_t dispfb2, uint64_t display2)
        {
            if (!started.load(std::memory_order_acquire))
                return false;
            std::unique_lock<std::mutex> lock(mutex);
            if (!running || owner != mem)
                return false;
            syncCanonicalFromOwnerLocked(mem);

            if ((submitIdx - retireIdx) >= kMaxFramesInFlight && !stop)
            {
                const bool prof = g_mtvuProfEnabled.load(std::memory_order_relaxed);
                const auto w0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                while ((submitIdx - retireIdx) >= kMaxFramesInFlight && !stop)
                    cvSpace.wait(lock);
                if (prof)
                {
                    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
                    g_mtvuProfEeWaitNs.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                }
            }

            MtvuFrameSlot &slot = ring[submitIdx & (kFrameSlots - 1u)];
            slot.jobs.swap(buildingJobs);
            buildingJobs.clear();
            slot.hasDisplayFlip = true;
            slot.pmode = pmode;
            slot.dispfb1 = dispfb1;
            slot.display1 = display1;
            slot.dispfb2 = dispfb2;
            slot.display2 = display2;
            slot.outGifBatch.clear();
            slot.modifiedCode = false;
            slot.state = 1u;
            ++submitIdx;
            if (g_mtvuProfEnabled.load(std::memory_order_relaxed))
            {
                g_mtvuProfFlips.fetch_add(1u, std::memory_order_relaxed);
                const uint64_t inFlight = submitIdx - retireIdx;
                uint64_t prev = g_mtvuProfPeakInFlight.load(std::memory_order_relaxed);
                while (inFlight > prev && !g_mtvuProfPeakInFlight.compare_exchange_weak(prev, inFlight, std::memory_order_relaxed)) {}
            }
            hasWork.store(true, std::memory_order_release);
            lock.unlock();
            cvWork.notify_one();
            return true;
        }

        void drain(PS2Memory *mem, std::atomic<uint64_t> *reasonCounter = nullptr)
        {
            const bool prof = g_mtvuProfEnabled.load(std::memory_order_relaxed);
            if (prof && reasonCounter)
                reasonCounter->fetch_add(1u, std::memory_order_relaxed);
            const auto w0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (hasWork.load(std::memory_order_acquire))
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (owner == mem && running)
                {
                    if (!buildingJobs.empty())
                    {
                        while ((submitIdx - retireIdx) >= kMaxFramesInFlight && !stop)
                            cvSpace.wait(lock);
                        MtvuFrameSlot &slot = ring[submitIdx & (kFrameSlots - 1u)];
                        slot.jobs.swap(buildingJobs);
                        buildingJobs.clear();
                        slot.hasDisplayFlip = false;
                        slot.outGifBatch.clear();
                        slot.modifiedCode = false;
                        slot.state = 1u;
                        ++submitIdx;
                        cvWork.notify_one();
                    }
                    while (retireIdx < submitIdx && running)
                        cvIdle.wait(lock);
                    if (canonicalSynced && mem)
                    {
                        if (mem->getVU1Code())
                            std::memcpy(mem->getVU1Code(), canonicalVu1Code, PS2_VU1_CODE_SIZE);
                        if (mem->getVU1Data())
                            std::memcpy(mem->getVU1Data(), canonicalVu1Data, PS2_VU1_DATA_SIZE);
                        mem->vif1_regs = canonicalVif1Regs;
                    }
                    canonicalSynced = false;
                }
            }
            g_gsWorker.drain();
            if (prof)
            {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
                g_mtvuProfEeWaitNs.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
            }
        }

        void shutdown(PS2Memory *mem)
        {
            std::vector<std::thread> toJoin;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (!running || (mem != nullptr && owner != mem))
                {
                    lock.unlock();
                    if (mem == nullptr || owner == mem)
                        g_gsWorker.shutdown();
                    return;
                }
                while (retireIdx < submitIdx)
                    cvIdle.wait(lock);
                stop = true;
                cvWork.notify_all();
                toJoin = std::move(workers);
                workers.clear();
                running = false;
                owner = nullptr;
                canonicalSynced = false;
                buildingJobs.clear();
                hasWork.store(false, std::memory_order_release);
                started.store(false, std::memory_order_release);
                freeBufs.clear();
            }
            for (auto &t : toJoin)
            {
                if (t.joinable())
                    t.join();
            }
            g_gsWorker.shutdown();
        }

        void workerLoop();
    };

    static MtvuWorker g_mtvuWorker;

    void MtvuWorker::workerLoop()
    {
        alignas(16) uint8_t localCode[PS2_VU1_CODE_SIZE]{};
        alignas(16) uint8_t localData[PS2_VU1_DATA_SIZE]{};
        PS2Memory workerMem;
        std::vector<uint8_t> *activeOutBatch = nullptr;

        workerMem.setGifPacketCallback([&activeOutBatch](const uint8_t *data, uint32_t size) {
            if (!activeOutBatch || !data || size < 16u)
                return;
            const uint8_t *szBytes = reinterpret_cast<const uint8_t *>(&size);
            activeOutBatch->insert(activeOutBatch->end(), szBytes, szBytes + 4u);
            activeOutBatch->insert(activeOutBatch->end(), data, data + size);
        });
        if (g_vu1WorkerBinder)
        {
            g_vu1WorkerBinder(workerMem);
        }

        for (;;)
        {
            uint64_t seq = 0u;
            VIFRegisters startVifRegs{};
            uint64_t startCodeGen = 1u;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cvWork.wait(lock, [this]() { return stop || claimIdx < submitIdx; });
                if (stop && claimIdx >= submitIdx)
                    break;
                seq = claimIdx++;
                MtvuFrameSlot &slot = ring[seq & (kFrameSlots - 1u)];
                slot.state = 2u;
                std::memcpy(localCode, canonicalVu1Code, PS2_VU1_CODE_SIZE);
                std::memcpy(localData, canonicalVu1Data, PS2_VU1_DATA_SIZE);
                startVifRegs = canonicalVif1Regs;
                startCodeGen = canonicalCodeGen;
            }

            MtvuFrameSlot &slot = ring[seq & (kFrameSlots - 1u)];
            workerMem.attachExternalVu1Buffers(localCode, localData, startVifRegs, startCodeGen);
            activeOutBatch = &slot.outGifBatch;

            const bool prof = g_mtvuProfEnabled.load(std::memory_order_relaxed);
            if (prof && !slot.jobs.empty())
            {
                const uint64_t act = g_mtvuProfActiveWorkers.fetch_add(1u, std::memory_order_relaxed) + 1u;
                uint64_t prev = g_mtvuProfPeakWorkers.load(std::memory_order_relaxed);
                while (act > prev && !g_mtvuProfPeakWorkers.compare_exchange_weak(prev, act, std::memory_order_relaxed)) {}
            }
            uint64_t frameVif1Ns = 0u;
            uint64_t frameGif3Ns = 0u;

            for (const MtvuJob &job : slot.jobs)
            {
                const auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                if (job.type == MtvuJob::Type::Vif1)
                {
                    workerMem.processVIF1Data(job.data.data(), static_cast<uint32_t>(job.data.size()));
                    if (prof)
                        frameVif1Ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                }
                else if (job.type == MtvuJob::Type::GifPath3)
                {
                    workerMem.submitGifPacket(GifPathId::Path3, job.data.data(), static_cast<uint32_t>(job.data.size()), true);
                    if (prof)
                        frameGif3Ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                }
            }

            if (prof)
            {
                if (!slot.jobs.empty())
                    g_mtvuProfActiveWorkers.fetch_sub(1u, std::memory_order_relaxed);
                g_mtvuProfVif1Ns.fetch_add(frameVif1Ns, std::memory_order_relaxed);
                g_mtvuProfGif3Ns.fetch_add(frameGif3Ns, std::memory_order_relaxed);
            }

            slot.endCodeGen = workerMem.getVU1CodeGeneration();
            slot.modifiedCode = (slot.endCodeGen != startCodeGen);
            if (slot.modifiedCode)
                std::memcpy(slot.endVu1Code, localCode, PS2_VU1_CODE_SIZE);
            std::memcpy(slot.endVu1Data, localData, PS2_VU1_DATA_SIZE);
            slot.endVif1Regs = workerMem.vif1_regs;
            activeOutBatch = nullptr;
            workerMem.detachExternalVu1Buffers();

            struct RetiredSend
            {
                std::vector<uint8_t> batch;
                bool hasFlip = false;
                uint64_t pmode = 0u, dispfb1 = 0u, display1 = 0u, dispfb2 = 0u, display2 = 0u;
            };
            std::vector<RetiredSend> toSend;

            {
                std::lock_guard<std::mutex> lock(mutex);
                slot.state = 3u;
                while (retireIdx < submitIdx)
                {
                    MtvuFrameSlot &rslot = ring[retireIdx & (kFrameSlots - 1u)];
                    if (rslot.state != 3u)
                        break;
                    if (rslot.modifiedCode)
                    {
                        std::memcpy(canonicalVu1Code, rslot.endVu1Code, PS2_VU1_CODE_SIZE);
                        canonicalCodeGen = rslot.endCodeGen;
                        if (owner && owner->getVU1Code())
                            std::memcpy(owner->getVU1Code(), rslot.endVu1Code, PS2_VU1_CODE_SIZE);
                    }
                    std::memcpy(canonicalVu1Data, rslot.endVu1Data, PS2_VU1_DATA_SIZE);
                    canonicalVif1Regs = rslot.endVif1Regs;

                    RetiredSend rs{};
                    rs.batch.swap(rslot.outGifBatch);
                    rs.hasFlip = rslot.hasDisplayFlip;
                    rs.pmode = rslot.pmode;
                    rs.dispfb1 = rslot.dispfb1;
                    rs.display1 = rslot.display1;
                    rs.dispfb2 = rslot.dispfb2;
                    rs.display2 = rslot.display2;
                    toSend.push_back(std::move(rs));

                    for (auto &j : rslot.jobs)
                        releaseBufferLocked(j.data);
                    rslot.jobs.clear();
                    rslot.state = 0u;
                    ++retireIdx;
                }
                const bool emptyNow = (retireIdx == submitIdx) && buildingJobs.empty();
                if (emptyNow)
                    hasWork.store(false, std::memory_order_release);
                cvSpace.notify_all();
                if (retireIdx == submitIdx)
                    cvIdle.notify_all();
            }

            for (auto &rs : toSend)
            {
                if (!rs.batch.empty())
                    g_gsWorker.enqueuePacketBatch(std::move(rs.batch));
                if (rs.hasFlip)
                {
                    if (!g_gsWorker.enqueueDisplayFlip(rs.pmode, rs.dispfb1, rs.display1, rs.dispfb2, rs.display2))
                    {
                        ps2NotifyGsDisplayFlip(rs.pmode, rs.dispfb1, rs.display1, rs.dispfb2, rs.display2);
                    }
                    if (prof)
                        g_mtvuProfFlips.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
    }

    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

void ps2DrainVu1Worker(PS2Memory *mem)
{
    g_mtvuWorker.drain(mem);
}

bool ps2EnqueueGifPath3(PS2Memory *mem, const uint8_t *data, size_t size)
{
    if (!mem || !data || size == 0u)
        return false;
    if (!g_mtvuWorker.started.load(std::memory_order_acquire))
        return false;
    std::vector<uint8_t> buf = g_mtvuWorker.acquireBuffer();
    buf.resize(size);
    std::memcpy(buf.data(), data, size);
    g_mtvuWorker.enqueueData(mem, MtvuJob::Type::GifPath3, std::move(buf));
    return true;
}

void ps2ShutdownVu1Worker(PS2Memory *mem)
{
    g_mtvuWorker.shutdown(mem);
}

void ps2SetGsFrontendAsyncHandler(std::function<void(const uint8_t *, uint32_t)> fn)
{
    g_gsWorker.setProcessFn(std::move(fn));
}

void ps2SetVu1WorkerBinder(std::function<void(PS2Memory &)> fn)
{
    g_vu1WorkerBinder = std::move(fn);
}

void ps2SetMtvuProfiling(bool enabled)
{
    g_mtvuProfEnabled.store(enabled, std::memory_order_release);
}

void ps2ConsumeMtvuProfile(uint64_t &vif1Ns, uint64_t &gif3Ns, uint64_t &eeWaitNs, uint64_t &flips)
{
    vif1Ns = g_mtvuProfVif1Ns.exchange(0u, std::memory_order_acq_rel);
    gif3Ns = g_mtvuProfGif3Ns.exchange(0u, std::memory_order_acq_rel);
    eeWaitNs = g_mtvuProfEeWaitNs.exchange(0u, std::memory_order_acq_rel);
    flips = g_mtvuProfFlips.exchange(0u, std::memory_order_acq_rel);
    const uint64_t dCsr = g_mtvuProfDrainCsr.exchange(0u, std::memory_order_acq_rel);
    const uint64_t dVifW = g_mtvuProfDrainVifW.exchange(0u, std::memory_order_acq_rel);
    const uint64_t dVifR = g_mtvuProfDrainVifR.exchange(0u, std::memory_order_acq_rel);
    const uint64_t dVuPtr = g_mtvuProfDrainVuPtr.exchange(0u, std::memory_order_acq_rel);
    const uint64_t peakW = g_mtvuProfPeakWorkers.exchange(0u, std::memory_order_acq_rel);
    const uint64_t peakIF = g_mtvuProfPeakInFlight.exchange(0u, std::memory_order_acq_rel);
    const uint64_t numW = g_mtvuProfNumWorkers.load(std::memory_order_relaxed);
    const uint64_t eeDma1Ns = g_mtvuProfEeDmaVif1Ns.exchange(0u, std::memory_order_acq_rel);
    const uint64_t eeDma0Ns = g_mtvuProfEeDmaVif0Ns.exchange(0u, std::memory_order_acq_rel);
    const uint64_t eeCsrR = g_mtvuProfEeCsrReads.exchange(0u, std::memory_order_acq_rel);
    const uint64_t eeIoR = g_mtvuProfEeIoReads.exchange(0u, std::memory_order_acq_rel);
    const uint64_t sprCnt = g_mtvuProfSprDmaCnt.exchange(0u, std::memory_order_acq_rel);
    const uint64_t fifoCnt = g_mtvuProfVif1FifoCnt.exchange(0u, std::memory_order_acq_rel);
    (void)eeCsrR; (void)eeIoR; (void)sprCnt; (void)fifoCnt;
    (void)numW; (void)peakW; (void)peakIF; (void)dCsr; (void)dVifW; (void)dVifR; (void)dVuPtr; (void)eeDma1Ns; (void)eeDma0Ns;
}

bool ps2IsMtvuProfiling() { return g_mtvuProfEnabled.load(std::memory_order_relaxed); }
void ps2AddVu1Prof(uint64_t ns, uint64_t jitBlocks, uint64_t interpSteps)
{
    g_mtvuProfVu1Ns.fetch_add(ns, std::memory_order_relaxed);
    g_mtvuProfVu1JitBlocks.fetch_add(jitBlocks, std::memory_order_relaxed);
    g_mtvuProfVu1InterpSteps.fetch_add(interpSteps, std::memory_order_relaxed);
}
void ps2AddGif1Prof(uint64_t ns) { g_mtvuProfGif1Ns.fetch_add(ns, std::memory_order_relaxed); }
void ps2ConsumeSubProfile(uint64_t &vu1Ns, uint64_t &gif1Ns, uint64_t &jitBlocks, uint64_t &interpSteps)
{
    vu1Ns = g_mtvuProfVu1Ns.exchange(0u, std::memory_order_acq_rel);
    gif1Ns = g_mtvuProfGif1Ns.exchange(0u, std::memory_order_acq_rel);
    jitBlocks = g_mtvuProfVu1JitBlocks.exchange(0u, std::memory_order_acq_rel);
    interpSteps = g_mtvuProfVu1InterpSteps.exchange(0u, std::memory_order_acq_rel);
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
}

PS2Memory::~PS2Memory()
{
    ps2ShutdownVu1Worker(this);
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    ps2ShutdownVu1Worker(this);
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM (+64B guard padding for branchless Ps2FastRead/Write)
        m_rdram = new uint8_t[ramSize + 64u];
        std::memset(m_rdram, 0, ramSize + 64u);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
}

uint32_t PS2Memory::advanceEeTimers(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    static thread_local uint32_t s_gifStatTick = 0u;
    if ((++s_gifStatTick & 63u) == 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        auto gifStatIt = m_ioRegisters.find(kGifStat);
        if (gifStatIt != m_ioRegisters.end())
            gifStatIt->second &= ~kGifFqcMask;
    }

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t clks = timer.mode & kEeTimerModeClksMask;
        const uint64_t clockHz = kEeTimerClockHz[clks];
        uint64_t ticks = 0u;
        if (eeCycles < kEeClockHz)
        {
            const uint64_t scaled = eeCycles * clockHz + timer.clockRemainder;
            if (scaled < kEeClockHz)
            {
                timer.clockRemainder = scaled;
                continue;
            }
            if (clks == 0u && timer.clockRemainder == 0u && (eeCycles & 1u) == 0u)
            {
                ticks = eeCycles >> 1u;
            }
            else
            {
                ticks = scaled / kEeClockHz;
                timer.clockRemainder = scaled % kEeClockHz;
            }
        }
        else
        {
            const uint64_t wholeSeconds = eeCycles / kEeClockHz;
            const uint64_t remainingCycles = eeCycles % kEeClockHz;
            const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
            ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
            timer.clockRemainder = scaled % kEeClockHz;
        }
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        g_mtvuWorker.drain(const_cast<PS2Memory *>(this), &g_mtvuProfDrainVuPtr);
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data))
    {
        g_mtvuWorker.drain(const_cast<PS2Memory *>(this), &g_mtvuProfDrainVuPtr);
        return ptr;
    }
    return nullptr;
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            if (g_mtvuProfEnabled.load(std::memory_order_relaxed))
                g_mtvuProfEeCsrReads.fetch_add(1u, std::memory_order_relaxed);
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            if (g_mtvuProfEnabled.load(std::memory_order_relaxed))
                g_mtvuProfEeCsrReads.fetch_add(1u, std::memory_order_relaxed);
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            if (off == 0u && (value & 0x3u) != 0u)
                g_mtvuWorker.drain(this, &g_mtvuProfDrainCsr);
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
            if (off == 0u && (regOff == 0x0070u || regOff == 0x0090u))
            {
                if (!g_mtvuWorker.enqueueDisplayFlip(this, gs_regs.pmode, gs_regs.dispfb1, gs_regs.display1, gs_regs.dispfb2, gs_regs.display2))
                    ps2NotifyGsDisplayFlip(gs_regs.pmode, gs_regs.dispfb1, gs_regs.display1, gs_regs.dispfb2, gs_regs.display2);
            }
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            if ((value & 0x3ull) != 0ull)
                g_mtvuWorker.drain(this, &g_mtvuProfDrainCsr);
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
            if (regOff == 0x0070u || regOff == 0x0090u)
            {
                if (!g_mtvuWorker.enqueueDisplayFlip(this, gs_regs.pmode, gs_regs.dispfb1, gs_regs.display1, gs_regs.dispfb2, gs_regs.display2))
                    ps2NotifyGsDisplayFlip(gs_regs.pmode, gs_regs.dispfb1, gs_regs.display1, gs_regs.dispfb2, gs_regs.display2);
            }
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (!scratch && physAddr == 0x10004000u) // VIF0_FIFO
    {
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        processVIF0Data(fifoData, sizeof(fifoData));
        return;
    }
    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO
    {
        if (g_mtvuProfEnabled.load(std::memory_order_relaxed))
            g_mtvuProfVif1FifoCnt.fetch_add(1u, std::memory_order_relaxed);
        alignas(16) uint8_t fifoData[16];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(fifoData), value);
        if (m_gifArbiter != nullptr)
        {
            // Mirror VIF1 MSKPATH3 (cmd 0x06) immediately onto EE-visible GIF_STAT.M3P
            // so games polling GIF_STAT bit 1 right after writing VIF1_FIFO do not deadlock
            // while the packet is queued in the async MTVU frame pool.
            uint32_t words[4];
            std::memcpy(words, fifoData, 16u);
            for (uint32_t w : words)
            {
                if (((w >> 24u) & 0x7Fu) == 0x06u)
                {
                    m_path3Masked = ((w & 0x8000u) != 0u);
                }
            }
            g_mtvuWorker.enqueueVif1Bytes(this, fifoData, sizeof(fifoData));
        }
        else
        {
            processVIF1Data(fifoData, sizeof(fifoData));
        }
        return;
    }

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}

bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) & ~(value & kEeTimerModeStatusMask);
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        g_mtvuWorker.drain(this, &g_mtvuProfDrainVifW);
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                const bool wasPath3Masked = m_path3Masked;
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
                m_path3Masked = false;
                if (wasPath3Masked)
                    flushMaskedPath3Packets();
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);

            if (tryProcessScratchpadDma(channelBase, value))
            {
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) && (m_gsVRAM || channelBase == 0x10008000u))
            {
                const bool dmaProf = g_mtvuProfEnabled.load(std::memory_order_relaxed);
                const auto dmaT0 = dmaProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                struct DmaProfGuard {
                    bool en; uint32_t ch; std::chrono::steady_clock::time_point t0;
                    ~DmaProfGuard() {
                        if (!en) return;
                        const auto ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                        if (ch == 0x10008000u) g_mtvuProfEeDmaVif0Ns.fetch_add(ns, std::memory_order_relaxed);
                        else g_mtvuProfEeDmaVif1Ns.fetch_add(ns, std::memory_order_relaxed);
                    }
                } dmaGuard{dmaProf, channelBase, dmaT0};
                const bool useMtvuAsync =
                    (m_gifArbiter != nullptr) &&
                    (channelBase == 0x10009000u || channelBase == 0x1000A000u);

                auto copyRegionToBuf = [&](std::vector<uint8_t> &dst, uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0u)
                        return;
                    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                    uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                    const bool scratch = isScratchpad(srcAddr);
                    const uint8_t *base2 = scratch ? m_scratchpad : m_rdram;
                    const uint32_t maxSz2 = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                    uint32_t src = scratch ? (srcAddr & (PS2_SCRATCHPAD_SIZE - 1u)) : (srcAddr & PS2_RAM_MASK);
                    if (src + bytes <= maxSz2)
                    {
                        const size_t oldSz = dst.size();
                        dst.resize(oldSz + bytes);
                        std::memcpy(dst.data() + oldSz, base2 + src, bytes);
                        return;
                    }
                    while (bytes > 0u)
                    {
                        if (src >= maxSz2)
                            src = 0u;
                        uint32_t chunk = bytes;
                        if (src + chunk > maxSz2)
                            chunk = maxSz2 - src;
                        if (chunk == 0u)
                            break;
                        const size_t oldSz = dst.size();
                        dst.resize(oldSz + chunk);
                        std::memcpy(dst.data() + oldSz, base2 + src, chunk);
                        bytes -= chunk;
                        src += chunk;
                    }
                };

                auto completeAsyncChannel = [&](uint32_t observedQwc)
                {
                    const uint32_t cause = (channelBase == 0x1000A000u) ? 2u : 1u;
                    if (channelBase == 0x1000A000u)
                    {
                        m_seenGifCopy = true;
                        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                        if (observedQwc != 0u)
                        {
                            constexpr uint32_t kGifStat = 0x10003020u;
                            constexpr uint32_t kGifFqcMask = 0x1F000000u;
                            const uint32_t fqc = std::min<uint32_t>(16u, observedQwc);
                            uint32_t &gifStat = m_ioRegisters[kGifStat];
                            gifStat = (gifStat & ~kGifFqcMask) | (fqc << 24u);
                        }
                    }
                    m_ioRegisters[channelBase + 0x20u] = 0u;
                    completeDmacChannel(channelBase, cause);
                };

                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    if (useMtvuAsync)
                    {
                        std::vector<uint8_t> buf = g_mtvuWorker.acquireBuffer();
                        copyRegionToBuf(buf, srcAddr, qwCount);
                        completeAsyncChannel(qwCount);
                        if (!buf.empty())
                        {
                            g_mtvuWorker.enqueueData(
                                this,
                                (channelBase == 0x1000A000u) ? MtvuJob::Type::GifPath3 : MtvuJob::Type::Vif1,
                                std::move(buf));
                        }
                        return;
                    }
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    const int kMaxChainTags = 65536;
                    std::vector<uint8_t> chainBuf = useMtvuAsync ? g_mtvuWorker.acquireBuffer() : std::move(s_dmaChainScratch);
                    chainBuf.clear();
                    if (chainBuf.capacity() < 65536u)
                        chainBuf.reserve(65536u);

                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount)
                    {
                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        uint32_t src;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                            src = srcAddr & (PS2_SCRATCHPAD_SIZE - 1u);
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                            src = srcAddr & PS2_RAM_MASK;
                        }

                        if (src + bytes <= maxSz2)
                        {
                            chainBuf.insert(chainBuf.end(), base2 + src, base2 + src + bytes);
                            return;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            const size_t oldSz = chainBuf.size();
                            chainBuf.resize(oldSz + chunk);
                            std::memcpy(chainBuf.data() + oldSz, base2 + src, chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendVifTagData = [&](uint32_t localTagAddr)
                    {
                        const bool tagScratch = isScratchpad(localTagAddr);
                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        const uint32_t tagPhys = tagScratch ? (localTagAddr & (PS2_SCRATCHPAD_SIZE - 1u))
                                                            : (localTagAddr & PS2_RAM_MASK);
                        if (tagPhys + 16u > localMax)
                            return;

                        // CHCR.TTE sends the DMAtag's upper 64 bits to the channel before
                        // the tag payload. VIF chains use those bytes for two VIFcodes.
                        const size_t oldSz = chainBuf.size();
                        chainBuf.resize(oldSz + 8u);
                        std::memcpy(chainBuf.data() + oldSz, localBase + tagPhys + 8u, 8u);
                    };

                    const bool isVifChannel =
                        channelBase == 0x10009000u || channelBase == 0x10008000u;
                    const bool transferTagData = isVifChannel && (chcr & 0x40u) != 0u;

                    int tagsProcessed = 0;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

                    while (tagsProcessed < kMaxChainTags)
                    {
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        const uint8_t *tagBase = tagInSPR ? m_scratchpad : m_rdram;
                        const uint32_t tagMax = tagInSPR ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        const uint32_t physTag = tagInSPR ? (tagAddr & (PS2_SCRATCHPAD_SIZE - 1u))
                                                          : (tagAddr & PS2_RAM_MASK);
                        if (physTag + 16u > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = 0u;
                        std::memcpy(&tag, tp, sizeof(tag));
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }

                        if (transferTagData)
                            appendVifTagData(currentTagAddr);

                        if (hasPayload)
                            appendData(dataAddr, tagQwc);
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                            break;
                    }

                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (!chainBuf.empty())
                    {
                        if (useMtvuAsync)
                        {
                            completeAsyncChannel(static_cast<uint32_t>(chainBuf.size() / 16u));
                            g_mtvuWorker.enqueueData(
                                this,
                                (channelBase == 0x1000A000u) ? MtvuJob::Type::GifPath3 : MtvuJob::Type::Vif1,
                                std::move(chainBuf));
                        }
                        else
                        {
                            PendingTransfer pt;
                            pt.fromScratchpad = false;
                            pt.srcAddr = 0;
                            pt.qwc = 0;
                            pt.chainData = std::move(chainBuf);
                            if (channelBase == 0x1000A000)
                            {
                                m_pendingGifTransfers.push_back(std::move(pt));
                            }
                            else if (channelBase == 0x10009000u)
                            {
                                m_pendingVif1Transfers.push_back(std::move(pt));
                            }
                            else if (channelBase == 0x10008000u)
                            {
                                m_pendingVif0Transfers.push_back(std::move(pt));
                            }
                        }
                    }
                    else if (useMtvuAsync)
                    {
                        completeAsyncChannel(0u);
                    }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                if (!useMtvuAsync)
                {
                    const bool autoProcessTransfers =
                        (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                    if (autoProcessTransfers)
                    {
                        processPendingTransfers();
                    }
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

bool PS2Memory::tryProcessScratchpadDma(uint32_t channelBase, uint32_t chcr)
{
    static constexpr uint32_t kSprFromChannel = 0x1000D000u;
    static constexpr uint32_t kSprToChannel = 0x1000D400u;
    if (channelBase != kSprFromChannel && channelBase != kSprToChannel)
        return false;

    const uint32_t mode = (chcr >> 2u) & 0x3u;
    if (mode != 0u)
    {
        return false;
    }

    if (g_mtvuProfEnabled.load(std::memory_order_relaxed))
        g_mtvuProfSprDmaCnt.fetch_add(1u, std::memory_order_relaxed);

    const uint32_t qwc = m_ioRegisters[channelBase + 0x20u] & 0xFFFFu;
    const uint32_t byteCount = qwc * 16u;
    const uint32_t originalMadr = m_ioRegisters[channelBase + 0x10u] & 0x7FFFFFF0u;
    const uint32_t originalSadr = m_ioRegisters[channelBase + 0x80u] & 0x3FF0u;

    uint32_t mainOffset = 0u;
    if (originalMadr < PS2_RAM_SIZE)
    {
        mainOffset = originalMadr;
    }
    else
    {
        try
        {
            mainOffset = translateAddress(originalMadr);
        }
        catch (const std::exception &)
        {
            return false;
        }
    }

    if (mainOffset > PS2_RAM_SIZE || byteCount > PS2_RAM_SIZE - mainOffset)
        return false;

    const bool fromScratchpad = channelBase == kSprFromChannel;
    uint32_t scratchOffset = originalSadr;
    uint32_t bytesLeft = byteCount;
    uint32_t copied = 0u;
    while (bytesLeft != 0u)
    {
        const uint32_t scratchChunk = PS2_SCRATCHPAD_SIZE - scratchOffset;
        const uint32_t chunk = std::min(bytesLeft, scratchChunk);
        if (fromScratchpad)
        {
            std::memcpy(m_rdram + mainOffset + copied, m_scratchpad + scratchOffset, chunk);
            if (mainOffset + copied < 0x00610000u)
                markModified(mainOffset + copied, chunk);
        }
        else
        {
            std::memcpy(m_scratchpad + scratchOffset, m_rdram + mainOffset + copied, chunk);
        }

        copied += chunk;
        bytesLeft -= chunk;
        scratchOffset = (scratchOffset + chunk) & (PS2_SCRATCHPAD_SIZE - 1u);
    }

    m_ioRegisters[channelBase + 0x10u] = (originalMadr + byteCount) & 0x7FFFFFF0u;
    m_ioRegisters[channelBase + 0x20u] = 0u;
    m_ioRegisters[channelBase + 0x80u] = (originalSadr + byteCount) & 0x3FF0u;
    completeDmacChannel(channelBase, fromScratchpad ? 8u : 9u);
    return true;
}

void PS2Memory::completeDmacChannel(uint32_t channelBase, uint32_t cause)
{
    static constexpr uint32_t kDStat = 0x1000E010u;
    m_ioRegisters[channelBase] &= ~0x100u;

    uint32_t dstat = m_ioRegisters.count(kDStat) ? m_ioRegisters[kDStat] : 0u;
    dstat |= 1u << cause;
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= 1u << 31u;
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[kDStat] = dstat;
    queueCompletedDmacCause(cause);
}

void PS2Memory::processPendingTransfers()
{
    const bool hadGif = !m_pendingGifTransfers.empty();
    uint32_t observedGifQwc = 0u;
    for (const auto &transfer : m_pendingGifTransfers)
    {
        const uint64_t transferQwc = !transfer.chainData.empty()
                                         ? (transfer.chainData.size() / 16u)
                                         : transfer.qwc;
        observedGifQwc = static_cast<uint32_t>(std::min<uint64_t>(16u, static_cast<uint64_t>(observedGifQwc) + transferQwc));
    }
    if (observedGifQwc != 0u)
    {
        constexpr uint32_t kGifStat = 0x10003020u;
        constexpr uint32_t kGifFqcMask = 0x1F000000u;
        uint32_t &gifStat = m_ioRegisters[kGifStat];
        gifStat = (gifStat & ~kGifFqcMask) | (observedGifQwc << 24u);
    }

    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = !m_pendingVif1Transfers.empty();
    for (auto &p : m_pendingVif1Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            if (p.chainData.capacity() > s_dmaChainScratch.capacity())
                s_dmaChainScratch = std::move(p.chainData);
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    if (m_gifArbiter)
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    std::vector<uint32_t> causes;
    causes.swap(m_completedDmacCauses);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    if (!data || sizeBytes < 16)
        return;

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            // Split masked PATH3 GIF streams along EOP=1 GIFtag packet boundaries so VIF1
            // MSKPATH3(0)..MSKPATH3(1) interleaving releases exactly one EOP packet per window
            // (matching real PS2 GIF PATH3 + IMT=1 / MSKPATH3 hardware behavior).
            size_t pktStart = 0u;
            size_t off = 0u;
            while (off + 16u <= sizeBytes)
            {
                uint64_t lo = 0u;
                std::memcpy(&lo, data + off, sizeof(lo));
                const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
                const bool eop = ((lo >> 15) & 1u) != 0u;
                const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3u);
                uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
                if (nreg == 0u)
                    nreg = 16u;
                const uint64_t dataQw = (flg == 0u) ? (static_cast<uint64_t>(nloop) * nreg)
                                      : (flg == 1u) ? ((static_cast<uint64_t>(nloop) * nreg + 1ull) / 2ull)
                                                    : static_cast<uint64_t>(nloop);
                const uint64_t tagBytes = (1ull + dataQw) * 16ull;
                if (tagBytes > sizeBytes - off)
                {
                    off = sizeBytes;
                    break;
                }
                off += static_cast<size_t>(tagBytes);
                if (eop)
                {
                    m_path3MaskedFifo.emplace_back(data + pktStart, data + off);
                    pktStart = off;
                }
            }
            if (pktStart < sizeBytes)
                m_path3MaskedFifo.emplace_back(data + pktStart, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked || g_mtvuWorker.hasWork.load(std::memory_order_acquire))
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked || g_mtvuWorker.hasWork.load(std::memory_order_acquire))
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        const EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }

    if (address >= 0x10003C30u && address < 0x10003E00u)
    {
        g_mtvuWorker.drain(this, &g_mtvuProfDrainVifR);
    }

    if (address == 0x10003020u) // GIF_STAT
    {
        uint32_t stat = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        const uint32_t mode = m_ioRegisters.count(0x10003010u) ? m_ioRegisters[0x10003010u] : 0u;
        const uint32_t ctrl = m_ioRegisters.count(0x10003000u) ? m_ioRegisters[0x10003000u] : 0u;

        // M3R and IMT mirror GIF_MODE, PSE mirrors GIF_CTRL, and M3P is the
        // effective PATH3 mask controlled by the VIF1 MSKPATH3 command.
        stat = (stat & ~0xFu) |
               (mode & 0x1u) |
               (m_path3Masked ? 0x2u : 0u) |
               (mode & 0x4u) |
               (ctrl & 0x8u);
        return stat;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
