#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "ps2_vu1_detail.h"
#include "../ps2_state_serialize.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfenv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <immintrin.h>
#include <limits>
#include <mutex>
#include <ps2_log.h>
#include <unordered_map>
#include <vector>

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define PS2X_VU1_X64_JIT 1
#endif

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    struct Vu1FastSidecar
    {
        const VU1Interpreter *owner = nullptr;
        uint32_t flagMask = 0u;
        uint32_t efuMask = 0u;
        uint32_t storeMask = 0u;
        uint32_t vfMask = 0u;
        uint32_t viMask = 0u;
        uint32_t accMask = 0u;
        bool codeReadsMac = true;
        bool codeReadsStatus = true;
        bool codeReadsClip = true;
    };

    static thread_local Vu1FastSidecar s_vuSidecars[8]{};

    static inline Vu1FastSidecar &vuSidecar(const VU1Interpreter *self)
    {
        if (s_vuSidecars[0].owner == self)
            return s_vuSidecars[0];
        if (s_vuSidecars[1].owner == self)
            return s_vuSidecars[1];
        for (auto &sc : s_vuSidecars)
        {
            if (sc.owner == self)
                return sc;
        }
        for (auto &sc : s_vuSidecars)
        {
            if (sc.owner == nullptr)
            {
                sc.owner = self;
                return sc;
            }
        }
        s_vuSidecars[7] = {};
        s_vuSidecars[7].owner = self;
        return s_vuSidecars[7];
    }

    static inline float fastNormOp(float value)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t exp = bits & 0x7F800000u;
        if (exp != 0u && exp != 0x7F800000u)
            return value;
        bits = (exp == 0u) ? (bits & 0x80000000u) : ((bits & 0x80000000u) | 0x7F7FFFFFu);
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    enum FastUpperOp : uint8_t
    {
        FU_NOP = 0,
        FU_ADDbc, FU_SUBbc, FU_MADDbc, FU_MSUBbc, FU_MAXbc, FU_MINIbc, FU_MULbc,
        FU_MULq, FU_MAXi, FU_MULi, FU_MINIi,
        FU_ADDq, FU_MADDq, FU_ADDi, FU_MADDi,
        FU_SUBq, FU_MSUBq, FU_SUBi, FU_MSUBi,
        FU_ADD, FU_MADD, FU_MUL, FU_MAX, FU_SUB, FU_MSUB, FU_OPMSUB, FU_MINI,
        FU_ADDAbc, FU_SUBAbc, FU_MADDAbc, FU_MSUBAbc, FU_MULAbc,
        FU_ITOF0, FU_ITOF4, FU_ITOF12, FU_ITOF15,
        FU_FTOI0, FU_FTOI4, FU_FTOI12, FU_FTOI15,
        FU_MULAq, FU_ABS, FU_MULAi, FU_CLIP,
        FU_ADDAq, FU_MADDAq, FU_ADDAi, FU_MADDAi,
        FU_SUBAq, FU_MSUBAq, FU_SUBAi, FU_MSUBAi,
        FU_ADDA, FU_MADDA, FU_MULA, FU_SUBA, FU_MSUBA, FU_OPMULA,
        FU_FALLBACK
    };

    enum FastLowerOp : uint8_t
    {
        FL_NOP = 0,
        FL_IBIT,
        FL_LQ, FL_SQ, FL_ILW, FL_ISW,
        FL_IADDIU, FL_ISUBIU,
        FL_FCEQ, FL_FCSET, FL_FCAND, FL_FCOR, FL_FCGET,
        FL_FMEQ, FL_FMAND, FL_FMOR,
        FL_B, FL_BAL, FL_JR, FL_JALR,
        FL_IBEQ, FL_IBNE, FL_IBLTZ, FL_IBGTZ, FL_IBLEZ, FL_IBGEZ,
        FL_IADD, FL_ISUB, FL_IADDI, FL_IAND, FL_IOR,
        FL_MOVE, FL_MR32, FL_LQI, FL_SQI, FL_LQD, FL_SQD,
        FL_DIV, FL_SQRT, FL_RSQRT, FL_WAITQ,
        FL_MTIR, FL_MFIR, FL_ILWR, FL_ISWR,
        FL_MFP, FL_WAITP,
        FL_XTOP, FL_XITOP, FL_XGKICK,
        FL_FALLBACK
    };

    struct FastVuPair
    {
        uint32_t upper = 0;
        uint32_t lower = 0;
        uint8_t uOp = FU_NOP;
        uint8_t uDest = 0;
        uint8_t uFs = 0;
        uint8_t uFt = 0;
        uint8_t uFd = 0;
        uint8_t uBc = 0;
        uint8_t lOp = FL_NOP;
        uint8_t lDest = 0;
        uint8_t lR1 = 0; // viS / vfS
        uint8_t lR2 = 0; // viT / vfT
        uint8_t lR3 = 0; // viD
        uint8_t shadowReg = 0;
        uint8_t writtenVi = 0;
        uint8_t flags = 0; // bit0=eBit, bit1=dBit, bit2=tBit, bit3=delaysBranch, bit4=isBranch, bit5=reserved, bit6=needMac, bit7=fdiv/efuWait
        uint8_t preStall = 0; // static VF/ACC/VI pipeline stall cycles before executing this pair
        int16_t lImm = 0;
    };

    static thread_local FastVuPair s_vu1FastCache[2048]{};
    static thread_local const VU1Interpreter *s_vu1FastCacheOwner = nullptr;

    static void decodeFastPair(FastVuPair &fp, uint32_t upper, uint32_t lower,
                               uint8_t shadowReg, uint16_t viWriteMask,
                               bool delaysBranch, bool isBranch, bool reserved)
    {
        fp = {};
        fp.upper = upper;
        fp.lower = lower;
        fp.shadowReg = shadowReg;
        fp.writtenVi = (viWriteMask & 0xFFFEu) ? static_cast<uint8_t>(std::countr_zero(static_cast<uint32_t>(viWriteMask & 0xFFFEu))) : 0u;
        fp.flags = ((upper & 0x40000000u) ? 1u : 0u) |
                   ((upper & 0x10000000u) ? 2u : 0u) |
                   ((upper & 0x08000000u) ? 4u : 0u) |
                   (delaysBranch ? 8u : 0u) |
                   (isBranch ? 16u : 0u) |
                   (reserved ? 32u : 0u);

        // Decode upper
        const uint8_t uop = static_cast<uint8_t>(upper & 0x3Fu);
        fp.uDest = DEST(upper);
        fp.uFs = FS(upper);
        fp.uFt = FT(upper);
        fp.uFd = FD(upper);
        fp.uBc = uop & 3u;
        if (uop <= 0x03u) fp.uOp = FU_ADDbc;
        else if (uop <= 0x07u) fp.uOp = FU_SUBbc;
        else if (uop <= 0x0Bu) fp.uOp = FU_MADDbc;
        else if (uop <= 0x0Fu) fp.uOp = FU_MSUBbc;
        else if (uop <= 0x13u) fp.uOp = FU_MAXbc;
        else if (uop <= 0x17u) fp.uOp = FU_MINIbc;
        else if (uop <= 0x1Bu) fp.uOp = FU_MULbc;
        else if (uop <= 0x2Fu)
        {
            static constexpr FastUpperOp kMap[20] = {
                FU_MULq, FU_MAXi, FU_MULi, FU_MINIi,
                FU_ADDq, FU_MADDq, FU_ADDi, FU_MADDi,
                FU_SUBq, FU_MSUBq, FU_SUBi, FU_MSUBi,
                FU_ADD, FU_MADD, FU_MUL, FU_MAX,
                FU_SUB, FU_MSUB, FU_OPMSUB, FU_MINI
            };
            fp.uOp = kMap[uop - 0x1Cu];
        }
        else if (uop >= 0x3Cu)
        {
            const uint8_t sp = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
            fp.uBc = sp & 3u;
            if (sp <= 0x03u) fp.uOp = FU_ADDAbc;
            else if (sp <= 0x07u) fp.uOp = FU_SUBAbc;
            else if (sp <= 0x0Bu) fp.uOp = FU_MADDAbc;
            else if (sp <= 0x0Fu) fp.uOp = FU_MSUBAbc;
            else if (sp >= 0x18u && sp <= 0x1Bu) fp.uOp = FU_MULAbc;
            else
            {
                switch (sp)
                {
                case 0x10: fp.uOp = FU_ITOF0; break;
                case 0x11: fp.uOp = FU_ITOF4; break;
                case 0x12: fp.uOp = FU_ITOF12; break;
                case 0x13: fp.uOp = FU_ITOF15; break;
                case 0x14: fp.uOp = FU_FTOI0; break;
                case 0x15: fp.uOp = FU_FTOI4; break;
                case 0x16: fp.uOp = FU_FTOI12; break;
                case 0x17: fp.uOp = FU_FTOI15; break;
                case 0x1C: fp.uOp = FU_MULAq; break;
                case 0x1D: fp.uOp = FU_ABS; break;
                case 0x1E: fp.uOp = FU_MULAi; break;
                case 0x1F: fp.uOp = FU_CLIP; break;
                case 0x20: fp.uOp = FU_ADDAq; break;
                case 0x21: fp.uOp = FU_MADDAq; break;
                case 0x22: fp.uOp = FU_ADDAi; break;
                case 0x23: fp.uOp = FU_MADDAi; break;
                case 0x24: fp.uOp = FU_SUBAq; break;
                case 0x25: fp.uOp = FU_MSUBAq; break;
                case 0x26: fp.uOp = FU_SUBAi; break;
                case 0x27: fp.uOp = FU_MSUBAi; break;
                case 0x28: fp.uOp = FU_ADDA; break;
                case 0x29: fp.uOp = FU_MADDA; break;
                case 0x2A: fp.uOp = FU_MULA; break;
                case 0x2C: fp.uOp = FU_SUBA; break;
                case 0x2D: fp.uOp = FU_MSUBA; break;
                case 0x2E: fp.uOp = FU_OPMULA; break;
                case 0x2F:
                case 0x30: fp.uOp = FU_NOP; break;
                default: fp.uOp = FU_FALLBACK; break;
                }
            }
        }
        else
        {
            fp.uOp = FU_FALLBACK;
        }

        // Decode lower
        if (upper & 0x80000000u)
        {
            fp.lOp = FL_IBIT;
            return;
        }
        if (lower == 0u || lower == 0x8000033Cu)
        {
            fp.lOp = FL_NOP;
            return;
        }
        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        fp.lDest = static_cast<uint8_t>((lower >> 21) & 0xFu);
        fp.lImm = IMM11(lower);
        switch (opHi)
        {
        case 0x00: fp.lOp = FL_LQ; fp.lR1 = VIS(lower); fp.lR2 = FT(lower); return;
        case 0x01: fp.lOp = FL_SQ; fp.lR1 = FS(lower); fp.lR2 = VIT(lower); return;
        case 0x04: fp.lOp = FL_ILW; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x05: fp.lOp = FL_ISW; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x08: fp.lOp = FL_IADDIU; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lImm = static_cast<int16_t>((lower & 0x7FFu) | ((lower >> 10) & 0x7800u)); return;
        case 0x09: fp.lOp = FL_ISUBIU; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lImm = static_cast<int16_t>((lower & 0x7FFu) | ((lower >> 10) & 0x7800u)); return;
        case 0x10: fp.lOp = FL_FCEQ; return;
        case 0x11: fp.lOp = FL_FCSET; return;
        case 0x12: fp.lOp = FL_FCAND; return;
        case 0x13: fp.lOp = FL_FCOR; return;
        case 0x18: fp.lOp = FL_FMEQ; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x1A: fp.lOp = FL_FMAND; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x1B: fp.lOp = FL_FMOR; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x1C: fp.lOp = FL_FCGET; fp.lR2 = VIT(lower); return;
        case 0x20: fp.lOp = FL_B; return;
        case 0x21: fp.lOp = FL_BAL; fp.lR2 = VIT(lower); return;
        case 0x24: fp.lOp = FL_JR; fp.lR1 = VIS(lower); return;
        case 0x25: fp.lOp = FL_JALR; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x28: fp.lOp = FL_IBEQ; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x29: fp.lOp = FL_IBNE; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
        case 0x2C: fp.lOp = FL_IBLTZ; fp.lR1 = VIS(lower); return;
        case 0x2D: fp.lOp = FL_IBGTZ; fp.lR1 = VIS(lower); return;
        case 0x2E: fp.lOp = FL_IBLEZ; fp.lR1 = VIS(lower); return;
        case 0x2F: fp.lOp = FL_IBGEZ; fp.lR1 = VIS(lower); return;
        case 0x40:
        {
            const uint8_t funct = static_cast<uint8_t>(lower & 0x3Fu);
            switch (funct)
            {
            case 0x30: fp.lOp = FL_IADD; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lR3 = VID(lower); return;
            case 0x31: fp.lOp = FL_ISUB; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lR3 = VID(lower); return;
            case 0x32: fp.lOp = FL_IADDI; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lImm = static_cast<int16_t>((static_cast<int32_t>((lower >> 6) & 0x1Fu) << 27) >> 27); return;
            case 0x34: fp.lOp = FL_IAND; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lR3 = VID(lower); return;
            case 0x35: fp.lOp = FL_IOR; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); fp.lR3 = VID(lower); return;
            case 0x3C: case 0x3D: case 0x3E: case 0x3F:
            {
                const uint8_t f2 = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
                switch (f2)
                {
                case 0x30: fp.lOp = FL_MOVE; fp.lR1 = FS(lower); fp.lR2 = FT(lower); return;
                case 0x31: fp.lOp = FL_MR32; fp.lR1 = FS(lower); fp.lR2 = FT(lower); return;
                case 0x34: fp.lOp = FL_LQI; fp.lR1 = VIS(lower); fp.lR2 = FT(lower); return;
                case 0x35: fp.lOp = FL_SQI; fp.lR1 = FS(lower); fp.lR2 = VIT(lower); return;
                case 0x36: fp.lOp = FL_LQD; fp.lR1 = VIS(lower); fp.lR2 = FT(lower); return;
                case 0x37: fp.lOp = FL_SQD; fp.lR1 = FS(lower); fp.lR2 = VIT(lower); return;
                case 0x38: fp.lOp = FL_DIV; fp.lR1 = FS(lower); fp.lR2 = FT(lower); fp.lR3 = static_cast<uint8_t>((lower >> 21) & 0xFu); fp.flags |= 0x80u; return;
                case 0x39: fp.lOp = FL_SQRT; fp.lR2 = FT(lower); fp.lR3 = static_cast<uint8_t>((lower >> 23) & 0x3u); fp.flags |= 0x80u; return;
                case 0x3A: fp.lOp = FL_RSQRT; fp.lR1 = FS(lower); fp.lR2 = FT(lower); fp.lR3 = static_cast<uint8_t>((lower >> 21) & 0xFu); fp.flags |= 0x80u; return;
                case 0x3B: fp.lOp = FL_WAITQ; fp.flags |= 0x80u; return;
                case 0x3C: fp.lOp = FL_MTIR; fp.lR1 = FS(lower); fp.lR2 = VIT(lower); fp.lR3 = static_cast<uint8_t>((lower >> 21) & 3u); return;
                case 0x3D: fp.lOp = FL_MFIR; fp.lR1 = VIS(lower); fp.lR2 = FT(lower); return;
                case 0x3E: fp.lOp = FL_ILWR; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
                case 0x3F: fp.lOp = FL_ISWR; fp.lR1 = VIS(lower); fp.lR2 = VIT(lower); return;
                case 0x64: fp.lOp = FL_MFP; fp.lR2 = FT(lower); return;
                case 0x68: fp.lOp = FL_XTOP; fp.lR2 = VIT(lower); return;
                case 0x69: fp.lOp = FL_XITOP; fp.lR2 = VIT(lower); return;
                case 0x6C: fp.lOp = FL_XGKICK; fp.lR1 = VIS(lower); return;
                case 0x7B: fp.lOp = FL_WAITP; fp.flags |= 0x80u; return;
                case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
                case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D:
                    fp.lOp = FL_FALLBACK; fp.flags |= 0x80u; return;
                default: fp.lOp = FL_FALLBACK; return;
                }
            }
            default: fp.lOp = FL_FALLBACK; return;
            }
        }
        default: fp.lOp = FL_FALLBACK; return;
        }
    }

    alignas(16) static constexpr uint32_t kDestMaskU32[16][4] = {
        {0u, 0u, 0u, 0u}, {0u, 0u, 0u, ~0u}, {0u, 0u, ~0u, 0u}, {0u, 0u, ~0u, ~0u},
        {0u, ~0u, 0u, 0u}, {0u, ~0u, 0u, ~0u}, {0u, ~0u, ~0u, 0u}, {0u, ~0u, ~0u, ~0u},
        {~0u, 0u, 0u, 0u}, {~0u, 0u, 0u, ~0u}, {~0u, 0u, ~0u, 0u}, {~0u, 0u, ~0u, ~0u},
        {~0u, ~0u, 0u, 0u}, {~0u, ~0u, 0u, ~0u}, {~0u, ~0u, ~0u, 0u}, {~0u, ~0u, ~0u, ~0u},
    };

    static inline void storeMaskPs(float *dst, __m128 val, uint8_t dest)
    {
        if (dest == 0xFu)
        {
            _mm_storeu_ps(dst, val);
            return;
        }
        const __m128 mask = _mm_load_ps(reinterpret_cast<const float *>(kDestMaskU32[dest & 0xFu]));
        const __m128 cur = _mm_loadu_ps(dst);
        _mm_storeu_ps(dst, _mm_or_ps(_mm_and_ps(val, mask), _mm_andnot_ps(mask, cur)));
    }

    static inline __m128 clampVuPs(__m128 v)
    {
        const __m128 maxV = _mm_set1_ps(3.4028234663852886e+38f);
        const __m128 minV = _mm_set1_ps(-3.4028234663852886e+38f);
        return _mm_max_ps(_mm_min_ps(v, maxV), minV);
    }

    static inline int32_t fastVuFtoi(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= 2147483647.0) return 2147483647;
        if (scaled <= -2147483648.0) return -2147483647 - 1;
        return static_cast<int32_t>(scaled);
    }

#ifdef PS2X_VU1_X64_JIT
    struct alignas(16) Vu1JitConsts
    {
        float maxVal[4] = {3.4028234663852886e+38f, 3.4028234663852886e+38f, 3.4028234663852886e+38f, 3.4028234663852886e+38f};
        float minVal[4] = {-3.4028234663852886e+38f, -3.4028234663852886e+38f, -3.4028234663852886e+38f, -3.4028234663852886e+38f};
        uint32_t signClear[4] = {0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu};
        float itof4[4] = {1.0f / 16.0f, 1.0f / 16.0f, 1.0f / 16.0f, 1.0f / 16.0f};
        float itof12[4] = {1.0f / 4096.0f, 1.0f / 4096.0f, 1.0f / 4096.0f, 1.0f / 4096.0f};
        float itof15[4] = {1.0f / 32768.0f, 1.0f / 32768.0f, 1.0f / 32768.0f, 1.0f / 32768.0f};
        float ftoi4[4] = {16.0f, 16.0f, 16.0f, 16.0f};
        float ftoi12[4] = {4096.0f, 4096.0f, 4096.0f, 4096.0f};
        float ftoi15[4] = {32768.0f, 32768.0f, 32768.0f, 32768.0f};
        float ftoiMax[4] = {2147483520.0f, 2147483520.0f, 2147483520.0f, 2147483520.0f};
        float ftoiMin[4] = {-2147483648.0f, -2147483648.0f, -2147483648.0f, -2147483648.0f};
        uint32_t destMask[16][4] = {
            {0u, 0u, 0u, 0u}, {0u, 0u, 0u, ~0u}, {0u, 0u, ~0u, 0u}, {0u, 0u, ~0u, ~0u},
            {0u, ~0u, 0u, 0u}, {0u, ~0u, 0u, ~0u}, {0u, ~0u, ~0u, 0u}, {0u, ~0u, ~0u, ~0u},
            {~0u, 0u, 0u, 0u}, {~0u, 0u, 0u, ~0u}, {~0u, 0u, ~0u, 0u}, {~0u, 0u, ~0u, ~0u},
            {~0u, ~0u, 0u, 0u}, {~0u, ~0u, 0u, ~0u}, {~0u, ~0u, ~0u, 0u}, {~0u, ~0u, ~0u, ~0u},
        };
        alignas(16) float zeroVal[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        alignas(16) uint32_t signBitMask[4] = {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u};
        uint8_t bitRev4[16] = {0u, 8u, 4u, 12u, 2u, 10u, 6u, 14u, 1u, 9u, 5u, 13u, 3u, 11u, 7u, 15u};
        // Mutable per-block scratch/handoff area (single-threaded EE/VU1 execution, accessed via R9)
        float outPendingQ = 0.0f;
        uint32_t workingClip = 0u;
        int32_t outDelayedViVal = 0;
        uint32_t clipPipe[4]{};
        uint32_t macPipe[4]{};
    };
    static thread_local Vu1JitConsts s_vu1JitConsts{};

    using Vu1JitBlockFn = uint32_t (*)(VU1State *state, uint8_t *vuData, uint32_t dataMask, Vu1JitConsts *consts);
    using Vu1JitLoopFn = uint64_t (*)(VU1State *state, uint8_t *vuData, uint32_t dataMask, Vu1JitConsts *consts, uint32_t maxIters);

    static constexpr uint16_t kJitReadsQ = 1u;
    static constexpr uint16_t kJitReadsFlags = 2u;
    static constexpr uint16_t kJitStartsWithBranch = 4u;
    static constexpr uint16_t kJitSelfLoop = 8u;
    static constexpr uint16_t kJitNeedsCleanFdiv = 16u;
    static constexpr uint16_t kJitWritesMac = 32u;
    static constexpr uint16_t kJitWritesClip = 64u;
    static constexpr uint16_t kJitHasFcset = 128u;
    static constexpr uint16_t kJitHasLeadingWaitq = 256u;

    struct Vu1JitBlock
    {
        Vu1JitBlockFn fn = nullptr;
        uint16_t len = 0u;
        uint16_t cycles = 0u; // exact cycle duration including static preStall cycles
        uint16_t flags = 0u;
        uint8_t compiled = 0u; // 0=uncompiled, 1=compiled (fn may be nullptr if len==0)
        uint8_t firstQRead = 0xFFu;
        uint8_t lastQRead = 0xFFu;
        uint8_t firstFdivIdx = 0xFFu;
        uint8_t outPendingQRem = 0u;
        uint8_t firstMacRead = 0xFFu;
        uint8_t lastMacRead = 0xFFu;
        uint8_t firstClipRead = 0xFFu;
        uint8_t lastClipRead = 0xFFu;
        uint8_t outMacMask = 0u;   // bit (d-1) set if macPipe[(len + d - 4) & 3] commits at m_cycle_after + d (d=1..3)
        uint8_t outClipMask = 0u;  // bit (d-1) set if clipPipe[(len + d - 4) & 3] commits at m_cycle_after + d (d=1..3)
        uint8_t stallsFdiv = 0u;   // 1 if an internal WAITQ/back-to-back DIV stalls cycles inside block
        uint8_t outDelayedViReg = 0u; // non-zero if delay slot writes a branch-delayed VI for the next instruction
        uint8_t fastChainable = 0u;   // 1 if block can chain in the tight clean-state inner loop
    };

    struct Vu1ProgramCacheSlot
    {
        uint64_t hash = 0u;
        uint32_t codeSize = 0u;
        uint64_t lruTick = 0u;
        bool valid = false;
        bool readsMac = true;
        bool readsStatus = true;
        bool readsClip = true;
        FastVuPair fastCache[2048]{};
        Vu1JitBlock jitBlocks[2048]{};
    };

    static constexpr size_t kVu1JitArenaSize = 32u * 1024u * 1024u;
    static constexpr size_t kVu1ProgCacheSlots = 64u;
    static std::mutex s_vu1JitCompileMutex;
    static uint8_t *s_vu1JitArena = nullptr;
    static size_t s_vu1JitArenaPos = 0u;
    static Vu1ProgramCacheSlot s_vu1ProgCache[kVu1ProgCacheSlots]{};
    static uint64_t s_vu1ProgCacheLru = 0u;
    static thread_local FastVuPair *s_activeFastCache = s_vu1FastCache;
    static thread_local Vu1JitBlock *s_activeJitBlocks = nullptr;
    static thread_local std::vector<uint8_t> *t_vu1XgkickCapture = nullptr;
    static thread_local uint32_t t_vu1XgkickCount = 0u;

    static void ensureVu1JitArena()
    {
        if (!s_vu1JitArena)
            s_vu1JitArena = static_cast<uint8_t *>(VirtualAlloc(nullptr, kVu1JitArenaSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    }

    static void resetAllVu1ProgCaches()
    {
        ensureVu1JitArena();
        s_vu1JitArenaPos = 0u;
        for (auto &slot : s_vu1ProgCache)
        {
            slot.valid = false;
            std::memset(slot.jitBlocks, 0, sizeof(slot.jitBlocks));
        }
    }

    static uint64_t hashVu1Code(const uint8_t *vuCode, uint32_t codeSize)
    {
        uint64_t h = 14695981039346656037ull;
        const uint32_t qwords = codeSize >> 3u;
        const uint64_t *p = reinterpret_cast<const uint64_t *>(vuCode);
        for (uint32_t i = 0; i < qwords; ++i)
        {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h ? h : 1ull;
    }

    struct X64Emit
    {
        uint8_t *buf = nullptr;
        size_t pos = 0u;
        size_t cap = 0u;
        bool overflow = false;

        void b(uint8_t v)
        {
            if (pos < cap) buf[pos++] = v;
            else overflow = true;
        }
        void u32(uint32_t v)
        {
            if (pos + 4u <= cap) { std::memcpy(buf + pos, &v, 4u); pos += 4u; }
            else overflow = true;
        }
        void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }

        void rex(bool w, uint8_t reg, uint8_t rm)
        {
            const uint8_t r = static_cast<uint8_t>((w ? 8u : 0u) | ((reg >> 3) << 2) | (rm >> 3));
            if (r != 0u) b(static_cast<uint8_t>(0x40u | r));
        }

        void modRmDisp(uint8_t reg, uint8_t base, int32_t disp)
        {
            const uint8_t r = reg & 7u;
            const uint8_t m = base & 7u;
            if (disp == 0 && m != 5u)
            {
                b(static_cast<uint8_t>((r << 3) | m));
            }
            else if (disp >= -128 && disp <= 127)
            {
                b(static_cast<uint8_t>(0x40u | (r << 3) | m));
                b(static_cast<uint8_t>(static_cast<int8_t>(disp)));
            }
            else
            {
                b(static_cast<uint8_t>(0x80u | (r << 3) | m));
                i32(disp);
            }
        }

        void sseMem(uint8_t op, uint8_t xmm, uint8_t base, int32_t disp, uint8_t prefix = 0u)
        {
            if (prefix) b(prefix);
            rex(false, xmm, base);
            b(0x0Fu);
            b(op);
            modRmDisp(xmm, base, disp);
        }

        void sseReg(uint8_t op, uint8_t dst, uint8_t src, uint8_t prefix = 0u)
        {
            if (prefix) b(prefix);
            rex(false, dst, src);
            b(0x0Fu);
            b(op);
            b(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
        }

        void shufps(uint8_t dst, uint8_t src, uint8_t imm)
        {
            sseReg(0xC6u, dst, src);
            b(imm);
        }

        void movupsLoad(uint8_t xmm, uint8_t base, int32_t disp) { sseMem(0x10u, xmm, base, disp); }
        void movupsStore(uint8_t base, int32_t disp, uint8_t xmm) { sseMem(0x11u, xmm, base, disp); }
        void movapsLoad(uint8_t xmm, uint8_t base, int32_t disp) { sseMem(0x28u, xmm, base, disp); }
        void movssBroadcast(uint8_t xmm, uint8_t base, int32_t disp)
        {
            sseMem(0x10u, xmm, base, disp, 0xF3u);
            shufps(xmm, xmm, 0x00u);
        }

        // 128-bit VEX AVX/FMA3 helpers (xmm0..7, base=rcx(1), zero AVX-SSE transition penalty)
        void vbroadcastss(uint8_t xmm, int32_t disp)
        {
            b(0xC4u); b(0xE2u); b(0x79u); b(0x18u);
            modRmDisp(xmm, 1u, disp);
        }
        void vmulpsMem(uint8_t dst, uint8_t src1, int32_t disp)
        {
            b(0xC5u); b(static_cast<uint8_t>(0x80u | ((~src1 & 0xFu) << 3))); b(0x59u);
            modRmDisp(dst, 1u, disp);
        }
        void vexPsMem(uint8_t op, uint8_t dst, uint8_t src1, int32_t disp)
        {
            b(0xC5u); b(static_cast<uint8_t>(0x80u | ((~src1 & 0xFu) << 3))); b(op);
            modRmDisp(dst, 1u, disp);
        }
        void vfmadd231psMem(uint8_t dst, uint8_t src1, int32_t disp)
        {
            b(0xC4u); b(0xE2u); b(static_cast<uint8_t>(((~src1 & 0xFu) << 3) | 0x01u)); b(0xB8u);
            modRmDisp(dst, 1u, disp);
        }
        void vfmadd231psReg(uint8_t dst, uint8_t src1, uint8_t src2)
        {
            b(0xC4u); b(0xE2u); b(static_cast<uint8_t>(((~src1 & 0xFu) << 3) | 0x01u)); b(0xB8u);
            b(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src2 & 7u)));
        }
        void vfnmadd231psMem(uint8_t dst, uint8_t src1, int32_t disp)
        {
            b(0xC4u); b(0xE2u); b(static_cast<uint8_t>(((~src1 & 0xFu) << 3) | 0x01u)); b(0xBCu);
            modRmDisp(dst, 1u, disp);
        }
        void vfnmadd231psReg(uint8_t dst, uint8_t src1, uint8_t src2)
        {
            b(0xC4u); b(0xE2u); b(static_cast<uint8_t>(((~src1 & 0xFu) << 3) | 0x01u)); b(0xBCu);
            b(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src2 & 7u)));
        }

        void clampVu(uint8_t xmm)
        {
            // R9 = consts; +0 = maxVal, +16 = minVal
            sseMem(0x5Du, xmm, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, maxVal))); // minps
            sseMem(0x5Fu, xmm, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, minVal))); // maxps
        }

        void storeMaskState(int32_t stateOff, uint8_t srcXmm, uint8_t dest)
        {
            if (dest == 0u) return;
            if (dest == 0xFu)
            {
                movupsStore(1u, stateOff, srcXmm);
                return;
            }
            if (dest == 0x8u)
            {
                // .x only -> movss [rcx + stateOff], srcXmm (F3 0F 11 /r)
                sseMem(0x11u, srcXmm, 1u, stateOff, 0xF3u);
                return;
            }
            if (dest == 0xCu)
            {
                // .xy only -> movlps [rcx + stateOff], srcXmm (0F 13 /r)
                sseMem(0x13u, srcXmm, 1u, stateOff);
                return;
            }
            if (dest == 0x3u)
            {
                // .zw only -> movhps [rcx + stateOff + 8], srcXmm (0F 17 /r)
                sseMem(0x17u, srcXmm, 1u, stateOff + 8);
                return;
            }
            // SSE4.1 blendps srcXmm, xmm5, keepOldMask (66 0F 3A 0C /r ib)
            movupsLoad(5u, 1u, stateOff);
            const uint8_t keepOld =
                static_cast<uint8_t>(((dest & 8u) ? 0u : 1u) |
                                     ((dest & 4u) ? 0u : 2u) |
                                     ((dest & 2u) ? 0u : 4u) |
                                     ((dest & 1u) ? 0u : 8u));
            b(0x66u);
            rex(false, srcXmm, 5u);
            b(0x0Fu); b(0x3Au); b(0x0Cu);
            b(static_cast<uint8_t>(0xC0u | ((srcXmm & 7u) << 3) | (5u & 7u)));
            b(keepOld);
            movupsStore(1u, stateOff, srcXmm);
        }

        void movEaxState(int32_t off) { b(0x8Bu); modRmDisp(0u, 1u, off); }
        void movStateEax(int32_t off) { b(0x89u); modRmDisp(0u, 1u, off); }
        void movEaxR9(int32_t off) { b(0x41u); b(0x8Bu); modRmDisp(0u, 9u, off); }
        void movR9Eax(int32_t off) { b(0x41u); b(0x89u); modRmDisp(0u, 9u, off); }
        void movzxEaxBitRev4()
        {
            // movzx eax, byte ptr [r9 + rax + offsetof(Vu1JitConsts, bitRev4)]
            b(0x41u); b(0x0Fu); b(0xB6u); b(0x84u); b(0x01u);
            i32(static_cast<int32_t>(offsetof(Vu1JitConsts, bitRev4)));
        }
        void movsxEaxAx() { b(0x0Fu); b(0xBFu); b(0xC0u); }
        void shlEax4AndR8d() { b(0xC1u); b(0xE0u); b(0x04u); b(0x44u); b(0x21u); b(0xC0u); }
        void addEaxImm(int32_t imm)
        {
            if (imm == 0) return;
            if (imm >= -128 && imm <= 127) { b(0x83u); b(0xC0u); b(static_cast<uint8_t>(static_cast<int8_t>(imm))); }
            else { b(0x05u); i32(imm); }
        }
    };

    static bool isJittableUpper(uint8_t uOp)
    {
        return uOp != FU_FALLBACK;
    }

    static bool lowerReadsMac(uint8_t lOp)
    {
        return lOp == FL_FMAND || lOp == FL_FMEQ || lOp == FL_FMOR;
    }

    static bool lowerReadsClip(uint8_t lOp)
    {
        return lOp == FL_FCAND || lOp == FL_FCEQ || lOp == FL_FCOR || lOp == FL_FCGET;
    }

    static bool lowerReadsFlags(uint8_t lOp)
    {
        return lowerReadsMac(lOp) || lowerReadsClip(lOp);
    }

    static bool isJittableFdivOp(uint8_t lOp)
    {
        return lOp == FL_DIV || lOp == FL_SQRT || lOp == FL_RSQRT || lOp == FL_WAITQ;
    }

    static bool isJittableLower(uint8_t lOp)
    {
        switch (lOp)
        {
        case FL_NOP:
        case FL_IBIT:
        case FL_LQ:
        case FL_SQ:
        case FL_LQI:
        case FL_SQI:
        case FL_LQD:
        case FL_SQD:
        case FL_MOVE:
        case FL_MR32:
        case FL_IADD:
        case FL_ISUB:
        case FL_IADDI:
        case FL_IADDIU:
        case FL_ISUBIU:
        case FL_IAND:
        case FL_IOR:
        case FL_ILW:
        case FL_ISW:
        case FL_ILWR:
        case FL_ISWR:
        case FL_MFP:
        case FL_MTIR:
        case FL_MFIR:
        case FL_XTOP:
        case FL_XITOP:
        case FL_FCSET:
        case FL_FCAND:
        case FL_FCEQ:
        case FL_FCOR:
        case FL_FCGET:
        case FL_FMAND:
        case FL_FMEQ:
        case FL_FMOR:
            return true;
        default:
            return false;
        }
    }

    struct JitAccState
    {
        bool loaded = false;
        bool dirty = false;
        uint8_t vfReg = 0u; // non-zero => xmm3 holds exact current value of vf[vfReg]
        bool vfCacheAllowed = true;
    };

    static void emitLoadVf(X64Emit &e, const JitAccState &acc, uint8_t dstXmm, uint8_t r)
    {
        if (r != 0u && r == acc.vfReg)
            e.sseReg(0x28u, dstXmm, 3u); // movaps dstXmm, xmm3
        else
            e.movupsLoad(dstXmm, 1u, static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(r) * 16);
    }

    static bool cpuHasAvx2Fma()
    {
        static const bool s_has = []() -> bool {
#if defined(_MSC_VER)
            int info[4]{};
            __cpuid(info, 1);
            const bool osxsave = (info[2] & (1 << 27)) != 0;
            const bool avx = (info[2] & (1 << 28)) != 0;
            const bool fma = (info[2] & (1 << 12)) != 0;
            if (!osxsave || !avx || !fma) return false;
            if ((_xgetbv(0) & 0x6ull) != 0x6ull) return false;
            __cpuidex(info, 7, 0);
            return (info[1] & (1 << 5)) != 0;
#elif defined(__x86_64__) || defined(_M_X64)
            return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#else
            return false;
#endif
        }();
        return s_has;
    }

    static void emitLoadVfBc(X64Emit &e, const JitAccState &acc, uint8_t dstXmm, uint8_t r, uint8_t bc)
    {
        if (r != 0u && r == acc.vfReg)
        {
            static constexpr uint8_t kBcImm[4] = {0x00u, 0x55u, 0xAAu, 0xFFu};
            e.sseReg(0x28u, dstXmm, 3u); // movaps dstXmm, xmm3
            e.shufps(dstXmm, dstXmm, kBcImm[bc & 3u]);
        }
        else if (cpuHasAvx2Fma())
        {
            e.vbroadcastss(dstXmm, static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(r) * 16 + static_cast<int32_t>(bc) * 4);
        }
        else
        {
            e.movssBroadcast(dstXmm, 1u, static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(r) * 16 + static_cast<int32_t>(bc) * 4);
        }
    }

    static void emitStoreVfState(X64Emit &e, JitAccState &acc, uint8_t r, uint8_t srcXmm, uint8_t dest)
    {
        if (r == 0u || dest == 0u) return;
        const int32_t off = static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(r) * 16;
        if (dest == 0xFu)
        {
            e.movupsStore(1u, off, srcXmm);
            if (acc.vfCacheAllowed)
            {
                if (srcXmm != 3u)
                    e.sseReg(0x28u, 3u, srcXmm); // movaps xmm3, srcXmm
                acc.vfReg = r;
            }
            else
            {
                acc.vfReg = 0u;
            }
        }
        else
        {
            e.storeMaskState(off, srcXmm, dest);
            if (acc.vfReg == r)
                acc.vfReg = 0u;
        }
    }

    static void emitFlushAcc(X64Emit &e, JitAccState &acc)
    {
        if (acc.dirty)
        {
            e.movupsStore(1u, static_cast<int32_t>(offsetof(VU1State, acc)), 2u);
            acc.dirty = false;
        }
    }

    static void emitEnsureAccLoaded(X64Emit &e, JitAccState &acc)
    {
        if (!acc.loaded)
        {
            e.movupsLoad(2u, 1u, static_cast<int32_t>(offsetof(VU1State, acc)));
            acc.loaded = true;
        }
    }

    static void emitStoreAccReg(X64Emit &e, JitAccState &acc, uint8_t srcXmm, uint8_t dest)
    {
        if (dest == 0u) return;
        if (dest == 0xFu)
        {
            if (srcXmm != 2u)
                e.sseReg(0x28u, 2u, srcXmm); // movaps xmm2, srcXmm
            acc.loaded = true;
            acc.dirty = true;
            return;
        }
        emitEnsureAccLoaded(e, acc);
        // SSE4.1 blendps xmm2, srcXmm, writeNewMask (bit i = 1 picks srcXmm lane i)
        const uint8_t takeNew =
            static_cast<uint8_t>(((dest & 8u) ? 1u : 0u) |
                                 ((dest & 4u) ? 2u : 0u) |
                                 ((dest & 2u) ? 4u : 0u) |
                                 ((dest & 1u) ? 8u : 0u));
        e.b(0x66u);
        e.rex(false, 2u, srcXmm);
        e.b(0x0Fu); e.b(0x3Au); e.b(0x0Cu);
        e.b(static_cast<uint8_t>(0xC0u | (2u << 3) | (srcXmm & 7u)));
        e.b(takeNew);
        acc.dirty = true;
    }

    static void emitJitUpper(X64Emit &e, const FastVuPair &fp, uint8_t pipeSlot, JitAccState &acc)
    {
        const uint8_t uOp = fp.uOp;
        if (uOp == FU_NOP) return;

        const auto vfOff = [](uint8_t r) -> int32_t { return static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(r) * 16; };
        const int32_t accOff = static_cast<int32_t>(offsetof(VU1State, acc));
        const int32_t qOff = static_cast<int32_t>(offsetof(VU1State, q));
        const int32_t iOff = static_cast<int32_t>(offsetof(VU1State, i));

        const int32_t fsOff = vfOff(fp.uFs);
        const int32_t ftOff = vfOff(fp.uFt);
        const int32_t ftBcOff = ftOff + static_cast<int32_t>(fp.uBc) * 4;
        const int32_t fdOff = vfOff(fp.uFd);

        if (uOp == FU_CLIP)
        {
            // limit = (wBits & 0x7F800000) ? (wBits & 0x7FFFFFFF) : 0x007FFFFF
            e.movEaxState(ftOff + 12);
            e.b(0x25u); e.u32(0x7FFFFFFFu);         // and eax, 0x7FFFFFFF
            e.b(0xA9u); e.u32(0x7F800000u);         // test eax, 0x7F800000
            e.b(0x75u); e.b(0x05u);                 // jnz +5
            e.b(0xB8u); e.u32(0x007FFFFFu);         // mov eax, 0x007FFFFF
            e.b(0x66u); e.b(0x0Fu); e.b(0x6Eu); e.b(0xC8u); // movd xmm1, eax
            e.shufps(1u, 1u, 0x00u);                // xmm1 = [limit, limit, limit, limit]

            e.movupsLoad(0u, 1u, fsOff);            // xmm0 = vf[fs]
            e.sseReg(0x28u, 4u, 0u);                // xmm4 = vf[fs]
            e.sseMem(0x57u, 4u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, signBitMask))); // xorps xmm4, signBitMask
            e.sseReg(0x66u, 0u, 1u, 0x66u);         // pcmpgtd xmm0, xmm1  (+x, +y, +z)
            e.sseReg(0x66u, 4u, 1u, 0x66u);         // pcmpgtd xmm4, xmm1  (-x, -y, -z)
            e.sseReg(0x28u, 5u, 0u);                // xmm5 = xmm0
            e.sseReg(0x62u, 0u, 4u, 0x66u);         // punpckldq xmm0, xmm4 (+x,-x,+y,-y)
            e.sseReg(0x6Au, 5u, 4u, 0x66u);         // punpckhdq xmm5, xmm4 (+z,-z,+w,-w)
            e.b(0x0Fu); e.b(0x50u); e.b(0xC0u);     // movmskps eax, xmm0
            e.b(0x89u); e.b(0x44u); e.b(0x24u); e.b(0x18u); // mov [rsp+24], eax
            e.b(0x0Fu); e.b(0x50u); e.b(0xC5u);     // movmskps eax, xmm5
            e.b(0x83u); e.b(0xE0u); e.b(0x03u);     // and eax, 3
            e.b(0xC1u); e.b(0xE0u); e.b(0x04u);     // shl eax, 4
            e.b(0x0Bu); e.b(0x44u); e.b(0x24u); e.b(0x18u); // or eax, [rsp+24]
            e.b(0x89u); e.b(0x44u); e.b(0x24u); e.b(0x18u); // mov [rsp+24], eax

            e.movEaxR9(static_cast<int32_t>(offsetof(Vu1JitConsts, workingClip)));
            e.b(0xC1u); e.b(0xE0u); e.b(0x06u);     // shl eax, 6
            e.b(0x0Bu); e.b(0x44u); e.b(0x24u); e.b(0x18u); // or eax, [rsp+24]
            e.b(0x25u); e.u32(0xFFFFFFu);           // and eax, 0xFFFFFF
            e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, workingClip)));
            e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, clipPipe)) + static_cast<int32_t>(pipeSlot & 3u) * 4);
            return;
        }

        const uint8_t dest = fp.uDest;
        const bool needMac = (fp.flags & 0x40u) != 0u;
        if (dest == 0u)
        {
            if (needMac)
            {
                e.b(0x31u); e.b(0xC0u); // xor eax, eax
                e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, macPipe)) + static_cast<int32_t>(pipeSlot & 3u) * 4);
            }
            return;
        }

        auto finishFmac = [&](uint8_t reg, int32_t dstOff, bool doStore)
        {
            if (needMac)
            {
                e.sseReg(0x28u, 5u, reg); // movaps xmm5, reg (save raw before clamp)
                e.clampVu(reg);
                // sBits = (bitRev4[movmskps(clamped)] & dest) << 4
                e.b(0x0Fu); e.b(0x50u); e.b(static_cast<uint8_t>(0xC0u | reg));
                e.movzxEaxBitRev4();
                e.b(0x83u); e.b(0xE0u); e.b(dest);
                e.b(0xC1u); e.b(0xE0u); e.b(0x04u);
                e.b(0x89u); e.b(0x44u); e.b(0x24u); e.b(0x18u); // mov [rsp+24], eax
                // zBits = bitRev4[movmskps(cmpeqps(clamped, zeroVal))] & dest
                e.sseReg(0x28u, 4u, reg);
                e.sseMem(0xC2u, 4u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, zeroVal))); e.b(0x00u);
                e.b(0x0Fu); e.b(0x50u); e.b(0xC4u); // movmskps eax, xmm4
                e.movzxEaxBitRev4();
                e.b(0x83u); e.b(0xE0u); e.b(dest);
                e.b(0x09u); e.b(0x44u); e.b(0x24u); e.b(0x18u); // or [rsp+24], eax
                // oBits = (bitRev4[movmskps(cmpltps(maxVal, andps(raw, signClear)))] & dest) << 12
                e.sseMem(0x54u, 5u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, signClear)));
                e.movapsLoad(4u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, maxVal)));
                e.sseReg(0xC2u, 4u, 5u); e.b(0x01u); // cmpltps xmm4, xmm5
                e.b(0x0Fu); e.b(0x50u); e.b(0xC4u); // movmskps eax, xmm4
                e.movzxEaxBitRev4();
                e.b(0x83u); e.b(0xE0u); e.b(dest);
                e.b(0xC1u); e.b(0xE0u); e.b(0x0Cu);
                e.b(0x0Bu); e.b(0x44u); e.b(0x24u); e.b(0x18u); // or eax, [rsp+24]
                e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, macPipe)) + static_cast<int32_t>(pipeSlot & 3u) * 4);
            }
            else
            {
                // Skip per-FMAC +/-FLT_MAX clamp when MAC flags are not observed:
                // finite 3D/lighting floats never overflow, and DIV/RSQRT/FTOI still clamp explicitly.
            }
            if (doStore)
            {
                if (dstOff == accOff)
                    emitStoreAccReg(e, acc, reg, dest);
                else
                    emitStoreVfState(e, acc, fp.uFd, reg, dest);
            }
        };

        const bool useFma = cpuHasAvx2Fma();
        switch (uOp)
        {
        case FU_MADDbc:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma)
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                emitEnsureAccLoaded(e, acc);
                e.sseReg(0x28u, 0u, 2u); // movaps xmm0, xmm2
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfmadd231psReg(0u, 1u, 3u);
                else e.vfmadd231psMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x58u, 0u, 2u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MADDAbc:
            if (useFma && !needMac && dest == 0xFu)
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                emitEnsureAccLoaded(e, acc);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfmadd231psReg(2u, 1u, 3u);
                else e.vfmadd231psMem(2u, 1u, fsOff);
                acc.dirty = true; return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x58u, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x58u, 0u, 2u); finishFmac(0u, accOff, true); return;
        case FU_MULAbc:
            if (!needMac && dest == 0xFu) {
                if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
                {
                    emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                    e.vmulpsMem(2u, 1u, fsOff);
                }
                else
                {
                    emitLoadVf(e, acc, 2u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 2u, 1u);
                }
                acc.loaded = true; acc.dirty = true; return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 0u, 1u);
            finishFmac(0u, accOff, true); return;
        case FU_MULbc:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                e.vmulpsMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 0u, 1u);
            finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_ADDbc:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                e.vexPsMem(0x58u, 0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x58u, 0u, 1u);
            finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_SUBbc:
            if (fp.uFd == 0u && !needMac) return;
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x5Cu, 0u, 1u);
            finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MSUBbc:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma)
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                emitEnsureAccLoaded(e, acc);
                e.sseReg(0x28u, 0u, 2u);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfnmadd231psReg(0u, 1u, 3u);
                else e.vfnmadd231psMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, fdOff, fp.uFd != 0u); return;
        case FU_MAXbc:
            if (fp.uFd == 0u) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                e.vexPsMem(0x5Fu, 0u, 1u, fsOff);
                emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x5Fu, 0u, 1u); emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
        case FU_MINIbc:
            if (fp.uFd == 0u) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                e.vexPsMem(0x5Du, 0u, 1u, fsOff);
                emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x5Du, 0u, 1u); emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
        case FU_MULq:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                e.vbroadcastss(1u, qOff);
                e.vmulpsMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x59u, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MULi:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                e.vbroadcastss(1u, iOff);
                e.vmulpsMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x59u, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MAXi:
            if (fp.uFd == 0u) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x5Fu, 0u, 1u); emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
        case FU_MINIi:
            if (fp.uFd == 0u) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x5Du, 0u, 1u); emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
        case FU_ADDq:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                e.vbroadcastss(1u, qOff);
                e.vexPsMem(0x58u, 0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MADDq:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma)
            {
                e.vbroadcastss(1u, qOff);
                emitEnsureAccLoaded(e, acc);
                e.sseReg(0x28u, 0u, 2u);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfmadd231psReg(0u, 1u, 3u);
                else e.vfmadd231psMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x58u, 0u, 2u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_ADDi:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFs != 0u && fp.uFs == acc.vfReg))
            {
                e.vbroadcastss(1u, iOff);
                e.vexPsMem(0x58u, 0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MADDi:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma)
            {
                e.vbroadcastss(1u, iOff);
                emitEnsureAccLoaded(e, acc);
                e.sseReg(0x28u, 0u, 2u);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfmadd231psReg(0u, 1u, 3u);
                else e.vfmadd231psMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x58u, 0u, 2u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_SUBq:
            if (fp.uFd == 0u && !needMac) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MSUBq:
            if (fp.uFd == 0u && !needMac) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, fdOff, fp.uFd != 0u); return;
        case FU_SUBi:
            if (fp.uFd == 0u && !needMac) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MSUBi:
            if (fp.uFd == 0u && !needMac) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, fdOff, fp.uFd != 0u); return;
        case FU_ADD:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFt != 0u && fp.uFt == acc.vfReg))
            {
                emitLoadVf(e, acc, 0u, fp.uFs);
                e.vexPsMem(0x58u, 0u, 0u, ftOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MADD:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma)
            {
                emitLoadVf(e, acc, 1u, fp.uFt);
                emitEnsureAccLoaded(e, acc);
                e.sseReg(0x28u, 0u, 2u);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfmadd231psReg(0u, 1u, 3u);
                else e.vfmadd231psMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x58u, 0u, 2u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MUL:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFt != 0u && fp.uFt == acc.vfReg))
            {
                emitLoadVf(e, acc, 0u, fp.uFs);
                e.vmulpsMem(0u, 0u, ftOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MAX:
            if (fp.uFd == 0u) return;
            if (useFma && !(fp.uFt != 0u && fp.uFt == acc.vfReg))
            {
                emitLoadVf(e, acc, 0u, fp.uFs);
                e.vexPsMem(0x5Fu, 0u, 0u, ftOff);
                emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x5Fu, 0u, 1u); emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
        case FU_SUB:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma && !(fp.uFt != 0u && fp.uFt == acc.vfReg))
            {
                emitLoadVf(e, acc, 0u, fp.uFs);
                e.vexPsMem(0x5Cu, 0u, 0u, ftOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, fdOff, fp.uFd != 0u); return;
        case FU_MSUB:
            if (fp.uFd == 0u && !needMac) return;
            if (useFma)
            {
                emitLoadVf(e, acc, 1u, fp.uFt);
                emitEnsureAccLoaded(e, acc);
                e.sseReg(0x28u, 0u, 2u);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfnmadd231psReg(0u, 1u, 3u);
                else e.vfnmadd231psMem(0u, 1u, fsOff);
                finishFmac(0u, fdOff, fp.uFd != 0u); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, fdOff, fp.uFd != 0u); return;
        case FU_MINI:
            if (fp.uFd == 0u) return;
            if (useFma && !(fp.uFt != 0u && fp.uFt == acc.vfReg))
            {
                emitLoadVf(e, acc, 0u, fp.uFs);
                e.vexPsMem(0x5Du, 0u, 0u, ftOff);
                emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x5Du, 0u, 1u); emitStoreVfState(e, acc, fp.uFd, 0u, dest); return;
        case FU_OPMSUB:
            if (fp.uFd == 0u && !needMac) return;
            emitLoadVf(e, acc, 0u, fp.uFs); e.shufps(0u, 0u, 0xC9u);
            emitLoadVf(e, acc, 1u, fp.uFt); e.shufps(1u, 1u, 0xD2u);
            e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc); e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, fdOff, fp.uFd != 0u); return;
        case FU_OPMULA:
            emitLoadVf(e, acc, 0u, fp.uFs); e.shufps(0u, 0u, 0xC9u);
            emitLoadVf(e, acc, 1u, fp.uFt); e.shufps(1u, 1u, 0xD2u);
            e.sseReg(0x59u, 0u, 1u);
            e.sseMem(0x54u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, destMask)) + 0xEu * 16);
            finishFmac(0u, accOff, true); return;
        case FU_ADDAbc:
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_SUBAbc:
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MSUBAbc:
            if (useFma && !needMac && dest == 0xFu)
            {
                emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc);
                emitEnsureAccLoaded(e, acc);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfnmadd231psReg(2u, 1u, 3u);
                else e.vfnmadd231psMem(2u, 1u, fsOff);
                acc.dirty = true; return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVfBc(e, acc, 1u, fp.uFt, fp.uBc); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x5Cu, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, accOff, true); return;
        case FU_ADDA:
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MADDA:
            if (useFma && !needMac && dest == 0xFu)
            {
                emitLoadVf(e, acc, 1u, fp.uFt);
                emitEnsureAccLoaded(e, acc);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfmadd231psReg(2u, 1u, 3u);
                else e.vfmadd231psMem(2u, 1u, fsOff);
                acc.dirty = true; return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x58u, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x58u, 0u, 2u); finishFmac(0u, accOff, true); return;
        case FU_MULA:
            if (!needMac && dest == 0xFu) {
                if (useFma && !(fp.uFt != 0u && fp.uFt == acc.vfReg))
                {
                    emitLoadVf(e, acc, 2u, fp.uFs);
                    e.vmulpsMem(2u, 2u, ftOff);
                }
                else
                {
                    emitLoadVf(e, acc, 2u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 2u, 1u);
                }
                acc.loaded = true; acc.dirty = true; return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_SUBA:
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MSUBA:
            if (useFma && !needMac && dest == 0xFu)
            {
                emitLoadVf(e, acc, 1u, fp.uFt);
                emitEnsureAccLoaded(e, acc);
                if (fp.uFs != 0u && fp.uFs == acc.vfReg) e.vfnmadd231psReg(2u, 1u, 3u);
                else e.vfnmadd231psMem(2u, 1u, fsOff);
                acc.dirty = true; return;
            }
            emitLoadVf(e, acc, 0u, fp.uFs); emitLoadVf(e, acc, 1u, fp.uFt); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x5Cu, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, accOff, true); return;
        case FU_MULAq:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x59u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MULAi:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x59u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_ADDAq:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MADDAq:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x58u, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x58u, 0u, 2u); finishFmac(0u, accOff, true); return;
        case FU_ADDAi:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x58u, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MADDAi:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x58u, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x58u, 0u, 2u); finishFmac(0u, accOff, true); return;
        case FU_SUBAq:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MSUBAq:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, qOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x5Cu, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, accOff, true); return;
        case FU_SUBAi:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x5Cu, 0u, 1u); finishFmac(0u, accOff, true); return;
        case FU_MSUBAi:
            emitLoadVf(e, acc, 0u, fp.uFs); e.movssBroadcast(1u, 1u, iOff); e.sseReg(0x59u, 0u, 1u);
            emitEnsureAccLoaded(e, acc);
            if (!needMac && dest == 0xFu) { e.sseReg(0x5Cu, 2u, 0u); acc.dirty = true; return; }
            e.sseReg(0x28u, 1u, 2u); e.sseReg(0x5Cu, 1u, 0u); finishFmac(1u, accOff, true); return;
        case FU_ABS:
            if (fp.uFt == 0u) return;
            emitLoadVf(e, acc, 0u, fp.uFs);
            e.sseMem(0x54u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, signClear)));
            emitStoreVfState(e, acc, fp.uFt, 0u, dest); return;
        case FU_ITOF0:
        case FU_ITOF4:
        case FU_ITOF12:
        case FU_ITOF15:
            if (fp.uFt == 0u) return;
            emitLoadVf(e, acc, 0u, fp.uFs);
            e.sseReg(0x5Bu, 0u, 0u); // cvtdq2ps xmm0, xmm0
            if (uOp == FU_ITOF4) e.sseMem(0x59u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, itof4)));
            else if (uOp == FU_ITOF12) e.sseMem(0x59u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, itof12)));
            else if (uOp == FU_ITOF15) e.sseMem(0x59u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, itof15)));
            emitStoreVfState(e, acc, fp.uFt, 0u, dest); return;
        case FU_FTOI0:
        case FU_FTOI4:
        case FU_FTOI12:
        case FU_FTOI15:
            if (fp.uFt == 0u) return;
            emitLoadVf(e, acc, 0u, fp.uFs);
            if (uOp == FU_FTOI4) e.sseMem(0x59u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, ftoi4)));
            else if (uOp == FU_FTOI12) e.sseMem(0x59u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, ftoi12)));
            else if (uOp == FU_FTOI15) e.sseMem(0x59u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, ftoi15)));
            e.sseMem(0x5Du, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, ftoiMax)));
            e.sseMem(0x5Fu, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, ftoiMin)));
            e.sseReg(0x5Bu, 0u, 0u, 0xF3u); // cvttps2dq xmm0, xmm0
            emitStoreVfState(e, acc, fp.uFt, 0u, dest); return;
        default:
            break;
        }
    }

    static void emitJitLower(X64Emit &e, const FastVuPair &fp, uint8_t pipeSlot, JitAccState &acc)
    {
        const uint8_t lOp = fp.lOp;
        if (lOp == FL_NOP) return;
        const auto vfOff = [](uint8_t r) -> int32_t { return static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(r) * 16; };
        const auto viOff = [](uint8_t r) -> int32_t { return static_cast<int32_t>(offsetof(VU1State, vi)) + static_cast<int32_t>(r) * 4; };

        auto emitStoreXmm0VuDataMask = [&](uint8_t dest)
        {
            if (dest == 0u) return;
            if (dest == 0xFu)
            {
                // movups [rdx + rax], xmm0
                e.b(0x0Fu); e.b(0x11u); e.b(0x04u); e.b(0x02u);
            }
            else
            {
                const int32_t maskOff = static_cast<int32_t>(offsetof(Vu1JitConsts, destMask)) + static_cast<int32_t>(dest & 0xFu) * 16;
                e.movapsLoad(4u, 9u, maskOff);
                // movups xmm5, [rdx + rax]
                e.b(0x0Fu); e.b(0x10u); e.b(0x2Cu); e.b(0x02u);
                e.sseReg(0x54u, 0u, 4u);
                e.sseReg(0x55u, 4u, 5u);
                e.sseReg(0x56u, 0u, 4u);
                // movups [rdx + rax], xmm0
                e.b(0x0Fu); e.b(0x11u); e.b(0x04u); e.b(0x02u);
            }
        };

        auto emitStoreVuDataMask = [&](uint8_t srcVf, uint8_t dest)
        {
            if (dest == 0u) return;
            emitLoadVf(e, acc, 0u, srcVf);
            emitStoreXmm0VuDataMask(dest);
        };

        switch (lOp)
        {
        case FL_IBIT:
        {
            float imm = 0.0f;
            std::memcpy(&imm, &fp.lower, 4);
            imm = fastNormOp(imm);
            uint32_t bits = 0u;
            std::memcpy(&bits, &imm, 4);
            e.b(0xC7u); e.modRmDisp(0u, 1u, static_cast<int32_t>(offsetof(VU1State, i))); e.u32(bits);
            return;
        }
        case FL_LQ:
            if (fp.lR2 == 0u || fp.lDest == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.addEaxImm(fp.lImm);
            e.shlEax4AndR8d();
            e.b(0x0Fu); e.b(0x10u); e.b(0x04u); e.b(0x02u); // movups xmm0, [rdx + rax]
            emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            return;
        case FL_SQ:
            if (fp.lDest == 0u) return;
            e.movEaxState(viOff(fp.lR2));
            e.addEaxImm(fp.lImm);
            e.shlEax4AndR8d();
            emitStoreVuDataMask(fp.lR1, fp.lDest);
            return;
        case FL_LQI:
            if (fp.lR2 != 0u && fp.lDest != 0u)
            {
                e.movEaxState(viOff(fp.lR1));
                e.shlEax4AndR8d();
                e.b(0x0Fu); e.b(0x10u); e.b(0x04u); e.b(0x02u);
                emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            }
            if (fp.lR1 != 0u)
            {
                e.movEaxState(viOff(fp.lR1));
                e.addEaxImm(1);
                e.movsxEaxAx();
                e.movStateEax(viOff(fp.lR1));
            }
            return;
        case FL_SQI:
            if (fp.lDest != 0u)
            {
                e.movEaxState(viOff(fp.lR2));
                e.shlEax4AndR8d();
                emitStoreVuDataMask(fp.lR1, fp.lDest);
            }
            if (fp.lR2 != 0u)
            {
                e.movEaxState(viOff(fp.lR2));
                e.addEaxImm(1);
                e.movsxEaxAx();
                e.movStateEax(viOff(fp.lR2));
            }
            return;
        case FL_LQD:
            if (fp.lR1 != 0u)
            {
                e.movEaxState(viOff(fp.lR1));
                e.addEaxImm(-1);
                e.movsxEaxAx();
                e.movStateEax(viOff(fp.lR1));
            }
            else if (fp.lR2 != 0u && fp.lDest != 0u)
            {
                e.movEaxState(viOff(0u));
            }
            if (fp.lR2 != 0u && fp.lDest != 0u)
            {
                e.shlEax4AndR8d();
                e.b(0x0Fu); e.b(0x10u); e.b(0x04u); e.b(0x02u);
                emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            }
            return;
        case FL_SQD:
            if (fp.lR2 != 0u)
            {
                e.movEaxState(viOff(fp.lR2));
                e.addEaxImm(-1);
                e.movsxEaxAx();
                e.movStateEax(viOff(fp.lR2));
            }
            else if (fp.lDest != 0u)
            {
                e.movEaxState(viOff(0u));
            }
            if (fp.lDest != 0u)
            {
                e.shlEax4AndR8d();
                emitStoreVuDataMask(fp.lR1, fp.lDest);
            }
            return;
        case FL_MOVE:
            if (fp.lR2 == 0u || fp.lDest == 0u) return;
            emitLoadVf(e, acc, 0u, fp.lR1);
            emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            return;
        case FL_MR32:
            if (fp.lR2 == 0u || fp.lDest == 0u) return;
            emitLoadVf(e, acc, 0u, fp.lR1);
            e.shufps(0u, 0u, 0x39u);
            emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            return;
        case FL_IADDI:
        case FL_IADDIU:
            if (fp.lR2 == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.addEaxImm(fp.lImm);
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_ISUBIU:
            if (fp.lR2 == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.addEaxImm(-static_cast<int32_t>(fp.lImm));
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_IADD:
            if (fp.lR3 == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.b(0x03u); e.modRmDisp(0u, 1u, viOff(fp.lR2)); // add eax, [rcx+off]
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR3));
            return;
        case FL_ISUB:
            if (fp.lR3 == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.b(0x2Bu); e.modRmDisp(0u, 1u, viOff(fp.lR2)); // sub eax, [rcx+off]
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR3));
            return;
        case FL_IAND:
            if (fp.lR3 == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.b(0x23u); e.modRmDisp(0u, 1u, viOff(fp.lR2)); // and eax, [rcx+off]
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR3));
            return;
        case FL_IOR:
            if (fp.lR3 == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.b(0x0Bu); e.modRmDisp(0u, 1u, viOff(fp.lR2)); // or eax, [rcx+off]
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR3));
            return;
        case FL_ILW:
        case FL_ILWR:
        {
            if (fp.lR2 == 0u) return;
            const int comp = (fp.lDest & 8u) ? 0 : ((fp.lDest & 4u) ? 1 : ((fp.lDest & 2u) ? 2 : 3));
            e.movEaxState(viOff(fp.lR1));
            if (lOp == FL_ILW) e.addEaxImm(fp.lImm);
            e.shlEax4AndR8d();
            // movsx eax, word [rdx + rax + comp*4]
            e.b(0x0Fu); e.b(0xBFu); e.b(0x44u); e.b(0x02u); e.b(static_cast<uint8_t>(comp * 4));
            e.movStateEax(viOff(fp.lR2));
            return;
        }
        case FL_MTIR:
            if (fp.lR2 == 0u) return;
            // movsx eax, word [rcx + vfOff(r1) + r3*4]
            e.b(0x0Fu); e.b(0xBFu); e.modRmDisp(0u, 1u, vfOff(fp.lR1) + static_cast<int32_t>(fp.lR3) * 4);
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_MFIR:
            if (fp.lR2 == 0u || fp.lDest == 0u) return;
            e.movEaxState(viOff(fp.lR1));
            e.movsxEaxAx();
            e.b(0x66u); e.b(0x0Fu); e.b(0x6Eu); e.b(0xC0u); // movd xmm0, eax
            e.shufps(0u, 0u, 0x00u);
            emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            return;
        case FL_XTOP:
            if (fp.lR2 == 0u) return;
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, top)));
            e.b(0x25u); e.u32(0x3FFu);
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_ISW:
        case FL_ISWR:
            if (fp.lDest == 0u) return;
            e.movEaxState(viOff(fp.lR2));
            e.b(0x0Fu); e.b(0xB7u); e.b(0xC0u); // movzx eax, ax
            e.b(0x66u); e.b(0x0Fu); e.b(0x6Eu); e.b(0xC0u); // movd xmm0, eax
            e.shufps(0u, 0u, 0x00u);
            e.movEaxState(viOff(fp.lR1));
            if (lOp == FL_ISW) e.addEaxImm(fp.lImm);
            e.shlEax4AndR8d();
            emitStoreXmm0VuDataMask(fp.lDest);
            return;
        case FL_MFP:
            if (fp.lR2 == 0u || fp.lDest == 0u) return;
            e.movssBroadcast(0u, 1u, static_cast<int32_t>(offsetof(VU1State, p)));
            emitStoreVfState(e, acc, fp.lR2, 0u, fp.lDest);
            return;
        case FL_FCAND:
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, clip)));
            e.b(0xA9u); e.u32(fp.lower & 0xFFFFFFu); // test eax, imm24
            e.b(0x0Fu); e.b(0x95u); e.b(0xC0u); // setne al
            e.b(0x0Fu); e.b(0xB6u); e.b(0xC0u); // movzx eax, al
            e.movStateEax(viOff(1u));
            return;
        case FL_FCEQ:
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, clip)));
            e.b(0x25u); e.u32(0xFFFFFFu);
            e.b(0x3Du); e.u32(fp.lower & 0xFFFFFFu);
            e.b(0x0Fu); e.b(0x94u); e.b(0xC0u); // sete al
            e.b(0x0Fu); e.b(0xB6u); e.b(0xC0u); // movzx eax, al
            e.movStateEax(viOff(1u));
            return;
        case FL_FCOR:
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, clip)));
            e.b(0x25u); e.u32(0xFFFFFFu);
            e.b(0x0Du); e.u32(fp.lower & 0xFFFFFFu);
            e.b(0x3Du); e.u32(0xFFFFFFu);
            e.b(0x0Fu); e.b(0x94u); e.b(0xC0u); // sete al
            e.b(0x0Fu); e.b(0xB6u); e.b(0xC0u); // movzx eax, al
            e.movStateEax(viOff(1u));
            return;
        case FL_FCGET:
            if (fp.lR2 == 0u) return;
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, clip)));
            e.b(0x25u); e.u32(0x0FFFu);
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_FMAND:
            if (fp.lR2 == 0u) return;
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, mac)));
            e.b(0x23u); e.modRmDisp(0u, 1u, viOff(fp.lR1));
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_FMOR:
            if (fp.lR2 == 0u) return;
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, mac)));
            e.b(0x0Bu); e.modRmDisp(0u, 1u, viOff(fp.lR1));
            e.movsxEaxAx();
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_FMEQ:
            if (fp.lR2 == 0u) return;
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, mac)));
            e.b(0x66u); e.b(0x3Bu); e.modRmDisp(0u, 1u, viOff(fp.lR1)); // cmp ax, [rcx+viOff]
            e.b(0x0Fu); e.b(0x94u); e.b(0xC0u); // sete al
            e.b(0x0Fu); e.b(0xB6u); e.b(0xC0u); // movzx eax, al
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_XITOP:
            if (fp.lR2 == 0u) return;
            e.movEaxState(static_cast<int32_t>(offsetof(VU1State, itop)));
            e.b(0x25u); e.u32(0x3FFu);
            e.movStateEax(viOff(fp.lR2));
            return;
        case FL_DIV:
        {
            const int32_t numOff = vfOff(fp.lR1) + static_cast<int32_t>(fp.lR3 & 3u) * 4;
            const int32_t denOff = vfOff(fp.lR2) + static_cast<int32_t>((fp.lR3 >> 2) & 3u) * 4;
            e.sseMem(0x10u, 0u, 1u, numOff, 0xF3u); // movss xmm0, [rcx + numOff]
            e.sseMem(0x10u, 1u, 1u, denOff, 0xF3u); // movss xmm1, [rcx + denOff]
            e.sseReg(0x5Eu, 0u, 1u, 0xF3u);         // divss xmm0, xmm1
            e.sseMem(0x5Du, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, maxVal)), 0xF3u); // minss xmm0, maxVal
            e.sseMem(0x5Fu, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, minVal)), 0xF3u); // maxss xmm0, minVal
            // movss dword ptr [rsp + 16], xmm0
            e.b(0xF3u); e.b(0x0Fu); e.b(0x11u); e.b(0x44u); e.b(0x24u); e.b(0x10u);
            return;
        }
        case FL_SQRT:
        {
            const int32_t valOff = vfOff(fp.lR2) + static_cast<int32_t>(fp.lR3 & 3u) * 4;
            e.sseMem(0x10u, 0u, 1u, valOff, 0xF3u); // movss xmm0, [rcx + valOff]
            e.sseMem(0x54u, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, signClear))); // andps xmm0, signClear
            e.sseReg(0x51u, 0u, 0u, 0xF3u);         // sqrtss xmm0, xmm0
            e.b(0xF3u); e.b(0x0Fu); e.b(0x11u); e.b(0x44u); e.b(0x24u); e.b(0x10u);
            return;
        }
        case FL_RSQRT:
        {
            const int32_t numOff = vfOff(fp.lR1) + static_cast<int32_t>(fp.lR3 & 3u) * 4;
            const int32_t denOff = vfOff(fp.lR2) + static_cast<int32_t>((fp.lR3 >> 2) & 3u) * 4;
            e.sseMem(0x10u, 0u, 1u, numOff, 0xF3u); // movss xmm0, [rcx + numOff]
            e.sseMem(0x10u, 1u, 1u, denOff, 0xF3u); // movss xmm1, [rcx + denOff]
            e.sseMem(0x54u, 1u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, signClear))); // andps xmm1, signClear
            e.sseReg(0x51u, 1u, 1u, 0xF3u);         // sqrtss xmm1, xmm1
            e.sseReg(0x5Eu, 0u, 1u, 0xF3u);         // divss xmm0, xmm1
            e.sseMem(0x5Du, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, maxVal)), 0xF3u);
            e.sseMem(0x5Fu, 0u, 9u, static_cast<int32_t>(offsetof(Vu1JitConsts, minVal)), 0xF3u);
            e.b(0xF3u); e.b(0x0Fu); e.b(0x11u); e.b(0x44u); e.b(0x24u); e.b(0x10u);
            return;
        }
        case FL_FCSET:
            e.b(0xB8u); e.u32(fp.lower & 0xFFFFFFu); // mov eax, imm24
            e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, workingClip)));
            e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, clipPipe)) + static_cast<int32_t>(pipeSlot & 3u) * 4);
            return;
        case FL_WAITQ:
            return; // committed BEFORE emitJitUpper in emitPair!
        default:
            break;
        }
    }

    static bool upperReadsQ(uint8_t uOp)
    {
        switch (uOp)
        {
        case FU_MULq: case FU_ADDq: case FU_MADDq: case FU_SUBq: case FU_MSUBq:
        case FU_MULAq: case FU_ADDAq: case FU_MADDAq: case FU_SUBAq: case FU_MSUBAq:
            return true;
        default:
            return false;
        }
    }

    static bool isFusibleBranch(uint8_t lOp)
    {
        return lOp == FL_B || lOp == FL_BAL || lOp == FL_JR || lOp == FL_JALR ||
               (lOp >= FL_IBEQ && lOp <= FL_IBGEZ);
    }

    static const Vu1JitBlock &getOrCompileVu1JitBlock(uint32_t startIdx, uint32_t pairCount)
    {
        std::lock_guard<std::mutex> jitLock(s_vu1JitCompileMutex);
        Vu1JitBlock &blk = s_activeJitBlocks[startIdx];
        if (blk.compiled)
            return blk;
        blk = Vu1JitBlock{};
        struct MarkCompiledGuard {
            Vu1JitBlock &b;
            ~MarkCompiledGuard() {
                std::atomic_thread_fence(std::memory_order_release);
                b.compiled = 1u;
            }
        } markCompiledGuard{blk};
        if (!s_vu1JitArena)
            return blk;

        constexpr uint32_t kMaxBlockLen = 128u;
        constexpr uint32_t kMaxBlockCycles = 240u;
        uint32_t len = 0u;
        uint32_t curCycle = 0u;
        uint32_t prevPairCyc = 0u;
        bool hasPrevPair = false;
        uint16_t bFlags = 0u;
        uint8_t firstQ = 0xFFu;
        uint8_t lastQ = 0xFFu;
        uint8_t firstFdiv = 0xFFu;
        uint8_t firstMacR = 0xFFu;
        uint8_t lastMacR = 0xFFu;
        uint8_t firstClipR = 0xFFu;
        uint8_t lastClipR = 0xFFu;
        uint8_t stallsFdiv = 0u;
        int pendingQRem = 0;
        uint16_t pairIdx[kMaxBlockLen + 4u]{};
        uint16_t pairCyc[kMaxBlockLen + 4u]{};
        uint8_t commitQBefore[kMaxBlockLen + 4u]{};
        uint8_t commitMacBeforePair[kMaxBlockLen + 4u]{};
        uint8_t commitClipBeforePair[kMaxBlockLen + 4u]{};
        uint8_t commitMacAt[kMaxBlockCycles + 16u]{};
        uint8_t commitClipAt[kMaxBlockCycles + 16u]{};

        auto hasPendingFlagCommitAt = [&](uint32_t cyc) -> bool
        {
            for (uint32_t d = 1u; d <= 4u; ++d)
            {
                if (commitMacAt[cyc + d] != 0u || commitClipAt[cyc + d] != 0u)
                    return true;
            }
            return false;
        };

        auto collectFlagCommitsUpTo = [&](uint32_t k, uint32_t targetCyc)
        {
            const uint32_t startC = hasPrevPair ? (prevPairCyc + 1u) : 0u;
            for (uint32_t c = startC; c <= targetCyc; ++c)
            {
                if (commitMacAt[c] != 0u) commitMacBeforePair[k] = commitMacAt[c];
                if (commitClipAt[c] != 0u) commitClipBeforePair[k] = commitClipAt[c];
            }
        };

        auto recordPairSchedule = [&](uint32_t k, uint32_t cyc, const FastVuPair &fp, bool isBrPair)
        {
            pairCyc[k] = static_cast<uint16_t>(cyc);
            collectFlagCommitsUpTo(k, cyc);
            prevPairCyc = cyc;
            hasPrevPair = true;
            if (fp.flags & 0x40u)
            {
                bFlags |= kJitWritesMac;
                commitMacAt[cyc + 4u] = static_cast<uint8_t>(1u + (cyc & 3u));
            }
            if (fp.uOp == FU_CLIP)
            {
                bFlags |= kJitWritesClip;
                commitClipAt[cyc + 4u] = static_cast<uint8_t>(1u + (cyc & 3u));
            }
            if (!isBrPair && fp.lOp == FL_FCSET)
            {
                bFlags |= kJitWritesClip | kJitHasFcset;
                commitClipAt[cyc + 4u] = static_cast<uint8_t>(1u + (cyc & 3u));
            }
            if (upperReadsQ(fp.uOp))
            {
                bFlags |= kJitReadsQ;
                if (firstQ == 0xFFu)
                    firstQ = static_cast<uint8_t>(cyc);
                if (firstFdiv == 0xFFu)
                    lastQ = static_cast<uint8_t>(cyc);
            }
            if (!isBrPair)
            {
                if (lowerReadsMac(fp.lOp))
                {
                    bFlags |= kJitReadsFlags;
                    if (firstMacR == 0xFFu) firstMacR = static_cast<uint8_t>(cyc);
                    lastMacR = static_cast<uint8_t>(cyc);
                }
                if (lowerReadsClip(fp.lOp))
                {
                    bFlags |= kJitReadsFlags;
                    if (firstClipR == 0xFFu) firstClipR = static_cast<uint8_t>(cyc);
                    lastClipR = static_cast<uint8_t>(cyc);
                }
            }
        };

        // Measure how many consecutive pairs can be compiled (following unconditional FL_B chains!)
        uint32_t curIdx = startIdx;
        uint32_t followedBranches = 0u;
        while (len < kMaxBlockLen && curIdx < pairCount)
        {
            const uint32_t idx = curIdx;
            const FastVuPair &fp = s_activeFastCache[idx];
            // Follow unconditional FL_B + delay slot inline into the same JIT block!
            if (fp.lOp == FL_B && (fp.flags & 0xA7u) == 0u && isJittableUpper(fp.uOp) &&
                idx + 1u < pairCount && len + 2u < kMaxBlockLen && followedBranches < 4u)
            {
                const FastVuPair &ds = s_activeFastCache[idx + 1u];
                const uint32_t brCyc = curCycle + fp.preStall;
                const uint32_t dsCyc = brCyc + 1u + ds.preStall;
                const uint32_t tgtIdx = (idx + 1u + static_cast<uint32_t>(static_cast<int32_t>(fp.lImm))) & 0x7FFu;
                if (dsCyc + 1u <= kMaxBlockCycles &&
                    (ds.flags & 0xBFu) == 0u && // no e/d/t/delayVi/isBranch/res/fdiv; allow needMac(64)
                    isJittableUpper(ds.uOp) && isJittableLower(ds.lOp) &&
                    tgtIdx < pairCount && tgtIdx != startIdx)
                {
                    int remAtBr = pendingQRem;
                    bool commitQBeforeBr = false;
                    if (remAtBr > 0 && fp.preStall > 0u)
                    {
                        remAtBr -= static_cast<int>(fp.preStall);
                        if (remAtBr <= 0) { commitQBeforeBr = true; remAtBr = 0; }
                    }
                    int afterBrQ = (remAtBr > 0) ? (remAtBr - 1) : 0;
                    bool commitQBeforeDs = (remAtBr > 0 && afterBrQ == 0);
                    int remAtDs = afterBrQ;
                    if (remAtDs > 0 && ds.preStall > 0u)
                    {
                        remAtDs -= static_cast<int>(ds.preStall);
                        if (remAtDs <= 0) { commitQBeforeDs = true; remAtDs = 0; }
                    }
                    int afterDsQ = (remAtDs > 0) ? (remAtDs - 1) : 0;
                    if (commitQBeforeBr) commitQBefore[len] = 1u;
                    pairIdx[len] = static_cast<uint16_t>(idx);
                    recordPairSchedule(len, brCyc, fp, true);
                    if (commitQBeforeDs) commitQBefore[len + 1u] = 1u;
                    pairIdx[len + 1u] = static_cast<uint16_t>(idx + 1u);
                    recordPairSchedule(len + 1u, dsCyc, ds, false);
                    len += 2u;
                    if (remAtDs > 0 && afterDsQ == 0)
                        commitQBefore[len] = 1u;
                    pendingQRem = afterDsQ;
                    curCycle = dsCyc + 1u;
                    curIdx = tgtIdx;
                    ++followedBranches;
                    continue;
                }
            }
            // Stop on eBit(1), dBit(2), tBit(4), isBranch(16), reserved(32); preStall & needMac(64) are JITted!
            if (fp.flags & 0x37u)
                break;
            if (!isJittableUpper(fp.uOp))
                break;
            const uint32_t execCyc = curCycle + fp.preStall;
            if (execCyc + 1u > kMaxBlockCycles)
                break;
            int remAtExec = pendingQRem;
            bool doCommitNow = false;
            if (remAtExec > 0 && fp.preStall > 0u)
            {
                remAtExec -= static_cast<int>(fp.preStall);
                if (remAtExec <= 0)
                {
                    doCommitNow = true;
                    remAtExec = 0;
                }
            }
            int nextPendingQRem = remAtExec;
            if (fp.flags & 0x80u)
            {
                if (!isJittableFdivOp(fp.lOp))
                    break;
                if (fp.lOp == FL_WAITQ)
                {
                    if (hasPendingFlagCommitAt(execCyc))
                        break;
                    if (remAtExec == 0)
                    {
                        if (firstQ != 0xFFu)
                            break;
                        bFlags |= (kJitNeedsCleanFdiv | kJitHasLeadingWaitq);
                        if (firstFdiv == 0xFFu)
                            firstFdiv = static_cast<uint8_t>(execCyc);
                    }
                    else
                    {
                        doCommitNow = true;
                        nextPendingQRem = 0;
                    }
                    stallsFdiv = 1u;
                }
                else
                {
                    if (remAtExec > 0)
                    {
                        if (hasPendingFlagCommitAt(execCyc))
                            break;
                        doCommitNow = true;
                        stallsFdiv = 1u;
                    }
                    nextPendingQRem = (fp.lOp == FL_RSQRT) ? 12 : 6;
                    if (firstFdiv == 0xFFu)
                        firstFdiv = static_cast<uint8_t>(execCyc);
                    bFlags |= kJitNeedsCleanFdiv;
                }
            }
            else if (!isJittableLower(fp.lOp))
            {
                break;
            }
            else if (remAtExec > 0)
            {
                --nextPendingQRem;
            }

            if (doCommitNow)
                commitQBefore[len] = 1u;
            pairIdx[len] = static_cast<uint16_t>(idx);
            recordPairSchedule(len, execCyc, fp, false);
            const bool completedNaturally = (remAtExec > 0 && nextPendingQRem == 0 && !(fp.flags & 0x80u));
            pendingQRem = nextPendingQRem;
            curCycle = execCyc + 1u;
            ++len;
            ++curIdx;
            if (completedNaturally)
                commitQBefore[len] = 1u;
            // If this pair delays branch VI read and the next pair is a branch, stop here so branch fusion handles it!
            if ((fp.flags & 8u) && curIdx < pairCount && (s_activeFastCache[curIdx].flags & 16u))
                break;
        }

        // Check if we can fuse a trailing conditional/unconditional/indirect branch + its delay slot
        bool fuseBranch = false;
        uint8_t delayedVi = 0u;
        uint8_t outDelayedViReg = 0u;
        if (curIdx + 1u < pairCount)
        {
            const FastVuPair &br = s_activeFastCache[curIdx];
            const FastVuPair &ds = s_activeFastCache[curIdx + 1u];
            const uint32_t brCyc = curCycle + br.preStall;
            const uint32_t dsCyc = brCyc + 1u + ds.preStall;
            const bool isIndirectBr = (br.lOp == FL_JR || br.lOp == FL_JALR);
            const uint32_t brTargetIdx = (curIdx + 1u + static_cast<uint32_t>(static_cast<int32_t>(br.lImm))) & 0x7FFu;
            const uint32_t brFallIdx = (curIdx + 2u) & 0x7FFu;
            const bool dsDelaysNextBranch =
                ((ds.flags & 8u) != 0u) && (ds.writtenVi != 0u) &&
                (isIndirectBr ||
                 (brTargetIdx < pairCount && (s_activeFastCache[brTargetIdx].flags & 16u)) ||
                 (brFallIdx < pairCount && (s_activeFastCache[brFallIdx].flags & 16u)));
            int remAtBr = pendingQRem;
            bool commitQBeforeBr = false;
            if (remAtBr > 0 && br.preStall > 0u)
            {
                remAtBr -= static_cast<int>(br.preStall);
                if (remAtBr <= 0) { commitQBeforeBr = true; remAtBr = 0; }
            }
            int afterBrQ = (remAtBr > 0) ? (remAtBr - 1) : 0;
            bool commitQBeforeDs = (remAtBr > 0 && afterBrQ == 0);
            int remAtDs = afterBrQ;
            if (remAtDs > 0 && ds.preStall > 0u)
            {
                remAtDs -= static_cast<int>(ds.preStall);
                if (remAtDs <= 0) { commitQBeforeDs = true; remAtDs = 0; }
            }
            bool dsLowerOk = false;
            if (ds.flags & 0x80u)
            {
                if (ds.lOp == FL_WAITQ)
                    dsLowerOk = (remAtDs > 0) && !hasPendingFlagCommitAt(dsCyc) && !(br.flags & 0x40u) && (br.uOp != FU_CLIP);
                else if (isJittableFdivOp(ds.lOp))
                    dsLowerOk = (remAtDs == 0) || (!hasPendingFlagCommitAt(dsCyc) && !(br.flags & 0x40u) && (br.uOp != FU_CLIP));
            }
            else
            {
                dsLowerOk = isJittableLower(ds.lOp);
            }
            if (dsCyc + 1u <= kMaxBlockCycles &&
                isFusibleBranch(br.lOp) &&
                (br.flags & 0xA7u) == 0u && // no e/d/t/res/fdiv; allow isBranch(16) and needMac(64)
                isJittableUpper(br.uOp) &&
                (ds.flags & 0x37u) == 0u && // no e/d/t/isBranch/res; allow delayVi(8), needMac(64), FDIV/WAITQ(128)
                isJittableUpper(ds.uOp) &&
                dsLowerOk)
            {
                if (dsDelaysNextBranch)
                    outDelayedViReg = ds.writtenVi;
                if (len >= 1u)
                {
                    const FastVuPair &prev = s_activeFastCache[pairIdx[len - 1u]];
                    const bool brReadsPrevVi =
                        (br.lOp == FL_JR || br.lOp == FL_JALR) ? (prev.writtenVi == br.lR1)
                        : (br.lOp == FL_B || br.lOp == FL_BAL) ? false
                        : (prev.writtenVi == br.lR1 || prev.writtenVi == br.lR2);
                    if ((prev.flags & 8u) != 0u && prev.writtenVi != 0u && brReadsPrevVi)
                        delayedVi = prev.writtenVi;
                }
                if (commitQBeforeBr)
                    commitQBefore[len] = 1u;
                pairIdx[len] = static_cast<uint16_t>(curIdx);
                recordPairSchedule(len, brCyc, br, true);
                if (commitQBeforeDs)
                    commitQBefore[len + 1u] = 1u;

                int afterDsQ = remAtDs;
                if (ds.flags & 0x80u)
                {
                    if (ds.lOp == FL_WAITQ)
                    {
                        commitQBefore[len + 1u] = 1u;
                        afterDsQ = 0;
                        stallsFdiv = 1u;
                    }
                    else
                    {
                        if (remAtDs > 0)
                        {
                            commitQBefore[len + 1u] = 1u;
                            stallsFdiv = 1u;
                        }
                        afterDsQ = (ds.lOp == FL_RSQRT) ? 12 : 6;
                        if (firstFdiv == 0xFFu)
                            firstFdiv = static_cast<uint8_t>(dsCyc);
                        bFlags |= kJitNeedsCleanFdiv;
                    }
                }
                else if (remAtDs > 0)
                {
                    afterDsQ = remAtDs - 1;
                    if (afterDsQ == 0)
                        commitQBefore[len + 2u] = 1u;
                }
                pairIdx[len + 1u] = static_cast<uint16_t>(curIdx + 1u);
                recordPairSchedule(len + 1u, dsCyc, ds, false);
                pendingQRem = afterDsQ;
                curCycle = dsCyc + 1u;
                fuseBranch = true;
                if (len == 0u)
                    bFlags |= kJitStartsWithBranch;
            }
        }

        // If we did NOT fuse a trailing branch, ensure we don't end on a pair that delays VI for the next branch
        if (!fuseBranch && len >= 1u && curIdx < pairCount &&
            (s_activeFastCache[pairIdx[len - 1u]].flags & 8u) &&
            (s_activeFastCache[curIdx].flags & 16u))
        {
            --len;
            curIdx = (len > 0u) ? (pairIdx[len - 1u] + 1u) : startIdx;
            curCycle = 0u;
            prevPairCyc = 0u;
            hasPrevPair = false;
            bFlags = 0u;
            firstQ = lastQ = firstFdiv = firstMacR = lastMacR = firstClipR = lastClipR = 0xFFu;
            stallsFdiv = 0u;
            pendingQRem = 0;
            std::memset(pairCyc, 0, sizeof(pairCyc));
            std::memset(commitQBefore, 0, sizeof(commitQBefore));
            std::memset(commitMacBeforePair, 0, sizeof(commitMacBeforePair));
            std::memset(commitClipBeforePair, 0, sizeof(commitClipBeforePair));
            std::memset(commitMacAt, 0, sizeof(commitMacAt));
            std::memset(commitClipAt, 0, sizeof(commitClipAt));
            for (uint32_t k = 0; k < len; ++k)
            {
                const FastVuPair &fp = s_activeFastCache[pairIdx[k]];
                const uint32_t execCyc = curCycle + fp.preStall;
                int remAtExec = pendingQRem;
                bool doCommitNow = false;
                if (remAtExec > 0 && fp.preStall > 0u)
                {
                    remAtExec -= static_cast<int>(fp.preStall);
                    if (remAtExec <= 0) { doCommitNow = true; remAtExec = 0; }
                }
                int nextPendingQRem = remAtExec;
                if (fp.flags & 0x80u)
                {
                    if (fp.lOp == FL_WAITQ)
                    {
                        if (remAtExec == 0)
                        {
                            bFlags |= (kJitNeedsCleanFdiv | kJitHasLeadingWaitq);
                            if (firstFdiv == 0xFFu) firstFdiv = static_cast<uint8_t>(execCyc);
                        }
                        else
                        {
                            doCommitNow = true;
                            nextPendingQRem = 0;
                        }
                        stallsFdiv = 1u;
                    }
                    else
                    {
                        if (remAtExec > 0) { doCommitNow = true; stallsFdiv = 1u; }
                        nextPendingQRem = (fp.lOp == FL_RSQRT) ? 12 : 6;
                        if (firstFdiv == 0xFFu) firstFdiv = static_cast<uint8_t>(execCyc);
                        bFlags |= kJitNeedsCleanFdiv;
                    }
                }
                else if (remAtExec > 0)
                {
                    --nextPendingQRem;
                }
                if (doCommitNow) commitQBefore[k] = 1u;
                recordPairSchedule(k, execCyc, fp, fp.lOp == FL_B);
                const bool completedNaturally = (remAtExec > 0 && nextPendingQRem == 0 && !(fp.flags & 0x80u));
                pendingQRem = nextPendingQRem;
                curCycle = execCyc + 1u;
                if (completedNaturally) commitQBefore[k + 1u] = 1u;
            }
        }

        if (len == 0u && !fuseBranch)
            return blk;

        const uint32_t totalLen = fuseBranch ? (len + 2u) : len;
        const uint32_t totalCycles = curCycle;
        collectFlagCommitsUpTo(totalLen, totalCycles);
        uint8_t outMacMask = 0u;
        uint8_t outClipMask = 0u;
        for (uint32_t d = 1u; d <= 3u; ++d)
        {
            if (commitMacAt[totalCycles + d] != 0u)
                outMacMask |= static_cast<uint8_t>(1u << (d - 1u));
            if (commitClipAt[totalCycles + d] != 0u)
                outClipMask |= static_cast<uint8_t>(1u << (d - 1u));
        }

        const size_t alignedStart = (s_vu1JitArenaPos + 15u) & ~size_t(15u);
        if (alignedStart + 16384u > kVu1JitArenaSize)
            return blk;

        auto emitCommitPendingQ = [&](X64Emit &e)
        {
            e.b(0x8Bu); e.b(0x44u); e.b(0x24u); e.b(0x10u); // mov eax, [rsp + 16]
            e.movStateEax(static_cast<int32_t>(offsetof(VU1State, q)));
        };

        auto emitCommitsBefore = [&](X64Emit &e, uint32_t k)
        {
            if (commitQBefore[k] != 0u)
                emitCommitPendingQ(e);
            if (commitMacBeforePair[k] != 0u)
            {
                const uint32_t slot = static_cast<uint32_t>(commitMacBeforePair[k] - 1u);
                e.movEaxR9(static_cast<int32_t>(offsetof(Vu1JitConsts, macPipe)) + static_cast<int32_t>(slot) * 4);
                e.movStateEax(static_cast<int32_t>(offsetof(VU1State, mac)));
            }
            if (commitClipBeforePair[k] != 0u)
            {
                const uint32_t slot = static_cast<uint32_t>(commitClipBeforePair[k] - 1u);
                e.movEaxR9(static_cast<int32_t>(offsetof(Vu1JitConsts, clipPipe)) + static_cast<int32_t>(slot) * 4);
                e.movStateEax(static_cast<int32_t>(offsetof(VU1State, clip)));
            }
        };

        auto emitEndHandoff = [&](X64Emit &e, uint32_t endK, JitAccState &acc)
        {
            emitFlushAcc(e, acc);
            emitCommitsBefore(e, endK);
            if (pendingQRem > 0)
            {
                e.b(0x8Bu); e.b(0x44u); e.b(0x24u); e.b(0x10u); // mov eax, [rsp + 16]
                e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, outPendingQ)));
            }
        };

        auto emitPair = [&](X64Emit &e, const FastVuPair &fp, uint32_t k, JitAccState &acc)
        {
            emitCommitsBefore(e, k);
            const uint8_t slot = static_cast<uint8_t>(pairCyc[k] & 3u);
            if (fp.shadowReg != 0u)
            {
                emitFlushAcc(e, acc);
                acc.loaded = false;
                acc.vfReg = 0u;
                acc.vfCacheAllowed = false;
                const int32_t sOff = static_cast<int32_t>(offsetof(VU1State, vf)) + static_cast<int32_t>(fp.shadowReg) * 16;
                e.movupsLoad(3u, 1u, sOff); // xmm3 = oldVf
                emitJitUpper(e, fp, slot, acc);
                emitFlushAcc(e, acc);
                acc.loaded = false;
                acc.vfReg = 0u;
                e.movupsLoad(2u, 1u, sOff); // xmm2 = upperVf
                e.movupsStore(1u, sOff, 3u); // restore oldVf
                emitJitLower(e, fp, slot, acc);
                acc.vfReg = 0u;
                e.movupsStore(1u, sOff, 2u); // restore upperVf
                acc.vfCacheAllowed = true;
            }
            else
            {
                emitJitUpper(e, fp, slot, acc);
                emitJitLower(e, fp, slot, acc);
            }
        };

        auto emitBranchCmp = [&](X64Emit &e, const FastVuPair &br, auto viOffFn)
        {
            if (delayedVi != 0u && br.lR1 == delayedVi)
            {
                e.b(0x8Bu); e.b(0x44u); e.b(0x24u); e.b(0x08u); // mov eax, [rsp + 8]
            }
            else
            {
                e.movEaxState(viOffFn(br.lR1));
            }
            if (br.lOp == FL_IBNE || br.lOp == FL_IBEQ)
            {
                if (delayedVi != 0u && br.lR2 == delayedVi)
                {
                    e.b(0x3Bu); e.b(0x44u); e.b(0x24u); e.b(0x08u); // cmp eax, [rsp + 8]
                }
                else
                {
                    e.b(0x3Bu); e.modRmDisp(0u, 1u, viOffFn(br.lR2));
                }
            }
            else
            {
                e.b(0x85u); e.b(0xC0u); // test eax, eax
            }
        };

        auto finishBlock = [&](size_t codePos) -> const Vu1JitBlock &
        {
            s_vu1JitArenaPos = alignedStart + codePos;
            blk.fn = reinterpret_cast<Vu1JitBlockFn>(s_vu1JitArena + alignedStart);
            blk.len = static_cast<uint16_t>(totalLen);
            blk.cycles = static_cast<uint16_t>(totalCycles);
            blk.flags = bFlags;
            blk.firstQRead = firstQ;
            blk.lastQRead = lastQ;
            blk.firstFdivIdx = firstFdiv;
            blk.outPendingQRem = static_cast<uint8_t>(pendingQRem);
            blk.firstMacRead = firstMacR;
            blk.lastMacRead = lastMacR;
            blk.firstClipRead = firstClipR;
            blk.lastClipRead = lastClipR;
            blk.outMacMask = outMacMask;
            blk.outClipMask = outClipMask;
            blk.stallsFdiv = stallsFdiv;
            blk.outDelayedViReg = outDelayedViReg;
            blk.fastChainable = (blk.fn != nullptr &&
                                 !(bFlags & kJitSelfLoop) &&
                                 pendingQRem == 0 &&
                                 outMacMask == 0u &&
                                 outClipMask == 0u &&
                                 outDelayedViReg == 0u) ? 1u : 0u;
            return blk;
        };

        X64Emit e{s_vu1JitArena + alignedStart, 0u, kVu1JitArenaSize - alignedStart, false};

        if (fuseBranch)
        {
            const uint32_t brIdx = curIdx;
            const FastVuPair &br = s_activeFastCache[brIdx];
            const FastVuPair &ds = s_activeFastCache[brIdx + 1u];
            const uint32_t targetPc = ((brIdx + 1u + static_cast<uint32_t>(static_cast<int32_t>(br.lImm))) * 8u) & 0x3FFFu;
            const uint32_t fallPc = ((brIdx + 2u) * 8u) & 0x3FFFu;
            const auto viOff = [](uint8_t r) -> int32_t { return static_cast<int32_t>(offsetof(VU1State, vi)) + static_cast<int32_t>(r) * 4; };

            // Emit an in-block native x86-64 self-loop when a conditional branch jumps back to startIdx
            // with no escaping MAC/CLIP/VI pipeline state across iterations (supports both pendingQRem==0
            // and software-pipelined DIV loops where pendingQRem <= firstFdiv!).
            const bool canPipelinedQ = (pendingQRem > 0) &&
                                       (firstFdiv != 0xFFu) &&
                                       (static_cast<uint32_t>(pendingQRem) <= static_cast<uint32_t>(firstFdiv)) &&
                                       !(bFlags & kJitHasLeadingWaitq);
            const bool canSelfLoop = (br.lOp >= FL_IBEQ && br.lOp <= FL_IBGEZ) &&
                                     (targetPc == startIdx * 8u) &&
                                     (len >= 1u) &&
                                     (pendingQRem == 0 || canPipelinedQ) &&
                                     (outMacMask == 0u || firstMacR == 0xFFu) &&
                                     (outClipMask == 0u || firstClipR == 0xFFu) &&
                                     (outDelayedViReg == 0u);
            if (canSelfLoop)
            {
                bFlags |= kJitSelfLoop;
                if (bFlags & kJitReadsQ)
                    bFlags |= kJitNeedsCleanFdiv;

                bool loopHasShadow = false;
                for (uint32_t k = 0; k <= len + 1u; ++k)
                {
                    if (s_activeFastCache[pairIdx[k]].shadowReg != 0u)
                    {
                        loopHasShadow = true;
                        break;
                    }
                }

                // mov r11d, dword ptr [rsp + 40] (5th Win64 arg: maxIters)
                e.b(0x44u); e.b(0x8Bu); e.b(0x5Cu); e.b(0x24u); e.b(0x28u);
                // xor r10d, r10d (r10d = itersDone)
                e.b(0x45u); e.b(0x31u); e.b(0xD2u);

                JitAccState acc{};
                if (!loopHasShadow)
                {
                    e.movupsLoad(2u, 1u, static_cast<int32_t>(offsetof(VU1State, acc)));
                    acc.loaded = true;
                }

                uint8_t setOp = 0x95u;
                switch (br.lOp)
                {
                case FL_IBNE:  setOp = 0x95u; break; // setne
                case FL_IBEQ:  setOp = 0x94u; break; // sete
                case FL_IBLTZ: setOp = 0x9Cu; break; // setl
                case FL_IBGTZ: setOp = 0x9Fu; break; // setg
                case FL_IBLEZ: setOp = 0x9Eu; break; // setle
                case FL_IBGEZ: setOp = 0x9Du; break; // setge
                default: break;
                }

                auto emitLoopBody = [&](uint32_t extraPipeCommitK) -> bool
                {
                    acc.vfReg = 0u;
                    for (uint32_t k = 0; k < len; ++k)
                    {
                        if (k == extraPipeCommitK)
                            emitCommitPendingQ(e);
                        if (delayedVi != 0u && k + 1u == len)
                        {
                            e.movEaxState(viOff(delayedVi));
                            e.b(0x89u); e.b(0x44u); e.b(0x24u); e.b(0x08u); // mov [rsp + 8], eax
                        }
                        emitPair(e, s_activeFastCache[pairIdx[k]], k, acc);
                        if (e.overflow) return false;
                    }
                    if (len == extraPipeCommitK)
                        emitCommitPendingQ(e);
                    emitCommitsBefore(e, len);
                    emitJitUpper(e, br, static_cast<uint8_t>(pairCyc[len] & 3u), acc);
                    emitBranchCmp(e, br, viOff);
                    // setCC al; shl eax, 31; or r10d, eax  (stores taken bit in bit 31 of r10d)
                    e.b(0x0Fu); e.b(setOp); e.b(0xC0u);
                    e.b(0xC1u); e.b(0xE0u); e.b(0x1Fu);
                    e.b(0x41u); e.b(0x09u); e.b(0xC2u);
                    if (len + 1u == extraPipeCommitK)
                        emitCommitPendingQ(e);
                    emitPair(e, ds, len + 1u, acc);
                    emitCommitsBefore(e, len + 2u);
                    if (loopHasShadow)
                    {
                        emitFlushAcc(e, acc);
                        acc.loaded = false;
                    }
                    return !e.overflow;
                };

                auto emitLoopExit = [&](uint32_t retPc, bool needFlushAcc)
                {
                    if (needFlushAcc)
                        e.movupsStore(1u, static_cast<int32_t>(offsetof(VU1State, acc)), 2u);
                    if (pendingQRem > 0)
                    {
                        e.b(0x8Bu); e.b(0x44u); e.b(0x24u); e.b(0x10u); // mov eax, [rsp + 16]
                        e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, outPendingQ)));
                    }
                    e.b(0x44u); e.b(0x89u); e.b(0xD0u);             // mov eax, r10d
                    e.b(0x48u); e.b(0xC1u); e.b(0xE0u); e.b(0x20u); // shl rax, 32
                    e.b(0x41u); e.b(0xBAu); e.u32(retPc);           // mov r10d, retPc
                    e.b(0x4Cu); e.b(0x09u); e.b(0xD0u);             // or rax, r10
                    e.b(0xC3u);                                     // ret
                };

                if (!canPipelinedQ)
                {
                    const size_t loopTopPos = e.pos;
                    if (!emitLoopBody(0xFFFFFFFFu)) return blk;
                    const bool needFlushAcc = (!loopHasShadow && acc.dirty);

                    // inc r10d; btr r10d, 31; jnc exit_fall (rel32)
                    e.b(0x41u); e.b(0xFFu); e.b(0xC2u);
                    e.b(0x41u); e.b(0x0Fu); e.b(0xBAu); e.b(0xF2u); e.b(0x1Fu);
                    e.b(0x0Fu); e.b(0x83u);
                    const size_t jncFallDispPos = e.pos;
                    e.i32(0);
                    // dec r11d; jnz loop_top
                    e.b(0x41u); e.b(0xFFu); e.b(0xCBu);
                    const int32_t relBack = static_cast<int32_t>(loopTopPos) - static_cast<int32_t>(e.pos + 6u);
                    e.b(0x0Fu); e.b(0x85u); e.i32(relBack);
                    // exit_taken:
                    emitLoopExit(targetPc, needFlushAcc);
                    // exit_fall:
                    const int32_t jncFallRel = static_cast<int32_t>(e.pos) - static_cast<int32_t>(jncFallDispPos + 4u);
                    std::memcpy(e.buf + jncFallDispPos, &jncFallRel, 4u);
                    emitLoopExit(fallPc, needFlushAcc);
                }
                else
                {
                    // Software-pipelined DIV self-loop: peel iter 0 (no incoming pendingQ),
                    // then loop steady-state iterations committing previous iter's pendingQ at pipeCommitK.
                    uint32_t pipeCommitK = len + 1u;
                    for (uint32_t k = 0; k <= len + 1u; ++k)
                    {
                        if (pairCyc[k] >= static_cast<uint32_t>(pendingQRem))
                        {
                            pipeCommitK = k;
                            break;
                        }
                    }

                    // Iter 0:
                    if (!emitLoopBody(0xFFFFFFFFu)) return blk;
                    // inc r10d; btr r10d, 31; jnc exit_fall (rel32)
                    e.b(0x41u); e.b(0xFFu); e.b(0xC2u);
                    e.b(0x41u); e.b(0x0Fu); e.b(0xBAu); e.b(0xF2u); e.b(0x1Fu);
                    e.b(0x0Fu); e.b(0x83u);
                    const size_t jncFall0Pos = e.pos;
                    e.i32(0);
                    // dec r11d; jz exit_taken (rel32)
                    e.b(0x41u); e.b(0xFFu); e.b(0xCBu);
                    e.b(0x0Fu); e.b(0x84u);
                    const size_t jzTaken0Pos = e.pos;
                    e.i32(0);

                    // Steady-state loop (iter 1+):
                    const size_t steadyTopPos = e.pos;
                    if (!emitLoopBody(pipeCommitK)) return blk;
                    const bool needFlushAcc = (!loopHasShadow && acc.dirty);
                    // inc r10d; btr r10d, 31; jnc exit_fall (rel32)
                    e.b(0x41u); e.b(0xFFu); e.b(0xC2u);
                    e.b(0x41u); e.b(0x0Fu); e.b(0xBAu); e.b(0xF2u); e.b(0x1Fu);
                    e.b(0x0Fu); e.b(0x83u);
                    const size_t jncFall1Pos = e.pos;
                    e.i32(0);
                    // dec r11d; jnz steadyTopPos
                    e.b(0x41u); e.b(0xFFu); e.b(0xCBu);
                    const int32_t relBack = static_cast<int32_t>(steadyTopPos) - static_cast<int32_t>(e.pos + 6u);
                    e.b(0x0Fu); e.b(0x85u); e.i32(relBack);

                    // exit_taken:
                    const int32_t jzTaken0Rel = static_cast<int32_t>(e.pos) - static_cast<int32_t>(jzTaken0Pos + 4u);
                    std::memcpy(e.buf + jzTaken0Pos, &jzTaken0Rel, 4u);
                    emitLoopExit(targetPc, needFlushAcc);

                    // exit_fall:
                    const int32_t jncFall0Rel = static_cast<int32_t>(e.pos) - static_cast<int32_t>(jncFall0Pos + 4u);
                    const int32_t jncFall1Rel = static_cast<int32_t>(e.pos) - static_cast<int32_t>(jncFall1Pos + 4u);
                    std::memcpy(e.buf + jncFall0Pos, &jncFall0Rel, 4u);
                    std::memcpy(e.buf + jncFall1Pos, &jncFall1Rel, 4u);
                    emitLoopExit(fallPc, needFlushAcc);
                }

                if (e.overflow)
                    return blk;
                return finishBlock(e.pos);
            }

            JitAccState acc{};
            for (uint32_t k = 0; k < len; ++k)
            {
                if (delayedVi != 0u && k + 1u == len)
                {
                    e.movEaxState(viOff(delayedVi));
                    e.b(0x89u); e.b(0x44u); e.b(0x24u); e.b(0x08u); // mov [rsp + 8], eax
                }
                emitPair(e, s_activeFastCache[pairIdx[k]], k, acc);
                if (e.overflow)
                    return blk;
            }
            emitCommitsBefore(e, len);
            emitJitUpper(e, br, static_cast<uint8_t>(pairCyc[len] & 3u), acc);

            if (br.lOp == FL_B)
            {
                e.b(0x41u); e.b(0xBAu); e.u32(targetPc); // mov r10d, targetPc
            }
            else if (br.lOp == FL_BAL)
            {
                if (br.lR2 != 0u)
                {
                    e.b(0xB8u); e.u32((brIdx + 2u) & 0x7FFu); // mov eax, linkAddr
                    e.movStateEax(viOff(br.lR2));
                }
                e.b(0x41u); e.b(0xBAu); e.u32(targetPc); // mov r10d, targetPc
            }
            else if (br.lOp == FL_JR || br.lOp == FL_JALR)
            {
                if (delayedVi != 0u && br.lR1 == delayedVi)
                {
                    e.b(0x8Bu); e.b(0x44u); e.b(0x24u); e.b(0x08u); // mov eax, [rsp + 8]
                }
                else
                {
                    e.movEaxState(viOff(br.lR1));
                }
                e.b(0x25u); e.u32(0x7FFu);               // and eax, 0x7FF
                e.b(0xC1u); e.b(0xE0u); e.b(0x03u);      // shl eax, 3
                e.b(0x41u); e.b(0x89u); e.b(0xC2u);      // mov r10d, eax
                if (br.lOp == FL_JALR && br.lR2 != 0u)
                {
                    e.b(0xB8u); e.u32((brIdx + 2u) & 0x7FFu); // mov eax, linkAddr
                    e.movStateEax(viOff(br.lR2));
                }
            }
            else
            {
                e.b(0x41u); e.b(0xBAu); e.u32(fallPc);   // mov r10d, fallPc
                e.b(0x41u); e.b(0xBBu); e.u32(targetPc); // mov r11d, targetPc
                emitBranchCmp(e, br, viOff);
                uint8_t cmovOp = 0x45u;
                switch (br.lOp)
                {
                case FL_IBNE:  cmovOp = 0x45u; break; // cmovne
                case FL_IBEQ:  cmovOp = 0x44u; break; // cmove
                case FL_IBLTZ: cmovOp = 0x4Cu; break; // cmovl
                case FL_IBGTZ: cmovOp = 0x4Fu; break; // cmovg
                case FL_IBLEZ: cmovOp = 0x4Eu; break; // cmovle
                case FL_IBGEZ: cmovOp = 0x4Du; break; // cmovge
                default: break;
                }
                e.b(0x45u); e.b(0x0Fu); e.b(cmovOp); e.b(0xD3u); // cmovCC r10d, r11d
            }

            if (outDelayedViReg != 0u)
            {
                e.movEaxState(viOff(outDelayedViReg));
                e.movR9Eax(static_cast<int32_t>(offsetof(Vu1JitConsts, outDelayedViVal)));
            }
            emitPair(e, ds, len + 1u, acc);
            emitEndHandoff(e, len + 2u, acc);
            e.b(0x44u); e.b(0x89u); e.b(0xD0u); // mov eax, r10d
            e.b(0xC3u); // ret
            if (e.overflow)
                return blk;
            return finishBlock(e.pos);
        }

        JitAccState acc{};
        for (uint32_t k = 0; k < len; ++k)
        {
            emitPair(e, s_activeFastCache[pairIdx[k]], k, acc);
            if (e.overflow)
                return blk;
        }
        emitEndHandoff(e, len, acc);
        const uint32_t nextPc = (curIdx < pairCount) ? (curIdx * 8u) : 0u;
        e.b(0xB8u); e.u32(nextPc); // mov eax, nextPc
        e.b(0xC3u); // ret
        if (e.overflow)
            return blk;
        return finishBlock(e.pos);
    }
#endif
}

void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    m_fdiv.valid = false;
    m_xgkick.active = false;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.currentTagEop = false;
    // Advance m_cycle past any previously recorded ready cycles instead of
    // memset-ing 64+ KB of pipeline/packet buffers on every MSCAL.
    m_cycle += 128u;
    m_efuResourceReady = 0;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
    Vu1FastSidecar &sc = vuSidecar(this);
    sc.flagMask = 0u;
    sc.efuMask = 0u;
    sc.storeMask = 0u;
    sc.vfMask = 0u;
    sc.viMask = 0u;
    sc.accMask = 0u;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_vfReady = {};
    m_viReady = {};
    m_accReady = {};
    m_vfLatestWrite = {};
    m_viLatestWrite = {};
    m_accLatestWrite = {};
    m_cycle = 0;
    m_nextWriteSequence = 0;
    resetScheduler();
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dst == m_state.vf[0])
        return;
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        uint32_t bits = 0u;
        std::memcpy(&bits, &result[component], sizeof(bits));
        const uint32_t exp = bits & 0x7F800000u;
        const uint32_t mag = bits & 0x7FFFFFFFu;
        if (exp != 0u && exp != 0x7F800000u && mag != 0x7F7FFFFFu)
        {
            laneFlags[component] = (bits & 0x80000000u) ? 0x2u : 0u;
            continue;
        }

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool isBc = (op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu);
    const bool isQ = (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u);
    const bool isI = (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u);
    const bool isVec = (op == 0x29u || op == 0x2Du || special == 0x29u || special == 0x2Du);
    const bool isCross = (op == 0x2Eu);
    if (!isBc && !isQ && !isI && !isVec && !isCross)
        return 0u;

    uint32_t extraSticky = 0u;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const float *rawVs = m_state.vf[fs];
    const float *rawVt = m_state.vf[ft];
    float scalarRight = 0.0f;
    if (isBc)
        scalarRight = fastNormOp(rawVt[(op < 0x3Cu ? op : special) & 3u]);
    else if (isQ)
        scalarRight = fastNormOp(m_state.q);
    else if (isI)
        scalarRight = fastNormOp(m_state.i);

    static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
    static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        const float left = fastNormOp(rawVs[isCross ? crossLeft[component] : component]);
        const float right = (isVec) ? fastNormOp(rawVt[component])
                                    : (isCross ? fastNormOp(rawVt[crossRight[component]]) : scalarRight);

        const float product = left * right;
        uint32_t pBits = 0u;
        std::memcpy(&pBits, &product, sizeof(pBits));
        const uint32_t pExp = pBits & 0x7F800000u;
        const uint32_t pMag = pBits & 0x7FFFFFFFu;
        if (pExp != 0u && pExp != 0x7F800000u && pMag != 0x7F7FFFFFu)
        {
            if (pBits & 0x80000000u)
                extraSticky |= 0x2u;
        }
        else
        {
            float pCopy = product;
            const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
            const uint8_t productFlags = normalizeFmacExactResult(pCopy, exactProduct);
            extraSticky |= productFlags & 0xFu;
        }
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    Vu1FastSidecar &sc = vuSidecar(this);
    const uint32_t freeMask = (~sc.flagMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.flagMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.mac = mac;
    entry.status = status;
    entry.extraSticky = extraSticky;
    entry.writesMac = true;
    entry.writesStatus = true;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    const Vu1FastSidecar &sc = vuSidecar(this);
    if (!sc.codeReadsMac && !sc.codeReadsStatus)
    {
        for (uint32_t c = 0; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            uint32_t bits = 0u;
            std::memcpy(&bits, &result[c], sizeof(bits));
            const uint32_t exp = bits & 0x7F800000u;
            if (exp == 0u)
            {
                bits &= 0x80000000u;
                std::memcpy(&result[c], &bits, sizeof(bits));
            }
            else if (exp == 0x7F800000u)
            {
                bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
                std::memcpy(&result[c], &bits, sizeof(bits));
            }
        }
        applyDest(dst, result, dest);
        return;
    }
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, sc.codeReadsStatus ? calculateFmacProductSticky(dest) : 0u);
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    const Vu1FastSidecar &sc = vuSidecar(this);
    if (!sc.codeReadsMac && !sc.codeReadsStatus)
    {
        for (uint32_t c = 0; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            uint32_t bits = 0u;
            std::memcpy(&bits, &result[c], sizeof(bits));
            const uint32_t exp = bits & 0x7F800000u;
            if (exp == 0u)
            {
                bits &= 0x80000000u;
                std::memcpy(&result[c], &bits, sizeof(bits));
            }
            else if (exp == 0x7F800000u)
            {
                bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
                std::memcpy(&result[c], &bits, sizeof(bits));
            }
        }
        applyDestAcc(result, dest);
        return;
    }
    uint8_t laneFlags[4]{};
    normalizeFmacResult(result, dest, laneFlags);
    updateFmacFlags(laneFlags, dest, sc.codeReadsStatus ? calculateFmacProductSticky(dest) : 0u);
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    Vu1FastSidecar &sc = vuSidecar(this);
    uint32_t m = sc.flagMask;
    while (m)
    {
        const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
        m &= m - 1u;
        if (m_flagPipeline[idx].issueCycle == m_cycle)
            m_flagPipeline[idx].writesStatus = false;
    }

    const uint32_t freeMask = (~sc.flagMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFFEu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.flagMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
    entry.writesSticky = true;
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    Vu1FastSidecar &sc = vuSidecar(this);
    const uint32_t freeMask = (~sc.flagMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(true, 0xFFFFFFFDu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.flagMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.clip = m_workingClip;
    entry.writesClip = true;
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    Vu1FastSidecar &sc = vuSidecar(this);
    uint32_t m = sc.flagMask;
    while (m)
    {
        const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
        m &= m - 1u;
        if (m_flagPipeline[idx].issueCycle == m_cycle)
            m_flagPipeline[idx].writesClip = false;
    }
    const uint32_t freeMask = (~sc.flagMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFFAu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.flagMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.clip = m_workingClip;
    entry.writesClip = true;
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    m_fdiv.valid = true;
    m_fdiv.readyCycle = m_cycle + latency;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    Vu1FastSidecar &sc = vuSidecar(this);
    const uint32_t freeMask = (~sc.efuMask) & 0x3u;
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFF9u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.efuMask |= (1u << idx);
    ScalarPipelineEntry &entry = m_efu[idx];
    entry.valid = true;
    entry.readyCycle = m_cycle + latency;
    entry.value = value;
    // EFU throughput is one cycle shorter than result visibility.
    m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if (m_activeVuData && address + 16u <= m_activeVuDataSize)
    {
        if (laneMask == 0xFu)
        {
            std::memcpy(m_activeVuData + address, words, 16u);
        }
        else
        {
            uint32_t oldWords[4];
            std::memcpy(oldWords, m_activeVuData + address, sizeof(oldWords));
            if (laneMask & 0x8u) oldWords[0] = words[0];
            if (laneMask & 0x4u) oldWords[1] = words[1];
            if (laneMask & 0x2u) oldWords[2] = words[2];
            if (laneMask & 0x1u) oldWords[3] = words[3];
            std::memcpy(m_activeVuData + address, oldWords, sizeof(oldWords));
        }
    }
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    Vu1FastSidecar &sc = vuSidecar(this);
    const uint32_t freeMask = (~sc.vfMask) & ((1u << kMaxPendingVfWrites) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFF7u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.vfMask |= (1u << idx);
    PendingVfWrite &write = m_vfWritePipeline[idx];
    write.valid = true;
    write.readyCycle = m_cycle + latency;
    write.sequence = ++m_nextWriteSequence;
    write.reg = reg;
    write.laneMask = laneMask;
    std::memcpy(write.value.data(), value, 16u);
    if (laneMask & 0x8u) m_vfLatestWrite[reg][0] = write.sequence;
    if (laneMask & 0x4u) m_vfLatestWrite[reg][1] = write.sequence;
    if (laneMask & 0x2u) m_vfLatestWrite[reg][2] = write.sequence;
    if (laneMask & 0x1u) m_vfLatestWrite[reg][3] = write.sequence;
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    Vu1FastSidecar &sc = vuSidecar(this);
    const uint32_t freeMask = (~sc.viMask) & ((1u << kMaxPendingViWrites) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFF6u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.viMask |= (1u << idx);
    PendingViWrite &write = m_viWritePipeline[idx];
    write.valid = true;
    write.readyCycle = m_cycle + latency;
    write.sequence = ++m_nextWriteSequence;
    write.reg = reg;
    write.value = value;
    m_viLatestWrite[reg] = write.sequence;
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    Vu1FastSidecar &sc = vuSidecar(this);
    const uint32_t freeMask = (~sc.accMask) & ((1u << kMaxPendingAccWrites) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(true, 0xFFFFFFF5u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    sc.accMask |= (1u << idx);
    PendingAccWrite &write = m_accWritePipeline[idx];
    write.valid = true;
    write.readyCycle = m_cycle + latency;
    write.sequence = ++m_nextWriteSequence;
    write.laneMask = laneMask;
    std::memcpy(write.value.data(), value, 16u);
    if (laneMask & 0x8u) m_accLatestWrite[0] = write.sequence;
    if (laneMask & 0x4u) m_accLatestWrite[1] = write.sequence;
    if (laneMask & 0x2u) m_accLatestWrite[2] = write.sequence;
    if (laneMask & 0x1u) m_accLatestWrite[3] = write.sequence;
}

void VU1Interpreter::commitReadyPipelines()
{
    Vu1FastSidecar &sc = vuSidecar(this);

    if (uint32_t m = sc.flagMask)
    {
        while (m)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            if (entry.readyCycle > m_cycle)
                continue;

            if (entry.writesMac)
                m_state.mac = entry.mac;
            if (entry.writesStatus)
            {
                const uint32_t current = entry.status & 0xFu;
                m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
            }
            if (entry.writesSticky)
            {
                m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
            }
            if (entry.writesClip)
                m_state.clip = entry.clip;
            entry.valid = false;
            sc.flagMask &= ~(1u << idx);
        }
    }

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv.valid = false;
    }

    if (uint32_t m = sc.efuMask)
    {
        while (m)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            ScalarPipelineEntry &entry = m_efu[idx];
            if (entry.readyCycle <= m_cycle)
            {
                m_state.p = entry.value;
                entry.valid = false;
                sc.efuMask &= ~(1u << idx);
            }
        }
    }

    if (uint32_t m = sc.storeMask)
    {
        while (m)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingStore &store = m_storePipeline[idx];
            if (store.readyCycle > m_cycle)
                continue;
            if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
            {
                if (store.laneMask == 0xFu)
                {
                    std::memcpy(m_activeVuData + store.address, store.words.data(), 16u);
                }
                else
                {
                    uint32_t oldWords[4];
                    std::memcpy(oldWords, m_activeVuData + store.address, sizeof(oldWords));
                    if (store.laneMask & 0x8u) oldWords[0] = store.words[0];
                    if (store.laneMask & 0x4u) oldWords[1] = store.words[1];
                    if (store.laneMask & 0x2u) oldWords[2] = store.words[2];
                    if (store.laneMask & 0x1u) oldWords[3] = store.words[3];
                    std::memcpy(m_activeVuData + store.address, oldWords, sizeof(oldWords));
                }
            }
            store.valid = false;
            sc.storeMask &= ~(1u << idx);
        }
    }

    if (uint32_t m = sc.vfMask)
    {
        while (m)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingVfWrite &write = m_vfWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            const uint8_t reg = write.reg;
            const uint64_t seq = write.sequence;
            const uint8_t lm = write.laneMask;
            if ((lm & 0x8u) && m_vfLatestWrite[reg][0] == seq) m_state.vf[reg][0] = write.value[0];
            if ((lm & 0x4u) && m_vfLatestWrite[reg][1] == seq) m_state.vf[reg][1] = write.value[1];
            if ((lm & 0x2u) && m_vfLatestWrite[reg][2] == seq) m_state.vf[reg][2] = write.value[2];
            if ((lm & 0x1u) && m_vfLatestWrite[reg][3] == seq) m_state.vf[reg][3] = write.value[3];
            write.valid = false;
            sc.vfMask &= ~(1u << idx);
        }
    }

    if (uint32_t m = sc.viMask)
    {
        while (m)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingViWrite &write = m_viWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            if (m_viLatestWrite[write.reg] == write.sequence)
                m_state.vi[write.reg] = static_cast<int16_t>(write.value);
            write.valid = false;
            sc.viMask &= ~(1u << idx);
        }
    }

    if (uint32_t m = sc.accMask)
    {
        while (m)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingAccWrite &write = m_accWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            const uint64_t seq = write.sequence;
            const uint8_t lm = write.laneMask;
            if ((lm & 0x8u) && m_accLatestWrite[0] == seq) m_state.acc[0] = write.value[0];
            if ((lm & 0x4u) && m_accLatestWrite[1] == seq) m_state.acc[1] = write.value[1];
            if ((lm & 0x2u) && m_accLatestWrite[2] == seq) m_state.acc[2] = write.value[2];
            if ((lm & 0x1u) && m_accLatestWrite[3] == seq) m_state.acc[3] = write.value[3];
            write.valid = false;
            sc.accMask &= ~(1u << idx);
        }
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t srcStart = (m_xgkick.sourceAddress + qwordOffset) % m_activeVuDataSize;
        if (srcStart + 16u <= m_activeVuDataSize)
        {
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + srcStart, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = (srcStart + i) % m_activeVuDataSize;
                m_xgkick.packet[qwordOffset + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    ++t_vu1XgkickCount;
    if (t_vu1XgkickCapture != nullptr)
    {
        if (m_xgkick.totalBytes >= 16u)
        {
            const uint32_t sz = m_xgkick.totalBytes;
            const size_t cur = t_vu1XgkickCapture->size();
            t_vu1XgkickCapture->resize(cur + 4u + sz);
            std::memcpy(t_vu1XgkickCapture->data() + cur, &sz, 4u);
            std::memcpy(t_vu1XgkickCapture->data() + cur + 4u, m_xgkick.packet.data(), sz);
        }
    }
    else if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void ps2SetVu1XgkickCapture(std::vector<uint8_t> *buf)
{
    t_vu1XgkickCapture = buf;
}

uint32_t ps2ConsumeVu1XgkickCount()
{
    const uint32_t c = t_vu1XgkickCount;
    t_vu1XgkickCount = 0u;
    return c;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = (qwordAddress * 16u) % m_activeVuDataSize;
    uint32_t offset = 0u;
    bool eop = false;
    while (!eop)
    {
        if (offset + 16u > XgkickPipeline::kBufferSize)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            return;
        }
        const uint32_t tagSrc = (sourceAddress + offset) % m_activeVuDataSize;
        uint64_t tagLo = 0u;
        if (tagSrc + 8u <= m_activeVuDataSize)
        {
            std::memcpy(&tagLo, m_activeVuData + tagSrc, sizeof(tagLo));
        }
        else
        {
            uint8_t tmp[8];
            for (uint32_t i = 0; i < 8u; ++i)
                tmp[i] = m_activeVuData[(tagSrc + i) % m_activeVuDataSize];
            std::memcpy(&tagLo, tmp, sizeof(tagLo));
        }

        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (nreg == 0u)
            nreg = 16u;

        uint64_t tagBytes = 16u;
        if (format == 0u)
            tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
        else if (format == 1u)
            tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
        else if (format == 2u || format == 3u)
            tagBytes += static_cast<uint64_t>(nloop) * 16u;
        else
        {
            reportReservedInstruction(false, 0xFFFFFFF8u);
            return;
        }

        if (tagBytes > XgkickPipeline::kBufferSize - offset)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            return;
        }

        const uint32_t copyLen = static_cast<uint32_t>(tagBytes);
        uint32_t remaining = copyLen;
        uint32_t dstOff = offset;
        uint32_t srcOff = tagSrc;
        while (remaining > 0u)
        {
            const uint32_t chunk = std::min<uint32_t>(remaining, m_activeVuDataSize - srcOff);
            std::memcpy(m_xgkick.packet.data() + dstOff, m_activeVuData + srcOff, chunk);
            dstOff += chunk;
            srcOff += chunk;
            if (srcOff >= m_activeVuDataSize)
                srcOff -= m_activeVuDataSize;
            remaining -= chunk;
        }

        offset += copyLen;
        eop = ((tagLo >> 15) & 1u) != 0u;
    }

    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.totalBytes = offset;
    m_xgkick.copiedBytes = offset;
    finishXgkick();
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    commitReadyPipelines();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    if (targetCycle <= m_cycle)
        return;
    m_cycle = targetCycle;
    m_state.cycles = m_cycle;
    commitReadyPipelines();
}

bool VU1Interpreter::pipelinesPending() const
{
    if (m_fdiv.valid || m_xgkick.active)
        return true;
    const Vu1FastSidecar &sc = vuSidecar(this);
    return (sc.flagMask | sc.efuMask | sc.storeMask | sc.vfMask | sc.viMask | sc.accMask) != 0u;
}

void VU1Interpreter::flushPipelines()
{
    Vu1FastSidecar &sc = vuSidecar(this);
    while (m_fdiv.valid || sc.flagMask != 0u || sc.efuMask != 0u)
    {
        uint64_t nextCycle = UINT64_MAX;
        if (m_fdiv.valid && m_fdiv.readyCycle < nextCycle)
            nextCycle = m_fdiv.readyCycle;
        uint32_t fm = sc.flagMask;
        while (fm)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(fm));
            fm &= fm - 1u;
            if (m_flagPipeline[idx].readyCycle < nextCycle)
                nextCycle = m_flagPipeline[idx].readyCycle;
        }
        uint32_t em = sc.efuMask;
        while (em)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(em));
            em &= em - 1u;
            if (m_efu[idx].readyCycle < nextCycle)
                nextCycle = m_efu[idx].readyCycle;
        }
        if (nextCycle == UINT64_MAX)
            break;
        if (nextCycle > m_cycle)
        {
            m_cycle = nextCycle;
            m_state.cycles = m_cycle;
        }
        commitReadyPipelines();
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const auto checkVfReads = [&](const InstructionUsage &usage)
    {
        for (uint32_t index = 0; index < usage.vfReadCount; ++index)
        {
            const VfAccess &access = usage.vfRead[index];
            const auto &rdy = m_vfReady[access.reg];
            const uint8_t lm = access.lanes;
            if ((lm & 0x8u) && rdy[0] > ready) ready = rdy[0];
            if ((lm & 0x4u) && rdy[1] > ready) ready = rdy[1];
            if ((lm & 0x2u) && rdy[2] > ready) ready = rdy[2];
            if ((lm & 0x1u) && rdy[3] > ready) ready = rdy[3];
        }
    };
    checkVfReads(decoded.upperUsage);
    checkVfReads(decoded.lowerUsage);

    if (const uint8_t accR = decoded.upperUsage.accRead)
    {
        if ((accR & 0x8u) && m_accReady[0] > ready) ready = m_accReady[0];
        if ((accR & 0x4u) && m_accReady[1] > ready) ready = m_accReady[1];
        if ((accR & 0x2u) && m_accReady[2] > ready) ready = m_accReady[2];
        if ((accR & 0x1u) && m_accReady[3] > ready) ready = m_accReady[3];
    }

    if (uint32_t viR = static_cast<uint32_t>(decoded.lowerUsage.viRead & 0xFFFEu))
    {
        while (viR)
        {
            const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viR));
            viR &= viR - 1u;
            if (m_viReady[reg] > ready)
                ready = m_viReady[reg];
        }
    }

    const Pipeline lp = decoded.lowerUsage.pipeline;
    if (lp == PipelineFdiv && m_fdiv.valid && m_fdiv.readyCycle > ready)
        ready = m_fdiv.readyCycle;
    else if (lp == PipelineEfu && m_efuResourceReady > ready)
        ready = m_efuResourceReady;
    else if (lp == PipelineXgkick && m_xgkick.active && m_cycle + 1u > ready)
        ready = m_cycle + 1u;

    if (decoded.lowerUsage.waitQ && m_fdiv.valid && m_fdiv.readyCycle > ready)
        ready = m_fdiv.readyCycle;
    if (decoded.lowerUsage.waitP)
    {
        if (uint32_t em = vuSidecar(this).efuMask)
        {
            while (em)
            {
                const uint32_t idx = static_cast<uint32_t>(std::countr_zero(em));
                em &= em - 1u;
                if (m_efu[idx].readyCycle > ready)
                    ready = m_efu[idx].readyCycle;
            }
        }
    }
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint64_t rdyCycle = m_cycle + (decoded.lowerUsage.vfLatency != 0u
                                                 ? decoded.lowerUsage.vfLatency
                                                 : decoded.lowerUsage.latency);
        auto &rdy = m_vfReady[lowerWrite.reg];
        const uint8_t lm = lowerWrite.lanes;
        if (lm & 0x8u) rdy[0] = rdyCycle;
        if (lm & 0x4u) rdy[1] = rdyCycle;
        if (lm & 0x2u) rdy[2] = rdyCycle;
        if (lm & 0x1u) rdy[3] = rdyCycle;
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint64_t rdyCycle = m_cycle + (decoded.upperUsage.vfLatency != 0u
                                                 ? decoded.upperUsage.vfLatency
                                                 : decoded.upperUsage.latency);
        auto &rdy = m_vfReady[upperWrite.reg];
        const uint8_t lm = upperWrite.lanes;
        if (lm & 0x8u) rdy[0] = rdyCycle;
        if (lm & 0x4u) rdy[1] = rdyCycle;
        if (lm & 0x2u) rdy[2] = rdyCycle;
        if (lm & 0x1u) rdy[3] = rdyCycle;
    }

    if (uint32_t viW = static_cast<uint32_t>(decoded.lowerUsage.viWrite & 0xFFFEu))
    {
        const uint64_t rdyCycle = m_cycle + (decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency);
        while (viW)
        {
            const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viW));
            viW &= viW - 1u;
            m_viReady[reg] = rdyCycle;
        }
    }
    if (const uint8_t accW = decoded.upperUsage.accWrite)
    {
        const uint64_t rdyCycle = m_cycle + kAccForwardLatency;
        if (accW & 0x8u) m_accReady[0] = rdyCycle;
        if (accW & 0x4u) m_accReady[1] = rdyCycle;
        if (accW & 0x2u) m_accReady[2] = rdyCycle;
        if (accW & 0x1u) m_accReady[3] = rdyCycle;
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x77:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7C:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x79:
            usage.latency = 29u;
            break;
        case 0x7D:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    const bool populateFast = (m_unit == Unit::VU1);

#ifdef PS2X_VU1_X64_JIT
    std::unique_lock<std::mutex> jitProgLock(s_vu1JitCompileMutex, std::defer_lock);
    if (populateFast)
    {
        jitProgLock.lock();
        ensureVu1JitArena();
        const uint64_t h = hashVu1Code(vuCode, codeSize);
        Vu1ProgramCacheSlot *hit = nullptr;
        for (auto &slot : s_vu1ProgCache)
        {
            if (slot.valid && slot.hash == h && slot.codeSize == codeSize)
            {
                hit = &slot;
                break;
            }
        }
        if (hit)
        {
            hit->lruTick = ++s_vu1ProgCacheLru;
            s_activeFastCache = hit->fastCache;
            s_activeJitBlocks = hit->jitBlocks;
            s_vu1FastCacheOwner = this;
            Vu1FastSidecar &sc = vuSidecar(this);
            sc.codeReadsMac = hit->readsMac;
            sc.codeReadsStatus = hit->readsStatus;
            sc.codeReadsClip = hit->readsClip;
            m_cachedVuCode = vuCode;
            m_cachedMemory = memory;
            m_cachedCodeSize = codeSize;
            m_cachedCodeGeneration = generation;
            m_decodedCodeCacheValid = true;
            return;
        }
        if (s_vu1JitArenaPos + 512u * 1024u > kVu1JitArenaSize)
            resetAllVu1ProgCaches();

        Vu1ProgramCacheSlot *victim = &s_vu1ProgCache[0];
        for (auto &slot : s_vu1ProgCache)
        {
            if (!slot.valid) { victim = &slot; break; }
            if (slot.lruTick < victim->lruTick) victim = &slot;
        }
        victim->valid = true;
        victim->hash = h;
        victim->codeSize = codeSize;
        victim->lruTick = ++s_vu1ProgCacheLru;
        std::memset(victim->jitBlocks, 0, sizeof(victim->jitBlocks));
        s_activeFastCache = victim->fastCache;
        s_activeJitBlocks = victim->jitBlocks;
    }
#endif

    bool readsMac = false;
    bool readsStatus = false;
    bool readsClip = false;
    for (uint32_t i = 0; i < pairCount; ++i)
    {
        const DecodedInstructionPair p = decodeInstructionPair(vuCode, i * 8u);
        m_decodedCodeCache[i] = p;
        if (!p.iBit)
        {
            const uint8_t opHi = static_cast<uint8_t>((p.lower >> 25) & 0x7Fu);
            if (opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu)
                readsMac = true;
            else if (opHi == 0x14u || opHi == 0x15u || opHi == 0x16u || opHi == 0x17u)
                readsStatus = true;
            else if (opHi == 0x10u || opHi == 0x11u || opHi == 0x12u || opHi == 0x13u || opHi == 0x1Cu)
                readsClip = true;
        }
        if (populateFast)
        {
            decodeFastPair(s_activeFastCache[i], p.upper, p.lower, p.upperVfShadowReg,
                           p.lowerUsage.viWrite, p.lowerUsage.delaysNextBranchRead,
                           p.lowerUsage.pipeline == PipelineBranch,
                           p.upperUsage.reserved || p.lowerUsage.reserved);
        }
    }
    if (populateFast)
    {
        s_vu1FastCacheOwner = this;
        // Precompute static VF/ACC/VI pipeline stall cycles per instruction pair.
        // Without this, Fast C++ / x64 JIT advance m_cycle by 1 per pair, which can
        // cause FDIV (Q), EFU (P), MAC, or CLIP commits to land late when an earlier
        // instruction stalled on a VF/ACC/VI hazard (e.g. DIV Q followed by a VF stall).
        {
            bool isBranchTarget[2048]{};
            bool isUncondBranch[2048]{};
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                const uint8_t lo = s_activeFastCache[i].lOp;
                if (lo == FL_B || lo == FL_BAL || (lo >= FL_IBEQ && lo <= FL_IBGEZ))
                {
                    const uint32_t tgt = ((i + 1u + static_cast<uint32_t>(static_cast<int32_t>(s_activeFastCache[i].lImm))) & 0x7FFu);
                    if (tgt < pairCount)
                        isBranchTarget[tgt] = true;
                    if (lo == FL_B || lo == FL_BAL)
                        isUncondBranch[i] = true;
                }
                else if (lo == FL_JR || lo == FL_JALR)
                {
                    isUncondBranch[i] = true;
                    if (lo == FL_JALR && i + 2u < pairCount)
                        isBranchTarget[i + 2u] = true;
                }
                if (lo == FL_BAL && i + 2u < pairCount)
                    isBranchTarget[i + 2u] = true;
            }

            uint32_t simCycle = 0u;
            uint32_t fdivReady = 0u;
            uint32_t vfReady[32][4]{};
            uint32_t accReady[4]{};
            uint32_t viReady[16]{};
            auto resetReady = [&]()
            {
                simCycle = 0u;
                fdivReady = 0u;
                std::memset(vfReady, 0, sizeof(vfReady));
                std::memset(accReady, 0, sizeof(accReady));
                std::memset(viReady, 0, sizeof(viReady));
            };

            for (uint32_t i = 0; i < pairCount; ++i)
            {
                // Only reset pipeline readiness after an unconditional branch delay slot or E-bit delay slot.
                // Do NOT reset at fall-through branch targets (isBranchTarget[i]): fall-through instructions
                // still have live FMAC/LSU/FDIV hazards from i-1..i-3 (e.g. SH:SM 0x1138 MSUB.w+DIV -> 0x1140 target -> 0x1150 MAXx.w).
                if (i >= 2u && (isUncondBranch[i - 2u] || (s_activeFastCache[i - 2u].flags & 1u)))
                    resetReady();

                const DecodedInstructionPair &d = m_decodedCodeCache[i];
                uint32_t ready = simCycle;
                const auto checkVf = [&](const InstructionUsage &usage)
                {
                    for (uint32_t k = 0; k < usage.vfReadCount; ++k)
                    {
                        const VfAccess &a = usage.vfRead[k];
                        const uint8_t lm = a.lanes;
                        const auto &rdy = vfReady[a.reg];
                        if ((lm & 0x8u) && rdy[0] > ready) ready = rdy[0];
                        if ((lm & 0x4u) && rdy[1] > ready) ready = rdy[1];
                        if ((lm & 0x2u) && rdy[2] > ready) ready = rdy[2];
                        if ((lm & 0x1u) && rdy[3] > ready) ready = rdy[3];
                    }
                };
                checkVf(d.upperUsage);
                checkVf(d.lowerUsage);

                if (const uint8_t accR = d.upperUsage.accRead)
                {
                    if ((accR & 0x8u) && accReady[0] > ready) ready = accReady[0];
                    if ((accR & 0x4u) && accReady[1] > ready) ready = accReady[1];
                    if ((accR & 0x2u) && accReady[2] > ready) ready = accReady[2];
                    if ((accR & 0x1u) && accReady[3] > ready) ready = accReady[3];
                }
                if (uint32_t viR = static_cast<uint32_t>(d.lowerUsage.viRead & 0xFFFEu))
                {
                    while (viR)
                    {
                        const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viR));
                        viR &= viR - 1u;
                        if (viReady[reg] > ready)
                            ready = viReady[reg];
                    }
                }

                const uint32_t stall = ready - simCycle;
                s_activeFastCache[i].preStall = static_cast<uint8_t>(std::min<uint32_t>(stall, 7u));

                const uint8_t lo = s_activeFastCache[i].lOp;
                if (lo == FL_WAITQ || lo == FL_DIV || lo == FL_SQRT || lo == FL_RSQRT)
                {
                    if (fdivReady > ready)
                        ready = fdivReady;
                }
                simCycle = ready;
                if (lo == FL_WAITQ)
                    fdivReady = 0u;
                else if (lo == FL_DIV || lo == FL_SQRT)
                    fdivReady = simCycle + 7u;
                else if (lo == FL_RSQRT)
                    fdivReady = simCycle + 13u;

                const VfAccess lowerWrite = d.lowerUsage.vfWrite;
                if (lowerWrite.reg != 0u && d.suppressedLowerVf != lowerWrite.reg)
                {
                    const uint32_t rdyCycle = simCycle + (d.lowerUsage.vfLatency != 0u ? d.lowerUsage.vfLatency : d.lowerUsage.latency);
                    auto &rdy = vfReady[lowerWrite.reg];
                    const uint8_t lm = lowerWrite.lanes;
                    if (lm & 0x8u) rdy[0] = rdyCycle;
                    if (lm & 0x4u) rdy[1] = rdyCycle;
                    if (lm & 0x2u) rdy[2] = rdyCycle;
                    if (lm & 0x1u) rdy[3] = rdyCycle;
                }
                const VfAccess upperWrite = d.upperUsage.vfWrite;
                if (upperWrite.reg != 0u)
                {
                    const uint32_t rdyCycle = simCycle + (d.upperUsage.vfLatency != 0u ? d.upperUsage.vfLatency : d.upperUsage.latency);
                    auto &rdy = vfReady[upperWrite.reg];
                    const uint8_t lm = upperWrite.lanes;
                    if (lm & 0x8u) rdy[0] = rdyCycle;
                    if (lm & 0x4u) rdy[1] = rdyCycle;
                    if (lm & 0x2u) rdy[2] = rdyCycle;
                    if (lm & 0x1u) rdy[3] = rdyCycle;
                }
                if (uint32_t viW = static_cast<uint32_t>(d.lowerUsage.viWrite & 0xFFFEu))
                {
                    const uint32_t rdyCycle = simCycle + (d.lowerUsage.viLatency != 0u ? d.lowerUsage.viLatency : d.lowerUsage.latency);
                    while (viW)
                    {
                        const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viW));
                        viW &= viW - 1u;
                        viReady[reg] = rdyCycle;
                    }
                }
                if (const uint8_t accW = d.upperUsage.accWrite)
                {
                    const uint32_t rdyCycle = simCycle + kAccForwardLatency;
                    if (accW & 0x8u) accReady[0] = rdyCycle;
                    if (accW & 0x4u) accReady[1] = rdyCycle;
                    if (accW & 0x2u) accReady[2] = rdyCycle;
                    if (accW & 0x1u) accReady[3] = rdyCycle;
                }
                ++simCycle;
            }
        }
        // Compute which FMAC pairs' MAC flags can actually reach an FMEQ/FMAND/FMOR.
        if (readsMac)
        {
            auto isFmacUpper = [](uint8_t uOp) -> bool
            {
                return uOp != FU_NOP && uOp != FU_MAXbc && uOp != FU_MINIbc &&
                       uOp != FU_MAXi && uOp != FU_MINIi && uOp != FU_MAX && uOp != FU_MINI &&
                       uOp != FU_ABS && uOp != FU_CLIP &&
                       !(uOp >= FU_ITOF0 && uOp <= FU_FTOI15);
            };
            auto isMacReader = [](uint8_t lOp) -> bool
            {
                return lOp == FL_FMEQ || lOp == FL_FMAND || lOp == FL_FMOR || lOp == FL_FALLBACK;
            };
            uint32_t returnTargets[64]{};
            uint32_t returnTargetCount = 0u;
            bool hasIndirectJump = false;
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                const uint8_t lo = s_activeFastCache[i].lOp;
                if (lo == FL_BAL || lo == FL_JALR)
                {
                    if (i + 2u < pairCount && returnTargetCount < 64u)
                        returnTargets[returnTargetCount++] = i + 2u;
                }
                if (lo == FL_JR || lo == FL_JALR)
                    hasIndirectJump = true;
            }
            uint8_t liveIn[2048]{};
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                if (isMacReader(s_activeFastCache[i].lOp))
                {
                    const uint8_t p = s_activeFastCache[i].preStall;
                    liveIn[i] = (p >= 4u) ? 0x10u : static_cast<uint8_t>(1u << p);
                }
            }
            auto transfer = [&](uint32_t idx, uint8_t outMask) -> uint8_t
            {
                if (outMask == 0u)
                    return 0u;
                const bool fmac = isFmacUpper(s_activeFastCache[idx].uOp);
                uint8_t inMask = static_cast<uint8_t>((outMask & 0x07u) << 1);
                if (outMask & 0x08u) inMask |= 0x10u;
                if ((outMask & 0x10u) && !fmac) inMask |= 0x10u;
                for (uint8_t s = 0u; s < s_activeFastCache[idx].preStall; ++s)
                {
                    uint8_t shifted = static_cast<uint8_t>((inMask & 0x07u) << 1);
                    if (inMask & 0x18u) shifted |= 0x10u;
                    inMask = shifted;
                }
                return inMask;
            };
            bool changed = true;
            for (int iter = 0; iter < 64 && changed; ++iter)
            {
                changed = false;
                for (int ii = static_cast<int>(pairCount) - 1; ii >= 0; --ii)
                {
                    const uint32_t i = static_cast<uint32_t>(ii);
                    uint8_t outMask = 0u;
                    bool uncondDelaySlot = false;
                    if (i > 0u)
                    {
                        const FastVuPair &prev = s_activeFastCache[i - 1u];
                        const uint8_t plo = prev.lOp;
                        if (plo == FL_B || plo == FL_BAL || (plo >= FL_IBEQ && plo <= FL_IBGEZ))
                        {
                            const uint32_t tgt = ((i + static_cast<uint32_t>(static_cast<int32_t>(prev.lImm))) & 0x7FFu);
                            if (tgt < pairCount) outMask |= liveIn[tgt];
                            if (plo == FL_B || plo == FL_BAL) uncondDelaySlot = true;
                        }
                        else if (plo == FL_JR || plo == FL_JALR)
                        {
                            // Conservative top element (0x1F) for indirect jumps: sound for any
                            // jump-table or return target without marking every FMAC in the program.
                            outMask |= 0x1Fu;
                            uncondDelaySlot = true;
                        }
                    }
                    if (!uncondDelaySlot && i + 1u < pairCount)
                        outMask |= liveIn[i + 1u];
                    const uint8_t newIn = static_cast<uint8_t>(liveIn[i] | transfer(i, outMask));
                    if (newIn != liveIn[i]) { liveIn[i] = newIn; changed = true; }
                }
            }
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                if (!isFmacUpper(s_activeFastCache[i].uOp))
                    continue;
                uint8_t outMask = 0u;
                bool uncondDelaySlot = false;
                if (i > 0u)
                {
                    const FastVuPair &prev = s_activeFastCache[i - 1u];
                    const uint8_t plo = prev.lOp;
                    if (plo == FL_B || plo == FL_BAL || (plo >= FL_IBEQ && plo <= FL_IBGEZ))
                    {
                        const uint32_t tgt = ((i + static_cast<uint32_t>(static_cast<int32_t>(prev.lImm))) & 0x7FFu);
                        if (tgt < pairCount) outMask |= liveIn[tgt];
                        if (plo == FL_B || plo == FL_BAL) uncondDelaySlot = true;
                    }
                    else if (plo == FL_JR || plo == FL_JALR)
                    {
                        outMask |= 0x1Fu;
                        uncondDelaySlot = true;
                    }
                }
                if (!uncondDelaySlot && i + 1u < pairCount)
                    outMask |= liveIn[i + 1u];
                // FMAC at i commits its MAC flags 4 cycles later (i+4), so only MAC readers at
                // distance >= 4 (outMask bits 3 and 4 = 0x18) can ever observe it!
                if (outMask & 0x18u)
                    s_activeFastCache[i].flags |= 0x40u;
            }
        }
#ifdef PS2X_VU1_X64_JIT
        for (auto &slot : s_vu1ProgCache)
        {
            if (slot.fastCache == s_activeFastCache)
            {
                slot.readsMac = readsMac;
                slot.readsStatus = readsStatus;
                slot.readsClip = readsClip;
                break;
            }
        }
#endif
    }
    Vu1FastSidecar &sc = vuSidecar(this);
    sc.codeReadsMac = readsMac;
    sc.codeReadsStatus = readsStatus;
    sc.codeReadsClip = readsClip;

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

#include <chrono>
extern bool ps2IsMtvuProfiling();
extern void ps2AddVu1Prof(uint64_t ns, uint64_t jitBlocks, uint64_t interpSteps);

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    const bool vuProf = ps2IsMtvuProfiling();
    const auto vuProfT0 = vuProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct ScopedVuProf {
        bool en;
        std::chrono::steady_clock::time_point t0;
        uint64_t jitB = 0u, interpS = 0u;
        ~ScopedVuProf() {
            if (en) {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
                ps2AddVu1Prof(static_cast<uint64_t>(ns), jitB, interpS);
            }
        }
    } vuProfScope{vuProf, vuProfT0};
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const unsigned int prevMxcsr = _mm_getcsr();
    // Set Round-Toward-Zero (0x6000) + Flush-To-Zero (0x8000) + Denormals-Are-Zero (0x0040)
    _mm_setcsr((prevMxcsr & ~0x6000u) | 0xE040u);
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;

    const bool useDecodedCache = memory != nullptr &&
                                 ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                  (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (useDecodedCache)
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != generation)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
    }

    Vu1FastSidecar &sc = vuSidecar(this);
    if (m_fdiv.valid || sc.flagMask != 0u || sc.efuMask != 0u)
        commitReadyPipelines();

    // Ultra-fast SSE inlined VU1 execution path when STATUS flags are not read by the program
    // (MAC and CLIP flags are tracked cycle-accurately via 4-slot local ring buffers!)
    if (useDecodedCache && m_unit == Unit::VU1 && s_vu1FastCacheOwner == this &&
        !sc.codeReadsStatus && (dataSize & (dataSize - 1u)) == 0u && dataSize >= 16u)
    {
        const uint32_t dataMask = dataSize - 1u;
        const uint32_t pcMask = 0x3FFFu;
        const bool trackMac = sc.codeReadsMac;
        const bool trackClip = sc.codeReadsClip;
        const __m128 kSignClear = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
        const __m128 kMaxVal = _mm_set1_ps(3.4028234663852886e+38f);
        const __m128 kZero = _mm_setzero_ps();
        static constexpr uint8_t kBitRev4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

        uint16_t macRing[4]{};
        uint8_t macRingMask = 0u;
        uint32_t clipRing[4]{};
        uint8_t clipRingMask = 0u;

        // Import any pre-existing pending flag entries (rare: mid-program resume)
        if (uint32_t fm = sc.flagMask)
        {
            while (fm)
            {
                const uint32_t idx = static_cast<uint32_t>(std::countr_zero(fm));
                fm &= fm - 1u;
                FlagPipelineEntry &e = m_flagPipeline[idx];
                if (e.readyCycle > m_cycle && e.readyCycle <= m_cycle + 4u)
                {
                    const uint32_t slot = static_cast<uint32_t>(e.readyCycle) & 3u;
                    if (e.writesMac)
                    {
                        macRing[slot] = static_cast<uint16_t>(e.mac);
                        macRingMask |= static_cast<uint8_t>(1u << slot);
                    }
                    if (e.writesClip)
                    {
                        clipRing[slot] = e.clip;
                        clipRingMask |= static_cast<uint8_t>(1u << slot);
                    }
                }
                e.valid = false;
                sc.flagMask &= ~(1u << idx);
            }
        }

        auto finishFmac = [&](float *dst, bool doStore, __m128 raw, uint8_t dest, bool needMac)
        {
            const __m128 clamped = clampVuPs(raw);
            if (needMac) [[unlikely]]
            {
                const uint32_t sBits = kBitRev4[_mm_movemask_ps(clamped)] & dest;
                const uint32_t zBits = kBitRev4[_mm_movemask_ps(_mm_cmpeq_ps(clamped, kZero))] & dest;
                const uint32_t oBits = kBitRev4[_mm_movemask_ps(_mm_cmpgt_ps(_mm_and_ps(raw, kSignClear), kMaxVal))] & dest;
                const uint32_t slot = static_cast<uint32_t>(m_cycle) & 3u;
                macRing[slot] = static_cast<uint16_t>(zBits | (sBits << 4) | (oBits << 12));
                macRingMask |= static_cast<uint8_t>(1u << slot);
            }
            if (doStore)
                storeMaskPs(dst, clamped, dest);
        };

        auto advanceRingOne = [&]()
        {
            ++m_cycle;
            if ((macRingMask | clipRingMask) != 0u || m_fdiv.valid || sc.efuMask != 0u) [[unlikely]]
            {
                const uint32_t slot = static_cast<uint32_t>(m_cycle) & 3u;
                const uint8_t bit = static_cast<uint8_t>(1u << slot);
                if (macRingMask & bit)
                {
                    m_state.mac = macRing[slot];
                    macRingMask &= static_cast<uint8_t>(~bit);
                }
                if (clipRingMask & bit)
                {
                    m_state.clip = clipRing[slot];
                    clipRingMask &= static_cast<uint8_t>(~bit);
                }
                if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
                {
                    m_state.q = m_fdiv.value;
                    m_fdiv.valid = false;
                }
                if (sc.efuMask != 0u) [[unlikely]]
                    commitReadyPipelines();
            }
        };

        auto advanceFastTo = [&](uint64_t targetCycle)
        {
            while (m_cycle < targetCycle)
                advanceRingOne();
        };

        auto execFastUpper = [&](const FastVuPair &fp)
        {
            const uint8_t uOp = fp.uOp;
            if (uOp == FU_NOP)
                return;
            const uint8_t dest = fp.uDest;
            const bool needMac = (fp.flags & 0x40u) != 0u;
            switch (uOp)
            {
            case FU_MADDbc:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc]))), dest, needMac);
                return;
            case FU_MADDAbc:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc]))), dest, needMac);
                return;
            case FU_MULAbc:
                finishFmac(m_state.acc, true, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest, needMac);
                return;
            case FU_MULbc:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest, needMac);
                return;
            case FU_ADDbc:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest, needMac);
                return;
            case FU_SUBbc:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest, needMac);
                return;
            case FU_MSUBbc:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc]))), dest, needMac);
                return;
            case FU_MAXbc:
                if (fp.uFd != 0u) storeMaskPs(m_state.vf[fp.uFd], _mm_max_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest);
                return;
            case FU_MINIbc:
                if (fp.uFd != 0u) storeMaskPs(m_state.vf[fp.uFd], _mm_min_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest);
                return;
            case FU_MULq:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q)), dest, needMac);
                return;
            case FU_MULi:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest, needMac);
                return;
            case FU_MAXi:
                if (fp.uFd != 0u) storeMaskPs(m_state.vf[fp.uFd], _mm_max_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest);
                return;
            case FU_MINIi:
                if (fp.uFd != 0u) storeMaskPs(m_state.vf[fp.uFd], _mm_min_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest);
                return;
            case FU_ADDq:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q)), dest, needMac);
                return;
            case FU_MADDq:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q))), dest, needMac);
                return;
            case FU_ADDi:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest, needMac);
                return;
            case FU_MADDi:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i))), dest, needMac);
                return;
            case FU_SUBq:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q)), dest, needMac);
                return;
            case FU_MSUBq:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q))), dest, needMac);
                return;
            case FU_SUBi:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest, needMac);
                return;
            case FU_MSUBi:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i))), dest, needMac);
                return;
            case FU_ADD:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest, needMac);
                return;
            case FU_MADD:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt]))), dest, needMac);
                return;
            case FU_MUL:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest, needMac);
                return;
            case FU_MAX:
                if (fp.uFd != 0u) storeMaskPs(m_state.vf[fp.uFd], _mm_max_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest);
                return;
            case FU_SUB:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest, needMac);
                return;
            case FU_MSUB:
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt]))), dest, needMac);
                return;
            case FU_OPMSUB:
            {
                const __m128 vs = _mm_loadu_ps(m_state.vf[fp.uFs]);
                const __m128 vt = _mm_loadu_ps(m_state.vf[fp.uFt]);
                const __m128 s1 = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
                const __m128 t1 = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
                finishFmac(m_state.vf[fp.uFd], fp.uFd != 0u, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(s1, t1)), dest, needMac);
                return;
            }
            case FU_OPMULA:
            {
                const __m128 vs = _mm_loadu_ps(m_state.vf[fp.uFs]);
                const __m128 vt = _mm_loadu_ps(m_state.vf[fp.uFt]);
                const __m128 s1 = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
                const __m128 t1 = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
                const __m128 prod = _mm_and_ps(_mm_mul_ps(s1, t1), _mm_load_ps(reinterpret_cast<const float *>(kDestMaskU32[0xEu])));
                finishFmac(m_state.acc, true, prod, dest, needMac);
                return;
            }
            case FU_MINI:
                if (fp.uFd != 0u) storeMaskPs(m_state.vf[fp.uFd], _mm_min_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest);
                return;
            case FU_ADDAbc:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest, needMac);
                return;
            case FU_SUBAbc:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc])), dest, needMac);
                return;
            case FU_MSUBAbc:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.vf[fp.uFt][fp.uBc]))), dest, needMac);
                return;
            case FU_ADDA:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest, needMac);
                return;
            case FU_MADDA:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt]))), dest, needMac);
                return;
            case FU_MULA:
                finishFmac(m_state.acc, true, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest, needMac);
                return;
            case FU_SUBA:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt])), dest, needMac);
                return;
            case FU_MSUBA:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_loadu_ps(m_state.vf[fp.uFt]))), dest, needMac);
                return;
            case FU_MULAq:
                finishFmac(m_state.acc, true, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q)), dest, needMac);
                return;
            case FU_MULAi:
                finishFmac(m_state.acc, true, _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest, needMac);
                return;
            case FU_ADDAq:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q)), dest, needMac);
                return;
            case FU_MADDAq:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q))), dest, needMac);
                return;
            case FU_ADDAi:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest, needMac);
                return;
            case FU_MADDAi:
                finishFmac(m_state.acc, true, _mm_add_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i))), dest, needMac);
                return;
            case FU_SUBAq:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q)), dest, needMac);
                return;
            case FU_MSUBAq:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.q))), dest, needMac);
                return;
            case FU_SUBAi:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i)), dest, needMac);
                return;
            case FU_MSUBAi:
                finishFmac(m_state.acc, true, _mm_sub_ps(_mm_loadu_ps(m_state.acc), _mm_mul_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), _mm_set1_ps(m_state.i))), dest, needMac);
                return;
            case FU_ABS:
                if (fp.uFt != 0u) storeMaskPs(m_state.vf[fp.uFt], _mm_and_ps(_mm_loadu_ps(m_state.vf[fp.uFs]), kSignClear), dest);
                return;
            case FU_ITOF0:
            case FU_ITOF4:
            case FU_ITOF12:
            case FU_ITOF15:
            {
                if (fp.uFt == 0u) return;
                static constexpr float kScales[4] = {1.0f, 1.0f / 16.0f, 1.0f / 4096.0f, 1.0f / 32768.0f};
                const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[fp.uFs]));
                __m128 fv = _mm_cvtepi32_ps(iv);
                if (uOp != FU_ITOF0)
                    fv = _mm_mul_ps(fv, _mm_set1_ps(kScales[uOp - FU_ITOF0]));
                storeMaskPs(m_state.vf[fp.uFt], fv, dest);
                return;
            }
            case FU_FTOI0:
            case FU_FTOI4:
            case FU_FTOI12:
            case FU_FTOI15:
            {
                if (fp.uFt == 0u) return;
                static constexpr float kScales[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
                const float scF = kScales[uOp - FU_FTOI0];
                const float *src = m_state.vf[fp.uFs];
                float *dst = m_state.vf[fp.uFt];
                for (int c = 0; c < 4; ++c)
                {
                    if (!(dest & (8u >> c))) continue;
                    const int32_t iv = fastVuFtoi(fastNormOp(src[c]), scF);
                    std::memcpy(&dst[c], &iv, 4);
                }
                return;
            }
            case FU_CLIP:
            {
                uint32_t wBits = 0u;
                std::memcpy(&wBits, &m_state.vf[fp.uFt][3], 4);
                const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
                auto ex = [limit](float val, uint32_t sm) -> bool {
                    uint32_t b; std::memcpy(&b, &val, 4); b ^= sm;
                    return static_cast<int32_t>(b) > limit;
                };
                uint32_t fl = 0u;
                const float *s = m_state.vf[fp.uFs];
                if (ex(s[0], 0u)) fl |= 0x01u;
                if (ex(s[0], 0x80000000u)) fl |= 0x02u;
                if (ex(s[1], 0u)) fl |= 0x04u;
                if (ex(s[1], 0x80000000u)) fl |= 0x08u;
                if (ex(s[2], 0u)) fl |= 0x10u;
                if (ex(s[2], 0x80000000u)) fl |= 0x20u;
                m_workingClip = ((m_workingClip << 6) | fl) & 0xFFFFFFu;
                if (trackClip)
                {
                    const uint32_t slot = static_cast<uint32_t>(m_cycle) & 3u;
                    clipRing[slot] = m_workingClip;
                    clipRingMask |= static_cast<uint8_t>(1u << slot);
                }
                return;
            }
            default:
                execUpper(fp.upper);
                return;
            }
        };

        auto execFastLower = [&](const FastVuPair &fp)
        {
            const uint8_t lOp = fp.lOp;
            if (lOp == FL_NOP)
                return;
            switch (lOp)
            {
            case FL_IBIT:
            {
                float imm = 0.0f;
                std::memcpy(&imm, &fp.lower, 4);
                m_state.i = fastNormOp(imm);
                return;
            }
            case FL_LQ:
            {
                if (fp.lR2 != 0u)
                {
                    const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lR1] + fp.lImm) * 16u) & dataMask;
                    storeMaskPs(m_state.vf[fp.lR2], _mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr)), fp.lDest);
                }
                return;
            }
            case FL_SQ:
            {
                const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lR2] + fp.lImm) * 16u) & dataMask;
                if (fp.lDest == 0xFu)
                    std::memcpy(vuData + addr, m_state.vf[fp.lR1], 16u);
                else
                {
                    uint32_t w[4]; std::memcpy(w, m_state.vf[fp.lR1], 16u);
                    queueStore(addr, w, fp.lDest);
                }
                return;
            }
            case FL_LQI:
            {
                if (fp.lR2 != 0u)
                {
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])) * 16u) & dataMask;
                    storeMaskPs(m_state.vf[fp.lR2], _mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr)), fp.lDest);
                }
                if (fp.lR1 != 0u) m_state.vi[fp.lR1] = static_cast<int16_t>(m_state.vi[fp.lR1] + 1);
                return;
            }
            case FL_SQI:
            {
                const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR2])) * 16u) & dataMask;
                if (fp.lDest == 0xFu)
                    std::memcpy(vuData + addr, m_state.vf[fp.lR1], 16u);
                else
                {
                    uint32_t w[4]; std::memcpy(w, m_state.vf[fp.lR1], 16u);
                    queueStore(addr, w, fp.lDest);
                }
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.vi[fp.lR2] + 1);
                return;
            }
            case FL_LQD:
            {
                if (fp.lR1 != 0u) m_state.vi[fp.lR1] = static_cast<int16_t>(m_state.vi[fp.lR1] - 1);
                if (fp.lR2 != 0u)
                {
                    const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])) * 16u) & dataMask;
                    storeMaskPs(m_state.vf[fp.lR2], _mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr)), fp.lDest);
                }
                return;
            }
            case FL_SQD:
            {
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.vi[fp.lR2] - 1);
                const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR2])) * 16u) & dataMask;
                if (fp.lDest == 0xFu)
                    std::memcpy(vuData + addr, m_state.vf[fp.lR1], 16u);
                else
                {
                    uint32_t w[4]; std::memcpy(w, m_state.vf[fp.lR1], 16u);
                    queueStore(addr, w, fp.lDest);
                }
                return;
            }
            case FL_MOVE:
                if (fp.lR2 != 0u) storeMaskPs(m_state.vf[fp.lR2], _mm_loadu_ps(m_state.vf[fp.lR1]), fp.lDest);
                return;
            case FL_MR32:
            {
                if (fp.lR2 != 0u)
                {
                    const __m128 v = _mm_loadu_ps(m_state.vf[fp.lR1]);
                    storeMaskPs(m_state.vf[fp.lR2], _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 3, 2, 1)), fp.lDest);
                }
                return;
            }
            case FL_IADDI:
            case FL_IADDIU:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.vi[fp.lR1] + fp.lImm);
                return;
            case FL_ISUBIU:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.vi[fp.lR1] - fp.lImm);
                return;
            case FL_IADD:
                if (fp.lR3 != 0u) m_state.vi[fp.lR3] = static_cast<int16_t>(m_state.vi[fp.lR1] + m_state.vi[fp.lR2]);
                return;
            case FL_ISUB:
                if (fp.lR3 != 0u) m_state.vi[fp.lR3] = static_cast<int16_t>(m_state.vi[fp.lR1] - m_state.vi[fp.lR2]);
                return;
            case FL_IAND:
                if (fp.lR3 != 0u) m_state.vi[fp.lR3] = static_cast<int16_t>(m_state.vi[fp.lR1] & m_state.vi[fp.lR2]);
                return;
            case FL_IOR:
                if (fp.lR3 != 0u) m_state.vi[fp.lR3] = static_cast<int16_t>(m_state.vi[fp.lR1] | m_state.vi[fp.lR2]);
                return;
            case FL_ILW:
            {
                const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lR1] + fp.lImm) * 16u) & dataMask;
                const int comp = (fp.lDest & 8u) ? 0 : ((fp.lDest & 4u) ? 1 : ((fp.lDest & 2u) ? 2 : 3));
                uint32_t v; std::memcpy(&v, vuData + addr + comp * 4, 4);
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(v & 0xFFFFu);
                return;
            }
            case FL_ISW:
            {
                const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lR1] + fp.lImm) * 16u) & dataMask;
                const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR2] & 0xFFFF));
                const uint32_t w[4] = {val, val, val, val};
                queueStore(addr, w, fp.lDest);
                return;
            }
            case FL_ILWR:
            {
                const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])) * 16u) & dataMask;
                const int comp = (fp.lDest & 8u) ? 0 : ((fp.lDest & 4u) ? 1 : ((fp.lDest & 2u) ? 2 : 3));
                uint32_t v; std::memcpy(&v, vuData + addr + comp * 4, 4);
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(v & 0xFFFFu);
                return;
            }
            case FL_ISWR:
            {
                const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])) * 16u) & dataMask;
                const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR2] & 0xFFFF));
                const uint32_t w[4] = {val, val, val, val};
                queueStore(addr, w, fp.lDest);
                return;
            }
            case FL_B:
                m_state.branchPending = true;
                m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                m_state.branchDelay = 1u;
                return;
            case FL_BAL:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>((m_state.pc + 16u) / 8u);
                m_state.branchPending = true;
                m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                m_state.branchDelay = 1u;
                return;
            case FL_JR:
                m_state.branchPending = true;
                m_state.branchTarget = (static_cast<uint32_t>(static_cast<uint16_t>(readBranchVi(fp.lR1))) * 8u) & pcMask;
                m_state.branchDelay = 1u;
                return;
            case FL_JALR:
                m_state.branchTarget = (static_cast<uint32_t>(static_cast<uint16_t>(readBranchVi(fp.lR1))) * 8u) & pcMask;
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>((m_state.pc + 16u) / 8u);
                m_state.branchPending = true;
                m_state.branchDelay = 1u;
                return;
            case FL_IBNE:
                if (static_cast<int16_t>(readBranchVi(fp.lR1)) != static_cast<int16_t>(readBranchVi(fp.lR2)))
                {
                    m_state.branchPending = true;
                    m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                    m_state.branchDelay = 1u;
                }
                return;
            case FL_IBEQ:
                if (static_cast<int16_t>(readBranchVi(fp.lR1)) == static_cast<int16_t>(readBranchVi(fp.lR2)))
                {
                    m_state.branchPending = true;
                    m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                    m_state.branchDelay = 1u;
                }
                return;
            case FL_IBLTZ:
                if (static_cast<int16_t>(readBranchVi(fp.lR1)) < 0)
                {
                    m_state.branchPending = true;
                    m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                    m_state.branchDelay = 1u;
                }
                return;
            case FL_IBGTZ:
                if (static_cast<int16_t>(readBranchVi(fp.lR1)) > 0)
                {
                    m_state.branchPending = true;
                    m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                    m_state.branchDelay = 1u;
                }
                return;
            case FL_IBLEZ:
                if (static_cast<int16_t>(readBranchVi(fp.lR1)) <= 0)
                {
                    m_state.branchPending = true;
                    m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                    m_state.branchDelay = 1u;
                }
                return;
            case FL_IBGEZ:
                if (static_cast<int16_t>(readBranchVi(fp.lR1)) >= 0)
                {
                    m_state.branchPending = true;
                    m_state.branchTarget = (m_state.pc + 8u + static_cast<uint32_t>(fp.lImm * 8)) & pcMask;
                    m_state.branchDelay = 1u;
                }
                return;
            case FL_DIV:
            {
                const float num = fastNormOp(m_state.vf[fp.lR1][fp.lR3 & 3u]);
                const float den = fastNormOp(m_state.vf[fp.lR2][(fp.lR3 >> 2) & 3u]);
                float res;
                uint32_t statusDi = 0u;
                if (den == 0.0f)
                {
                    statusDi = (num == 0.0f) ? 0x10u : 0x20u;
                    res = (std::signbit(num) != std::signbit(den)) ? -3.4028234663852886e+38f : 3.4028234663852886e+38f;
                }
                else
                {
                    res = num / den;
                }
                queueQ(res, 7u, statusDi);
                return;
            }
            case FL_SQRT:
            {
                const float val = fastNormOp(m_state.vf[fp.lR2][fp.lR3]);
                queueQ(std::sqrt(std::fabs(val)), 7u, val < 0.0f ? 0x10u : 0u);
                return;
            }
            case FL_RSQRT:
            {
                const float num = fastNormOp(m_state.vf[fp.lR1][fp.lR3 & 3u]);
                const float rad = fastNormOp(m_state.vf[fp.lR2][(fp.lR3 >> 2) & 3u]);
                const float den = std::sqrt(std::fabs(rad));
                uint32_t statusDi = rad < 0.0f ? 0x10u : 0u;
                float res;
                if (den != 0.0f)
                    res = num / den;
                else
                {
                    statusDi = (num == 0.0f) ? 0x10u : 0x20u;
                    res = std::signbit(num) ? -3.4028234663852886e+38f : 3.4028234663852886e+38f;
                }
                queueQ(res, 13u, statusDi);
                return;
            }
            case FL_WAITQ:
            case FL_WAITP:
                return;
            case FL_MFP:
                if (fp.lR2 != 0u) storeMaskPs(m_state.vf[fp.lR2], _mm_set1_ps(m_state.p), fp.lDest);
                return;
            case FL_MTIR:
            {
                uint32_t fval; std::memcpy(&fval, &m_state.vf[fp.lR1][fp.lR3], 4);
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(fval & 0xFFFFu);
                return;
            }
            case FL_MFIR:
            {
                if (fp.lR2 != 0u)
                {
                    const int32_t val = static_cast<int16_t>(m_state.vi[fp.lR1] & 0xFFFF);
                    float f; std::memcpy(&f, &val, 4);
                    storeMaskPs(m_state.vf[fp.lR2], _mm_set1_ps(f), fp.lDest);
                }
                return;
            }
            case FL_XTOP:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.top & 0x3FFu);
                return;
            case FL_XITOP:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.itop & 0x3FFu);
                return;
            case FL_XGKICK:
                startXgkick(static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])));
                return;
            case FL_FCAND:
                m_state.vi[1] = ((m_state.clip & (fp.lower & 0xFFFFFFu)) != 0u) ? 1 : 0;
                return;
            case FL_FCEQ:
                m_state.vi[1] = ((m_state.clip & 0xFFFFFFu) == (fp.lower & 0xFFFFFFu)) ? 1 : 0;
                return;
            case FL_FCOR:
                m_state.vi[1] = ((m_state.clip | (fp.lower & 0xFFFFFFu)) == 0xFFFFFFu) ? 1 : 0;
                return;
            case FL_FCSET:
                m_workingClip = fp.lower & 0xFFFFFFu;
                if (trackClip)
                {
                    const uint32_t slot = static_cast<uint32_t>(m_cycle) & 3u;
                    clipRing[slot] = m_workingClip;
                    clipRingMask |= static_cast<uint8_t>(1u << slot);
                }
                return;
            case FL_FCGET:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.clip & 0x0FFFu);
                return;
            case FL_FMEQ:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = ((m_state.mac & 0xFFFFu) == static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1]))) ? 1 : 0;
                return;
            case FL_FMAND:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.mac & static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])));
                return;
            case FL_FMOR:
                if (fp.lR2 != 0u) m_state.vi[fp.lR2] = static_cast<int16_t>(m_state.mac | static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lR1])));
                return;
            default:
                execLower(fp.lower, vuData, dataSize, gs, memory, fp.upper);
                return;
            }
        };

        const uint32_t pairCountLimit = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
        while (m_cycle < budgetEnd && !m_stopRequested)
        {
            if (m_state.pc + 8u > codeSize)
                break;

#ifdef PS2X_VU1_X64_JIT
            if (!m_state.branchPending && !m_state.ebit && !m_state.haltAfterDelaySlot && sc.efuMask == 0u)
            {
                const uint32_t pcIdx = m_state.pc >> 3u;
                const Vu1JitBlock &blk = s_activeJitBlocks[pcIdx].compiled
                                             ? s_activeJitBlocks[pcIdx]
                                             : getOrCompileVu1JitBlock(pcIdx, pairCountLimit);
                const uint64_t maxSteps = budgetEnd - m_cycle;
                if (blk.len > 0u && blk.cycles <= maxSteps &&
                    (!(blk.flags & kJitStartsWithBranch) || !m_viBranchBackupValid))
                {
                    bool canRun = true;
                    bool commitFdivEarly = false;
                    bool flushMacEarly = false;
                    bool flushClipEarly = false;

                    if (m_fdiv.valid)
                    {
                        const uint64_t d = (m_fdiv.readyCycle > m_cycle) ? (m_fdiv.readyCycle - m_cycle) : 0u;
                        if (d == 0u)
                        {
                            commitFdivEarly = true;
                        }
                        else if (blk.flags & kJitNeedsCleanFdiv)
                        {
                            if (((blk.cycles >= d && blk.firstFdivIdx >= d && (blk.firstQRead == 0xFFu || blk.firstQRead >= d)) ||
                                 (!(blk.flags & kJitSelfLoop) && (macRingMask | clipRingMask) == 0u &&
                                  ((blk.flags & kJitHasLeadingWaitq) ||
                                   (blk.firstQRead == 0xFFu || blk.firstQRead >= blk.firstFdivIdx)))))
                                commitFdivEarly = true;
                            else
                                canRun = false;
                        }
                        else if (blk.lastQRead != 0xFFu && static_cast<uint64_t>(blk.lastQRead) >= d)
                        {
                            if (blk.cycles >= d && blk.firstQRead >= d)
                                commitFdivEarly = true;
                            else
                                canRun = false;
                        }
                    }

                    if (canRun && macRingMask != 0u)
                    {
                        if (blk.stallsFdiv)
                        {
                            canRun = false;
                        }
                        else
                        {
                            uint32_t minD = 5u, maxD = 0u;
                            for (uint32_t d = 1u; d <= 4u; ++d)
                            {
                                if (macRingMask & (1u << (static_cast<uint32_t>(m_cycle + d) & 3u)))
                                {
                                    if (d < minD) minD = d;
                                    maxD = d;
                                }
                            }
                            if (blk.cycles >= maxD &&
                                (blk.firstMacRead == 0xFFu || blk.firstMacRead >= maxD))
                                flushMacEarly = true;
                            else if ((blk.firstMacRead != 0xFFu && blk.lastMacRead >= minD) ||
                                     ((blk.flags & kJitWritesMac) && blk.cycles >= 4u))
                                canRun = false;
                        }
                    }

                    if (canRun && clipRingMask != 0u)
                    {
                        if (blk.stallsFdiv || (blk.flags & kJitHasFcset))
                        {
                            canRun = false;
                        }
                        else
                        {
                            uint32_t minD = 5u, maxD = 0u;
                            for (uint32_t d = 1u; d <= 4u; ++d)
                            {
                                if (clipRingMask & (1u << (static_cast<uint32_t>(m_cycle + d) & 3u)))
                                {
                                    if (d < minD) minD = d;
                                    maxD = d;
                                }
                            }
                            if (blk.cycles >= maxD &&
                                (blk.firstClipRead == 0xFFu || blk.firstClipRead >= maxD))
                                flushClipEarly = true;
                            else if ((blk.firstClipRead != 0xFFu && blk.lastClipRead >= minD) ||
                                     ((blk.flags & kJitWritesClip) && blk.cycles >= 4u))
                                canRun = false;
                        }
                    }

                    if (canRun)
                    {
                        if (vuProf) ++vuProfScope.jitB;
                        if (commitFdivEarly)
                        {
                            m_state.q = m_fdiv.value;
                            m_fdiv.valid = false;
                        }
                        if (flushMacEarly)
                        {
                            for (uint32_t d = 1u; d <= 4u; ++d)
                            {
                                const uint32_t slot = static_cast<uint32_t>(m_cycle + d) & 3u;
                                const uint8_t bit = static_cast<uint8_t>(1u << slot);
                                if (macRingMask & bit)
                                {
                                    m_state.mac = macRing[slot];
                                    macRingMask &= static_cast<uint8_t>(~bit);
                                }
                            }
                        }
                        if (flushClipEarly)
                        {
                            for (uint32_t d = 1u; d <= 4u; ++d)
                            {
                                const uint32_t slot = static_cast<uint32_t>(m_cycle + d) & 3u;
                                const uint8_t bit = static_cast<uint8_t>(1u << slot);
                                if (clipRingMask & bit)
                                {
                                    m_state.clip = clipRing[slot];
                                    clipRingMask &= static_cast<uint8_t>(~bit);
                                }
                            }
                        }
                        if (blk.flags & kJitWritesClip)
                            s_vu1JitConsts.workingClip = m_workingClip;

                        uint32_t nextPc = 0u;
                        uint32_t executedSteps = blk.len;
                        uint32_t executedCycles = blk.cycles;
                        if (blk.flags & kJitSelfLoop)
                        {
                            const uint32_t maxIters = static_cast<uint32_t>(std::min<uint64_t>(1024ull, maxSteps / blk.cycles));
                            const uint64_t res = reinterpret_cast<Vu1JitLoopFn>(blk.fn)(&m_state, vuData, dataMask, &s_vu1JitConsts, maxIters);
                            nextPc = static_cast<uint32_t>(res & 0xFFFFu);
                            const uint32_t iters = static_cast<uint32_t>(res >> 32u);
                            executedSteps = iters * blk.len;
                            executedCycles = iters * blk.cycles;
                        }
                        else
                        {
                            nextPc = blk.fn(&m_state, vuData, dataMask, &s_vu1JitConsts);
                        }
                        if (blk.flags & kJitWritesClip)
                            m_workingClip = s_vu1JitConsts.workingClip;
                        m_viBranchBackupValid = false;
                        if (blk.outDelayedViReg != 0u)
                            recordViWriteForBranch(blk.outDelayedViReg, s_vu1JitConsts.outDelayedViVal);
                        m_state.pc = nextPc;
                        if ((macRingMask | clipRingMask) != 0u)
                        {
                            const uint32_t steps = std::min<uint32_t>(executedCycles, 4u);
                            for (uint32_t d = 1u; d <= steps; ++d)
                            {
                                const uint32_t slot = static_cast<uint32_t>(m_cycle + d) & 3u;
                                const uint8_t bit = static_cast<uint8_t>(1u << slot);
                                if (macRingMask & bit)
                                {
                                    m_state.mac = macRing[slot];
                                    macRingMask &= static_cast<uint8_t>(~bit);
                                }
                                if (clipRingMask & bit)
                                {
                                    m_state.clip = clipRing[slot];
                                    clipRingMask &= static_cast<uint8_t>(~bit);
                                }
                            }
                        }
                        m_cycle += executedCycles;
                        if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
                        {
                            m_state.q = m_fdiv.value;
                            m_fdiv.valid = false;
                        }
                        if (blk.outPendingQRem != 0u)
                        {
                            m_fdiv.value = s_vu1JitConsts.outPendingQ;
                            m_fdiv.readyCycle = m_cycle + blk.outPendingQRem;
                            m_fdiv.valid = true;
                        }
                        if (blk.outMacMask != 0u)
                        {
                            for (uint32_t d = 1u; d <= 3u; ++d)
                            {
                                if (blk.outMacMask & (1u << (d - 1u)))
                                {
                                    const uint32_t pipeSlot = (blk.cycles + d - 4u) & 3u;
                                    const uint32_t ringSlot = static_cast<uint32_t>(m_cycle + d) & 3u;
                                    macRing[ringSlot] = static_cast<uint16_t>(s_vu1JitConsts.macPipe[pipeSlot]);
                                    macRingMask |= static_cast<uint8_t>(1u << ringSlot);
                                }
                            }
                        }
                        if (blk.outClipMask != 0u)
                        {
                            for (uint32_t d = 1u; d <= 3u; ++d)
                            {
                                if (blk.outClipMask & (1u << (d - 1u)))
                                {
                                    const uint32_t pipeSlot = (blk.cycles + d - 4u) & 3u;
                                    const uint32_t ringSlot = static_cast<uint32_t>(m_cycle + d) & 3u;
                                    clipRing[ringSlot] = s_vu1JitConsts.clipPipe[pipeSlot];
                                    clipRingMask |= static_cast<uint8_t>(1u << ringSlot);
                                }
                            }
                        }
                        // Tight clean-state (and clean-FDIV-pipelined) JIT chaining inner loop!
                        if ((macRingMask | clipRingMask) == 0u && !m_viBranchBackupValid)
                        {
                            s_vu1JitConsts.workingClip = m_workingClip;
                            while (m_cycle + 256u < budgetEnd && m_state.pc + 8u <= codeSize)
                            {
                                const Vu1JitBlock &nb = s_activeJitBlocks[m_state.pc >> 3u];
                                if (!m_fdiv.valid)
                                {
                                    if (nb.fastChainable)
                                    {
                                        m_state.pc = nb.fn(&m_state, vuData, dataMask, &s_vu1JitConsts);
                                        m_cycle += nb.cycles;
                                    }
                                    else if ((nb.flags & kJitSelfLoop) && nb.outPendingQRem == 0u && nb.outMacMask == 0u &&
                                             nb.outClipMask == 0u && nb.outDelayedViReg == 0u && nb.cycles > 0u)
                                    {
                                        const uint32_t maxIters = static_cast<uint32_t>(std::min<uint64_t>(1024ull, (budgetEnd - m_cycle) / nb.cycles));
                                        if (maxIters == 0u)
                                            break;
                                        const uint64_t res = reinterpret_cast<Vu1JitLoopFn>(nb.fn)(&m_state, vuData, dataMask, &s_vu1JitConsts, maxIters);
                                        m_state.pc = static_cast<uint32_t>(res & 0xFFFFu);
                                        const uint32_t iters = static_cast<uint32_t>(res >> 32u);
                                        m_cycle += iters * nb.cycles;
                                    }
                                    else if (nb.fn != nullptr && !(nb.flags & kJitSelfLoop) &&
                                             nb.outMacMask == 0u && nb.outClipMask == 0u && nb.outDelayedViReg == 0u &&
                                             nb.outPendingQRem != 0u)
                                    {
                                        m_state.pc = nb.fn(&m_state, vuData, dataMask, &s_vu1JitConsts);
                                        m_cycle += nb.cycles;
                                        m_fdiv.value = s_vu1JitConsts.outPendingQ;
                                        m_fdiv.readyCycle = m_cycle + nb.outPendingQRem;
                                        m_fdiv.valid = true;
                                    }
                                    else
                                    {
                                        break;
                                    }
                                }
                                else
                                {
                                    // Software-pipelined FDIV chaining: when m_fdiv completes before firstQRead & firstFdivIdx
                                    if (nb.fn != nullptr && !(nb.flags & (kJitSelfLoop | kJitHasLeadingWaitq)) &&
                                        nb.outMacMask == 0u && nb.outClipMask == 0u && nb.outDelayedViReg == 0u)
                                    {
                                        const uint64_t d = (m_fdiv.readyCycle > m_cycle) ? (m_fdiv.readyCycle - m_cycle) : 0ull;
                                        if (d == 0ull || (nb.cycles >= d && nb.firstQRead >= d && nb.firstFdivIdx >= d))
                                        {
                                            m_state.q = m_fdiv.value;
                                            m_fdiv.valid = false;
                                            m_state.pc = nb.fn(&m_state, vuData, dataMask, &s_vu1JitConsts);
                                            m_cycle += nb.cycles;
                                            if (nb.outPendingQRem != 0u)
                                            {
                                                m_fdiv.value = s_vu1JitConsts.outPendingQ;
                                                m_fdiv.readyCycle = m_cycle + nb.outPendingQRem;
                                                m_fdiv.valid = true;
                                            }
                                            continue;
                                        }
                                    }
                                    break;
                                }
                            }
                            m_workingClip = s_vu1JitConsts.workingClip;
                        }
                        continue;
                    }
                }
            }
#endif

            if (vuProf) ++vuProfScope.interpS;
            const FastVuPair &fp = s_activeFastCache[m_state.pc >> 3u];
            if (fp.flags & 32u) [[unlikely]]
            {
                const DecodedInstructionPair &d = m_decodedCodeCache[m_state.pc >> 3u];
                reportReservedInstruction(d.upperUsage.reserved, d.upperUsage.reserved ? d.upper : d.lower);
                break;
            }

            if (fp.preStall != 0u || (fp.flags & 0x80u)) [[unlikely]]
            {
                uint64_t rdy = m_cycle + fp.preStall;
                if (fp.flags & 0x80u)
                {
                    if (fp.lOp == FL_WAITQ || fp.lOp == FL_DIV || fp.lOp == FL_SQRT || fp.lOp == FL_RSQRT)
                    {
                        if (m_fdiv.valid && m_fdiv.readyCycle > rdy)
                            rdy = m_fdiv.readyCycle;
                    }
                    else if (fp.lOp == FL_WAITP)
                    {
                        uint32_t em = sc.efuMask;
                        while (em)
                        {
                            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(em));
                            em &= em - 1u;
                            if (m_efu[idx].readyCycle > rdy)
                                rdy = m_efu[idx].readyCycle;
                        }
                    }
                    else if (m_efuResourceReady > rdy)
                    {
                        rdy = m_efuResourceReady;
                    }
                }
                if (rdy > m_cycle)
                {
                    const uint64_t target = std::min(rdy, budgetEnd);
                    advanceFastTo(target);
                    if (m_cycle >= budgetEnd)
                        break;
                }
            }

            const int32_t oldVi = fp.writtenVi ? m_state.vi[fp.writtenVi] : 0;

            if (fp.shadowReg != 0u) [[unlikely]]
            {
                const __m128 oldVf = _mm_loadu_ps(m_state.vf[fp.shadowReg]);
                execFastUpper(fp);
                const __m128 upperVf = _mm_loadu_ps(m_state.vf[fp.shadowReg]);
                _mm_storeu_ps(m_state.vf[fp.shadowReg], oldVf);
                execFastLower(fp);
                _mm_storeu_ps(m_state.vf[fp.shadowReg], upperVf);
            }
            else
            {
                execFastUpper(fp);
                execFastLower(fp);
            }

            m_viBranchBackupValid = false;
            if (fp.writtenVi != 0u && (fp.flags & 8u))
                recordViWriteForBranch(fp.writtenVi, oldVi);

            uint32_t nextPc = m_state.pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            m_state.pc = nextPc;

            if (m_state.branchPending)
            {
                if (m_state.branchDelay == 0u)
                {
                    m_state.pc = m_state.branchTarget;
                    m_state.branchPending = false;
                }
                else
                {
                    --m_state.branchDelay;
                }
            }

            const bool dHalt = (fp.flags & 2u) && m_state.dBitEnabled;
            const bool tHalt = (fp.flags & 4u) && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            if (m_state.haltAfterDelaySlot) [[unlikely]]
            {
                m_state.stoppedByD = m_pendingHaltD;
                m_state.stoppedByT = m_pendingHaltT;
                programEnded = true;
            }
            else if (m_state.ebit) [[unlikely]]
            {
                programEnded = true;
            }
            else if (haltBit && !(fp.flags & 16u)) [[unlikely]]
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (fp.flags & 1u) [[unlikely]]
            {
                m_state.ebit = true;
            }
            else if (haltBit) [[unlikely]]
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }

            advanceRingOne();
            if (programEnded)
                break;
        }

        if (programEnded)
        {
            for (uint32_t i = 0; i < 4u && (macRingMask || clipRingMask); ++i)
                advanceRingOne();
        }
        else
        {
            if (!m_stopRequested && m_cycle >= budgetEnd)
            {
                static uint32_t s_abortLogs = 0u;
                if (s_abortLogs < 16u)
                {
                    ++s_abortLogs;
                    std::printf("[VU1_BUDGET_ABORT] fast pc=0x%04x cycles=%u\n", m_state.pc, maxCycles);
                    std::fflush(stdout);
                }
            }
            if (macRingMask || clipRingMask)
        {
            for (uint32_t d = 1u; d <= 4u; ++d)
            {
                const uint32_t slot = static_cast<uint32_t>(m_cycle + d) & 3u;
                const uint8_t bit = static_cast<uint8_t>(1u << slot);
                if (macRingMask & bit)
                {
                    const uint32_t freeMask = (~sc.flagMask) & ((1u << kMaxFlagEntries) - 1u);
                    if (freeMask)
                    {
                        const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                        sc.flagMask |= (1u << idx);
                        auto &e = m_flagPipeline[idx];
                        e = {}; e.valid = true; e.readyCycle = m_cycle + d; e.mac = macRing[slot]; e.writesMac = true;
                    }
                }
                if (clipRingMask & bit)
                {
                    const uint32_t freeMask = (~sc.flagMask) & ((1u << kMaxFlagEntries) - 1u);
                    if (freeMask)
                    {
                        const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                        sc.flagMask |= (1u << idx);
                        auto &e = m_flagPipeline[idx];
                        e = {}; e.valid = true; e.readyCycle = m_cycle + d; e.clip = clipRing[slot]; e.writesClip = true;
                    }
                }
            }
            }
        }
    }
    else
    {
        DecodedInstructionPair fallbackDecoded{};
        while (m_cycle < budgetEnd && !m_stopRequested)
        {
            if (m_state.pc + 8u > codeSize)
                break;

            const DecodedInstructionPair *decodedPtr = nullptr;
            if (useDecodedCache && (m_state.pc & 7u) == 0u && (m_state.pc >> 3u) < kMaxDecodedPairs)
            {
                decodedPtr = &m_decodedCodeCache[m_state.pc >> 3u];
            }
            else
            {
                fallbackDecoded = decodeInstructionPair(vuCode, m_state.pc);
                decodedPtr = &fallbackDecoded;
            }
            const DecodedInstructionPair &decoded = *decodedPtr;

            if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
            {
                reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
                break;
            }

            uint64_t readyCycle = calculatePairReadyCycle(decoded);
            while (readyCycle > m_cycle)
            {
                if (readyCycle >= budgetEnd)
                {
                    advanceTo(budgetEnd);
                    break;
                }
                advanceTo(readyCycle);
                readyCycle = calculatePairReadyCycle(decoded);
            }
            if (m_cycle >= budgetEnd)
                break;

            uint8_t writtenVi = 0u;
            int32_t oldVi = 0;
            if (const uint32_t viW = static_cast<uint32_t>(decoded.lowerUsage.viWrite & 0xFFFEu))
            {
                writtenVi = static_cast<uint8_t>(std::countr_zero(viW));
                oldVi = m_state.vi[writtenVi];
            }

            if (decoded.iBit)
            {
                execUpper(decoded.upper);
                float immediate = 0.0f;
                std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
                m_state.i = fastNormOp(immediate);
            }
            else if (decoded.upperVfShadowReg != 0u)
            {
                float oldVf[4];
                float upperVf[4];
                std::memcpy(oldVf, m_state.vf[decoded.upperVfShadowReg], sizeof(oldVf));
                execUpper(decoded.upper);
                std::memcpy(upperVf, m_state.vf[decoded.upperVfShadowReg], sizeof(upperVf));
                std::memcpy(m_state.vf[decoded.upperVfShadowReg], oldVf, sizeof(oldVf));
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
                std::memcpy(m_state.vf[decoded.upperVfShadowReg], upperVf, sizeof(upperVf));
            }
            else
            {
                execUpper(decoded.upper);
                execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            }

            m_viBranchBackupValid = false;

            if (writtenVi != 0u)
            {
                m_state.vi[writtenVi] = static_cast<int16_t>(m_state.vi[writtenVi]);
                if (decoded.lowerUsage.delaysNextBranchRead)
                    recordViWriteForBranch(writtenVi, oldVi);
            }

            markPairWrites(decoded);

            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            m_state.vi[0] = 0;

            uint32_t nextPc = m_state.pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            m_state.pc = nextPc;

            if (m_state.branchPending)
            {
                if (m_state.branchDelay == 0u)
                {
                    m_state.pc = m_state.branchTarget & microAddressMask();
                    m_state.branchPending = false;
                }
                else
                {
                    --m_state.branchDelay;
                }
            }

            const bool dHalt = decoded.dBit && m_state.dBitEnabled;
            const bool tHalt = decoded.tBit && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

            if (m_state.haltAfterDelaySlot)
            {
                m_state.stoppedByD = m_pendingHaltD;
                m_state.stoppedByT = m_pendingHaltT;
                programEnded = true;
            }
            else if (m_state.ebit)
                programEnded = true;
            else if (haltBit && !haltBranch)
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (decoded.eBit)
                m_state.ebit = true;
            else if (haltBranch)
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }

            advanceOneCycle();
            if (programEnded)
                break;
        }
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    m_state.cycles = m_cycle;
    _mm_setcsr(prevMxcsr);
}

namespace ps2_state
{
    void saveVuState(const VU1Interpreter &vu, std::vector<uint8_t> &out)
    {
        BinWriter w{out};
        const VU1State &st = vu.state();
        w.writePod(st);
    }

    bool loadVuState(VU1Interpreter &vu, const uint8_t *&cur, const uint8_t *end)
    {
        BinReader r{cur, end};
        VU1State st{};
        if (!r.readPod(st))
            return false;
        vu.reset();
        vu.state() = st;
        cur = r.cur;
        return r.ok;
    }

    void invalidateVuCaches()
    {
        resetAllVu1ProgCaches();
    }
}
