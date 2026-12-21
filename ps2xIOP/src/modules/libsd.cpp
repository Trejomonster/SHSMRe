#include "module_factories.h"
#include "emulator/core/iop_cpu.h"
#include "emulator/core/iop_memory.h"
#include "emulator/core/iop_spu2.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kLibSdSid = 0x80000701u;
        constexpr uint32_t kSpu2SramSize = 2u * 1024u * 1024u; // 2 MB SPU2 SRAM
        constexpr uint32_t kSpu2SramMask = kSpu2SramSize - 1u;
        constexpr uint32_t kNumCores = 2u;
        constexpr uint32_t kVoicesPerCore = 24u;
        constexpr uint32_t kTotalVoices = kNumCores * kVoicesPerCore;

        struct Spu2Voice
        {
            uint32_t ssa = 0u;
            uint32_t lsa = 0u;
            uint32_t blockAddr = 0u;
            uint16_t volL = 0u;
            uint16_t volR = 0u;
            uint16_t pitch = 0x1000u;
            uint16_t adsr1 = 0u;
            uint16_t adsr2 = 0u;

            bool active = false;
            bool releasing = false;
            float envGain = 0.0f;

            // ADPCM decoder state (28 samples per 16-byte block)
            int32_t hist1 = 0;
            int32_t hist2 = 0;
            int16_t decoded[28]{};
            int16_t prevSample = 0;
            uint8_t blockFlags = 0u;
            uint32_t sampleIdx = 28u;
            uint32_t phase = 0u; // 12-bit fractional phase (0x1000 = 1 sample)
        };

        struct Spu2Core
        {
            uint16_t mvolL = 0x3FFFu;
            uint16_t mvolR = 0x3FFFu;
            uint16_t evolL = 0u;
            uint16_t evolR = 0u;
            uint16_t avolL = 0u;
            uint16_t avolR = 0u;
            uint16_t bvolL = 0x7FFFu;
            uint16_t bvolR = 0x7FFFu;
            uint16_t mmix = 0x0FFCu;
            uint32_t pmon = 0u;
            uint32_t non = 0u;
            uint32_t endx = 0x00FFFFFFu; // Idle voices report ENDX=1 until keyed on (SD_S_KON clears the bit).
            uint32_t vmixL = 0x00FFFFFFu;
            uint32_t vmixR = 0x00FFFFFFu;
            uint32_t vmixEL = 0u;
            uint32_t vmixER = 0u;
            uint32_t esa = 0u;
            uint32_t eea = 0u;
            uint32_t tsa = 0u;
            uint32_t irqa = 0u;
            uint16_t coreAttr[16]{};
        };

        struct Spu2AutoDma
        {
            bool active = false;
            bool loop = false;
            uint32_t iopAddr = 0u;
            uint32_t size = 0u;
            uint32_t framePos = 0u; // stereo frames consumed within [0, size/4)
            uint32_t currentHalf = 0u;
            bool irqPending = false;
        };

        struct Spu2State
        {
            std::mutex mutex;
            std::vector<uint8_t> sram;
            std::array<Spu2Voice, kTotalVoices> voices{};
            std::array<Spu2Core, kNumCores> cores{};
            std::array<Spu2AutoDma, kNumCores> autoDma{};
            const uint8_t *iopRam = nullptr;
            uint64_t transCount = 0u;
            uint64_t blockTransCount = 0u;
            uint64_t konCount = 0u;
            std::array<uint64_t, 32> ordCounts{};
            bool initialized = false;

            Spu2State()
                : sram(kSpu2SramSize, 0u)
            {
            }

            void resetLocked()
            {
                if (sram.size() != kSpu2SramSize)
                    sram.assign(kSpu2SramSize, 0u);
                else
                    std::fill(sram.begin(), sram.end(), uint8_t{0});
                voices = {};
                cores = {};
                autoDma = {};
                transCount = 0u;
                blockTransCount = 0u;
                konCount = 0u;
                initialized = true;
            }
        };

        Spu2State &spu2()
        {
            static Spu2State s_spu2;
            return s_spu2;
        }

        float decodeSpu2Volume(uint16_t raw)
        {
            if (raw & 0x8000u)
            {
                // Sweep mode — approximate with full volume.
                return 1.0f;
            }
            // 15-bit signed: 0x0000..0x3FFF => 0..+1.0, 0x4000..0x7FFF => -1.0..0
            int16_t signed15 = static_cast<int16_t>(raw << 1) >> 1;
            return static_cast<float>(signed15) / 16384.0f;
        }

        void decodeAdpcmBlock(const uint8_t *sram, Spu2Voice &v)
        {
            static constexpr int32_t kFilter0[5] = {0, 60, 115, 98, 122};
            static constexpr int32_t kFilter1[5] = {0, 0, -52, -55, -60};

            const uint32_t addr = v.blockAddr & ~0xFu & kSpu2SramMask;
            const uint8_t *blk = sram + addr;
            uint32_t shift = blk[0] & 0x0Fu;
            if (shift > 12u)
                shift = 9u;
            uint32_t filter = (blk[0] >> 4u) & 0x07u;
            if (filter > 4u)
                filter = 4u;
            v.blockFlags = blk[1];

            if (v.blockFlags & 0x04u) // LOOP_START
            {
                v.lsa = addr;
            }

            const int32_t f0 = kFilter0[filter];
            const int32_t f1 = kFilter1[filter];
            int32_t s1 = v.hist1;
            int32_t s2 = v.hist2;

            for (int i = 0; i < 14; ++i)
            {
                const uint8_t byte = blk[2 + i];
                const int32_t nib0 = static_cast<int32_t>(static_cast<int16_t>((byte & 0x0Fu) << 12)) >> shift;
                int32_t sample0 = nib0 + ((s1 * f0 + s2 * f1 + 32) >> 6);
                sample0 = std::clamp(sample0, -32768, 32767);
                s2 = s1;
                s1 = sample0;
                v.decoded[i * 2] = static_cast<int16_t>(sample0);

                const int32_t nib1 = static_cast<int32_t>(static_cast<int16_t>((byte & 0xF0u) << 8)) >> shift;
                int32_t sample1 = nib1 + ((s1 * f0 + s2 * f1 + 32) >> 6);
                sample1 = std::clamp(sample1, -32768, 32767);
                s2 = s1;
                s1 = sample1;
                v.decoded[i * 2 + 1] = static_cast<int16_t>(sample1);
            }

            v.hist1 = s1;
            v.hist2 = s2;
            v.sampleIdx = 0u;
        }

        class LibSdService final : public IopService
        {
        public:
            explicit LibSdService(IopHost &host)
                : m_host(host)
            {
            }

            [[nodiscard]] std::string_view name() const override
            {
                return "libsd";
            }

            [[nodiscard]] std::span<const uint32_t> sids() const override
            {
                return kSids;
            }

            [[nodiscard]] std::span<const std::string_view> moduleAliases() const override
            {
                return kModuleAliases;
            }

            void reset() override
            {
                resetSpu2();
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                if (request.sid != kLibSdSid)
                {
                    return {};
                }

                m_host.audioCommand(request.sid,
                                    request.function,
                                    request.send,
                                    request.receive);

                RpcResult result;
                result.handled = true;
                result.resultAddress = request.receive.address;
                return result;
            }

        private:
            inline static constexpr std::array<uint32_t, 1> kSids{kLibSdSid};
            inline static constexpr std::array<std::string_view, 1> kModuleAliases{"libsd"};

            IopHost &m_host;
        };
    }

    void resetSpu2()
    {
        auto &s = spu2();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.resetLocked();
        s.iopRam = nullptr;
    }

    void saveSpu2State(std::vector<uint8_t> &out)
    {
        auto &s = spu2();
        std::lock_guard<std::mutex> lock(s.mutex);
        auto appendBytes = [&](const void *src, size_t n)
        {
            const auto *p = static_cast<const uint8_t *>(src);
            out.insert(out.end(), p, p + n);
        };
        auto appendPod = [&](const auto &v) { appendBytes(&v, sizeof(v)); };

        constexpr uint32_t kSpu2Magic = 0x32555053u; // "SPU2"
        constexpr uint32_t kSpu2Version = 1u;
        appendPod(kSpu2Magic);
        appendPod(kSpu2Version);
        const uint8_t initByte = s.initialized ? 1u : 0u;
        appendPod(initByte);
        appendPod(s.transCount);
        appendPod(s.blockTransCount);
        appendPod(s.konCount);
        if (s.sram.size() != kSpu2SramSize)
            s.sram.resize(kSpu2SramSize, 0u);
        const uint32_t sramSize = static_cast<uint32_t>(s.sram.size());
        appendPod(sramSize);
        appendBytes(s.sram.data(), sramSize);
        appendPod(s.voices);
        appendPod(s.cores);
        appendPod(s.autoDma);
    }

    bool loadSpu2State(const uint8_t *&cur, const uint8_t *end, const uint8_t *iopRam)
    {
        auto readBytes = [&](void *dst, size_t n) -> bool
        {
            if (static_cast<size_t>(end - cur) < n)
                return false;
            std::memcpy(dst, cur, n);
            cur += n;
            return true;
        };
        auto readPod = [&](auto &v) -> bool { return readBytes(&v, sizeof(v)); };

        uint32_t magic = 0u;
        uint32_t version = 0u;
        uint8_t initByte = 0u;
        uint64_t transCount = 0u;
        uint64_t blockTransCount = 0u;
        uint64_t konCount = 0u;
        uint32_t sramSize = 0u;
        if (!readPod(magic) || magic != 0x32555053u ||
            !readPod(version) || version != 1u ||
            !readPod(initByte) ||
            !readPod(transCount) ||
            !readPod(blockTransCount) ||
            !readPod(konCount) ||
            !readPod(sramSize) || sramSize != kSpu2SramSize)
        {
            return false;
        }

        std::vector<uint8_t> loadedSram(kSpu2SramSize, 0u);
        std::array<Spu2Voice, kTotalVoices> loadedVoices{};
        std::array<Spu2Core, kNumCores> loadedCores{};
        std::array<Spu2AutoDma, kNumCores> loadedAutoDma{};
        if (!readBytes(loadedSram.data(), kSpu2SramSize) ||
            !readPod(loadedVoices) ||
            !readPod(loadedCores) ||
            !readPod(loadedAutoDma))
        {
            return false;
        }

        auto &s = spu2();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.sram.swap(loadedSram);
        s.voices = loadedVoices;
        s.cores = loadedCores;
        s.autoDma = loadedAutoDma;
        s.iopRam = iopRam;
        s.transCount = transCount;
        s.blockTransCount = blockTransCount;
        s.konCount = konCount;
        s.initialized = (initByte != 0u);
        return true;
    }

    void muteSpu2OnLegacyLoad(const uint8_t *iopRam)
    {
        auto &s = spu2();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.iopRam = iopRam;
        for (auto &v : s.voices)
        {
            v.active = false;
            v.releasing = false;
            v.envGain = 0.0f;
        }
        for (auto &ad : s.autoDma)
        {
            ad.active = false;
            ad.irqPending = false;
        }
    }

    bool dispatchLibSdImport(uint16_t ordinal, IopCpuState &cpu, IopMemory &memory)
    {
        auto setV0 = [&](uint32_t v)
        {
            cpu.gpr[2] = v;
        };
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const uint32_t a3 = cpu.gpr[7];

        auto &s = spu2();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.iopRam = memory.ram().data();
        if (ordinal < s.ordCounts.size())
            ++s.ordCounts[ordinal];

        switch (ordinal)
        {
        case 4: // sceSdInit(flag)
            s.resetLocked();
            setV0(0u);
            return true;

        case 5: // sceSdSetParam(entry, value)
        {
            const uint16_t entry = static_cast<uint16_t>(a0);
            const uint16_t value = static_cast<uint16_t>(a1);
            const uint32_t core = entry & 1u;
            const uint32_t voice = (entry >> 1u) & 0x1Fu;
            const uint16_t reg = entry & 0xFF00u;
            if (reg <= 0x0700u && voice < kVoicesPerCore)
            {
                Spu2Voice &v = s.voices[core * kVoicesPerCore + voice];
                switch (reg)
                {
                case 0x0000u: v.volL = value; break;
                case 0x0100u: v.volR = value; break;
                case 0x0200u: v.pitch = value & 0x3FFFu; break;
                case 0x0300u: v.adsr1 = value; break;
                case 0x0400u: v.adsr2 = value; break;
                default: break;
                }
            }
            else
            {
                Spu2Core &c = s.cores[core];
                switch (reg)
                {
                case 0x0800u: c.mmix = value; break;
                case 0x0900u: c.mvolL = value; break;
                case 0x0A00u: c.mvolR = value; break;
                case 0x0B00u: c.evolL = value; break;
                case 0x0C00u: c.evolR = value; break;
                case 0x0D00u: c.avolL = value; break;
                case 0x0E00u: c.avolR = value; break;
                case 0x0F00u: c.bvolL = value; break;
                case 0x1000u: c.bvolR = value; break;
                default: break;
                }
            }
            setV0(0u);
            return true;
        }

        case 6: // sceSdGetParam(entry)
        {
            const uint16_t entry = static_cast<uint16_t>(a0);
            const uint32_t core = entry & 1u;
            const uint32_t voice = (entry >> 1u) & 0x1Fu;
            const uint16_t reg = entry & 0xFF00u;
            uint16_t ret = 0u;
            if (reg <= 0x0700u && voice < kVoicesPerCore)
            {
                const Spu2Voice &v = s.voices[core * kVoicesPerCore + voice];
                switch (reg)
                {
                case 0x0000u: ret = v.volL; break;
                case 0x0100u: ret = v.volR; break;
                case 0x0200u: ret = v.pitch; break;
                case 0x0300u: ret = v.adsr1; break;
                case 0x0400u: ret = v.adsr2; break;
                case 0x0500u: ret = v.active ? static_cast<uint16_t>(v.envGain * 32767.0f) : 0u; break;
                case 0x0600u: ret = v.volL; break;
                case 0x0700u: ret = v.volR; break;
                default: break;
                }
            }
            else
            {
                const Spu2Core &c = s.cores[core];
                switch (reg)
                {
                case 0x0800u: ret = c.mmix; break;
                case 0x0900u: ret = c.mvolL; break;
                case 0x0A00u: ret = c.mvolR; break;
                case 0x0B00u: ret = c.evolL; break;
                case 0x0C00u: ret = c.evolR; break;
                case 0x0D00u: ret = c.avolL; break;
                case 0x0E00u: ret = c.avolR; break;
                case 0x0F00u: ret = c.bvolL; break;
                case 0x1000u: ret = c.bvolR; break;
                case 0x1100u: ret = c.mvolL; break;
                case 0x1200u: ret = c.mvolR; break;
                default: break;
                }
            }
            setV0(ret);
            return true;
        }

        case 7: // sceSdSetSwitch(entry, value)
        {
            const uint16_t entry = static_cast<uint16_t>(a0);
            const uint32_t core = entry & 1u;
            const uint16_t reg = entry & 0xFF00u;
            Spu2Core &c = s.cores[core];
            switch (reg)
            {
            case 0x1300u: c.pmon = a1; break;
            case 0x1400u: c.non = a1; break;
            case 0x1500u: // SD_S_KON
                if (a1 != 0u)
                {
                    for (uint32_t vi = 0u; vi < kVoicesPerCore; ++vi)
                    {
                        if ((a1 & (1u << vi)) != 0u)
                        {
                            Spu2Voice &v = s.voices[core * kVoicesPerCore + vi];
                            v.blockAddr = v.ssa & ~0xFu & kSpu2SramMask;
                            v.hist1 = 0;
                            v.hist2 = 0;
                            v.prevSample = 0;
                            v.sampleIdx = 28u;
                            v.phase = 0u;
                            v.active = true;
                            v.releasing = false;
                            v.envGain = 1.0f;
                            c.endx &= ~(1u << vi);
                            ++s.konCount;
                        }
                    }
                }
                break;
            case 0x1600u: // SD_S_KOFF
                for (uint32_t vi = 0u; vi < kVoicesPerCore; ++vi)
                {
                    if ((a1 & (1u << vi)) != 0u)
                    {
                        Spu2Voice &v = s.voices[core * kVoicesPerCore + vi];
                        v.releasing = true;
                    }
                }
                break;
            case 0x1700u: c.endx = a1; break;
            case 0x1800u: c.vmixL = a1; break;
            case 0x1900u: c.vmixEL = a1; break;
            case 0x1A00u: c.vmixR = a1; break;
            case 0x1B00u: c.vmixER = a1; break;
            default: break;
            }
            setV0(0u);
            return true;
        }

        case 8: // sceSdGetSwitch(entry)
        {
            const uint16_t entry = static_cast<uint16_t>(a0);
            const uint32_t core = entry & 1u;
            const uint16_t reg = entry & 0xFF00u;
            const Spu2Core &c = s.cores[core];
            uint32_t ret = 0u;
            switch (reg)
            {
            case 0x1300u: ret = c.pmon; break;
            case 0x1400u: ret = c.non; break;
            case 0x1700u: ret = c.endx; break;
            case 0x1800u: ret = c.vmixL; break;
            case 0x1900u: ret = c.vmixEL; break;
            case 0x1A00u: ret = c.vmixR; break;
            case 0x1B00u: ret = c.vmixER; break;
            default: break;
            }
            setV0(ret);
            return true;
        }

        case 9: // sceSdSetAddr(entry, value)
        {
            const uint16_t entry = static_cast<uint16_t>(a0);
            const uint32_t core = entry & 1u;
            const uint32_t voice = (entry >> 1u) & 0x1Fu;
            const uint16_t reg = entry & 0xFF00u;
            if (reg == 0x2000u && voice < kVoicesPerCore)
            {
                Spu2Voice &v = s.voices[core * kVoicesPerCore + voice];
                v.ssa = a1 & kSpu2SramMask;
                if (!v.active)
                    v.blockAddr = v.ssa & ~0xFu & kSpu2SramMask;
            }
            else if (reg == 0x2100u && voice < kVoicesPerCore)
            {
                Spu2Voice &v = s.voices[core * kVoicesPerCore + voice];
                v.lsa = a1 & kSpu2SramMask;
                if (!v.active)
                    v.blockAddr = v.lsa & ~0xFu & kSpu2SramMask;
            }
            else if (reg == 0x1C00u) s.cores[core].esa = a1 & kSpu2SramMask;
            else if (reg == 0x1D00u) s.cores[core].eea = a1 & kSpu2SramMask;
            else if (reg == 0x1E00u) s.cores[core].tsa = a1 & kSpu2SramMask;
            else if (reg == 0x1F00u) s.cores[core].irqa = a1 & kSpu2SramMask;
            setV0(0u);
            return true;
        }

        case 10: // sceSdGetAddr(entry)
        {
            const uint16_t entry = static_cast<uint16_t>(a0);
            const uint32_t core = entry & 1u;
            const uint32_t voice = (entry >> 1u) & 0x1Fu;
            const uint16_t reg = entry & 0xFF00u;
            uint32_t ret = 0u;
            if (voice < kVoicesPerCore)
            {
                const Spu2Voice &v = s.voices[core * kVoicesPerCore + voice];
                if (reg == 0x2000u) ret = v.ssa;
                else if (reg == 0x2100u) ret = v.lsa;
                else if (reg == 0x2200u) ret = v.blockAddr; // SD_VA_NAX
            }
            if (reg == 0x1C00u) ret = s.cores[core].esa;
            else if (reg == 0x1D00u) ret = s.cores[core].eea;
            else if (reg == 0x1E00u) ret = s.cores[core].tsa;
            else if (reg == 0x1F00u) ret = s.cores[core].irqa;
            setV0(ret);
            return true;
        }

        case 11: // sceSdSetCoreAttr(entry, value)
        {
            const uint32_t core = a0 & 1u;
            const uint32_t attr = (a0 >> 1u) & 0xFu;
            s.cores[core].coreAttr[attr] = static_cast<uint16_t>(a1);
            setV0(0u);
            return true;
        }

        case 12: // sceSdGetCoreAttr(entry)
        {
            const uint32_t core = a0 & 1u;
            const uint32_t attr = (a0 >> 1u) & 0xFu;
            setV0(s.cores[core].coreAttr[attr]);
            return true;
        }

        case 17: // sceSdVoiceTrans(channel, mode, m_addr, s_addr, size)
        {
            const uint16_t mode = static_cast<uint16_t>(a1);
            const uint32_t mAddr = a2;
            const uint32_t sAddr = a3 & kSpu2SramMask;
            const uint32_t size = memory.read32(cpu.gpr[29] + 16u);
            if (size > 0u && size <= kSpu2SramSize && mAddr != 0u)
            {
                if ((mode & 0x03u) == 0u) // SD_TRANS_MODE_WRITE (IOP -> SPU2 SRAM)
                {
                    std::vector<uint8_t> tmp(size);
                    if (memory.readRam(mAddr, tmp.data(), size))
                    {
                        for (uint32_t i = 0u; i < size; ++i)
                        {
                            s.sram[(sAddr + i) & kSpu2SramMask] = tmp[i];
                        }
                        ++s.transCount;
                    }
                }
                else // SD_TRANS_MODE_READ (SPU2 SRAM -> IOP)
                {
                    std::vector<uint8_t> tmp(size);
                    for (uint32_t i = 0u; i < size; ++i)
                    {
                        tmp[i] = s.sram[(sAddr + i) & kSpu2SramMask];
                    }
                    (void)memory.writeRam(mAddr, tmp.data(), size);
                }
            }
            setV0(size);
            return true;
        }

        case 18: // sceSdBlockTrans(channel, mode, m_addr, size, ...)
        {
            const uint32_t ch = a0 & 1u;
            const uint16_t mode = static_cast<uint16_t>(a1);
            const uint32_t mAddr = a2;
            const uint32_t size = a3;
            const uint16_t dir = mode & 0x03u;
            Spu2AutoDma &adma = s.autoDma[ch];
            if (dir == 2u) // SD_TRANS_MODE_STOP
            {
                adma.active = false;
                adma.irqPending = false;
                setV0(0u);
                return true;
            }
            if (dir == 0u && mAddr != 0u && size >= 1024u) // SD_TRANS_MODE_WRITE
            {
                adma.active = true;
                adma.loop = (mode & 0x10u) != 0u;
                adma.iopAddr = IopMemory::physicalAddress(mAddr);
                adma.size = size & ~1023u;
                adma.framePos = 0u;
                adma.currentHalf = 0u;
                adma.irqPending = false;
                ++s.blockTransCount;
            }
            setV0(size);
            return true;
        }

        case 19: // sceSdVoiceTransStatus(channel, flag)
            setV0(1u); // Always completed
            return true;

        case 20: // sceSdBlockTransStatus(channel, flag)
        {
            const uint32_t ch = a0 & 1u;
            const Spu2AutoDma &adma = s.autoDma[ch];
            const uint32_t curAddr = adma.active ? (adma.iopAddr + adma.framePos * 4u) : 0u;
            setV0((adma.currentHalf << 24u) | (curAddr & 0x00FFFFFFu));
            return true;
        }
        case 21: // sceSdSetTransCallback
        case 22: // sceSdSetIRQCallback
        case 23: // sceSdSetEffectAttr
        case 24: // sceSdGetEffectAttr
        case 25: // sceSdClearEffectWorkArea
        case 26: // sceSdSetTransIntrHandler
        case 27: // sceSdSetSpu2IntrHandler
            setV0(0u);
            return true;

        default:
            setV0(0u);
            return true;
        }
    }

    bool pollSpu2AutoDmaIrq(uint32_t channel)
    {
        auto &s = spu2();
        std::lock_guard<std::mutex> lock(s.mutex);
        Spu2AutoDma &adma = s.autoDma[channel & 1u];
        if (!adma.irqPending)
            return false;
        adma.irqPending = false;
        return true;
    }

    std::unique_ptr<IopService> createLibSdService(IopHost &host)
    {
        return std::make_unique<LibSdService>(host);
    }
}

namespace
{
    std::atomic<uint64_t> g_dualsenseVoiceMask{0ull};
    std::atomic<float> g_dualsenseVolumeGain{3.7f};
    std::atomic<uint64_t> g_voiceNoteVoiceMask{0ull};
    std::atomic<float> g_voiceNoteVolumeGain{3.7f};
}

extern "C" void ps2Spu2SetDualSenseVoiceMask(uint64_t mask)
{
    g_dualsenseVoiceMask.store(mask, std::memory_order_relaxed);
}

extern "C" void ps2Spu2SetDualSenseVolume(float gain)
{
    g_dualsenseVolumeGain.store(std::clamp(gain, 0.0f, 20.0f), std::memory_order_relaxed);
}

extern "C" void ps2Spu2SetVoiceNoteVoiceMask(uint64_t mask)
{
    g_voiceNoteVoiceMask.store(mask, std::memory_order_relaxed);
}

extern "C" void ps2Spu2SetVoiceNoteVolume(float gain)
{
    g_voiceNoteVolumeGain.store(std::clamp(gain, 0.0f, 20.0f), std::memory_order_relaxed);
}

extern "C" void ps2Spu2MixIntoSplit3(int16_t *outMainStereo, int16_t *outDualSenseStereo, int16_t *outVoiceNoteStereo, unsigned int frames)
{
    if (!outMainStereo || frames == 0u)
        return;

    if (outDualSenseStereo)
        std::memset(outDualSenseStereo, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));
    if (outVoiceNoteStereo)
        std::memset(outVoiceNoteStereo, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));

    using namespace ps2x::iop::detail;
    auto &s = spu2();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.initialized)
        return;

    const uint64_t dsMask = outDualSenseStereo ? g_dualsenseVoiceMask.load(std::memory_order_relaxed) : 0ull;
    const uint64_t vnMask = outVoiceNoteStereo ? g_voiceNoteVoiceMask.load(std::memory_order_relaxed) : 0ull;

    const float coreVolL[2] = {
        decodeSpu2Volume(s.cores[0].mvolL),
        decodeSpu2Volume(s.cores[1].mvolL),
    };
    const float coreVolR[2] = {
        decodeSpu2Volume(s.cores[0].mvolR),
        decodeSpu2Volume(s.cores[1].mvolR),
    };

    for (unsigned int f = 0u; f < frames; ++f)
    {
        float mixL = 0.0f;
        float mixR = 0.0f;
        float dsMixL = 0.0f;
        float dsMixR = 0.0f;
        float vnMixL = 0.0f;
        float vnMixR = 0.0f;

        for (uint32_t idx = 0u; idx < kTotalVoices; ++idx)
        {
            Spu2Voice &v = s.voices[idx];
            if (!v.active)
                continue;

            const uint32_t core = idx / kVoicesPerCore;
            const uint32_t vi = idx % kVoicesPerCore;

            if (v.sampleIdx >= 28u)
            {
                decodeAdpcmBlock(s.sram.data(), v);
            }

            const int16_t curSample = v.decoded[v.sampleIdx];
            const float frac = static_cast<float>(v.phase & 0xFFFu) / 4096.0f;
            const float sample = static_cast<float>(v.prevSample) * (1.0f - frac) +
                                 static_cast<float>(curSample) * frac;

            const float gainL = decodeSpu2Volume(v.volL) * coreVolL[core] * v.envGain;
            const float gainR = decodeSpu2Volume(v.volR) * coreVolR[core] * v.envGain;
            if (outDualSenseStereo && ((dsMask >> idx) & 1ull) != 0ull)
            {
                dsMixL += sample * gainL;
                dsMixR += sample * gainR;
            }
            else if (outVoiceNoteStereo && ((vnMask >> idx) & 1ull) != 0ull)
            {
                vnMixL += sample * gainL;
                vnMixR += sample * gainR;
            }
            else
            {
                mixL += sample * gainL;
                mixR += sample * gainR;
            }

            if (v.releasing)
            {
                v.envGain -= 1.0f / 64.0f;
                if (v.envGain <= 0.0f)
                {
                    v.envGain = 0.0f;
                    v.active = false;
                    v.releasing = false;
                    v.blockAddr = v.lsa & ~0xFu & kSpu2SramMask;
                    s.cores[core].endx |= (1u << vi);
                    continue;
                }
            }

            const uint32_t step = v.pitch;
            v.phase += step;
            while (v.phase >= 0x1000u)
            {
                v.phase -= 0x1000u;
                v.prevSample = v.decoded[v.sampleIdx];
                ++v.sampleIdx;
                if (v.sampleIdx >= 28u)
                {
                    if (v.blockFlags & 0x01u) // LOOP_END
                    {
                        s.cores[core].endx |= (1u << vi);
                        if (v.blockFlags & 0x02u) // LOOP_REPEAT
                        {
                            v.blockAddr = v.lsa & ~0xFu & kSpu2SramMask;
                        }
                        else
                        {
                            v.active = false;
                            v.blockAddr = v.lsa & ~0xFu & kSpu2SramMask;
                            break;
                        }
                    }
                    else
                    {
                        v.blockAddr = (v.blockAddr + 16u) & kSpu2SramMask;
                    }
                    decodeAdpcmBlock(s.sram.data(), v);
                }
            }
        }

        // Mix active SPU2 AutoDMA channels (512B L + 512B R interleaved 16-bit PCM @ 48kHz).
        if (s.iopRam != nullptr)
        {
            for (uint32_t ch = 0u; ch < kNumCores; ++ch)
            {
                Spu2AutoDma &adma = s.autoDma[ch];
                if (!adma.active || adma.size < 1024u)
                    continue;
                const uint32_t totalFrames = adma.size / 4u;
                const uint32_t halfFrames = totalFrames / 2u;
                if (adma.framePos >= totalFrames)
                {
                    if (adma.loop)
                        adma.framePos = 0u;
                    else
                    {
                        adma.active = false;
                        continue;
                    }
                }
                const uint32_t blockIndex = adma.framePos / 256u;
                const uint32_t sampleInBlock = adma.framePos % 256u;
                const uint32_t blockOffset = adma.iopAddr + blockIndex * 1024u;
                if (blockOffset + 1024u <= IopMemory::RamSize)
                {
                    int16_t sL = 0;
                    int16_t sR = 0;
                    std::memcpy(&sL, s.iopRam + blockOffset + sampleInBlock * 2u, 2u);
                    std::memcpy(&sR, s.iopRam + blockOffset + 512u + sampleInBlock * 2u, 2u);
                    const float bL = static_cast<float>(s.cores[ch].bvolL & 0x7FFFu) / 32767.0f;
                    const float bR = static_cast<float>(s.cores[ch].bvolR & 0x7FFFu) / 32767.0f;
                    mixL += static_cast<float>(sL) * bL * coreVolL[ch];
                    mixR += static_cast<float>(sR) * bR * coreVolR[ch];
                }
                ++adma.framePos;
                if (adma.framePos == halfFrames)
                {
                    adma.currentHalf = 1u;
                    adma.irqPending = true;
                }
                else if (adma.framePos >= totalFrames)
                {
                    adma.currentHalf = 0u;
                    adma.irqPending = true;
                    if (adma.loop)
                        adma.framePos = 0u;
                    else
                        adma.active = false;
                }
            }
        }

        const int32_t outL = std::clamp(static_cast<int32_t>(outMainStereo[f * 2u]) + static_cast<int32_t>(mixL), -32768, 32767);
        const int32_t outR = std::clamp(static_cast<int32_t>(outMainStereo[f * 2u + 1u]) + static_cast<int32_t>(mixR), -32768, 32767);
        outMainStereo[f * 2u] = static_cast<int16_t>(outL);
        outMainStereo[f * 2u + 1u] = static_cast<int16_t>(outR);

        if (outDualSenseStereo)
        {
            const float dsBoost = g_dualsenseVolumeGain.load(std::memory_order_relaxed);
            auto softClamp16 = [dsBoost](float v) -> int16_t {
                if (dsBoost > 2.0f || v > 24000.0f || v < -24000.0f)
                {
                    v = std::tanh(v / 32768.0f) * 32767.0f;
                }
                return static_cast<int16_t>(std::clamp(static_cast<int32_t>(v), -32768, 32767));
            };
            outDualSenseStereo[f * 2u] = softClamp16(dsMixL * dsBoost);
            outDualSenseStereo[f * 2u + 1u] = softClamp16(dsMixR * dsBoost);
        }
        if (outVoiceNoteStereo)
        {
            const float vnBoost = g_voiceNoteVolumeGain.load(std::memory_order_relaxed);
            auto softClamp16 = [vnBoost](float v) -> int16_t {
                if (vnBoost > 2.0f || v > 24000.0f || v < -24000.0f)
                {
                    v = std::tanh(v / 32768.0f) * 32767.0f;
                }
                return static_cast<int16_t>(std::clamp(static_cast<int32_t>(v), -32768, 32767));
            };
            outVoiceNoteStereo[f * 2u] = softClamp16(vnMixL * vnBoost);
            outVoiceNoteStereo[f * 2u + 1u] = softClamp16(vnMixR * vnBoost);
        }
    }
}

extern "C" void ps2Spu2MixIntoSplit(int16_t *outMainStereo, int16_t *outDualSenseStereo, unsigned int frames)
{
    ps2Spu2MixIntoSplit3(outMainStereo, outDualSenseStereo, nullptr, frames);
}

extern "C" void ps2Spu2MixInto(int16_t *outStereo, unsigned int frames)
{
    ps2Spu2MixIntoSplit3(outStereo, nullptr, nullptr, frames);
}
