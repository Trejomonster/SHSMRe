#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace
{
    static inline float fastNormVu(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t exp = bits & 0x7F800000u;
        if (exp != 0u && exp != 0x7F800000u)
            return value;
        bits = (exp == 0u) ? (bits & 0x80000000u) : ((bits & 0x80000000u) | 0x7F7FFFFFu);
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    int32_t vuFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }
}

// ============================================================================
// Upper instructions (FMAC pipeline)
// ============================================================================
void VU1Interpreter::execUpper(uint32_t instr)
{
    m_currentUpperInstruction = instr;
    const uint8_t op = static_cast<uint8_t>(instr & 0x3Fu);
    if (op >= 0x3Cu)
    {
        const uint8_t specialOpFast = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        if (specialOpFast == 0x2Fu || specialOpFast == 0x30u) // NOP
            return;
    }

    const uint8_t dest = DEST(instr);
    const uint8_t ft = FT(instr);
    const uint8_t fs = FS(instr);
    const uint8_t fd = FD(instr);

    float *vd = m_state.vf[fd];
    const float *rawVs = m_state.vf[fs];
    const float *rawVt = m_state.vf[ft];
    const float *rawAcc = m_state.acc;
    auto vs = [rawVs](int c) -> float { return fastNormVu(rawVs[c]); };
    auto vt = [rawVt](int c) -> float { return fastNormVu(rawVt[c]); };
    auto acc = [rawAcc](int c) -> float { return fastNormVu(rawAcc[c]); };
    float result[4];

    // Upper opcode decoding (bits 5:0 of upper word)
    switch (op)
    {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03: // ADDbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) + bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07: // SUBbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) - bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B: // MADDbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F: // MSUBbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13: // MAXbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) { const float s = vs(c); result[c] = (s > bc) ? s : bc; }
        applyDest(vd, result, dest);
        return;
    }
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17: // MINIbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) { const float s = vs(c); result[c] = (s < bc) ? s : bc; }
        applyDest(vd, result, dest);
        return;
    }
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B: // MULbc
    {
        const float bc = vt(op & 3);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) * bc;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x1C: // MULq
    {
        const float q = fastNormVu(m_state.q);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) * q;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x1D: // MAXi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) { const float s = vs(c); result[c] = (s > i) ? s : i; }
        applyDest(vd, result, dest);
        return;
    }
    case 0x1E: // MULi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) * i;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x1F: // MINIi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) { const float s = vs(c); result[c] = (s < i) ? s : i; }
        applyDest(vd, result, dest);
        return;
    }
    case 0x20: // ADDq
    {
        const float q = fastNormVu(m_state.q);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) + q;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x21: // MADDq
    {
        const float q = fastNormVu(m_state.q);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * q;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x22: // ADDi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) + i;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x23: // MADDi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * i;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x24: // SUBq
    {
        const float q = fastNormVu(m_state.q);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) - q;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x25: // MSUBq
    {
        const float q = fastNormVu(m_state.q);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * q;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x26: // SUBi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) - i;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x27: // MSUBi
    {
        const float i = fastNormVu(m_state.i);
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * i;
        applyFmacDest(vd, result, dest);
        return;
    }
    case 0x28: // ADD
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) + vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x29: // MADD
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x2A: // MUL
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) * vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x2B: // MAX
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) { const float s = vs(c), t = vt(c); result[c] = (s > t) ? s : t; }
        applyDest(vd, result, dest);
        return;
    case 0x2C: // SUB
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = vs(c) - vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x2D: // MSUB
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * vt(c);
        applyFmacDest(vd, result, dest);
        return;
    case 0x2E: // OPMSUB
        result[0] = acc(0) - vs(1) * vt(2);
        result[1] = acc(1) - vs(2) * vt(0);
        result[2] = acc(2) - vs(0) * vt(1);
        result[3] = 0.0f;
        applyFmacDest(vd, result, dest);
        return;
    case 0x2F: // MINI
        for (int c = 0; c < 4; c++)
            if (dest & (8u >> c)) { const float s = vs(c), t = vt(c); result[c] = (s < t) ? s : t; }
        applyDest(vd, result, dest);
        return;

    // Upper special group (low op 0x3C..0x3F).
    // Like lower1 special, the real selector is not just bits 5:0.  Dobie decodes:
    //   op = (instr & 0x3) | ((instr >> 4) & 0x7C)
    // Several instructions in this group also use FT as the destination, not FD.
    case 0x3C:
    case 0x3D:
    case 0x3E:
    case 0x3F:
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        float *vtDest = m_state.vf[ft];

        switch (specialOp)
        {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03: // ADDAbc
        {
            const float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) + bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07: // SUBAbc
        {
            const float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) - bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B: // MADDAbc
        {
            const float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x0F: // MSUBAbc
        {
            const float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x10: // ITOF0
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv;
                std::memcpy(&iv, &rawVs[c], 4);
                result[c] = static_cast<float>(iv);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x11: // ITOF4
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv;
                std::memcpy(&iv, &rawVs[c], 4);
                result[c] = static_cast<float>(iv) * (1.0f / 16.0f);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x12: // ITOF12
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv;
                std::memcpy(&iv, &rawVs[c], 4);
                result[c] = static_cast<float>(iv) * (1.0f / 4096.0f);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x13: // ITOF15
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv;
                std::memcpy(&iv, &rawVs[c], 4);
                result[c] = static_cast<float>(iv) * (1.0f / 32768.0f);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x14: // FTOI0
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv = vuFloatToInt(vs(c), 1.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x15: // FTOI4
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv = vuFloatToInt(vs(c), 16.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x16: // FTOI12
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv = vuFloatToInt(vs(c), 4096.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x17: // FTOI15
            for (int c = 0; c < 4; c++)
            {
                if (!(dest & (8u >> c))) continue;
                int32_t iv = vuFloatToInt(vs(c), 32768.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x18:
        case 0x19:
        case 0x1A:
        case 0x1B: // MULAbc
        {
            const float bc = vt(specialOp & 3);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) * bc;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x1C: // MULAq
        {
            const float q = fastNormVu(m_state.q);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) * q;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x1D: // ABS
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = std::fabs(vs(c));
            applyDest(vtDest, result, dest);
            return;
        case 0x1E: // MULAi
        {
            const float i = fastNormVu(m_state.i);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) * i;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x1F: // CLIP
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &m_state.vf[ft][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;

            const auto exceedsClipPlane = [limit](float value, uint32_t signMask)
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                bits ^= signMask;
                int32_t orderedBits = 0;
                std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
                return orderedBits > limit;
            };

            uint32_t flags = 0u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x00000000u))
                flags |= 0x01u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x80000000u))
                flags |= 0x02u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x00000000u))
                flags |= 0x04u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x80000000u))
                flags |= 0x08u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x00000000u))
                flags |= 0x10u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x80000000u))
                flags |= 0x20u;
            queueClip(flags);
            return;
        }
        case 0x20: // ADDAq
        {
            const float q = fastNormVu(m_state.q);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) + q;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x21: // MADDAq
        {
            const float q = fastNormVu(m_state.q);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * q;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x22: // ADDAi
        {
            const float i = fastNormVu(m_state.i);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) + i;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x23: // MADDAi
        {
            const float i = fastNormVu(m_state.i);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * i;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x24: // SUBAq
        {
            const float q = fastNormVu(m_state.q);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) - q;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x25: // MSUBAq
        {
            const float q = fastNormVu(m_state.q);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * q;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x26: // SUBAi
        {
            const float i = fastNormVu(m_state.i);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) - i;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x27: // MSUBAi
        {
            const float i = fastNormVu(m_state.i);
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * i;
            applyFmacDestAcc(result, dest);
            return;
        }
        case 0x28: // ADDA
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) + vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x29: // MADDA
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) + vs(c) * vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x2A: // MULA
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) * vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x2C: // SUBA
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = vs(c) - vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x2D: // MSUBA
            for (int c = 0; c < 4; c++)
                if (dest & (8u >> c)) result[c] = acc(c) - vs(c) * vt(c);
            applyFmacDestAcc(result, dest);
            return;
        case 0x2E: // OPMULA
            result[0] = vs(1) * vt(2);
            result[1] = vs(2) * vt(0);
            result[2] = vs(0) * vt(1);
            result[3] = 0.0f;
            applyFmacDestAcc(result, dest);
            return;
        case 0x2F:
        case 0x30: // NOP
            return;
        default:
            reportReservedInstruction(true, instr);
            return;
        }
    }

    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    default:
        reportReservedInstruction(true, instr);
        return;
    }
}
