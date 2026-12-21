#pragma once

#include "ps2_vk_host.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace shsm_prompt
{
    enum PromptTexKind : uint8_t
    {
        PROMPT_NONE = 0,
        PROMPT_FONT_EUR = 1,          // 256x64 T8
        PROMPT_UI_X = 2,              // 32x32  T4
        PROMPT_UI_SQUARE = 3,         // 32x32  T4
        PROMPT_UI_LEFT_STICK = 4,     // 32x32  T4
        PROMPT_GESTURE_CROSS = 5,     // 32x32  T8
        PROMPT_GESTURE_CIRCLE = 6,    // 32x32  T8
        PROMPT_GESTURE_SQUARE = 7,    // 32x32  T8
        PROMPT_GESTURE_TRIANGLE = 8,  // 32x32  T8
    };

    inline uint8_t classifyPromptTexture(uint32_t w, uint32_t h, uint8_t tpsm, uint64_t palHash)
    {
        // GS_PSM_T8 == 0x13 (19), GS_PSM_T4 == 0x14 (20)
        if (w == 256u && h == 64u && tpsm == 0x13u && palHash == 0xacfe1777cea43f5dull)
            return PROMPT_FONT_EUR;
        if (w == 32u && h == 32u)
        {
            if (tpsm == 0x14u)
            {
                if (palHash == 0xcb6b2c547579aa28ull) return PROMPT_UI_X;
                if (palHash == 0x8efde74b09a4f6baull) return PROMPT_UI_SQUARE;
                if (palHash == 0x8d98d7bc3321b6faull) return PROMPT_UI_LEFT_STICK;
            }
            else if (tpsm == 0x13u)
            {
                if (palHash == 0x800587737d036558ull) return PROMPT_GESTURE_CROSS;
                if (palHash == 0x53a0392963386bbdull) return PROMPT_GESTURE_CIRCLE;
                if (palHash == 0x08b194de161a7af3ull) return PROMPT_GESTURE_SQUARE;
                if (palHash == 0x57b81ed7fa2c90e8ull) return PROMPT_GESTURE_TRIANGLE;
            }
        }
        return PROMPT_NONE;
    }

    struct ColorRGBA
    {
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
    };

    inline uint32_t packPs2Rgba(float r, float g, float b, float a)
    {
        const uint32_t ri = static_cast<uint32_t>(std::clamp(std::lround(r * 255.0f), 0L, 255L));
        const uint32_t gi = static_cast<uint32_t>(std::clamp(std::lround(g * 255.0f), 0L, 255L));
        const uint32_t bi = static_cast<uint32_t>(std::clamp(std::lround(b * 255.0f), 0L, 255L));
        // CRITICAL: PS2 alpha range is 0..128 (0x80 = fully opaque in main.frag)
        const uint32_t ai = static_cast<uint32_t>(std::clamp(std::lround(a * 128.0f), 0L, 128L));
        return ri | (gi << 8) | (bi << 16) | (ai << 24);
    }

    inline void blendPixel(std::vector<uint32_t> &buf, int bw, int bh, int x, int y, float sr, float sg, float sb, float sa)
    {
        if (x < 0 || y < 0 || x >= bw || y >= bh || sa <= 0.001f)
            return;
        sa = std::clamp(sa, 0.0f, 1.0f);
        uint32_t &dst = buf[static_cast<size_t>(y) * bw + x];
        const float dr = (dst & 0xFFu) / 255.0f;
        const float dg = ((dst >> 8) & 0xFFu) / 255.0f;
        const float db = ((dst >> 16) & 0xFFu) / 255.0f;
        const float da = std::clamp(((dst >> 24) & 0xFFu) / 128.0f, 0.0f, 1.0f);

        const float oa = sa + da * (1.0f - sa);
        if (oa <= 0.001f)
            return;
        const float or_ = (sr * sa + dr * da * (1.0f - sa)) / oa;
        const float og  = (sg * sa + dg * da * (1.0f - sa)) / oa;
        const float ob  = (sb * sa + db * da * (1.0f - sa)) / oa;
        dst = packPs2Rgba(or_, og, ob, oa);
    }

    inline float sdRoundBox(float px, float py, float cx, float cy, float hx, float hy, float r)
    {
        const float dx = std::fabs(px - cx) - (hx - r);
        const float dy = std::fabs(py - cy) - (hy - r);
        const float ox = std::max(dx, 0.0f);
        const float oy = std::max(dy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - r;
    }

    inline float smoothstep01(float edge0, float edge1, float x)
    {
        const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    // Clean 5x7 uppercase bitmap glyphs + arrows/symbols
    inline const uint8_t *getGlyph5x7(char c)
    {
        static constexpr uint8_t kSpace[7] = {0,0,0,0,0,0,0};
        static constexpr uint8_t kA[7] = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
        static constexpr uint8_t kB[7] = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
        static constexpr uint8_t kC[7] = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
        static constexpr uint8_t kD[7] = {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E};
        static constexpr uint8_t kE[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
        static constexpr uint8_t kF[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
        static constexpr uint8_t kG[7] = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E};
        static constexpr uint8_t kH[7] = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
        static constexpr uint8_t kI[7] = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
        static constexpr uint8_t kJ[7] = {0x07,0x02,0x02,0x02,0x12,0x12,0x0C};
        static constexpr uint8_t kK[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
        static constexpr uint8_t kL[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
        static constexpr uint8_t kM[7] = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
        static constexpr uint8_t kN[7] = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
        static constexpr uint8_t kO[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
        static constexpr uint8_t kP[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
        static constexpr uint8_t kQ[7] = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
        static constexpr uint8_t kR[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
        static constexpr uint8_t kS[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
        static constexpr uint8_t kT[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
        static constexpr uint8_t kU[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
        static constexpr uint8_t kV[7] = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
        static constexpr uint8_t kW[7] = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
        static constexpr uint8_t kX[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
        static constexpr uint8_t kY[7] = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
        static constexpr uint8_t kZ[7] = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
        static constexpr uint8_t k0[7] = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
        static constexpr uint8_t k1[7] = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
        static constexpr uint8_t k2[7] = {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F};
        static constexpr uint8_t k3[7] = {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E};
        static constexpr uint8_t k4[7] = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
        static constexpr uint8_t k5[7] = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
        static constexpr uint8_t k6[7] = {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E};
        static constexpr uint8_t k7[7] = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
        static constexpr uint8_t k8[7] = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
        static constexpr uint8_t k9[7] = {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C};
        static constexpr uint8_t kPlus[7] = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
        static constexpr uint8_t kMinus[7] = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
        static constexpr uint8_t kSlash[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
        static constexpr uint8_t kDot[7] = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
        // Special arrow/symbol tokens: '^' = Up, 'v' = Down, '<' = Left, '>' = Right, '\b' = Backspace
        static constexpr uint8_t kUp[7]    = {0x04,0x0E,0x15,0x04,0x04,0x04,0x04};
        static constexpr uint8_t kDown[7]  = {0x04,0x04,0x04,0x04,0x15,0x0E,0x04};
        static constexpr uint8_t kLeft[7]  = {0x00,0x04,0x08,0x1F,0x08,0x04,0x00};
        static constexpr uint8_t kRight[7] = {0x00,0x04,0x02,0x1F,0x02,0x04,0x00};
        static constexpr uint8_t kBksp[7]  = {0x00,0x07,0x0D,0x1F,0x0D,0x07,0x00};

        switch (c)
        {
        case 'A': return kA; case 'B': return kB; case 'C': return kC; case 'D': return kD;
        case 'E': return kE; case 'F': return kF; case 'G': return kG; case 'H': return kH;
        case 'I': return kI; case 'J': return kJ; case 'K': return kK; case 'L': return kL;
        case 'M': return kM; case 'N': return kN; case 'O': return kO; case 'P': return kP;
        case 'Q': return kQ; case 'R': return kR; case 'S': return kS; case 'T': return kT;
        case 'U': return kU; case 'V': return kV; case 'W': return kW; case 'X': return kX;
        case 'Y': return kY; case 'Z': return kZ;
        case '0': return k0; case '1': return k1; case '2': return k2; case '3': return k3;
        case '4': return k4; case '5': return k5; case '6': return k6; case '7': return k7;
        case '8': return k8; case '9': return k9;
        case '+': return kPlus; case '-': return kMinus; case '/': return kSlash; case '.': return kDot;
        case '^': return kUp; case 'v': return kDown; case '<': return kLeft; case '>': return kRight;
        case '\b': return kBksp;
        default: return kSpace;
        }
    }

    inline void drawBitmapText(std::vector<uint32_t> &buf, int bw, int bh,
                               float cx, float cy, float targetW, float targetH,
                               const char *text, float r, float g, float b, float a = 1.0f)
    {
        if (!text || text[0] == '\0')
            return;
        const int len = static_cast<int>(std::strlen(text));
        const float cols = static_cast<float>(len * 6 - 1);
        const float rows = 7.0f;
        const float scale = std::min(targetW / cols, targetH / rows);
        const float drawW = cols * scale;
        const float drawH = rows * scale;
        const float startX = cx - drawW * 0.5f;
        const float startY = cy - drawH * 0.5f;

        // Subtle anti-aliased sampling using 2x2 sub-samples per pixel
        const int ix0 = std::max(0, static_cast<int>(std::floor(startX - 1.5f)));
        const int iy0 = std::max(0, static_cast<int>(std::floor(startY - 1.5f)));
        const int ix1 = std::min(bw - 1, static_cast<int>(std::ceil(startX + drawW + 1.5f)));
        const int iy1 = std::min(bh - 1, static_cast<int>(std::ceil(startY + drawH + 1.5f)));

        auto sampleMask = [&](float px, float py) -> float {
            const float gx = (px - startX) / scale;
            const float gy = (py - startY) / scale;
            if (gx < 0.0f || gy < 0.0f || gx >= cols || gy >= rows)
                return 0.0f;
            const int ci = static_cast<int>(gx) / 6;
            const int colInGlyph = static_cast<int>(gx) % 6;
            const int ri = static_cast<int>(gy);
            if (ci < 0 || ci >= len || colInGlyph >= 5 || ri < 0 || ri >= 7)
                return 0.0f;
            const uint8_t *gRows = getGlyph5x7(text[ci]);
            return ((gRows[ri] >> (4 - colInGlyph)) & 1u) ? 1.0f : 0.0f;
        };

        for (int y = iy0; y <= iy1; ++y)
        {
            for (int x = ix0; x <= ix1; ++x)
            {
                // Soft dark outline/shadow offset by 1px down
                float shadow = 0.0f;
                float fg = 0.0f;
                static constexpr float kSub[2] = {0.25f, 0.75f};
                for (float oy : kSub)
                {
                    for (float ox : kSub)
                    {
                        fg += sampleMask(x + ox, y + oy);
                        shadow += sampleMask(x + ox, y + oy - 1.2f);
                    }
                }
                fg *= 0.25f;
                shadow *= 0.25f;
                if (shadow > 0.01f && fg < 0.99f)
                    blendPixel(buf, bw, bh, x, y, 0.03f, 0.05f, 0.08f, shadow * 0.65f * a);
                if (fg > 0.01f)
                    blendPixel(buf, bw, bh, x, y, r, g, b, fg * a);
            }
        }
    }

    inline void drawKeycap(std::vector<uint32_t> &buf, int bw, int bh,
                           float x0, float y0, float x1, float y1,
                           const char *label,
                           ColorRGBA accent = {0.82f, 0.89f, 0.97f, 1.0f},
                           float cornerFrac = 0.19f)
    {
        const float w = x1 - x0;
        const float h = y1 - y0;
        if (w < 6.0f || h < 6.0f)
            return;

        const float pad = std::max(1.5f, std::min(w, h) * 0.06f);
        const float bx0 = x0 + pad;
        const float by0 = y0 + pad;
        const float bx1 = x1 - pad;
        const float by1 = y1 - pad;
        const float bwBox = bx1 - bx0;
        const float bhBox = by1 - by0;
        const float cx = (bx0 + bx1) * 0.5f;
        const float cy = (by0 + by1) * 0.5f;
        const float r = std::min(bwBox, bhBox) * cornerFrac;
        const float borderW = std::max(1.6f, std::min(bwBox, bhBox) * 0.065f);

        const int ix0 = std::max(0, static_cast<int>(std::floor(x0 - 2.0f)));
        const int iy0 = std::max(0, static_cast<int>(std::floor(y0 - 2.0f)));
        const int ix1 = std::min(bw - 1, static_cast<int>(std::ceil(x1 + 2.0f)));
        const int iy1 = std::min(bh - 1, static_cast<int>(std::ceil(y1 + 2.0f)));

        for (int y = iy0; y <= iy1; ++y)
        {
            for (int x = ix0; x <= ix1; ++x)
            {
                const float px = x + 0.5f;
                const float py = y + 0.5f;

                // Soft outer drop shadow
                const float dShadow = sdRoundBox(px, py - borderW * 0.85f, cx, cy, bwBox * 0.5f, bhBox * 0.5f, r);
                const float shA = 1.0f - smoothstep01(-0.5f, 3.0f, dShadow);
                if (shA > 0.005f)
                    blendPixel(buf, bw, bh, x, y, 0.0f, 0.0f, 0.0f, shA * 0.55f);

                // Keycap outer body
                const float d = sdRoundBox(px, py, cx, cy, bwBox * 0.5f, bhBox * 0.5f, r);
                const float bodyA = 1.0f - smoothstep01(-0.8f, 0.8f, d);
                if (bodyA <= 0.005f)
                    continue;

                const float vGrad = std::clamp((py - by0) / bhBox, 0.0f, 1.0f);
                // 3D rim: darker lower skirt, crisp slate-blue top face
                float cr = 0.14f * (1.0f - vGrad) + 0.06f * vGrad;
                float cg = 0.18f * (1.0f - vGrad) + 0.08f * vGrad;
                float cb = 0.24f * (1.0f - vGrad) + 0.12f * vGrad;

                // Bottom bezel lip (3D thickness)
                const float dTopFace = sdRoundBox(px, py + borderW * 0.55f, cx, cy, bwBox * 0.5f - borderW * 0.9f, bhBox * 0.5f - borderW * 1.15f, r * 0.72f);
                const float inTop = 1.0f - smoothstep01(-0.7f, 0.7f, dTopFace);

                // Outer edge stroke
                const float edgeStroke = smoothstep01(-borderW * 1.05f, -borderW * 0.35f, d);
                const float rimR = accent.r * (0.95f * (1.0f - vGrad) + 0.48f * vGrad);
                const float rimG = accent.g * (0.95f * (1.0f - vGrad) + 0.53f * vGrad);
                const float rimB = accent.b * (0.95f * (1.0f - vGrad) + 0.62f * vGrad);

                // Blend top bevel highlight
                if (inTop > 0.0f)
                {
                    const float topR = 0.20f * (1.0f - vGrad) + 0.11f * vGrad;
                    const float topG = 0.25f * (1.0f - vGrad) + 0.14f * vGrad;
                    const float topB = 0.33f * (1.0f - vGrad) + 0.20f * vGrad;
                    cr = cr * (1.0f - inTop) + topR * inTop;
                    cg = cg * (1.0f - inTop) + topG * inTop;
                    cb = cb * (1.0f - inTop) + topB * inTop;
                }

                // Mix crisp border
                cr = cr * (1.0f - edgeStroke) + rimR * edgeStroke;
                cg = cg * (1.0f - edgeStroke) + rimG * edgeStroke;
                cb = cb * (1.0f - edgeStroke) + rimB * edgeStroke;

                blendPixel(buf, bw, bh, x, y, cr, cg, cb, bodyA);
            }
        }

        if (label && label[0] != '\0')
        {
            const float textW = bwBox * 0.66f;
            const float textH = bhBox * 0.50f;
            drawBitmapText(buf, bw, bh, cx, cy - borderW * 0.42f, textW, textH, label, 0.96f, 0.98f, 1.0f, 1.0f);
        }
    }

    // mode: 1 = LMB (ice blue), 2 = RMB (ice blue), 3 = Mouse Move (arrows), 4 = RMB (coral red for No)
    inline void drawMouseIcon(std::vector<uint32_t> &buf, int bw, int bh,
                              float x0, float y0, float x1, float y1,
                              int mode)
    {
        const float w = x1 - x0;
        const float h = y1 - y0;
        const float cx = (x0 + x1) * 0.5f;
        const float cy = (y0 + y1) * 0.5f;

        const float mh = h * 0.84f;
        const float mw = std::min(w * 0.62f, mh * 0.68f);
        const float hx = mw * 0.5f;
        const float hy = mh * 0.5f;
        const float r = hx * 0.90f;
        const float stroke = std::max(1.8f, mw * 0.055f);
        const float splitY = cy - hy * 0.10f;

        float hiR = 0.36f, hiG = 0.88f, hiB = 1.00f; // Ice blue #5CE1FF
        if (mode == 4)
        {
            hiR = 1.00f; hiG = 0.42f; hiB = 0.47f; // Coral red #FF6B78
        }

        const int ix0 = std::max(0, static_cast<int>(std::floor(x0 - 2.0f)));
        const int iy0 = std::max(0, static_cast<int>(std::floor(y0 - 2.0f)));
        const int ix1 = std::min(bw - 1, static_cast<int>(std::ceil(x1 + 2.0f)));
        const int iy1 = std::min(bh - 1, static_cast<int>(std::ceil(y1 + 2.0f)));

        for (int y = iy0; y <= iy1; ++y)
        {
            for (int x = ix0; x <= ix1; ++x)
            {
                const float px = x + 0.5f;
                const float py = y + 0.5f;

                const float dSh = sdRoundBox(px, py - stroke * 0.8f, cx, cy, hx, hy, r);
                const float shA = 1.0f - smoothstep01(-0.5f, 3.0f, dSh);
                if (shA > 0.005f)
                    blendPixel(buf, bw, bh, x, y, 0.0f, 0.0f, 0.0f, shA * 0.55f);

                const float d = sdRoundBox(px, py, cx, cy, hx, hy, r);
                const float bodyA = 1.0f - smoothstep01(-0.8f, 0.8f, d);
                if (bodyA <= 0.005f)
                    continue;

                const float vGrad = std::clamp((py - (cy - hy)) / mh, 0.0f, 1.0f);
                float cr = 0.16f * (1.0f - vGrad) + 0.08f * vGrad;
                float cg = 0.20f * (1.0f - vGrad) + 0.10f * vGrad;
                float cb = 0.27f * (1.0f - vGrad) + 0.15f * vGrad;

                // Highlight left or right upper button sector
                const bool inUpper = (py < splitY);
                if (inUpper && (mode == 1 || mode == 2 || mode == 4))
                {
                    const bool isLeft = (px < cx);
                    const bool activeSide = (mode == 1) ? isLeft : !isLeft;
                    if (activeSide)
                    {
                        const float sideGrad = 1.0f - 0.25f * vGrad;
                        cr = hiR * sideGrad;
                        cg = hiG * sideGrad;
                        cb = hiB * sideGrad;
                    }
                }

                // Subtle button divider lines
                const float hDiv = 1.0f - smoothstep01(stroke * 0.35f, stroke * 0.8f, std::fabs(py - splitY));
                const float vDiv = (py < splitY) ? (1.0f - smoothstep01(stroke * 0.35f, stroke * 0.8f, std::fabs(px - cx))) : 0.0f;
                const float divMask = std::max(hDiv, vDiv);
                if (divMask > 0.01f)
                {
                    cr = cr * (1.0f - divMask) + 0.06f * divMask;
                    cg = cg * (1.0f - divMask) + 0.08f * divMask;
                    cb = cb * (1.0f - divMask) + 0.12f * divMask;
                }

                // Outer crisp rim
                const float edge = smoothstep01(-stroke * 1.15f, -stroke * 0.30f, d);
                cr = cr * (1.0f - edge) + 0.90f * edge;
                cg = cg * (1.0f - edge) + 0.94f * edge;
                cb = cb * (1.0f - edge) + 0.99f * edge;

                // Scroll wheel pill
                const float dWheel = sdRoundBox(px, py, cx, cy - hy * 0.42f, mw * 0.075f, mh * 0.12f, mw * 0.075f);
                const float wMask = 1.0f - smoothstep01(-0.7f, 0.7f, dWheel);
                if (wMask > 0.01f)
                {
                    cr = cr * (1.0f - wMask) + 0.95f * wMask;
                    cg = cg * (1.0f - wMask) + 0.97f * wMask;
                    cb = cb * (1.0f - wMask) + 1.00f * wMask;
                }

                blendPixel(buf, bw, bh, x, y, cr, cg, cb, bodyA);
            }
        }

        if (mode == 3)
        {
            const float arrowSz = std::min(w, h) * 0.24f;
            drawBitmapText(buf, bw, bh, cx - hx - arrowSz * 0.55f, cy, arrowSz, arrowSz, "<", 0.36f, 0.88f, 1.00f, 1.0f);
            drawBitmapText(buf, bw, bh, cx + hx + arrowSz * 0.55f, cy, arrowSz, arrowSz, ">", 0.36f, 0.88f, 1.00f, 1.0f);
        }
    }

    inline void drawWasdCluster(std::vector<uint32_t> &buf, int bw, int bh, float x0, float y0, float x1, float y1)
    {
        const float w = x1 - x0;
        const float h = y1 - y0;
        const float kw = w / 3.0f;
        const float kh = h / 2.0f;
        drawKeycap(buf, bw, bh, x0 + kw, y0, x0 + kw * 2.0f, y0 + kh, "W");
        drawKeycap(buf, bw, bh, x0, y0 + kh, x0 + kw, y1, "A");
        drawKeycap(buf, bw, bh, x0 + kw, y0 + kh, x0 + kw * 2.0f, y1, "S");
        drawKeycap(buf, bw, bh, x0 + kw * 2.0f, y0 + kh, x1, y1, "D");
    }

    inline void drawArrowsCluster(std::vector<uint32_t> &buf, int bw, int bh, float x0, float y0, float x1, float y1)
    {
        const float w = x1 - x0;
        const float h = y1 - y0;
        const float kw = w / 3.0f;
        const float kh = h / 2.0f;
        drawKeycap(buf, bw, bh, x0 + kw, y0, x0 + kw * 2.0f, y0 + kh, "^");
        drawKeycap(buf, bw, bh, x0, y0 + kh, x0 + kw, y1, "<");
        drawKeycap(buf, bw, bh, x0 + kw, y0 + kh, x0 + kw * 2.0f, y1, "v");
        drawKeycap(buf, bw, bh, x0 + kw * 2.0f, y0 + kh, x1, y1, ">");
    }

    inline void drawUpDownCluster(std::vector<uint32_t> &buf, int bw, int bh, float x0, float y0, float x1, float y1)
    {
        const float h = y1 - y0;
        const float w = x1 - x0;
        const float kh = std::min(h * 0.44f, w * 0.72f);
        const float cy = (y0 + y1) * 0.5f;
        drawKeycap(buf, bw, bh, x0 + w * 0.12f, cy - kh - 2.0f, x1 - w * 0.12f, cy - 2.0f, "^");
        drawKeycap(buf, bw, bh, x0 + w * 0.12f, cy + 2.0f, x1 - w * 0.12f, cy + kh + 2.0f, "v");
    }

    inline void drawAdCluster(std::vector<uint32_t> &buf, int bw, int bh, float x0, float y0, float x1, float y1)
    {
        const float w = x1 - x0;
        const float kw = w * 0.49f;
        const float h = y1 - y0;
        const float kh = std::min(h * 0.85f, kw * 1.15f);
        const float cy = (y0 + y1) * 0.5f;
        drawKeycap(buf, bw, bh, x0, cy - kh * 0.5f, x0 + kw, cy + kh * 0.5f, "A");
        drawKeycap(buf, bw, bh, x1 - kw, cy - kh * 0.5f, x1, cy + kh * 0.5f, "D");
    }

    inline const char *shortKeyLabel(int inputCode)
    {
        static char s_single[4]{};
        if (inputCode >= 'A' && inputCode <= 'Z') { s_single[0] = static_cast<char>(inputCode); s_single[1] = 0; return s_single; }
        if (inputCode >= '0' && inputCode <= '9') { s_single[0] = static_cast<char>(inputCode); s_single[1] = 0; return s_single; }
        switch (inputCode)
        {
        case 32:  return "SPC";
        case 256: return "ESC";
        case 257: case 335: return "ENT";
        case 258: return "TAB";
        case 259: return "\b";
        case 261: return "DEL";
        case 262: return ">";
        case 263: return "<";
        case 264: return "v";
        case 265: return "^";
        case 340: case 344: return "SHFT";
        case 341: case 345: return "CTRL";
        case 342: case 346: return "ALT";
        case -3:  return "MMB";
        case -4:  return "M4";
        case -5:  return "M5";
        default:  return "?";
        }
    }

    inline void drawBoundAction(std::vector<uint32_t> &buf, int bw, int bh,
                                float x0, float y0, float x1, float y1,
                                int inputCode, bool rmbCoral = false)
    {
        if (inputCode == ps2_vk_host::INPUT_MOUSE_LEFT)
        {
            drawMouseIcon(buf, bw, bh, x0, y0, x1, y1, 1);
            return;
        }
        if (inputCode == ps2_vk_host::INPUT_MOUSE_RIGHT)
        {
            drawMouseIcon(buf, bw, bh, x0, y0, x1, y1, rmbCoral ? 4 : 2);
            return;
        }
        drawKeycap(buf, bw, bh, x0, y0, x1, y1, shortKeyLabel(inputCode));
    }

    // Builds 1024x256 (4x of 256x64) HD Font_EUR replacement atlas matching exact UV boxes.
    inline void buildKbmFontEurAtlas(std::vector<uint32_t> &outRgba,
                                     const ps2_vk_host::KeyBindings &kb,
                                     bool yesNoActive,
                                     bool startGameActive,
                                     bool mouseActionActive)
    {
        constexpr int S = 4;
        constexpr int W = 256 * S;
        constexpr int H = 64 * S;
        outRgba.assign(static_cast<size_t>(W) * H, 0u);

        auto box = [](int x0, int y0, int x1, int y1, auto &&fn) {
            fn(static_cast<float>(x0 * S), static_cast<float>(y0 * S),
               static_cast<float>(x1 * S), static_cast<float>(y1 * S));
        };

        // Exact 20 glyph boxes dumped from Font_EUR UV table at 0x794480:
        // 0x01: Cross (Interact / Confirm / Grab / Take Photo)
        box(231, 0, 251, 20, [&](float x0, float y0, float x1, float y1) {
            if (mouseActionActive)
                drawMouseIcon(outRgba, W, H, x0, y0, x1, y1, 1); // LMB ice blue
            else
                drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.interact);
        });
        // 0x02: Circle (Phone / Back / No in UI_YesNo / Back in pointer minigames & camera)
        box(231, 21, 251, 41, [&](float x0, float y0, float x1, float y1) {
            if (yesNoActive || mouseActionActive)
                drawMouseIcon(outRgba, W, H, x0, y0, x1, y1, 4); // RMB coral red = Back/No
            else
                drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.phone);
        });
        // 0x03: Cross alt (Select/Continue)
        box(85, 29, 105, 49, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.interact);
        });
        // 0x04: Circle alt (Back/Cancel)
        box(30, 30, 50, 50, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.cancel);
        });
        // 0x05: Square (Yes in UI_YesNo / Primary Mouse action)
        box(0, 38, 20, 58, [&](float x0, float y0, float x1, float y1) {
            drawMouseIcon(outRgba, W, H, x0, y0, x1, y1, 1); // LMB ice blue = Sí
        });
        // 0x06: Triangle (Flashlight)
        box(203, 42, 223, 62, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.flashlight);
        });
        // 0x07: Start ("COMENZAR EL JUEGO" / Pause)
        box(147, 0, 176, 22, [&](float x0, float y0, float x1, float y1) {
            if (startGameActive)
                drawKeycap(outRgba, W, H, x0, y0, x1, y1, "ENTER", {0.36f, 0.88f, 1.00f, 1.0f});
            else
                drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.pause);
        });
        // 0x08: R2 (Zoom)
        box(177, 0, 203, 24, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.zoom);
        });
        // 0x09: D-Pad Down
        box(60, 0, 87, 28, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.phoneDown);
        });
        // 0x0a: L1 (Flare / Rotate)
        box(203, 25, 230, 41, [&](float x0, float y0, float x1, float y1) {
            drawKeycap(outRgba, W, H, x0, y0, x1, y1, "L1");
        });
        // 0x0b: Left Stick (Walk / Move)
        box(60, 29, 84, 46, [&](float x0, float y0, float x1, float y1) {
            drawWasdCluster(outRgba, W, H, x0, y0, x1, y1);
        });
        // 0x0c: L2 (Sprint)
        box(204, 0, 230, 24, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.sprint);
        });
        // 0x0d: R1 (Look Behind)
        box(116, 26, 143, 42, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.lookBehind);
        });
        // 0x0e: D-Pad (Navigate)
        box(30, 0, 59, 29, [&](float x0, float y0, float x1, float y1) {
            drawArrowsCluster(outRgba, W, H, x0, y0, x1, y1);
        });
        // 0x0f: Square alt (Delete)
        box(224, 42, 244, 62, [&](float x0, float y0, float x1, float y1) {
            drawKeycap(outRgba, W, H, x0, y0, x1, y1, "DEL");
        });
        // 0x10: D-Pad Up/Down
        box(0, 0, 29, 37, [&](float x0, float y0, float x1, float y1) {
            drawUpDownCluster(outRgba, W, H, x0, y0, x1, y1);
        });
        // 0x11: Right Stick alt (Look)
        box(147, 23, 174, 42, [&](float x0, float y0, float x1, float y1) {
            drawMouseIcon(outRgba, W, H, x0, y0, x1, y1, 3);
        });
        // 0x12: Right Stick (Look Around)
        box(175, 25, 202, 44, [&](float x0, float y0, float x1, float y1) {
            drawMouseIcon(outRgba, W, H, x0, y0, x1, y1, 3);
        });
        // 0x13: D-Pad Up
        box(88, 0, 115, 28, [&](float x0, float y0, float x1, float y1) {
            drawBoundAction(outRgba, W, H, x0, y0, x1, y1, kb.phoneUp);
        });
        // 0x14: Rotate Left Stick (Twist)
        box(116, 0, 146, 25, [&](float x0, float y0, float x1, float y1) {
            drawAdCluster(outRgba, W, H, x0, y0, x1, y1);
        });
    }

    // Builds 128x128 (4x of 32x32) HD standalone UI button replacement icon.
    inline void buildKbmStandaloneIcon(std::vector<uint32_t> &outRgba,
                                       uint8_t kind,
                                       const ps2_vk_host::KeyBindings &kb,
                                       bool /*yesNoActive*/)
    {
        constexpr int S = 128;
        outRgba.assign(static_cast<size_t>(S) * S, 0u);
        switch (kind)
        {
        case PROMPT_UI_X:
            drawBoundAction(outRgba, S, S, 8.0f, 8.0f, 120.0f, 120.0f, kb.interact);
            break;
        case PROMPT_UI_SQUARE:
            drawMouseIcon(outRgba, S, S, 8.0f, 8.0f, 120.0f, 120.0f, 1);
            break;
        case PROMPT_UI_LEFT_STICK:
            drawWasdCluster(outRgba, S, S, 4.0f, 14.0f, 124.0f, 114.0f);
            break;
        // Enemy push / grapple QTE cross mapped to Arrow keys
        case PROMPT_GESTURE_TRIANGLE:
            drawKeycap(outRgba, S, S, 8.0f, 8.0f, 120.0f, 120.0f, "^", {0.36f, 0.88f, 1.00f, 1.0f});
            break;
        case PROMPT_GESTURE_CROSS:
            drawKeycap(outRgba, S, S, 8.0f, 8.0f, 120.0f, 120.0f, "v", {0.36f, 0.88f, 1.00f, 1.0f});
            break;
        case PROMPT_GESTURE_SQUARE:
            drawKeycap(outRgba, S, S, 8.0f, 8.0f, 120.0f, 120.0f, "<", {0.36f, 0.88f, 1.00f, 1.0f});
            break;
        case PROMPT_GESTURE_CIRCLE:
            drawKeycap(outRgba, S, S, 8.0f, 8.0f, 120.0f, 120.0f, ">", {0.36f, 0.88f, 1.00f, 1.0f});
            break;
        default:
            break;
        }
    }
} // namespace shsm_prompt
